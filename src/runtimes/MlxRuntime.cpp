#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <algorithm>
#include <memory>
#include "RequestId.h"
#include <iiSDKCore/Process/Process.h>
#include <thread>
#include <array>
#if defined(_WIN32)
#include <windows.h>
#elif !defined(__EMSCRIPTEN__)
#include <dlfcn.h>
#endif
#include "Runtime.h"
#include "Parameters.h"
#include "MemoryEstimate.h"

namespace iiLocalLLM {
namespace {
/// Resolve relative to this module, independent of the application executable,
/// the process working directory and any earlier SDK prefix.
std::filesystem::path libraryLocation(){
#ifdef _WIN32
    HMODULE library{};
    if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&libraryLocation),&library))return {};
    std::wstring name(32768,L'\0');
    auto count=GetModuleFileNameW(library,name.data(),static_cast<DWORD>(name.size()));
    if(!count || count>=name.size())return {};
    name.resize(count);
    return name;
#elif !defined(__EMSCRIPTEN__)
    Dl_info info{};
    if(dladdr(reinterpret_cast<void*>(&libraryLocation),&info) && info.dli_fname)
        return std::filesystem::path(info.dli_fname);
#endif
    return {};
}

/// Persistent offline Python worker. The scheduler serializes its requests.
/// I/O drains stdout and stderr concurrently with bounded request writes.
class MlxWorker {
public:
    MlxWorker(ModelSpec spec, MlxRuntimeOptions options, RuntimeDevice device)
        : spec(std::move(spec)), options(std::move(options)), device(std::move(device)) {}
    ~MlxWorker() { stop(); }
    void stop()
    {
        // The process token owns and reaps the child tree on release.
        process.reset();
        input.clear();
    }
    void start(const CancellationToken& cancel)
    {
        if(process) {
            const auto status=process->wait_for(std::chrono::milliseconds(0));
            if(status && !*status)return;
            stop();
        }
        cancel.throwIfCancelled();
        input.clear(); diagnostics.clear();
        ii::process::Launch launch;
        launch.arguments={options.pythonExecutable,"-u",options.workerScript};
        launch.environment={{"HF_HUB_OFFLINE","1"},{"TRANSFORMERS_OFFLINE","1"},
                            {"TOKENIZERS_PARALLELISM","false"},{"PYTHONUNBUFFERED","1"}};
        auto started=ii::process::Process::start(launch);
        if(!started)throw Error(ErrorCode::RuntimeUnavailable,started.error().message);
        process.emplace(std::move(*started));
        const auto result = call({{"op", "load"}, {"path", spec.path},
              {"context_tokens", spec.contextTokens}, {"backend", enumName(device.backend)}}, cancel);
        if (result.field("backend").text() != enumName(device.backend)) {
            stop();
            throw Error(ErrorCode::ProtocolError, std::string("MLX worker did not confirm the selected execution backend"));
        }
    }
    ii::json::Object call(const ii::json::Object& request, const CancellationToken& cancel, const TextCallback& onText = {}, int timeout = 0)
    {
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeout>0?timeout:options.timeoutMs);
        const auto wire=ii::json::serialize(request)+'\n';
        auto remaining=ii::core::byte_view(wire);
        std::array<std::byte,16384> buffer;
        try {
            for (;;) {
                cancel.throwIfCancelled();
                if (std::chrono::steady_clock::now()>=deadline)
                    throw Error(ErrorCode::Timeout,"MLX worker timed out");
                bool progress=false;
                if(!remaining.empty()){
                    auto n=process->input().write(remaining.first(std::min(remaining.size(),buffer.size())));
                    if(n){remaining=remaining.subspan(*n);progress=*n!=0;}
                    else if(n.error().code!=ii::io::ErrorCode::would_block)
                        throw Error(ErrorCode::RuntimeFailure,"MLX worker write failed");
                }
                auto receive=[&](ii::io::Channel channel,std::string& bytes){
                    auto part=channel.read(buffer);
                    if(!part)return part.error().code!=ii::io::ErrorCode::would_block;
                    if(part->bytes){
                        bytes+=std::string_view(reinterpret_cast<const char*>(buffer.data()),part->bytes);
                        progress=true;
                    }
                    return part->eof;
                };
                (void)receive(process->error(),diagnostics);
                if(diagnostics.size()>4096)diagnostics.erase(0,diagnostics.size()-4096);
                const bool exited=receive(process->output(),input);
                if (input.size() > 16 * 1024 * 1024) throw Error(ErrorCode::ProtocolError, std::string("MLX worker frame too large"));
                for (;;) {
                    const auto pos = input.find('\n');
                    if(pos==std::string::npos)break;
                    const auto bytes = input.substr(0,pos);
                    input.erase(0, pos + 1);
                    
                    const auto doc = ii::json::read_document(bytes).value_or(ii::json::Item{});
                    if (!doc.is_object())
                        throw Error(ErrorCode::ProtocolError, std::string("Invalid MLX worker JSON"));
                    const auto event = doc.object();
                    const auto type = event.field("type").text();
                    if (type == std::string("error"))
                        throw Error(ErrorCode::RuntimeFailure, event.field("message").text());
                    if (type == std::string("result")) return event;
                    if (type != std::string("delta") || !onText || !event.field("text").is_text())
                        throw Error(ErrorCode::ProtocolError, std::string("Unexpected MLX worker event"));
                    if (!onText(event.field("text").text())) {
                        // Process termination also releases every native MLX cache; next request reloads lazily.
                        stop();
                        return {{"finish_reason", "stop"},
                            {"generated_tokens", event.field("generated_tokens")},
                            {"cached_tokens", event.field("cached_tokens")}};
                    }
                }
                if(!progress)std::this_thread::sleep_for(std::chrono::milliseconds(3));
                if(exited)
                    throw Error(ErrorCode::RuntimeFailure, std::string("MLX worker exited: ") + std::string(diagnostics));
            }
        } catch (...) { stop(); throw; }
    }
    ModelSpec spec;
    MlxRuntimeOptions options;
    RuntimeDevice device;
    std::optional<ii::process::Process> process;
private:
    std::string input, diagnostics;
};
class MlxContext final : public RuntimeContext {
public:
    explicit MlxContext(std::shared_ptr<MlxWorker> worker) : worker(std::move(worker)), id(iiLocalLLM::detail::requestId()) {}
    ~MlxContext() override
    {
        if(worker->process){
            try { worker->call({{"op", "drop"}, {"context_id", id}}, {}, {}, 1000); }
            catch (...) {}
        }
    }
    RuntimeResult generate(const TokenList& prompt, const GenerationOptions& options, const CancellationToken& cancel,
                           const TextCallback& onText) override
    {
        validateGenerationOptions(options, "mlx");
        worker->start(cancel);
        ii::json::Array tokens;
        for (const auto token : prompt) tokens.push_back(token);
        auto request = generationOptionsToJson(options);
        request.set("op", "generate"); request.set("context_id", id); request.set("tokens", tokens);
        const auto result = worker->call(request, cancel, onText);
        const auto reason = result.field("finish_reason").text();
        if (reason != std::string("stop") && reason != std::string("length"))
            throw Error(ErrorCode::ProtocolError, std::string("MLX returned an invalid finish reason"));
        return {reason == std::string("stop") ? FinishReason::Stop : FinishReason::Length,
            result.field("generated_tokens").int32(), result.field("cached_tokens").int32()};
    }
private:
    std::shared_ptr<MlxWorker> worker;
    std::string id;
};
class MlxModel final : public RuntimeModel {
public:
    explicit MlxModel(std::shared_ptr<MlxWorker> worker) : worker(std::move(worker)) {}
    TokenList tokenize(const std::vector<ChatMessage>& messages, const CancellationToken& cancel) override
    {
        worker->start(cancel);
        ii::json::Array chat;
        for (const auto& message : messages)
            chat.push_back(ii::json::Object{{"role", enumName(message.role)}, {"content", message.content}});
        const auto result = worker->call({{"op", "tokenize"}, {"messages", chat}}, cancel);
        if (!result.field("tokens").is_array())
            throw Error(ErrorCode::ProtocolError, std::string("MLX tokenizer omitted tokens"));
        TokenList tokens;
        for (const auto& v : result.field("tokens").array()) {
            if (!v.is_number() || v.number() != v.int32(-1) || v.int32(-1) < 0)
                throw Error(ErrorCode::ProtocolError, std::string("MLX tokenizer returned an invalid token"));
            tokens.push_back(v.int32());
        }
        return tokens;
    }
    std::unique_ptr<RuntimeContext> createContext(const CancellationToken& cancel) override
    { cancel.throwIfCancelled(); return std::make_unique<MlxContext>(worker); }
private:
    std::shared_ptr<MlxWorker> worker;
};
class MlxRuntime final : public Runtime {
public:
    explicit MlxRuntime(MlxRuntimeOptions options) : options(std::move(options)) {}
    std::string id() const override { return "mlx"; }
    bool supportsModel(const ModelSpec& spec) const override
    {
        if (!spec.format.empty() && spec.format != std::string("mlx")) return false;
        const auto dir=iiFileProvider::fsio::path(spec.path);
        if(!iiFileProvider::fsio::ordinary(dir,true) || !iiFileProvider::fsio::ordinary(dir/"config.json") ||
            !(iiFileProvider::fsio::ordinary(dir/"tokenizer.json") || iiFileProvider::fsio::ordinary(dir/"tokenizer.model")))return false;
        return std::ranges::any_of(std::filesystem::directory_iterator(dir),[](const auto& f){
            return f.path().extension()==".safetensors" && iiFileProvider::fsio::ordinary(f.path());
        });
    }
    std::vector<RuntimeDevice> devices(const HardwareInfo& hardware) const override
    {
        std::vector<RuntimeDevice> result{{ComputeBackend::Cpu, {}}};
        // This worker implements MLX CPU/Metal, not CUDA/Vulkan MLX variants.
        // Apple Silicon has one built-in Metal GPU; do not claim arbitrary external GPU routing.
        if (hardware.appleSilicon) {
            for (const auto& gpu : hardware.gpus) {
                if (gpu.id.starts_with("metal/") && gpu.vendor == GpuVendor::Apple
                    && std::ranges::contains(gpu.availableBackends, ComputeBackend::Metal)) {
                    result.push_back({ComputeBackend::Metal, gpu.id});
                    break;
                }
            }
        }
        return result;
    }
    MemoryEstimate estimateMemory(const ModelSpec& spec, int contextSlots) const override
    {
        auto estimate = Runtime::estimateMemory(spec, contextSlots);
        ii::json::Object object;
        try {
            const auto bytes=iiFileProvider::native::File::read(iiFileProvider::fsio::path(spec.path)/"config.json",1024*1024);
            auto parsed=ii::json::read_document(bytes);
            if(!parsed || !parsed->is_object())return estimate;
            object=parsed->object();
        }catch(const iiFileProvider::native::FileError&){return estimate;}
        auto integer = [&](const char* name, std::uint64_t fallback = 0) -> std::uint64_t {
            const auto value = object.field(std::string_view(name));
            return value.is_number() && value.number() > 0 && value.number() <= 1048576
                && value.number() == value.int32() ? std::uint64_t(value.int32()) : fallback;
        };
        const auto heads = integer("num_attention_heads");
        const auto dim = integer("head_dim", heads ? integer("hidden_size") / heads : 0);
        const auto context = detail::kvReservation(integer("num_hidden_layers"), integer("num_key_value_heads", heads),
            dim, dim, spec.contextTokens, contextSlots);
        if (context) { estimate.contextBytes = context; estimate.basis = std::string("MLX bundle sizes + f16 KV config + scratch reserve"); }
        return estimate;
    }
    std::shared_ptr<RuntimeModel> load(const ModelSpec& spec, const RuntimeDevice& device, const CancellationToken& cancel) override
    {
        if(!std::filesystem::is_directory(iiFileProvider::fsio::path(spec.path)))throw Error(ErrorCode::NotFound,"MLX requires a local model directory");
        if(!std::filesystem::is_regular_file(iiFileProvider::fsio::path(options.workerScript)) || options.pythonExecutable.empty() || options.timeoutMs<1)
            throw Error(ErrorCode::RuntimeUnavailable, std::string("Set MLX Python executable, worker script and positive timeout in the service installation"));
        if (device.backend != ComputeBackend::Cpu && device.backend != ComputeBackend::Metal)
            throw Error(ErrorCode::RuntimeUnavailable, std::string("This MLX worker supports CPU and Metal only"));
        if (!spec.options.empty()) throw Error(ErrorCode::InvalidArgument, std::string("MLX model options are not supported; configure the model tokenizer files"));
        auto worker = std::make_shared<MlxWorker>(spec, options, device);
        worker->start(cancel);
        return std::make_shared<MlxModel>(worker);
    }
private:
    MlxRuntimeOptions options;
};
}
std::shared_ptr<Runtime> createMlxRuntime(MlxRuntimeOptions options)
{
    if(options.workerScript.empty()){
        const auto library=libraryLocation();
        if(!library.empty())options.workerScript=iiFileProvider::fsio::text(library.parent_path().parent_path()/
            "share/iiLocalLLM/runtimes/mlx_worker.py");
    }
    return std::make_shared<MlxRuntime>(std::move(options));
}
} // namespace iiLocalLLM
