#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <memory>
#include "TestPeer.h"
#include <iiLocalLLM.h>
#include "../src/runtimes/Utf8Stream.h"
#include "EventWait.h"
#include <atomic>
#include <chrono>
#include <limits>
#include <thread>

using namespace iiLocalLLM;
using namespace std::chrono_literals;

struct Probe {
    std::atomic<int> loads{0}, unloads{0}, contexts{0}, destroyed{0}, active{0}, peak{0};
    std::atomic<int> preparedDestroyedAfterUnload{0};
    std::uint64_t memoryBytes = 128 * 1024 * 1024;
    std::atomic<bool> started{false}, release{true}, fail{false};
    std::string answer = std::string("가나다");
    std::vector<ConversationRequest> preparedConversations;
    std::int64_t nativeInputTokens=0;
    std::atomic<int> embeddingCalls{0};
    bool invalidEmbedding = false;
};
class FakePromptState final : public RuntimePromptState {
public:
    explicit FakePromptState(std::shared_ptr<Probe> probe) : p(std::move(probe)), unloaded(p->unloads.load()) {}
    ~FakePromptState() override { if (p->unloads.load() > unloaded) ++p->preparedDestroyedAfterUnload; }
private:
    std::shared_ptr<Probe> p;
    int unloaded;
};

class FakeContext final : public RuntimeContext {
public:
    explicit FakeContext(std::shared_ptr<Probe> probe) : p(std::move(probe)) { ++p->contexts; }
    ~FakeContext() override { ++p->destroyed; }
    RuntimeResult generateConversation(const RuntimeConversationPrompt& prompt, const GenerationOptions& options,
        const CancellationToken& cancel, const TextCallback& emitText) override {
        return generate(prompt.tokens, options, cancel, emitText);
    }
    RuntimeResult generate(const TokenList& prompt, const GenerationOptions&,
                           const CancellationToken& cancel, const TextCallback& emitText) override
    {
        ++p->active;
        p->peak = std::max(p->peak.load(), p->active.load());
        struct Exit { Probe* p; ~Exit() { --p->active; } } exit{p.get()};
        p->started = true;
        while (!p->release) { cancel.throwIfCancelled(); std::this_thread::sleep_for(1ms); }
        cancel.throwIfCancelled();
        if (p->fail) throw Error(ErrorCode::RuntimeFailure, std::string("injected failure"));
        int reuse = 0;
        while (reuse < std::min(previous.size(), prompt.size()) && previous[reuse] == prompt[reuse]) ++reuse;
        iiLocalLLM::detail::Utf8Stream decode;
        for (const char ch : p->answer) {
            cancel.throwIfCancelled();
            auto text = decode(std::string_view(&ch,1));
            if (!text.empty() && !emitText(text)) break;
        }
        previous = prompt;
        return {FinishReason::Stop, 3, reuse};
    }
private:
    std::shared_ptr<Probe> p;
    TokenList previous;
};

class FakeModel final : public RuntimeModel, public EmbeddingRuntimeModel {
public:
    explicit FakeModel(std::shared_ptr<Probe> probe) : p(std::move(probe)) {}
    ~FakeModel() override { ++p->unloads; }
    RuntimeConversationPrompt prepareConversation(const ConversationRequest& request, const CancellationToken&) override {
        p->preparedConversations.push_back(request);
        TokenList tokens;
        for (const auto& message : request.messages)
            for (const auto ch : message.object()["content"].text()) {
                // The fixture counts decoded characters, independently of
                // how many bytes carry each character on the IPC boundary.
                if ((ch & 0xc0) != 0x80) tokens.push_back(static_cast<unsigned char>(ch));
            }
        tokens.push_back(3);
        return {tokens, {}, std::make_shared<FakePromptState>(p),p->nativeInputTokens};
    }
    RuntimeConversationReply parseConversation(const RuntimeConversationPrompt&, const std::string& text) override {
        const auto reply = ii::json::read_document(text).value_or(ii::json::Item{}).object();
        return {reply["text"].text(), reply["reasoning"].text(), reply["tool_calls"].array()};
    }
    TokenList tokenize(const std::vector<ChatMessage>& messages, const CancellationToken&) override
    {
        TokenList tokens;
        for (const auto& message : messages) {
            tokens.push_back(message.role == Role::System ? 1 : message.role == Role::User ? 2 : 3);
            for (const auto ch : message.content) tokens.push_back(static_cast<unsigned char>(ch));
        }
        tokens.push_back(3);
        return tokens;
    }
    std::unique_ptr<RuntimeContext> createContext(const CancellationToken&) override
    { return std::make_unique<FakeContext>(p); }
    std::vector<float> embedText(const std::string& text, const CancellationToken& cancel) override {
        cancel.throwIfCancelled(); ++p->embeddingCalls;
        if (p->invalidEmbedding) return {std::numeric_limits<float>::quiet_NaN(), 1.0f};
        return {float(text.size()), 1.0f};
    }
private:
    std::shared_ptr<Probe> p;
};

class FakeRuntime final : public Runtime {
public:
    explicit FakeRuntime(std::shared_ptr<Probe> probe) : p(std::move(probe)) {}
    std::string id() const override { return "test"; }
    bool supportsModel(const ModelSpec& spec) const override { return spec.format == std::string("test"); }
    std::vector<RuntimeDevice> devices(const HardwareInfo&) const override { return {{ComputeBackend::Cpu, {}}}; }
    MemoryEstimate estimateMemory(const ModelSpec&, int) const override { return {p->memoryBytes, 0, 0, "test reservation"}; }
    std::shared_ptr<RuntimeModel> load(const ModelSpec&, const RuntimeDevice&, const CancellationToken&) override
    { ++p->loads; return std::make_shared<FakeModel>(p); }
private:
    std::shared_ptr<Probe> p;
};

class ServiceTests {
private:
    std::unique_ptr<iiFileProvider::native::TemporaryDirectory> storage;
    ServiceOptions options() const
    {
        ServiceOptions result;
        result.modelsDirectory = iiFileProvider::fsio::text(storage->path()/"Models");
        result.keepAliveMs = 300000;
        return result;
    }
    static void installFixture(Service& service, const std::string& id = "small", int context = 128,
                               const std::vector<std::string>& capabilities = {"text-generation", "chat"})
    {
        iiFileProvider::native::TemporaryDirectory package(std::filesystem::temp_directory_path());
        if (!package.isValid()) throw std::runtime_error("Cannot create test package");
        ModelManifest manifest{id, "test", "test", "none", context, capabilities, "model.test"};
        iiFileProvider::native::File::write(package.path()/"manifest.json",ii::json::serialize(manifestObject(manifest)));
        iiFileProvider::native::File::write(package.path()/"model.test","fixture");
        (void)service.installModel(package.path()).get();
    }
    static void setup(Service& service, const std::shared_ptr<Probe>& p, int context = 128)
    {
        service.registerRuntime(std::make_shared<FakeRuntime>(p)).get();
        installFixture(service, "small", context);
        (void)service.loadModel({"model://small", context}).get();
    }
    static ChatRequest request(const std::string& session, const std::string& prompt = std::string("hello"))
    {
        ChatRequest r;
        r.sessionId = session;
        r.prompt = prompt;
        r.options.maxTokens = 8;
        return r;
    }
public:
    void init()
    {
        storage=std::make_unique<iiFileProvider::native::TemporaryDirectory>(std::filesystem::temp_directory_path());
        CTEST_CHECK(storage->isValid());
    }
    void cleanup() { storage.reset(); }

    void embeddingUsesDeclaredCapabilityAndReleasesTheModel() {
        auto p = std::make_shared<Probe>(); Service service(options());
        service.registerRuntime(std::make_shared<FakeRuntime>(p)).get();
        installFixture(service, "embedding", 128, {"embedding"});
        const auto values = service.embedText("model://embedding", "creative work").get();
        CTEST_COMPARE(values.size(), 2); CTEST_COMPARE(values[0], 13.0f); CTEST_COMPARE(values[1], 1.0f);
        CTEST_COMPARE(p->embeddingCalls.load(), 1);
        CancellationToken cancelled; cancelled.cancel();
        CTEST_THROWS(Error, (void)service.embedText("model://embedding", "test", cancelled).get());
        CTEST_THROWS(Error, (void)service.embedText("model://embedding", " ").get());
        p->invalidEmbedding = true;
        CTEST_THROWS(Error, (void)service.embedText("model://embedding", "invalid").get());
        service.unloadModel("model://embedding").get();
        CTEST_COMPARE(p->unloads.load(), 1);
        installFixture(service, "chat-only", 128, {"chat"});
        CTEST_THROWS(Error, (void)service.embedText("model://chat-only", "test").get());
    }
    void embeddingReleasesCachedContextsWithoutDeletingSessions() {
        auto p = std::make_shared<Probe>(); Service service(options());
        service.registerRuntime(std::make_shared<FakeRuntime>(p)).get();
        installFixture(service, "both", 128, {"text-generation", "chat", "embedding"});
        (void)service.loadModel({"model://both", 128}).get();
        const auto session = service.createSession("model://both").get();
        CTEST_COMPARE(service.chat(request(session)).result.get().errorCode, ErrorCode::None);
        CTEST_COMPARE(service.stats().get().cachedContexts, 1);
        (void)service.embedText("model://both", "original artwork").get();
        const auto stats = service.stats().get();
        CTEST_COMPARE(stats.cachedContexts, 0); CTEST_COMPARE(stats.sessions, 1);
        CTEST_CHECK(!service.session(session).get().messages.empty());
    }

    void conversationBudgetUsesTokenizerWithoutGeneration()
    {
        auto p = std::make_shared<Probe>(); Service service(options()); setup(service, p, 128);
        ConversationRequest r; r.model = "model://small"; r.options.maxTokens = 8;
        std::string korean;for(int i=0;i<200;++i)korean+="가";
        r.messages = {ii::json::Object{{"role","user"},{"content",korean}}};
        const auto budget = service.measureConversation(r).get();
        CTEST_COMPARE(budget.inputTokens, 201); CTEST_COMPARE(budget.contextTokens, 128);
        CTEST_COMPARE(p->contexts.load(), 0); CTEST_CHECK(!p->started.load());
        CancellationToken cancelled; cancelled.cancel();
        try { (void)service.measureConversation(r, cancelled).get(); iillm_ctest::fail(__FILE__, __LINE__, "Cancelled measurement succeeded"); }
        catch (const Error& e) { CTEST_COMPARE(e.code(), ErrorCode::Cancelled); }
        r.messages.push_back(ii::json::Object{{"role", "tool"}, {"tool_call_id", "orphan"}, {"content", "bad"}});
        CTEST_THROWS(Error, (void)service.measureConversation(r).get());
        service.unloadModel("model://small").get(); // Measurement released its residency lease.
        CTEST_COMPARE(p->unloads.load(), 1);
        r.messages.pop_back(); r.keepAliveMs = 0;
        (void)service.measureConversation(r).get();
        (void)service.stats().get(); // Wait until all preparation temporaries have been destroyed.
        CTEST_COMPARE(p->unloads.load(), 2);
        CTEST_COMPARE(p->preparedDestroyedAfterUnload.load(), 0);
    }
    void structuredConversationPreservesToolsAndModelScopedCache()
    {
        auto p = std::make_shared<Probe>(); Service service(options()); setup(service, p, 1024);
        const ii::json::Object call{{"id", "call-1"}, {"type", "function"},
            {"function", ii::json::Object{{"name", "Read"}, {"arguments", "{\"path\":\"a.txt\"}"}}}};
        p->answer = std::string(ii::json::serialize(ii::json::Object{{"tool_calls", ii::json::Array{call}}}));
        ConversationRequest r; r.model = "model://small"; r.contextId = "agent-session"; r.options.maxTokens = 64;
        r.tools = {ii::json::Object{{"type", "function"}, {"function", ii::json::Object{{"name", "Read"},
            {"parameters", ii::json::Object{{"type", "object"}}}}}}};
        r.messages = {ii::json::Object{{"role", "user"}, {"content", "Read a.txt"}}};
        const auto first = service.converse(r).result.get();
        CTEST_COMPARE(first.errorCode, ErrorCode::None); CTEST_COMPARE(first.toolCalls, ii::json::Array{call});
        CTEST_COMPARE(service.stats().get().sessions, 0); // The durable transcript belongs to the caller.
        r.messages.push_back(ii::json::Object{{"role", "assistant"}, {"tool_calls", first.toolCalls}});
        r.messages.push_back(ii::json::Object{{"role", "tool"}, {"tool_call_id", "call-1"}, {"content", "observed"}});
        p->answer = "{\"text\":\"observed\"}";
        std::string streamed;
        const auto second = service.converse(r, [&](const StreamEvent& e) {
            if (e.kind == StreamEventKind::Delta) streamed += e.text;
        }).result.get();
        CTEST_COMPARE(second.errorCode, ErrorCode::None); CTEST_COMPARE(second.text, "observed"); CTEST_COMPARE(streamed, second.text);
        CTEST_CHECK(second.usage.cachedTokens > 0); CTEST_COMPARE(p->contexts.load(), 1);
        installFixture(service, "other", 1024); (void)service.loadModel({"model://other", 1024}).get();
        r.model = "model://other";
        const auto other = service.converse(r).result.get();
        CTEST_COMPARE(other.errorCode, ErrorCode::None); CTEST_COMPARE(other.usage.cachedTokens, 0); CTEST_COMPARE(p->contexts.load(), 2);
        r.messages = {ii::json::Object{{"role", "user"}, {"content", "Read a.txt"}}};
        p->answer = std::string(ii::json::serialize(ii::json::Object{{"text", "visible"}, {"tool_calls", ii::json::Array{call}}}));
        const auto failed = service.converse(r, [](const StreamEvent& event) {
            if (event.kind == StreamEventKind::Delta) throw std::runtime_error("consumer failed");
        }).result.get();
        CTEST_COMPARE(failed.errorCode, ErrorCode::ConsumerFailure); CTEST_CHECK(failed.toolCalls.empty());
    }
    void structuredConversationRejectsBrokenToolProtocol()
    {
        auto p = std::make_shared<Probe>(); Service service(options()); setup(service, p);
        ConversationRequest r; r.model = "model://small"; r.options.maxTokens = 8;
        r.messages = {ii::json::Object{{"role", "tool"}, {"tool_call_id", "orphan"}, {"content", "data"}}};
        CTEST_COMPARE(service.converse(r).result.get().errorCode, ErrorCode::InvalidArgument);
        r.messages = {ii::json::Object{{"role", "user"}, {"content", "hello"}}}; r.toolChoice = "invalid";
        CTEST_COMPARE(service.converse(r).result.get().errorCode, ErrorCode::InvalidArgument);
        r.toolChoice = "required";
        CTEST_COMPARE(service.converse(r).result.get().errorCode, ErrorCode::InvalidArgument);
        r.toolChoice = "auto";
        r.messages.push_back(ii::json::Object{{"role", "assistant"}, {"tool_calls", ii::json::Array{
            ii::json::Object{{"id", "pending"}, {"type", "function"}, {"function", ii::json::Object{{"name", "Read"}, {"arguments", "{}"}}}}
        }}});
        r.messages.push_back(ii::json::Object{{"role", "user"}, {"content", "skip the result"}});
        CTEST_COMPARE(service.converse(r).result.get().errorCode, ErrorCode::InvalidArgument);
        CTEST_COMPARE(p->contexts.load(), 0);
    }




    void bundledStarterAliasSupportsConversation()
    {
        Service service(options());
        auto probe = std::make_shared<Probe>();
        service.registerRuntime(std::make_shared<FakeRuntime>(probe)).get();
        installFixture(service, "qwen2.5-0.5b-instruct-q4");
        const auto model = service.resolveModel("qwen2.5:0.5b").get();
        CTEST_COMPARE(model.uri, std::string("model://qwen2.5-0.5b-instruct-q4"));
        const auto session = service.createSession("qwen2.5:0.5b", "Be concise.").get();
        CTEST_COMPARE(service.chat(request(session)).result.get().errorCode, ErrorCode::None);
        const auto next = service.chat(request(session, "Again.")).result.get();
        CTEST_COMPARE(next.errorCode, ErrorCode::None);
        CTEST_CHECK(next.usage.cachedTokens > 0);
        service.resetSession(session).get();
        const auto history = service.session(session).get().messages;
        CTEST_COMPARE(history.size(), 1);
        CTEST_COMPARE(history.front().role, Role::System);
        CTEST_COMPARE(history.front().content, std::string("Be concise."));
        CTEST_COMPARE(service.chat(request(session)).result.get().usage.cachedTokens, 0);
        service.closeSession(session).get();
    }
    void residencyReuseLruAndSessionRestoration()
    {
        auto p = std::make_shared<Probe>();
        auto o = options(); o.memoryBudgetBytes = 2 * p->memoryBytes;
        Service service(o); setup(service, p);
        installFixture(service, "b"); installFixture(service, "c");
        (void)service.loadModel({"model://small"}).get(); CTEST_COMPARE(p->loads.load(), 1);
        const auto a = service.createSession("model://small").get();
        const auto b = service.createSession("model://b").get();
        const auto c = service.createSession("model://c").get();
        CTEST_COMPARE(service.chat(request(a)).result.get().errorCode, ErrorCode::None);
        CTEST_COMPARE(service.chat(request(b)).result.get().errorCode, ErrorCode::None);
        CTEST_COMPARE(p->loads.load(), 2); CTEST_COMPARE(service.models().get().size(), 2);
        CTEST_COMPARE(service.chat(request(a)).result.get().errorCode, ErrorCode::None); // Touch a; b is oldest.
        CTEST_COMPARE(service.chat(request(c)).result.get().errorCode, ErrorCode::None);
        CTEST_CHECK(!service.resolveModel("model://b").get().loaded);
        CTEST_COMPARE(service.session(b).get().messages.size(), 2); // LRU discarded KV, not conversation.
        const auto restored = service.chat(request(b, "again")).result.get();
        CTEST_COMPARE(restored.errorCode, ErrorCode::None); CTEST_COMPARE(restored.usage.cachedTokens, 0);
        CTEST_COMPARE(service.session(b).get().messages.size(), 4);
        const auto stats = service.stats().get();
        CTEST_COMPARE(stats.loadedModels, 2); CTEST_COMPARE(stats.residentBytes, 2 * p->memoryBytes);
        CTEST_COMPARE(stats.modelLoads, std::uint64_t(4)); CTEST_COMPARE(stats.modelEvictions, std::uint64_t(2));
        CTEST_CHECK(stats.availableRamKnown); CTEST_CHECK(stats.availableRamBytes > 0);
    }
    void hostPinnedModelSurvivesIdleAndMemoryPressure()
    {
        auto p = std::make_shared<Probe>();
        auto o = options(); o.memoryBudgetBytes = p->memoryBytes; o.keepAliveMs = 0;
        Service service(o); service.registerRuntime(std::make_shared<FakeRuntime>(p)).get();
        installFixture(service, "resident"); installFixture(service, "other");
        CancellationToken cancelled; cancelled.cancel();
        CTEST_THROWS(Error, (void)service.pinModel({"model://resident", 128}, cancelled).get());
        CTEST_COMPARE(p->loads.load(), 0);
        const auto pinned = service.pinModel({"model://resident", 128}).get();
        CTEST_CHECK(service.isModelPinned("model://resident").get()); CTEST_COMPARE(pinned.expiresInMs, std::int64_t(-1));
        CTEST_COMPARE(p->loads.load(), 1);
        CTEST_COMPARE(service.pinModel({"model://resident", 128}).get().expiresInMs, std::int64_t(-1));
        CTEST_COMPARE(p->loads.load(), 1);
        iillm_ctest::processFor(200);
        CTEST_COMPARE(service.models().get().size(), 1);
        CTEST_THROWS(Error, (void)service.loadModel({"model://other", 128}).get());
        CTEST_THROWS(Error, service.unloadModel("model://resident").get());
        CTEST_COMPARE(p->unloads.load(), 0);
        service.unpinModel("model://resident").get();
        CTEST_WAIT_COMPARE_TIMEOUT(p->unloads.load(), 1, 2000);
        (void)service.loadModel({"model://other", 128}).get();
        CTEST_COMPARE(p->loads.load(), 2);
    }
    void expiryRunsWithoutRequestsAndZeroLifetimeReleasesAfterCancellation()
    {
        auto p = std::make_shared<Probe>();
        Service service(options()); setup(service, p);
        const auto session = service.createSession("model://small").get();
        auto r = request(session); r.keepAliveMs = 30;
        CTEST_COMPARE(service.chat(r).result.get().errorCode, ErrorCode::None);
        CTEST_WAIT_COMPARE_TIMEOUT(p->unloads.load(), 1, 2000); // No service API calls drive this eviction.
        CTEST_COMPARE(service.stats().get().cachedContexts, 0);
        CTEST_COMPARE(service.session(session).get().messages.size(), 2);
        p->release = false; p->started = false; r.keepAliveMs = 0;
        const auto active = service.chat(r);
        CTEST_WAIT_DEFAULT(p->started.load());
        auto snapshot = service.models();
        CTEST_COMPARE(snapshot.wait_for(50ms), std::future_status::ready);
        const auto resident = snapshot.get();
        CTEST_COMPARE(resident.size(), 1); CTEST_COMPARE(resident.front().activeRequests, 1);
        CTEST_COMPARE(resident.front().expiresInMs, std::int64_t(-1));
        iillm_ctest::processFor(150); CTEST_COMPARE(p->unloads.load(), 1); // Active lease survives a zero TTL.
        active.cancel(); CTEST_COMPARE(active.result.get().finishReason, FinishReason::Cancelled);
        CTEST_COMPARE(p->unloads.load(), 2); CTEST_COMPARE(service.stats().get().loadedModels, 0);
        CTEST_COMPARE(service.session(session).get().messages.size(), 2);
        p->release = true;
        CTEST_COMPARE(service.chat(r).result.get().errorCode, ErrorCode::None);
        CTEST_COMPARE(service.stats().get().loadedModels, 0);
    }
    void admissionRejectsBeforeRuntimeAllocation()
    {
        auto p = std::make_shared<Probe>(); auto o = options(); o.memoryBudgetBytes = p->memoryBytes - 1;
        Service service(o); service.registerRuntime(std::make_shared<FakeRuntime>(p)).get(); installFixture(service);
        const auto session = service.createSession("model://small").get();
        CTEST_COMPARE(service.chat(request(session)).result.get().errorCode, ErrorCode::ResourceLimit);
        CTEST_COMPARE(p->loads.load(), 0); CTEST_COMPARE(service.session(session).get().messages.size(), 0);
        CTEST_COMPARE(service.stats().get().residentBytes, std::uint64_t(0));
    }
    void managedLifecycleAndIntegrityGate()
    {
        auto p = std::make_shared<Probe>();
        const auto opts = options();
        Service service(opts);
        service.registerRuntime(std::make_shared<FakeRuntime>(p)).get();
        installFixture(service);
        CTEST_COMPARE(p->loads.load(), 0); // Install/list/resolve/verify do not load the engine.
        CTEST_COMPARE(service.installedModels().get().models.size(), 1);
        CTEST_CHECK(!service.resolveModel(std::string("model://small")).get().loaded);
        CTEST_CHECK(service.verifyModel(std::string("model://small")).get().valid);
        CTEST_THROWS(Error, (void)service.loadModel({"/model.test"}).get());
        CTEST_THROWS(Error, (void)service.loadModel({"model://small", 129}).get());
        ModelLoadRequest untrusted{"model://small"};
        untrusted.options={{"__iilocal_gguf_offset",0},{"__iilocal_gguf_size",4}};
        CTEST_THROWS(Error, (void)service.loadModel(untrusted).get());
        CTEST_COMPARE(p->loads.load(),0);
        auto loaded = service.loadModel({"model://small"}).get();
        CTEST_COMPARE(loaded.contextTokens, 128);
        CTEST_CHECK(service.installedModels().get().models.front().loaded);
        CTEST_THROWS(Error, service.removeModel(std::string("model://small")).get());
        const auto session = service.createSession(std::string("model://small")).get();
        CTEST_THROWS(Error, service.unloadModel(std::string("model://small")).get());
        service.closeSession(session).get();
        service.unloadModel(std::string("model://small")).get();
        iiFileProvider::native::File::write(iiFileProvider::fsio::path(opts.modelsDirectory)/"small/model.test","changed");
        CTEST_CHECK(!service.verifyModel(std::string("model://small")).get().valid);
        CTEST_THROWS(Error, (void)service.loadModel({"model://small"}).get());
        CTEST_COMPARE(p->loads.load(), 1); // Corrupt installed bytes never reach a runtime.
        service.removeModel(std::string("model://small")).get();
        CTEST_CHECK(service.installedModels().get().models.empty());
    }
    void manifestCapabilitiesGateChat()
    {
        auto p = std::make_shared<Probe>();
        Service service(options());
        service.registerRuntime(std::make_shared<FakeRuntime>(p)).get();
        installFixture(service, "text-only", 128, {"text-generation"});
        (void)service.loadModel({"model://text-only"}).get();
        CTEST_THROWS(Error, (void)service.createSession(std::string("model://text-only")).get());
        CTEST_COMPARE(service.stats().get().sessions, 0);
    }
    void ipcOwnsExecutionChoice()
    {
        auto p = std::make_shared<Probe>();
        Service service(options());
        setup(service, p);
        LocalIpcServer server(service);
        const auto name = iiFileProvider::fsio::text(iiLocalLLMClient::socketPath("policy-"+iiLocalLLM::detail::requestId().substr(0,8)));
        CTEST_CHECK(server.listen(name));
        TestPeer socket(name);
        auto& messages=socket.messages;
        auto send = [&](const std::string& method, const ii::json::Object& params) {
            socket.write(ii::json::serialize(ii::json::Object{{"id", "r"}, {"method", method}, {"params", params}}) + '\n');
        };
        send("hardware.get", {});
        CTEST_WAIT_COMPARE((socket.poll(),messages.size()), 1);
        CTEST_COMPARE(socket.take()["result"].object(), hardwareObject(service.hardware()));
        for (const auto& field : {"runtime", "backend", "device", "device_id", "gpu_layers"}) {
            send("models.load", {{"model", "model://auto"}, {std::string(field), "cpu"}});
            CTEST_WAIT_COMPARE((socket.poll(),messages.size()), 1);
            CTEST_COMPARE(socket.take()["error"].object()["code"].text(), std::string("invalid_argument"));
        }
        send("models.load", {{"model", "model://auto"}, {"options", ii::json::Object{{"backend", "cuda"}}}});
        CTEST_WAIT_COMPARE((socket.poll(),messages.size()), 1);
        CTEST_COMPARE(socket.take()["error"].object()["code"].text(), std::string("invalid_argument"));
        CTEST_COMPARE(p->loads.load(), 1);
        installFixture(service, std::string("auto"));
        send("models.load", {{"model", "model://auto"}});
        CTEST_WAIT_COMPARE((socket.poll(),messages.size()), 1);
        const auto loaded = socket.take()["result"].object();
        CTEST_COMPARE(loaded["model"].text(), std::string("model://auto"));
        CTEST_COMPARE(loaded["execution"].object()["runtime"].text(), std::string("test"));
        CTEST_COMPARE(loaded["execution"].object()["backend"].text(), std::string("cpu"));
        CTEST_COMPARE(p->loads.load(), 2);
    }
    void multiTurnAndStreaming()
    {
        auto p = std::make_shared<Probe>();
        Service service(options());
        setup(service, p);
        const auto id = service.createSession("model://small", std::string("system")).get();
        std::vector<StreamEvent> events;
        auto h = service.chat(request(id), [&](const auto& e) { events.push_back(e); });
        const auto result = h.result.get();
        CTEST_COMPARE(result.text, p->answer);
        CTEST_COMPARE(result.finishReason, FinishReason::Stop);
        CTEST_COMPARE(events.front().kind, StreamEventKind::Started);
        CTEST_COMPARE(events.back().kind, StreamEventKind::Finished);
        CTEST_COMPARE(service.session(id).get().messages.size(), 3);
        const auto second = service.chat(request(id, std::string("again"))).result.get();
        CTEST_CHECK(second.usage.cachedTokens > 0);
        CTEST_COMPARE(p->contexts.load(), 1);
        CTEST_COMPARE(service.session(id).get().messages.size(), 5);
    }
    void cancellationRollsBackAndInvalidatesCache()
    {
        auto p = std::make_shared<Probe>();
        Service service(options());
        setup(service, p);
        const auto id = service.createSession(std::string("model://small")).get();
        auto h = service.chat(request(id), [&](const auto& e) {
            if (e.kind == StreamEventKind::Delta) throw std::runtime_error("consumer failed");
        });
        CTEST_COMPARE(h.result.get().finishReason, FinishReason::Error);
        CTEST_CHECK(service.session(id).get().messages.empty());
        CTEST_COMPARE(service.stats().get().cachedContexts, 0);
        p->started = false;
        p->release = false;
        auto cancelled = service.chat(request(id));
        CTEST_WAIT_DEFAULT(p->started.load());
        cancelled.cancel();
        CTEST_COMPARE(cancelled.result.get().finishReason, FinishReason::Cancelled);
        CTEST_CHECK(service.session(id).get().messages.empty());
    }
    void fifoAndQueueLimit()
    {
        auto p = std::make_shared<Probe>();
        auto opts = options();
        opts.maxQueuedRequests = 1;
        Service service(opts);
        setup(service, p);
        const auto id = service.createSession(std::string("model://small")).get();
        p->release = false;
        auto first = service.chat(request(id));
        CTEST_WAIT_DEFAULT(p->started.load());
        auto second = service.chat(request(id, std::string("second")));
        auto third = service.chat(request(id, std::string("third")));
        CTEST_COMPARE(third.result.get().errorCode, ErrorCode::QueueFull);
        second.cancel();
        p->release = true;
        CTEST_COMPARE(first.result.get().finishReason, FinishReason::Stop);
        CTEST_COMPARE(second.result.get().finishReason, FinishReason::Cancelled);
        CTEST_COMPARE(p->peak.load(), 1);
        CTEST_COMPARE(service.session(id).get().messages.size(), 2);
    }
    void lruAndModelLifecycle()
    {
        auto p = std::make_shared<Probe>();
        auto opts = options();
        opts.maxCachedContexts = 1;
        Service service(opts);
        setup(service, p);
        const auto a = service.createSession(std::string("model://small")).get();
        const auto b = service.createSession(std::string("model://small")).get();
        (void)service.chat(request(a)).result.get();
        (void)service.chat(request(b)).result.get();
        CTEST_COMPARE(p->destroyed.load(), 1);
        CTEST_COMPARE(service.stats().get().cacheEvictions, std::uint64_t(1));
        CTEST_THROWS(Error, service.unloadModel(std::string("model://small")).get());
        service.resetSession(b).get();
        CTEST_COMPARE(service.stats().get().cachedContexts, 0);
        service.closeSession(a).get();
        service.closeSession(b).get();
        service.unloadModel(std::string("model://small")).get();
        CTEST_CHECK(service.models().get().empty());
    }
    void contextTrimsCompleteTurnsAndRejectsOversize()
    {
        auto p = std::make_shared<Probe>();
        Service service(options());
        setup(service, p, 24);
        const auto id = service.createSession("model://small", std::string("S")).get();
        CTEST_COMPARE(service.chat(request(id)).result.get().finishReason, FinishReason::Stop);
        auto result = service.chat(request(id, std::string("world"))).result.get();
        CTEST_COMPARE(result.usage.droppedMessages, 2);
        const auto before = service.session(id).get().messages;
        auto oversized = service.chat(request(id, std::string(40, 'x'))).result.get();
        CTEST_COMPARE(oversized.errorCode, ErrorCode::ContextOverflow);
        CTEST_COMPARE(service.session(id).get().messages, before);
    }
    void failuresAndInvalidRequests()
    {
        auto p = std::make_shared<Probe>();
        Service service(options());
        setup(service, p);
        const auto id = service.createSession(std::string("model://small")).get();
        auto invalid = request(id);
        invalid.options.maxTokens = 0;
        CTEST_COMPARE(service.chat(invalid).result.get().errorCode, ErrorCode::InvalidArgument);
        p->fail = true;
        CTEST_COMPARE(service.chat(request(id)).result.get().errorCode, ErrorCode::RuntimeFailure);
        p->fail = false;
        CTEST_COMPARE(service.chat(request(id)).result.get().finishReason, FinishReason::Stop);
        CTEST_COMPARE(service.chat(request(std::string("missing"))).result.get().errorCode, ErrorCode::NotFound);
    }
    void stopAcrossChunks()
    {
        auto p = std::make_shared<Probe>();
        p->answer = std::string("abcSTOPtail");
        Service service(options());
        setup(service, p);
        const auto id = service.createSession(std::string("model://small")).get();
        auto r = request(id);
        r.options.stop = {"STOP"};
        std::string streamed;
        const auto result = service.chat(r, [&](const auto& e) {
            if (e.kind == StreamEventKind::Delta) streamed += e.text;
        }).result.get();
        CTEST_COMPARE(result.text, std::string("abc"));
        CTEST_COMPARE(streamed, result.text);
    }
    void shutdownSettlesActiveAndQueuedRequests()
    {
        auto p = std::make_shared<Probe>();
        auto service = std::make_unique<Service>(options());
        setup(*service, p);
        const auto id = service->createSession(std::string("model://small")).get();
        p->release = false;
        auto active = service->chat(request(id));
        CTEST_WAIT_DEFAULT(p->started.load());
        auto queued = service->chat(request(id));
        service.reset();
        CTEST_COMPARE(active.result.get().finishReason, FinishReason::Cancelled);
        CTEST_COMPARE(queued.result.get().finishReason, FinishReason::Cancelled);
        CTEST_COMPARE(p->contexts.load(), p->destroyed.load());
    }
    void queuedTurnsObserveCommittedHistory()
    {
        auto p = std::make_shared<Probe>();
        Service service(options());
        setup(service, p);
        const auto id = service.createSession(std::string("model://small")).get();
        p->release = false;
        auto first = service.chat(request(id));
        CTEST_WAIT_DEFAULT(p->started.load());
        auto second = service.chat(request(id, std::string("again")));
        p->release = true;
        const auto firstResult = first.result.get();
        const auto secondResult = second.result.get();
        CTEST_COMPARE(firstResult.finishReason, FinishReason::Stop);
        CTEST_CHECK(secondResult.usage.promptTokens > firstResult.usage.promptTokens);
        CTEST_COMPARE(service.session(id).get().messages.size(), 4);
    }
    void cacheTokenBudgetAndRegistrationErrors()
    {
        auto p = std::make_shared<Probe>();
        auto opts = options();
        opts.maxCachedContexts = 3;
        opts.maxCachedContextTokens = 128;
        Service service(opts);
        setup(service, p);
        CTEST_THROWS(Error, service.registerRuntime(std::make_shared<FakeRuntime>(p)).get());
        installFixture(service, "big", 129);
        CTEST_THROWS(Error, (void)service.loadModel({"model://big", 129}).get());
        const auto a = service.createSession(std::string("model://small")).get();
        const auto b = service.createSession(std::string("model://small")).get();
        (void)service.chat(request(a)).result.get();
        (void)service.chat(request(b)).result.get();
        const auto stats = service.stats().get();
        CTEST_COMPARE(stats.reservedContextTokens, 128);
        CTEST_COMPARE(stats.cachedContexts, 1);
        CTEST_COMPARE(stats.cacheEvictions, std::uint64_t(1));
    }
    void ipcRoundTripAndFraming()
    {
        auto p = std::make_shared<Probe>();
        Service service(options());
        setup(service, p);
        LocalIpcServer server(service);
        const auto name = iiFileProvider::fsio::text(iiLocalLLMClient::socketPath("ipc-"+iiLocalLLM::detail::requestId().substr(0,8)));
        CTEST_CHECK_MESSAGE(server.listen(name), server.errorString().c_str());
        LocalIpcServer duplicate(service);
        CTEST_CHECK(!duplicate.listen(name)); // Never unlink a live endpoint.
        TestPeer socket(name);
        auto& messages=socket.messages;
        socket.write("not-json\n{\"id\":\"c\",\"method\":\"sessions.");
        CTEST_WAIT_COMPARE((socket.poll(),messages.size()), 1);
        CTEST_COMPARE(messages[0]["error"].object()["code"].text(), std::string("protocol_error"));
        socket.write("create\",\"params\":{\"model\":\"model://small\"}}\n");
        CTEST_WAIT_COMPARE((socket.poll(),messages.size()), 2);
        const auto session = messages.back()["result"].object()["session_id"].text();
        CTEST_CHECK(!session.empty());
        const ii::json::Object chat{{"id", "g"}, {"method", "chat"},
            {"params", ii::json::Object{{"session_id", session}, {"prompt", "hello"},
                {"options", ii::json::Object{{"max_tokens", 8}}}}}};
        socket.write(ii::json::serialize(chat) + '\n');
        CTEST_WAIT_COMPARE((socket.poll(),messages.back()["event"].text()), std::string("done"));
        CTEST_COMPARE(messages[2]["event"].text(), std::string("accepted"));
        CTEST_COMPARE(messages[3]["event"].text(), std::string("started"));
        std::string text;
        for (const auto& m : messages) if (m["event"] == std::string("delta")) text += m["text"].text();
        CTEST_COMPARE(text, p->answer);
        CTEST_COMPARE(messages.back()["result"].object()["text"].text(), text);
        socket.connection.close();
        server.close();
    }
    void utf8BoundariesAndTruncatedFinalToken()
    {
        detail::Utf8Stream decoder;
        const auto bytes = std::string("가😀");
        std::string output;
        for (const auto byte : bytes) output += std::string(decoder(std::string(1, byte)));
        output += decoder.finish();
        CTEST_COMPARE(output, std::string("가😀"));
        CTEST_COMPARE(std::string(decoder(*ii::core::decode_hex("eab0"))), std::string{});
        CTEST_COMPARE(decoder.finish(), std::string("\xef\xbf\xbd"));
    }
    void ipcCancellationBypassesFullConnectionLimit()
    {
        auto p = std::make_shared<Probe>();
        Service service(options());
        setup(service, p);
        const auto session = service.createSession(std::string("model://small")).get();
        IpcOptions options;
        options.maxInFlightPerConnection = 1;
        LocalIpcServer server(service, options);
        const auto name = iiFileProvider::fsio::text(iiLocalLLMClient::socketPath("ipc-"+iiLocalLLM::detail::requestId().substr(0,8)));
        CTEST_CHECK(server.listen(name));
        TestPeer socket(name);
        auto& messages=socket.messages;
        p->release = false;
        auto send = [&](const ii::json::Object& request) { socket.write(ii::json::serialize(request) + '\n'); };
        send({{"id", "g"}, {"method", "chat"},
              {"params", ii::json::Object{{"session_id", session}, {"prompt", "hello"},
                  {"options", ii::json::Object{{"max_tokens", 8}}}}}});
        CTEST_WAIT_DEFAULT(p->started.load());
        CTEST_WAIT_DEFAULT(socket.poll());
        const auto requestId = messages.front()["request_id"].text();
        CTEST_CHECK(!requestId.empty());
        send({{"id", "x"}, {"method", "cancel"},
              {"params", ii::json::Object{{"request_id", requestId}}}});
        CTEST_WAIT_COMPARE(p->active.load(), 0);
        CTEST_WAIT_DEFAULT((socket.poll(),std::any_of(messages.begin(), messages.end(), [](const auto& m) { return m["event"] == "done"; })));
        CTEST_CHECK(service.session(session).get().messages.empty());
        const auto done = *std::find_if(messages.begin(), messages.end(), [](const auto& m) { return m["event"] == std::string("done"); });
        CTEST_COMPARE(done["result"].object()["finish_reason"].text(), std::string("cancelled"));
        server.close();
    }
    void ipcDisconnectCancelsAndOutputLimitRollsBack()
    {
        auto p = std::make_shared<Probe>();
        Service service(options());
        setup(service, p);
        const auto session = service.createSession(std::string("model://small")).get();
        IpcOptions options;
        options.maxBufferedOutputBytes = 256;
        LocalIpcServer server(service, options);
        const auto name = iiFileProvider::fsio::text(iiLocalLLMClient::socketPath("ipc-"+iiLocalLLM::detail::requestId().substr(0,8)));
        CTEST_CHECK(server.listen(name));
        const auto chat = ii::json::serialize(ii::json::Object{{"id", "g"}, {"method", "chat"},
            {"params", ii::json::Object{{"session_id", session}, {"prompt", "hello"},
                {"options", ii::json::Object{{"max_tokens", 8}}}}}}) + '\n';
        TestPeer socket(name);
        p->release = false;
        socket.write(chat);
        CTEST_WAIT_DEFAULT(p->started.load());
        socket.connection.close();
        CTEST_WAIT_COMPARE(p->active.load(), 0);
        CTEST_CHECK(service.session(session).get().messages.empty());
        p->release = true;
        p->started = false;
        // An undrained worker inbox must remain bounded and must not commit a partial turn.
        p->answer = std::string(1000, 'x');
        TestPeer slow(name);
        slow.write(chat);
        CTEST_WAIT_DEFAULT(p->started.load());
        CTEST_WAIT_DEFAULT((slow.poll(),!slow.connection));
        CTEST_CHECK(service.session(session).get().messages.empty());
        CTEST_COMPARE(service.stats().get().cachedContexts, 0);
        server.close();
    }
};

int main(int argc, char** argv)
{
    
    if (argc > 2) {
        std::cerr << "Expected a case name or --offline" << std::endl;
        return 1;
    }
    const std::string_view selection = argc == 2 ? argv[1] : "";
    const bool offline = selection == "--offline";
    iillm_ctest::CTestRunner runner(offline ? std::string_view{} : selection);
    ServiceTests tests;
    auto runCase = [&](std::string_view name, auto method) {
        runner.run(name, [&] {
            struct Cleanup { ServiceTests& tests;~Cleanup(){tests.cleanup();} } cleanup{tests};
            tests.init();
            (tests.*method)();
        });
    };
    if (!offline)
        runCase("embeddingUsesDeclaredCapabilityAndReleasesTheModel", &ServiceTests::embeddingUsesDeclaredCapabilityAndReleasesTheModel);
    if (!offline)
        runCase("embeddingReleasesCachedContextsWithoutDeletingSessions", &ServiceTests::embeddingReleasesCachedContextsWithoutDeletingSessions);
    if (!offline)
        runCase("conversationBudgetUsesTokenizerWithoutGeneration", &ServiceTests::conversationBudgetUsesTokenizerWithoutGeneration);
    if (!offline)
        runCase("structuredConversationPreservesToolsAndModelScopedCache", &ServiceTests::structuredConversationPreservesToolsAndModelScopedCache);
    if (!offline)
        runCase("structuredConversationRejectsBrokenToolProtocol", &ServiceTests::structuredConversationRejectsBrokenToolProtocol);
    if (!offline)
        runCase("bundledStarterAliasSupportsConversation", &ServiceTests::bundledStarterAliasSupportsConversation);
    if (!offline)
        runCase("residencyReuseLruAndSessionRestoration", &ServiceTests::residencyReuseLruAndSessionRestoration);
    if (!offline)
        runCase("hostPinnedModelSurvivesIdleAndMemoryPressure", &ServiceTests::hostPinnedModelSurvivesIdleAndMemoryPressure);
    if (!offline)
        runCase("expiryRunsWithoutRequestsAndZeroLifetimeReleasesAfterCancellation", &ServiceTests::expiryRunsWithoutRequestsAndZeroLifetimeReleasesAfterCancellation);
    if (!offline)
        runCase("admissionRejectsBeforeRuntimeAllocation", &ServiceTests::admissionRejectsBeforeRuntimeAllocation);
    if (!offline)
        runCase("managedLifecycleAndIntegrityGate", &ServiceTests::managedLifecycleAndIntegrityGate);
    if (!offline)
        runCase("manifestCapabilitiesGateChat", &ServiceTests::manifestCapabilitiesGateChat);
    if (!offline)
        runCase("ipcOwnsExecutionChoice", &ServiceTests::ipcOwnsExecutionChoice);
    if (!offline)
        runCase("multiTurnAndStreaming", &ServiceTests::multiTurnAndStreaming);
    if (!offline)
        runCase("cancellationRollsBackAndInvalidatesCache", &ServiceTests::cancellationRollsBackAndInvalidatesCache);
    if (!offline)
        runCase("fifoAndQueueLimit", &ServiceTests::fifoAndQueueLimit);
    if (!offline)
        runCase("lruAndModelLifecycle", &ServiceTests::lruAndModelLifecycle);
    if (!offline)
        runCase("contextTrimsCompleteTurnsAndRejectsOversize", &ServiceTests::contextTrimsCompleteTurnsAndRejectsOversize);
    if (!offline)
        runCase("failuresAndInvalidRequests", &ServiceTests::failuresAndInvalidRequests);
    if (!offline)
        runCase("stopAcrossChunks", &ServiceTests::stopAcrossChunks);
    if (!offline)
        runCase("shutdownSettlesActiveAndQueuedRequests", &ServiceTests::shutdownSettlesActiveAndQueuedRequests);
    if (!offline)
        runCase("queuedTurnsObserveCommittedHistory", &ServiceTests::queuedTurnsObserveCommittedHistory);
    if (!offline)
        runCase("cacheTokenBudgetAndRegistrationErrors", &ServiceTests::cacheTokenBudgetAndRegistrationErrors);
    if (!offline)
        runCase("ipcRoundTripAndFraming", &ServiceTests::ipcRoundTripAndFraming);
    runCase("utf8BoundariesAndTruncatedFinalToken", &ServiceTests::utf8BoundariesAndTruncatedFinalToken);
    if (!offline)
        runCase("ipcCancellationBypassesFullConnectionLimit", &ServiceTests::ipcCancellationBypassesFullConnectionLimit);
    if (!offline)
        runCase("ipcDisconnectCancelsAndOutputLimitRollsBack", &ServiceTests::ipcDisconnectCancelsAndOutputLimitRollsBack);
    return runner.result();
}
