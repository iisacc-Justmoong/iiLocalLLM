#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <cstdint>
#include <chrono>
#include <iiSDKCore/Core/Text/Arguments.h>
#include <iiSDKCore/Core/Text/Number.h>
#include <thread>
#include <iiLocalLLM.h>
#include "IpcEndpoint.h"
#include "PrivateFile.h"
#include <csignal>
#include <iostream>
#include <optional>

namespace {
volatile std::sig_atomic_t interrupted = 0;
void interrupt(int) { interrupted = 1; }
std::string required(const ii::json::Object& object, const std::string& key)
{
    const auto value = object.field(key);
    if (!value.is_text() || ii::core::trim_ascii(value.text()).empty())
        throw iiLocalLLM::Error(iiLocalLLM::ErrorCode::InvalidArgument, key + std::string(" is required"));
    return value.text();
}
}
int main(int argc, char** argv)
{
    try {
        const std::vector<ii::core::Option> optionsSpec={
            {"help","Display usage","","","h"},{"version","Display version","","","v"},
            {"socket", "Local socket path/name", "path", "", "s"},
        {"config", "JSON model catalog (optional)", "file", "", "c"},
        {"mlx-python", "Python with mlx-lm installed", "executable", "python3"},
        {"mlx-worker", "Path to mlx_worker.py", "path"},
        {"models-root", "Service-owned Models directory", "directory", "Models"},
        {"registry", "Download registry JSON (aliases, pinned manifests and URLs)", "file"},
        {"memory-budget-mib", "Model residency budget; 0 uses physical RAM policy", "MiB", "0"},
        {"memory-reserve-mib", "Live available RAM headroom", "MiB", "256"},
        {"llama-kv-cache", "GGUF KV cache format: f16, q8_0, or q4_0 (quantized formats are lossy)", "format", "f16"},
        {"llama-gpu-layers", "GGUF GPU layers: -1 for all, 0 for CPU, or a positive limit", "count", "-1"},
        {"max-models", "Maximum resident models", "count", "4"},
        {"context-tokens", "Default model context capacity", "count", "2048"},
        {"keep-alive", "Idle model lifetime, e.g. 5m or 0; default is hardware-dependent", "duration"},
        {"http-port", "Enable HTTP on 127.0.0.1; 0 selects an available port", "port"},
        {"http-workers", "Maximum ordinary HTTP responses in flight (1..64).", "count", "8"},
        {"http-control-requests", "Separate HTTP control responses in flight (1..16).", "count", "2"},
        {"install", "Install a local manifest bundle; repeat for multiple bundles", "directory"},
        {"hardware", "Inspect startup hardware as JSON and exit"}};
        const auto parser=ii::core::parse_arguments(std::vector<std::string>(argv+1,argv+argc),optionsSpec);
        if(parser.present("version")) {std::cout<<"iiLocalLLMD "<<IILOCALLLM_APP_VERSION<<'\n';return 0;}
        if(parser.present("help")){
            std::cout<<"iiLocalLLM local JSON IPC service\n"<<ii::core::option_help(optionsSpec);
            return parser.present("help")?0:2;
        }
        auto worker = parser.get(std::string("mlx-worker"));
        iiLocalLLM::ServiceOptions options;
        options.modelsDirectory = parser.get(std::string("models-root"));
        options.registryFile = parser.get(std::string("registry"));
        auto integer = [&](const char* key, std::uint64_t maximum) {
            auto value=ii::core::parse_integer<std::uint64_t>(parser.get(key));
            if(!value || *value>maximum)throw std::runtime_error(std::string(key)+" has an invalid integer value");
            return *value;
        };
        options.memoryBudgetBytes = integer("memory-budget-mib", 1048576) * 1024 * 1024;
        options.memoryReserveBytes = integer("memory-reserve-mib", 1048576) * 1024 * 1024;
        options.maxModels = int(integer("max-models", 1024));
        options.defaultContextTokens = int(integer("context-tokens", 1048576));
        iiLocalLLM::LlamaMemoryOptions llama;
        const auto cache = parser.get(std::string("llama-kv-cache"));
        if (cache == std::string("f16")) llama.kvCache = iiLocalLLM::LlamaKvCache::F16;
        else if (cache == std::string("q8_0")) llama.kvCache = iiLocalLLM::LlamaKvCache::Q8_0;
        else if (cache == std::string("q4_0")) llama.kvCache = iiLocalLLM::LlamaKvCache::Q4_0;
        else throw std::runtime_error("llama-kv-cache must be f16, q8_0, or q4_0");
        const auto layers=ii::core::parse_integer<int>(parser.get("llama-gpu-layers")).value_or(-2);
        if ( layers < -1 || layers > 1048576)
            throw std::runtime_error("llama-gpu-layers must be -1 or an integer in [0, 1048576]");
        llama.runtime.maxGpuLayers = layers;
        iiLocalLLM::HttpOptions httpOptions;
        httpOptions.workerThreads = int(integer("http-workers", 64));
        httpOptions.maxControlRequests = int(integer("http-control-requests", 16));
        if (!httpOptions.workerThreads || !httpOptions.maxControlRequests)
            throw std::runtime_error("HTTP capacity must be positive");
        if (!parser.present("http-port") && (parser.present("http-workers") || parser.present("http-control-requests")))
            throw std::runtime_error("HTTP capacity options require --http-port");
        if (parser.present("keep-alive")) options.keepAliveMs = iiLocalLLM::parseKeepAlive(parser.get("keep-alive"));
        // Validate private credentials before hardware/driver initialization.
        iiLocalLLM::Service service(options, {parser.get(std::string("mlx-python")), worker}, llama);
        if (parser.present(std::string("hardware"))) {
            std::cout << ii::json::serialize(iiLocalLLM::hardwareObject(service.hardware())).data();
            return 0;
        }
        for (const auto& directory : parser.values(std::string("install"))) {
            const auto model = service.installModel(directory).get();
            std::cout << ii::json::serialize(iiLocalLLM::modelRecordObject(model)).data() << std::endl;
        }
        if (parser.present("install") && !parser.present("socket") && !parser.present("http-port")) return 0;
        if (parser.present(std::string("config"))) {
            const auto configPath = parser.get(std::string("config"));
            const auto bytes=iiFileProvider::native::File::read(iiFileProvider::fsio::path(configPath),1024*1024);
            const auto document=ii::json::read_document(bytes).value_or(ii::json::Item{});
            if(!document.is_object()
                || !document.object().field("models").is_array())
                throw std::runtime_error("Config must contain a models array");
            for (const auto& value : document.object().field("models").array()) {
                if (!value.is_object()) throw std::runtime_error("Model must be an object");
                const auto o = value.object();
                for (auto it = o.begin(); it != o.end(); ++it) {
                    if (it->first != std::string("model")
                        && it->first != std::string("context_tokens") && it->first != std::string("options") && it->first != std::string("keep_alive"))
                        throw iiLocalLLM::Error(iiLocalLLM::ErrorCode::InvalidArgument,
                            std::string("Unknown model field; execution is selected by the service: ") + it->first);
                }
                const auto ctx = o.field("context_tokens");
                if (!ctx.missing() && (!ctx.is_number() || ctx.number() != ctx.int32() || ctx.int32() < 0 || ctx.int32() > 1024 * 1024))
                    throw std::runtime_error("context_tokens must be an integer in [0, 1048576]");
                if (o.contains("options") && !o.field("options").is_object())
                    throw std::runtime_error("options must be an object");
                const auto model = service.loadModel({required(o, std::string("model")),
                    ctx.int32(0), o.field("options").object(), iiLocalLLM::parseKeepAlive(o.field("keep_alive"))}).get();
                std::cout << "Model " << model.model.uri << ": "
                    << ii::json::serialize(iiLocalLLM::executionObject(model.execution)).data() << std::endl;
            }
        }
        iiLocalLLM::LocalIpcServer server(service);
        if (parser.present(std::string("socket")) || !parser.present(std::string("http-port"))) {
            if (!server.listen(parser.present("socket") ? parser.get("socket") : iiLocalLLMClient::defaultEndpoint())) throw std::runtime_error(server.errorString());
            std::cout << "iiLocalLLM listening: " << server.serverName() << std::endl;
        }
        iiLocalLLM::HttpApiServer http(service, httpOptions);
        if (parser.present(std::string("http-port"))) {
            const auto port=ii::core::parse_integer<unsigned>(parser.get("http-port")).value_or(65536);
            if ( port > 65535) throw std::runtime_error("http-port must be an integer in [0, 65535]");
            if (!http.listen(std::uint16_t(port))) throw std::runtime_error(http.errorString());
            std::cout << "iiLocalLLM HTTP: http://127.0.0.1:" << http.port() << std::endl;
        }
        std::signal(SIGINT, interrupt); std::signal(SIGTERM, interrupt);
        while(!interrupted)std::this_thread::sleep_for(std::chrono::milliseconds(100));
        http.close();
        server.close();
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
