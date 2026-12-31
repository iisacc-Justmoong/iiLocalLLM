#include <string>
#include <vector>
#include <memory>
#include <iiLocalLLM.h>
#include <iostream>

using namespace iiLocalLLM;
// Adapter conformance test: bypasses service policy to exercise the actual CPU fallback implementation.
int main(int argc, char** argv)
{
    
    const auto args = std::vector<std::string>(argv,argv+argc);
    if (args.size() < 3) return 2;
    try {
        std::shared_ptr<Runtime> runtime;
        ModelSpec spec{"cpu-test", args[2], 256};
        if (args[1] == std::string("llama.cpp")) {
            const bool resident = args.size() == 4 && args[3] == std::string("resident");
            runtime = resident ? createLlamaRuntime({false, 0, true}) : createLlamaRuntime();
            spec.options.set("chat_template", std::string("chatml"));
        } else {
            if (args.size() != 5) return 2;
            runtime = createMlxRuntime({args[3], args[4]});
        }
        const auto model = runtime->load(spec, {ComputeBackend::Cpu, {}}, {});
        std::vector<ChatMessage> messages{{Role::User, "Tell a short story."}};
        const auto tokens = model->tokenize(messages, {});
        auto context = model->createContext({});
        GenerationOptions options;
        options.maxTokens = 8;
        options.temperature = 0;
        std::string text;
        const auto result = context->generate(tokens, options, {}, [&](const auto& delta) { text += delta; return true; });
        if (text.empty() || result.generatedTokens < 1) return 3;
        messages.push_back({Role::Assistant, text});
        messages.push_back({Role::User, "Continue."});
        std::string secondText;
        const auto second = context->generate(model->tokenize(messages, {}), options, {},
            [&](const auto& delta) { secondText += delta; return true; });
        if (secondText.empty() || second.cachedTokens < 1) return 4;
        std::cout << runtime->id() << " CPU inference: " << text
                  << " (second turn cached tokens: " << second.cachedTokens << ")\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
