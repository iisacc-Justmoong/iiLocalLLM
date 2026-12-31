#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include "Runtime.h"
#include <iostream>

int main(int argc, char** argv) {
    
    if (argc != 2) return 2;
    using namespace iiLocalLLM;
    try {
        ModelSpec spec{"nemotron-bolt", std::string::fromLocal8Bit(argv[1]), 2048,
            {{"enable_thinking", false}, {"tool_grammar", false}, {"threads", 4}}, "gguf", {}};
        auto runtime = createLlamaRuntime();
        auto model = runtime->load(spec, {ComputeBackend::Cpu, {}}, {});
        auto context = model->createContext({});
        ConversationRequest request;
        request.model = "model://nemotron-bolt";
        request.toolChoice = "none";
        request.enableThinking = false;
        request.messages = {ii::json::Object{{"role", "system"}, {"content", "Reply briefly in Korean."}},
                            ii::json::Object{{"role", "user"}, {"content", "안녕!"}}};
        request.options.temperature = 0;
        request.options.maxTokens = 96;
        const auto prompt = model->prepareConversation(request, {});
        std::string raw;
        const auto generated = context->generateConversation(prompt, request.options, {},
            [&](const std::string& delta) { raw += delta; return true; });
        const auto reply = model->parseConversation(prompt, raw);
        std::cout << ii::json::serialize(ii::json::Object{{"text", reply.text},
            {"prompt_tokens", prompt.tokenCount()}, {"generated_tokens", generated.generatedTokens},
            {"finish_reason", enumName(generated.finishReason)}}).data() << '\n';
        return generated.finishReason == FinishReason::Stop && generated.generatedTokens > 0
            && !ii::core::trim_ascii(reply.text).empty() && reply.toolCalls.empty() ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
