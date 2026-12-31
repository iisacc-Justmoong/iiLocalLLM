#include <iiJson/Document.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <filesystem>
#include <iiLocalLLM.h>
#include <iostream>
#include <thread>

using namespace iiLocalLLM;
void copyPackage(const std::string& source, const std::string& destination)
{
    const auto src=iiFileProvider::fsio::path(source);
    const auto dest=iiFileProvider::fsio::path(destination);
    iiFileProvider::native::File::createDirectories(dest);
    for(const auto& entry:std::filesystem::directory_iterator(src)){
        auto child=dest/entry.path().filename();
        if(entry.is_directory())copyPackage(iiFileProvider::fsio::text(entry.path()),iiFileProvider::fsio::text(child));
        else iiFileProvider::fsio::copyFile(entry.path(),child);
    }
}
int main(int argc, char** argv)
{
    
    const auto args = std::vector<std::string>(argv,argv+argc);
    if (args.size() < 3) return 2;
    try {
        const auto runtime = args[1];
        MlxRuntimeOptions mlx;
        if (runtime == std::string("mlx")) {
            if (args.size() < 5) return 2;
            mlx = {args[3], args[4], 120000};
        }
        iiFileProvider::native::TemporaryDirectory root(std::filesystem::temp_directory_path());
        if (!root.isValid()) throw std::runtime_error("Cannot create fixture catalog");
        const auto package = iiFileProvider::fsio::text(root.path()/"package");
        iiFileProvider::native::File::createDirectories(iiFileProvider::fsio::path(package));
        const bool gguf = runtime == std::string("llama.cpp");
        if (gguf) {
            ModelSpec invalid{"invalid", args[2], 512, {{"tool_grammar", "false"}}};
            try {
                createLlamaRuntime()->load(invalid, {ComputeBackend::Cpu, {}}, {});
                throw std::runtime_error("Non-boolean tool_grammar was accepted");
            } catch (const Error& error) {
                if (error.code() != ErrorCode::InvalidArgument || !std::string(error.what()).contains("must be a boolean")) throw;
            }
            iiFileProvider::fsio::copyFile(iiFileProvider::fsio::path(args[2]),iiFileProvider::fsio::path(package)/"model.gguf");
        } else copyPackage(args[2], package);
        ModelManifest manifest{"smoke", "llama", gguf ? "gguf" : "mlx", gguf ? "Q4_0" : "4bit", 512,
            {"text-generation", "chat"}, gguf ? "model.gguf" : "."};
        iiFileProvider::native::File::write(iiFileProvider::fsio::path(package)/"manifest.json",ii::json::serialize(manifestObject(manifest)));
        ServiceOptions options;
        options.modelsDirectory = iiFileProvider::fsio::text(root.path()/"Models");
        Service service(options, mlx);
        const auto installed = service.installModel(package).get();
        if (!service.verifyModel(installed.uri).get().valid) throw std::runtime_error("Installed fixture failed integrity verification");
        ModelLoadRequest model{installed.uri, 512};
        if (runtime == std::string("llama.cpp") && args.size() > 3) model.options.set("chat_template", args[3]);
        const auto loaded = service.loadModel(model).get();
        if (loaded.execution.runtime != runtime) throw std::runtime_error("Wrong automatic model runtime");
        const auto hardware = service.hardware();
        if (hardware.appleSilicon && hardware.metalAvailable && loaded.execution.device.backend != ComputeBackend::Metal)
            throw std::runtime_error("Expected automatic Metal selection on this Apple Silicon host");
        const auto session = service.createSession(model.model).get();
        ChatRequest request;
        request.sessionId = session;
        request.prompt = std::string("Write a short sentence about the sky.");
        request.options.maxTokens = 24;
        request.options.temperature = 0;
        std::string streamed;
        auto first = service.chat(request, [&](const StreamEvent& e) {
            if (e.kind == StreamEventKind::Delta) streamed += e.text;
        }).result.get();
        if (first.errorCode != ErrorCode::None || first.text.empty() || first.text != streamed)
            throw std::runtime_error((first.errorMessage + std::string(" Empty/mismatched inference output")));
        request.prompt = std::string("Now write one more sentence.");
        const auto second = service.chat(request).result.get();
        if (second.errorCode != ErrorCode::None || second.text.empty() || second.usage.cachedTokens < 1)
            throw std::runtime_error((second.errorMessage + std::string(" Failed second turn or no KV reuse")));
        if (service.session(session).get().messages.size() != 4) return 3;
        service.resetSession(session).get();
        const auto cold = service.chat(request).result.get();
        if (cold.errorCode != ErrorCode::None || cold.usage.cachedTokens != 0) return 4;
        const auto historyBeforeCancel = service.session(session).get().messages;
        std::promise<void> deltaSeen;
        auto deltaFuture = deltaSeen.get_future();
        std::atomic_bool release{false};
        bool signalled = false;
        auto interrupted = service.chat(request, [&](const StreamEvent& event) {
            if (event.kind == StreamEventKind::Delta && !signalled) {
                signalled = true;
                deltaSeen.set_value();
                while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        const auto ready = deltaFuture.wait_for(std::chrono::seconds(30));
        interrupted.cancel();
        release = true;
        if (ready != std::future_status::ready || interrupted.result.get().finishReason != FinishReason::Cancelled) return 5;
        if (service.session(session).get().messages != historyBeforeCancel || service.stats().get().cachedContexts != 0) return 6;
        const auto resumed = service.chat(request).result.get();
        if (resumed.errorCode != ErrorCode::None || resumed.text.empty() || resumed.usage.cachedTokens != 0) return 7;
        // A strong positive bias must change the selected token through each real adapter.
        request.options.maxTokens = 1;
        request.options.repetitionPenalty = 1.1;
        request.options.presencePenalty = .1;
        request.options.frequencyPenalty = .1;
        request.options.repetitionContextSize = -1;
        std::vector<std::string> biased;
        for (const auto* token : {"42", "43"}) {
            request.options.logitBias = {{token,100}};
            const auto result = service.chat(request).result.get();
            if (result.errorCode != ErrorCode::None || result.text.empty())
                throw std::runtime_error(("Biased generation failed: " + result.errorMessage));
            biased.push_back(result.text);
        }
        if (biased[0] == biased[1]) throw std::runtime_error("logit_bias did not affect real inference");
        request.options.logitBias = {};
        request.options.maxTokens = 3; request.options.temperature = .7;
        request.options.minP = .05; request.options.minKeep = 2;
        request.options.xtcProbability = .1;
        request.options.typicalP = gguf ? .95 : 1;
        const auto sampled = service.chat(request).result.get();
        if (sampled.errorCode != ErrorCode::None) throw std::runtime_error(sampled.errorMessage);
        std::cout << ii::json::serialize(ii::json::Object{{"execution", executionObject(loaded.execution)}, {"text", first.text},
            {"prompt_tokens", first.usage.promptTokens}, {"generated_tokens", first.usage.generatedTokens},
            {"second_turn_cached_tokens", second.usage.cachedTokens}}).data();
        service.closeSession(session).get();
        service.unloadModel(model.model).get();
        service.removeModel(model.model).get();
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
