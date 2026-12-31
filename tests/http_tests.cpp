#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <iiLocalLLM.h>
#include "EventWait.h"
#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#endif
#include <iiNetwork/Http.h>
#include <atomic>
#include <functional>
#include <future>
#include <chrono>
#include <mutex>
#include <thread>
using namespace iiLocalLLM;
using namespace std::chrono_literals;
namespace {
struct Probe {
    std::mutex mutex;
    std::vector<ChatMessage> messages;
    std::string mode;
    GenerationOptions options;
    ConversationRequest conversation;
    std::atomic_int entered = 0, cancelled = 0;
};
class Context : public RuntimeContext {
public:
    explicit Context(std::shared_ptr<Probe> probe) : probe(std::move(probe)) {}
    std::shared_ptr<Probe> probe;
    RuntimeResult generateConversation(const RuntimeConversationPrompt&, const GenerationOptions&,
        const CancellationToken& token, const TextCallback& text) override {
        token.throwIfCancelled(); ++probe->entered; text("fixture raw response");
        return {FinishReason::Stop, 5, 0};
    }
    RuntimeResult generate(const TokenList&, const GenerationOptions& options, const CancellationToken& token, const TextCallback& text) override
    {
        ++probe->entered;
        std::string mode;
        { std::lock_guard lock(probe->mutex); mode = probe->mode; probe->options = options; }
        int emitted = 0;
        try {
            const std::vector<std::string> parts = mode == "large" ? std::vector<std::string>{std::string(20000, 'x')} : std::vector<std::string>{"안", "녕", " 🌍"};
            const int count = mode == "slow" ? 200 : parts.size();
            for (int i = 0; i < count && emitted < options.maxTokens; ++i) {
                token.throwIfCancelled();
                std::this_thread::sleep_for(10ms);
                token.throwIfCancelled();
                ++emitted;
                if (!text(parts[i % parts.size()])) break;
                if (mode == "fail") throw Error(ErrorCode::RuntimeFailure, std::string("Fixture failure after output"));
            }
            return {FinishReason::Stop, emitted, 0};
        } catch (const Error& error) { if (error.code() == ErrorCode::Cancelled) ++probe->cancelled; throw; }
    }
};
class Model : public RuntimeModel {
public:
    explicit Model(std::shared_ptr<Probe> probe) : probe(std::move(probe)) {}
    std::shared_ptr<Probe> probe;
    RuntimeConversationPrompt prepareConversation(const ConversationRequest& request, const CancellationToken&) override {
        std::lock_guard lock(probe->mutex); probe->conversation = request;
        return {{1, 2, 3}, {}, {}};
    }
    RuntimeConversationReply parseConversation(const RuntimeConversationPrompt&, const std::string&) override {
        std::lock_guard lock(probe->mutex);
        const auto last = probe->conversation.messages.back().object();
        if (last["role"] == "tool") return {last["content"].text(), {}, {}};
        return {{}, {}, ii::json::Array{ii::json::Object{{"id", "app-call"}, {"type", "function"},
            {"function", ii::json::Object{{"name", "app_lookup"}, {"arguments", "{\"key\":\"value\"}"}}}}}};
    }
    TokenList tokenize(const std::vector<ChatMessage>& messages, const CancellationToken&) override
    {
        std::lock_guard lock(probe->mutex);
        probe->messages = messages; probe->mode = messages.back().content;
        return TokenList(messages.size() * 4, 1);
    }
    std::unique_ptr<RuntimeContext> createContext(const CancellationToken&) override { return std::make_unique<Context>(probe); }
};
class Engine : public Runtime {
public:
    explicit Engine(std::shared_ptr<Probe> probe) : probe(std::move(probe)) {}
    std::shared_ptr<Probe> probe;
    std::string id() const override { return "http-fixture"; }
    bool supportsModel(const ModelSpec& model) const override { return model.format == "test"; }
    std::vector<RuntimeDevice> devices(const HardwareInfo&) const override { return {{ComputeBackend::Cpu, {}}}; }
    std::shared_ptr<RuntimeModel> load(const ModelSpec&, const RuntimeDevice&, const CancellationToken&) override { return std::make_shared<Model>(probe); }
};
void write(const std::string& name, const std::string& bytes)
{
    iiFileProvider::native::File::write(iiFileProvider::fsio::path(name),bytes);
}
struct Fixture {
    iiFileProvider::native::TemporaryDirectory root{std::filesystem::temp_directory_path()};
    std::shared_ptr<Probe> probe = std::make_shared<Probe>();
    std::unique_ptr<Service> service;
    explicit Fixture(int queue = 64)
    {
        if (!root.isValid()) throw std::runtime_error("Cannot create test directory");
        ServiceOptions options; options.modelsDirectory = iiFileProvider::fsio::text(root.path()/"Models"); options.maxQueuedRequests = queue; options.keepAliveMs = 300000;
        service = std::make_unique<Service>(options);
        service->registerRuntime(std::make_shared<Engine>(probe)).get();
        const auto source = iiFileProvider::fsio::text(root.path()/"source");
        iiFileProvider::native::File::createDirectories(root.path()/"source");
        write(source + "/manifest.json", ii::json::serialize(ii::json::Object{{"id", "test"}, {"architecture", "fixture"}, {"format", "test"},
            {"entry_point", "model.test"}, {"quantization", "none"}, {"context_length", 512}, {"capabilities", ii::json::Array{"chat"}}}));
        write(source + "/model.test", "fixture");
        (void)service->installModel(source).get(); (void)service->loadModel({"model://test", 512}).get();
    }
};
ii::json::Object body(std::string prompt = "hello", bool stream = false)
{
    return {{"model", "model://test"}, {"messages", ii::json::Array{ii::json::Object{{"role", "user"}, {"content", prompt}}}},
        {"max_tokens", 256}, {"stream", stream}, {"temperature", 0}};
}
struct Reply { int status; std::string bytes; std::string contentType; };
Reply request(std::uint16_t port, std::string bytes, std::string path = "/v1/chat/completions", bool get = false,
              std::vector<std::pair<std::string,std::string>> headers={},bool disconnectOnData=false, std::function<void(std::string_view)> onData={}){
    ii::network::HttpRequest packet;
    packet.url="http://127.0.0.1:"+std::to_string(port)+path;
    packet.proxy.type=ii::network::ProxyType::disabled;
    packet.method=get?"GET":"POST";packet.body=std::move(bytes);
    packet.headers["Content-Type"]="application/json";
    for(const auto& [name,value]:headers)packet.headers[name]=value;
    std::string result;
    packet.consume=[&](std::string_view chunk){result+=chunk;if(onData)onData(chunk);return !disconnectOnData;};
    auto response=ii::network::perform_http(std::move(packet));
    return {int(response.status),std::move(result),response.header_fields.get("Content-Type").value_or("")};
}
Reply post(std::uint16_t port, const ii::json::Object& value) { return request(port, ii::json::serialize(value)); }
ii::json::Object object(const Reply& reply) { return ii::json::read_document(reply.bytes).value_or(ii::json::Item{}).object(); }
std::vector<ii::json::Object> events(const Reply& reply)
{
    std::vector<ii::json::Object> result;
    for (const auto& line : ii::core::split_fields(reply.bytes, '\n'))
        if (line.starts_with("data: ") && line != "data: [DONE]") result.push_back(ii::json::read_document(line.substr(6)).value_or(ii::json::Item{}).object());
    return result;
}
}
class HttpTests {
public:
    void connectedRpcCancellationFinishesTheEventStream(int code) {
        class Handler final:public RpcHandler {
        public:
            ErrorCode code;
            explicit Handler(ErrorCode c):code(c){}
            RpcHandle dispatch(std::string,ii::json::Object,std::string,RpcEventCallback callback) override {
                callback({{"event","hook"},{"data",ii::json::Object{{"outcome","blocked"}}}});
                std::promise<ii::json::Item> promise;auto result=promise.get_future().share();
                promise.set_exception(std::make_exception_ptr(Error(code,"HOOK_STOP")));
                return {"hook-stop",{},result};
            }
        };
        Fixture fixture;HttpApiServer server(*fixture.service);server.setRpcHandler(std::make_shared<Handler>(ErrorCode(code)));CTEST_CHECK(server.listen());
        const auto response=request(server.port(),ii::json::serialize(ii::json::Object{{"id","request"},{"method","test/hook"},{"stream",true}}),
            "/v1/rpc",false,{{"Authorization","Bearer fixture"}});
        CTEST_COMPARE(response.status,200);CTEST_CHECK(response.bytes.ends_with("data: [DONE]\n\n"));
        const auto frames=events(response);CTEST_COMPARE(frames.size(),3);CTEST_COMPARE(frames.front()["event"],"accepted");
        CTEST_COMPARE(frames[1]["data"].object()["event"],"hook");CTEST_COMPARE(frames.back()["event"],"done");
        CTEST_COMPARE(frames.back()["error"].object()["code"],enumName(ErrorCode(code)));
        CTEST_COMPARE(frames.back()["error"].object()["message"],"HOOK_STOP");CTEST_COMPARE(frames.back()["request_id"],"hook-stop");
    }
    void waitingRpcCannotOccupyThePermissionControlCapacity() {
        class Handler final:public RpcHandler {
        public:
            std::promise<ii::json::Item> held,heldControl;std::atomic_bool entered=false,controlEntered=false;
            bool isControlMethod(const std::string& method) const override {return method=="agent.permissions.pending"||method=="test/controlWait";}
            RpcHandle dispatch(std::string method,ii::json::Object,std::string,RpcEventCallback) override {
                if(method=="test/wait") {entered=true;return {"wait",{},held.get_future().share()};}
                if(method=="test/controlWait") {controlEntered=true;return {"control-wait",{},heldControl.get_future().share()};}
                std::promise<ii::json::Item> value;auto future=value.get_future().share();value.set_value(ii::json::Object{{"requests",ii::json::Array{}}});
                return {"control",{},future};
            }
        };
        Fixture fixture;auto handler=std::make_shared<Handler>();HttpOptions limits;limits.workerThreads=1;limits.maxControlRequests=1;limits.requestTimeoutMs=1800;
        HttpApiServer server(*fixture.service,limits);server.setRpcHandler(handler);CTEST_CHECK(server.listen());
        const std::vector<std::pair<std::string,std::string>> headers{{"Authorization","Bearer fixture-credential"}};
        auto rpc=[&](const std::string& method){return request(server.port(),ii::json::serialize(ii::json::Object{{"id",method},{"method",method}}),"/v1/rpc",false,headers);};
        auto waiting=std::async(std::launch::async,[&]{return rpc("test/wait");});
        struct Release {std::shared_ptr<Handler> handler;~Release(){try{handler->held.set_value(ii::json::Object{});}catch(...) {}}} release{handler};
        CTEST_WAIT_DEFAULT(handler->entered.load());const auto start=std::chrono::steady_clock::now();
        const auto control=rpc("agent.permissions.pending");CTEST_COMPARE(control.status,200);
        CTEST_CHECK_MESSAGE(std::chrono::steady_clock::now()-start<700ms,"Permission control waited behind ordinary HTTP work");
        CTEST_COMPARE(rpc("test/ordinary").status,429);
        CTEST_COMPARE(request(server.port(),{},"/v1/models",true).status,429);
        CTEST_COMPARE(request(server.port(),{},"/health",true).status,200);
        handler->held.set_value(ii::json::Object{});CTEST_COMPARE(waiting.get().status,200);
        auto controlWaiting=std::async(std::launch::async,[&]{return rpc("test/controlWait");});
        struct ControlRelease {std::shared_ptr<Handler> handler;~ControlRelease(){try{handler->heldControl.set_value(ii::json::Object{});}catch(...) {}}} controlRelease{handler};
        CTEST_WAIT_DEFAULT(handler->controlEntered.load());
        CTEST_COMPARE(rpc("agent.permissions.pending").status,429);
        CTEST_COMPARE(rpc("test/ordinary").status,200);
        handler->heldControl.set_value(ii::json::Object{});CTEST_COMPARE(controlWaiting.get().status,200);
        CTEST_COMPARE(rpc("agent.permissions.pending").status,200);
    }
    void slowResponseKeepsCapacityUntilTheSocketCloses(bool streaming, bool control) {
        class Handler final:public RpcHandler {
        public:
            bool isControlMethod(const std::string& method) const override {return method.starts_with("control/");}
            RpcHandle dispatch(std::string method,ii::json::Object,std::string,RpcEventCallback) override {
                std::promise<ii::json::Item> value;auto future=value.get_future().share();
                constexpr int largeBytes = 16*1024*1024;
                value.set_value(ii::json::Object{{"data",method.ends_with("large")?std::string(largeBytes,'x'):"ok"}});
                return {"response",{},future};
            }
        };
        Fixture fixture;HttpOptions limits;limits.workerThreads=1;limits.maxControlRequests=1;
        limits.maxBufferedOutputBytes=24*1024*1024;limits.writeTimeoutMs=10000;
        HttpApiServer server(*fixture.service,limits);server.setRpcHandler(std::make_shared<Handler>());CTEST_CHECK(server.listen());
        const auto prefix=control?std::string("control/"):std::string("work/");
        // Set the receive window before connecting. Leave response bytes
        // unread to assert that a blocked stream retains its admission lease.
#ifdef _WIN32
        const auto socket=::socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
        CTEST_CHECK(socket!=INVALID_SOCKET);
        struct Close {SOCKET peer;~Close(){if(peer!=INVALID_SOCKET)closesocket(peer);}void release(){closesocket(peer);peer=INVALID_SOCKET;}} stalled{socket};
#else
        const auto socket=::socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
        CTEST_CHECK(socket>=0);
        struct Close { int peer;~Close(){if(peer>=0)::close(peer);}void release(){::close(peer);peer=-1;} } stalled{socket};
#endif
        const int receiveBytes = 1024;
        CTEST_COMPARE(setsockopt(socket, SOL_SOCKET, SO_RCVBUF,
            reinterpret_cast<const char *>(&receiveBytes), sizeof(receiveBytes)), 0);
        sockaddr_in address{}; address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK); address.sin_port = htons(server.port());
        CTEST_COMPARE(::connect(socket, reinterpret_cast<const sockaddr *>(&address), sizeof(address)), 0);
        const auto body=ii::json::serialize(ii::json::Object{{"id","slow"},{"method",prefix+"large"},{"stream",streaming}});
        const std::string headers="POST /v1/rpc HTTP/1.1\r\nHost: 127.0.0.1:"+std::to_string(server.port())
            +"\r\nAuthorization: Bearer fixture\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: "+std::to_string(body.size())+"\r\n\r\n";
        const auto payload=headers+body;
        CTEST_COMPARE(::send(socket,payload.data(),payload.size(),0),payload.size());
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(socket,&reads);
        timeval timeout{5,0};
        CTEST_CHECK(::select(int(socket+1),&reads,nullptr,nullptr,&timeout)>0);
        auto probe=[&](const std::string& method){return request(server.port(),ii::json::serialize(ii::json::Object{{"id","probe"},{"method",method}}),
            "/v1/rpc",false,{{"Authorization","Bearer fixture"}}).status;};
        CTEST_COMPARE(probe(prefix+"small"),429);
        CTEST_COMPARE(probe((control?std::string("work/"):std::string("control/"))+"small"),200);
        stalled.release();CTEST_WAIT_COMPARE(probe(prefix+"small"),200);
    }
    void structuredToolsRoundTripAndSse()
    {
        Fixture fixture; HttpApiServer http(*fixture.service); CTEST_CHECK(http.listen());
        auto value = body();
        value["tools"] = ii::json::Array{ii::json::Object{{"type", "function"}, {"function", ii::json::Object{{"name", "app_lookup"},
            {"description", "Read an app value"}, {"parameters", ii::json::Object{{"type", "object"}}}}}}};
        value["tool_choice"] = "required"; value["parallel_tool_calls"] = false;
        const auto first = post(http.port(), value); CTEST_COMPARE(first.status, 200);
        const auto choice = object(first)["choices"].array().front().object();
        CTEST_COMPARE(choice["finish_reason"].text(), "tool_calls");
        const auto message = choice["message"].object(); CTEST_CHECK(message["content"].null());
        const auto call = message["tool_calls"].array().front().object();
        CTEST_COMPARE(call["id"].text(), "app-call"); CTEST_COMPARE(call["function"].object()["arguments"].text(), "{\"key\":\"value\"}");
        { std::lock_guard lock(fixture.probe->mutex);
            CTEST_COMPARE(fixture.probe->conversation.toolChoice, "required"); CTEST_CHECK(!fixture.probe->conversation.parallelToolCalls); }
        auto history = value["messages"].array(); history.push_back(message);
        history.push_back(ii::json::Object{{"role", "tool"}, {"tool_call_id", "app-call"}, {"content", "actual app value"}});
        auto followup = value; followup["messages"] = history; followup["tool_choice"] = "auto";
        const auto second = post(http.port(), followup); CTEST_COMPARE(second.status, 200);
        CTEST_COMPARE(object(second)["choices"].array().front().object()["message"].object()["content"].text(), "actual app value");
        value["stream"] = true; value["stream_options"] = ii::json::Object{{"include_usage", true}};
        const auto stream = post(http.port(), value); CTEST_COMPARE(stream.status, 200);
        CTEST_CHECK(stream.bytes.ends_with("data: [DONE]\n\n"));
        int toolChunks = 0, terminals = 0;
        for (const auto& event : events(stream)) for (const auto& item : event["choices"].array()) {
            const auto part = item.object(); const auto calls = part["delta"].object()["tool_calls"].array();
            if (!calls.empty()) {
                ++toolChunks; CTEST_COMPARE(calls.front().object()["index"].int32(), 0); CTEST_COMPARE(calls.front().object()["id"].text(), "app-call");
            }
            if (part["finish_reason"] == "tool_calls") ++terminals;
        }
        CTEST_COMPARE(toolChunks, 1); CTEST_COMPARE(terminals, 1);
        CTEST_COMPARE(events(stream).back()["usage"].object()["completion_tokens"].int32(), 5);
        CTEST_COMPARE(fixture.service->stats().get().sessions, 0);
    }
    void automaticResidencyAndKeepAlive()
    {
        Fixture fixture; HttpApiServer http(*fixture.service); CTEST_CHECK(http.listen());
        fixture.service->unloadModel("model://test").get();
        auto value = body(); value["keep_alive"] = "5m";
        CTEST_COMPARE(post(http.port(), value).status, 200);
        CTEST_COMPARE(fixture.service->models().get().size(), 1);
        CTEST_COMPARE(fixture.service->models().get().front().keepAliveMs, std::int64_t(300000));
        const auto before = fixture.service->stats().get().modelLoads;
        CTEST_COMPARE(post(http.port(), value).status, 200);
        CTEST_COMPARE(fixture.service->stats().get().modelLoads, before);
        value["keep_alive"] = 0;
        CTEST_COMPARE(post(http.port(), value).status, 200);
        CTEST_CHECK(fixture.service->models().get().empty());
        CTEST_COMPARE(fixture.service->stats().get().cachedContexts, 0);
        for (const auto& invalid : {ii::json::Item(-1), ii::json::Item("forever"), ii::json::Item(nullptr)}) {
            value["keep_alive"] = invalid; CTEST_COMPARE(post(http.port(), value).status, 400);
        }
        CTEST_COMPARE(fixture.service->stats().get().modelLoads, before);
    }
    void jsonConversationAndDiscovery()
    {
        Fixture fixture; HttpApiServer http(*fixture.service); CTEST_CHECK(http.listen());
        CTEST_COMPARE(object(request(http.port(), {}, "/health", true)).field("status").text(), std::string("ok"));
        const auto models = object(request(http.port(), {}, "/v1/models", true)).field("data").array();
        CTEST_COMPARE(models.size(), 1); CTEST_COMPARE(models[0].object().field("id").text(), std::string("model://test"));
        auto value = body();
        value["messages"] = ii::json::Array{ii::json::Object{{"role", "system"}, {"content", "concise"}}, ii::json::Object{{"role", "user"}, {"content", "old"}},
            ii::json::Object{{"role", "assistant"}, {"content", "previous"}}, ii::json::Object{{"role", "user"}, {"content", "latest"}}};
        const auto reply = post(http.port(), value); CTEST_COMPARE(reply.status, 200);
        const auto result = object(reply);
        CTEST_COMPARE(result.field("object").text(), std::string("chat.completion"));
        CTEST_COMPARE(result.field("choices").array()[0].object().field("message").object().field("content").text(), std::string("안녕 🌍"));
        CTEST_COMPARE(result.field("usage").object().field("prompt_tokens").int32(), 16);
        { std::lock_guard lock(fixture.probe->mutex); CTEST_COMPARE(fixture.probe->messages.size(), 4); CTEST_COMPARE(fixture.probe->messages[2].content, std::string("previous")); }
        CTEST_COMPARE(fixture.service->stats().get().sessions, 0); CTEST_COMPARE(fixture.service->stats().get().cachedContexts, 0);
        const auto second = post(http.port(), body("fresh")); CTEST_COMPARE(second.status, 200);
        { std::lock_guard lock(fixture.probe->mutex); CTEST_COMPARE(fixture.probe->messages.size(), 1); }
        http.close(); CTEST_COMPARE(http.port(), std::uint16_t(0)); CTEST_CHECK(http.listen());
    }
    void sseStreamsUnicodeUsageAndStop()
    {
        Fixture fixture; HttpApiServer http(*fixture.service); CTEST_CHECK(http.listen());
        auto value = body("slow", true); value["max_tokens"] = 5; value["stream_options"] = ii::json::Object{{"include_usage", true}};
        int fragments = 0;
        const auto reply = request(http.port(), ii::json::serialize(value), "/v1/chat/completions", false, {},
            false, [&](std::string_view) { ++fragments; });
        CTEST_COMPARE(reply.status, 200); CTEST_CHECK(reply.contentType.starts_with("text/event-stream")); CTEST_CHECK(fragments > 1);
        CTEST_CHECK(reply.bytes.ends_with("data: [DONE]\n\n")); CTEST_COMPARE(reply.bytes.find("data: [DONE]"), reply.bytes.rfind("data: [DONE]"));
        const auto chunks = events(reply); CTEST_COMPARE(chunks.front().field("object").text(), std::string("chat.completion.chunk"));
        CTEST_COMPARE(chunks.front().field("choices").array()[0].object().field("delta").object().field("role").text(), std::string("assistant"));
        CTEST_CHECK(chunks.front().field("usage").null());
        CTEST_COMPARE(chunks.back().field("usage").object().field("completion_tokens").int32(), 5);
        value = body("hello", true); value["stop"] = std::string("안녕");
        const auto stopped = events(post(http.port(), value)); std::string text;
        for (const auto& chunk : stopped) for (const auto& choice : chunk.field("choices").array()) text += choice.object().field("delta").object().field("content").text();
        CTEST_CHECK(text.empty()); CTEST_COMPARE(fixture.service->stats().get().cachedContexts, 0);
    }
    void validationAndHttpBoundaries()
    {
        Fixture fixture; HttpOptions options; options.maxRequestBytes = 2048; HttpApiServer http(*fixture.service, options); CTEST_CHECK(http.listen());
        CTEST_COMPARE(request(http.port(), "{").status, 400);
        CTEST_COMPARE(request(http.port(), std::string(3000, 'x')).status, 413);
        CTEST_COMPARE(request(http.port(), "{}", "/missing").status, 404);
        CTEST_COMPARE(request(http.port(), "{}", "/v1/chat/completions", false, {{"Content-Type", "text/plain"}}).status, 415);
        CTEST_COMPARE(request(http.port(), "{}", "/v1/chat/completions", false, {{"Origin", "https://example.com"}}).status, 403);
        CTEST_COMPARE(request(http.port(), "{}", "/v1/chat/completions", false, {{"Host", "rebind.example"}}).status, 403);
        for (const auto& patch : std::vector<ii::json::Object>{{{"model", "/model.gguf"}}, {{"runtime", "mlx"}}, {{"n", 2}}, {{"tools", ii::json::Object{}}},
            {{"tool_choice", "invalid"}}, {{"tool_choice", "required"}}, {{"parallel_tool_calls", "false"}},
            {{"stream", 1}}, {{"max_tokens", 3.5}}, {{"max_tokens", 0}}, {{"max_tokens", 4}, {"max_completion_tokens", 4}},
            {{"min_p",1.1}}, {{"frequency_penalty","bad"}}, {{"logit_bias",ii::json::Object{{"bad",1}}}},
            {{"messages", ii::json::Array{ii::json::Object{{"role", "assistant"}, {"content", "invalid end"}}}}},
            {{"messages", ii::json::Array{ii::json::Object{{"role", "user"}, {"content", ii::json::Array{}}}}}}}) {
            auto value = body(); for (auto it = patch.begin(); it != patch.end(); ++it) value[it->first] = it->second;
            const auto reply = post(http.port(), value); CTEST_COMPARE(reply.status, 400); CTEST_CHECK(object(reply).contains("error"));
        }
        auto missing = body(); missing["model"] = "model://missing";
        CTEST_COMPARE(post(http.port(), missing).status, 404);
        CTEST_COMPARE(fixture.probe->entered.load(), 0); CTEST_COMPARE(fixture.service->stats().get().sessions, 0);
        HttpApiServer occupied(*fixture.service);CTEST_CHECK(occupied.listen());
        HttpApiServer conflict(*fixture.service); CTEST_CHECK(!conflict.listen(occupied.port())); CTEST_CHECK(!conflict.errorString().empty());
    }
    void detailedGenerationParametersReachRuntime()
    {
        Fixture fixture; HttpApiServer http(*fixture.service); CTEST_CHECK(http.listen());
        auto value = body();
        value.set("min_p",.05); value.set("repetition_penalty",1.1);
        value.set("presence_penalty",.2); value.set("frequency_penalty",.3);
        value.set("logit_bias",ii::json::Object{{"42",-5}});
        CTEST_COMPARE(post(http.port(),value).status,200);
        std::lock_guard lock(fixture.probe->mutex);
        CTEST_COMPARE(fixture.probe->options.minP,.05);
        CTEST_COMPARE(fixture.probe->options.repetitionPenalty,1.1);
        CTEST_COMPARE(fixture.probe->options.presencePenalty,.2);
        CTEST_COMPARE(fixture.probe->options.frequencyPenalty,.3);
        CTEST_COMPARE(fixture.probe->options.logitBias,ii::json::Object({{"42",-5}}));
    }
    void runtimeFailureDisconnectAndCleanup()
    {
        Fixture fixture; HttpApiServer http(*fixture.service); CTEST_CHECK(http.listen());
        const auto failed = post(http.port(), body("fail")); CTEST_COMPARE(failed.status, 500);
        const auto stream = post(http.port(), body("fail", true)); CTEST_COMPARE(stream.status, 200);
        const auto chunks = events(stream); CTEST_CHECK(chunks.back().contains("error")); CTEST_CHECK(stream.bytes.ends_with("data: [DONE]\n\n"));
        request(http.port(), ii::json::serialize(body("slow", true)), "/v1/chat/completions", false, {},
            true);
        CTEST_WAIT_VERIFY(fixture.probe->cancelled.load() > 0, 3000);
        CTEST_COMPARE(fixture.service->stats().get().sessions, 0); CTEST_COMPARE(fixture.service->stats().get().cachedContexts, 0);
        CTEST_COMPARE(post(http.port(), body()).status, 200);
    }
    void queueLimitsDeadlineAndSharedScheduler()
    {
        Fixture fixture(1); const auto session = fixture.service->createSession("model://test").get();
        auto native = fixture.service->chat({session, "slow", {}});
        CTEST_WAIT_DEFAULT(fixture.probe->entered.load() == 1);
        auto queued = fixture.service->stats();
        HttpApiServer http(*fixture.service); CTEST_CHECK(http.listen());
        const auto full = post(http.port(), body()); CTEST_COMPARE(full.status, 429);
        CTEST_COMPARE(object(full).field("error").object().field("code").text(), std::string("queue_full"));
        native.cancel(); (void)native.result.get(); (void)queued.get();
        HttpOptions options; options.requestTimeoutMs = 80; HttpApiServer deadline(*fixture.service, options); CTEST_CHECK(deadline.listen());
        native = fixture.service->chat({session, "slow", {}}); CTEST_WAIT_DEFAULT(fixture.probe->entered.load() == 2);
        CTEST_COMPARE(post(deadline.port(), body()).status, 504);
        native.cancel(); (void)native.result.get();
        // The timed-out HTTP job is cancelled but may still occupy the sole queue slot
        // until the scheduler observes it. Wait for admission before asserting cleanup.
        const auto drained = [&] {
            try { (void)fixture.service->stats().get(); return true; }
            catch (const Error& error) { if (error.code() == ErrorCode::QueueFull) return false; throw; }
        };
        CTEST_WAIT_DEFAULT(drained());
        fixture.service->closeSession(session).get(); CTEST_COMPARE(fixture.service->stats().get().sessions, 0);
    }
    void outputLimitAndServerShutdown()
    {
        Fixture fixture; HttpOptions options; options.maxBufferedOutputBytes = 1024; HttpApiServer http(*fixture.service, options); CTEST_CHECK(http.listen());
        CTEST_COMPARE(post(http.port(), body("large")).status, 429);
        CTEST_COMPARE(fixture.service->stats().get().sessions, 0);
        const auto port=http.port();
        auto reply=std::async(std::launch::async,[port]{return post(port,body("slow",true));});
        CTEST_WAIT_DEFAULT(fixture.probe->entered.load() >= 2);
        http.close(); (void)reply.get();
        CTEST_COMPARE(fixture.service->stats().get().sessions, 0); CTEST_COMPARE(fixture.service->stats().get().cachedContexts, 0);
        CTEST_CHECK(fixture.probe->cancelled.load() > 0);
    }
};
int main(int argc, char** argv)
{
    if (argc > 2) {
        std::cerr << "Expected an optional case name" << std::endl;
        return 1;
    }
    iillm_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    HttpTests tests;
    runner.run("connectedRpcCancellationFinishesTheEventStream:hook-cancellation", [&] { tests.connectedRpcCancellationFinishesTheEventStream(int(ErrorCode::Cancelled)); });
    runner.run("connectedRpcCancellationFinishesTheEventStream:backend-shutdown", [&] { tests.connectedRpcCancellationFinishesTheEventStream(int(ErrorCode::ShuttingDown)); });
    runner.run("waitingRpcCannotOccupyThePermissionControlCapacity", [&] { tests.waitingRpcCannotOccupyThePermissionControlCapacity(); });
    runner.run("slowResponseKeepsCapacityUntilTheSocketCloses:json-work", [&] { tests.slowResponseKeepsCapacityUntilTheSocketCloses(false, false); });
    runner.run("slowResponseKeepsCapacityUntilTheSocketCloses:sse-work", [&] { tests.slowResponseKeepsCapacityUntilTheSocketCloses(true, false); });
    runner.run("slowResponseKeepsCapacityUntilTheSocketCloses:json-control", [&] { tests.slowResponseKeepsCapacityUntilTheSocketCloses(false, true); });
    runner.run("slowResponseKeepsCapacityUntilTheSocketCloses:sse-control", [&] { tests.slowResponseKeepsCapacityUntilTheSocketCloses(true, true); });
    runner.run("structuredToolsRoundTripAndSse", [&] { tests.structuredToolsRoundTripAndSse(); });
    runner.run("automaticResidencyAndKeepAlive", [&] { tests.automaticResidencyAndKeepAlive(); });
    runner.run("jsonConversationAndDiscovery", [&] { tests.jsonConversationAndDiscovery(); });
    runner.run("sseStreamsUnicodeUsageAndStop", [&] { tests.sseStreamsUnicodeUsageAndStop(); });
    runner.run("validationAndHttpBoundaries", [&] { tests.validationAndHttpBoundaries(); });
    runner.run("detailedGenerationParametersReachRuntime", [&] { tests.detailedGenerationParametersReachRuntime(); });
    runner.run("runtimeFailureDisconnectAndCleanup", [&] { tests.runtimeFailureDisconnectAndCleanup(); });
    runner.run("queueLimitsDeadlineAndSharedScheduler", [&] { tests.queueLimitsDeadlineAndSharedScheduler(); });
    runner.run("outputLimitAndServerShutdown", [&] { tests.outputLimitAndServerShutdown(); });
    return runner.result();
}
