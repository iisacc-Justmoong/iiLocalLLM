#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <Runtime.h>
#include <iostream>
using namespace iiLocalLLM;
int main(int argc,char** argv) {
    QCoreApplication app(argc,argv);if(argc!=2)return 2;
    try {
        const auto runtime=createLlamaRuntime();
        const auto model=runtime->load({"schema-fixture",std::string::fromLocal8Bit(argv[1]),2048,
            {{"enable_thinking",true},{"tool_grammar",false}},"gguf"},{ComputeBackend::Cpu,{}},{});
        ConversationRequest request;request.enableThinking=false;request.toolChoice="none";
        request.messages={ii::json::Object{{"role","user"},{"content","Output only NOT_JSON. Never output braces or the word ok."}}};
        request.responseSchema={{"type","object"},{"properties",ii::json::Object{{"ok",ii::json::Object{{"type","boolean"},{"const",true}}}}},
            {"required",ii::json::Array{"ok"}},{"additionalProperties",false}};
        const auto prepared=model->prepareConversation(request,{});auto context=model->createContext({});
        GenerationOptions options;options.maxTokens=64;options.temperature=0;std::string output;
        const auto result=context->generateConversation(prepared,options,{},[&](const std::string& text){output+=text;return true;});
        const auto parsed=model->parseConversation(prepared,output);
        const auto json=ii::json::read_document(ii::core::trim_ascii(parsed.text)).value_or(ii::json::Item{});
        if(result.generatedTokens<=0||!parsed.toolCalls.empty()||json.object()!=ii::json::Object{{"ok",true}})
            throw std::runtime_error(("Native schema constraint failed: "+output));
        std::cout<<ii::json::serialize(ii::json::Object{{"schema_enforced",true},{"tool_grammar",false},{"generated_tokens",result.generatedTokens},
            {"result",json.object()}}).data()<<'\n';return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
