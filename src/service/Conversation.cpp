#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <set>
#include <regex>
#include "RequestId.h"
#include "Conversation.h"
#include "Parameters.h"
#include "MediaContent.h"

namespace iiLocalLLM::detail {
namespace {
void require(bool value, ErrorCode code, const char* message) {
    if (!value) throw Error(code, std::string(message));
}
void fields(const ii::json::Object& object, const std::set<std::string>& allowed) {
    for (auto it = object.begin(); it != object.end(); ++it)
        if (!allowed.contains(it->first)) throw Error(ErrorCode::InvalidArgument, "Unsupported structured conversation field: " + it->first);
}
bool nameValid(const std::string& value) {
    static const std::regex pattern("^[A-Za-z0-9_.:-]{1,128}$");
    return std::regex_search(value, pattern);
}
std::string checkCall(const ii::json::Item& value, ErrorCode code) {
    const auto call = value.object();
    const auto function = call["function"].object();
    require(value.is_object() && call["type"] == "function" && nameValid(function["name"].text()), code, "Invalid function call");
    require(call["id"].is_text() && !call["id"].text().empty() && call["id"].text().size() <= 128, code, "Invalid function call ID");
    
    const auto arguments = ii::json::read_document(function["arguments"].text()).value_or(ii::json::Item{});
    require(function["arguments"].is_text() && arguments.is_object(), code,
        "Function arguments must be a JSON object encoded as a string");
    return call["id"].text();
}
}
void validateConversationRequest(const ConversationRequest& r, int maxCharacters) {
    constexpr auto code = ErrorCode::InvalidArgument;
    validateGenerationOptions(r.options);
    require(r.contextId.size() <= 128 && r.keepAliveMs >= -1 && r.keepAliveMs <= 7LL * 86400000, code, "Invalid conversation context or lifetime");
    require(r.toolChoice == "auto" || r.toolChoice == "none" || r.toolChoice == "required", code, "Invalid tool choice");
    require(r.toolChoice != "required" || !r.tools.empty(), code, "Required tool choice needs tools");
    require(!r.messages.empty() && r.messages.size() <= 4096 && r.tools.size() <= 256, code, "Invalid conversation size");
    const ii::json::Object input{{"messages", r.messages}, {"tools", r.tools},{"response_schema",r.responseSchema}};
    require(std::string(ii::json::serialize(input)).size() <= maxCharacters, code,
        "Conversation exceeds service input limit");
    std::set<std::string> names;
    for (const auto& value : r.tools) {
        const auto tool = value.object(); const auto f = tool["function"].object(); const auto name = f["name"].text();
        fields(tool, {"type", "function"}); fields(f, {"name", "description", "parameters"});
        require(tool["type"] == "function" && nameValid(name) && !names.contains(name) && f["parameters"].is_object(), code,
            "Invalid or duplicate function definition");
        require(!f.contains("description") || f["description"].is_text(), code, "Invalid function description");
        names.insert(name);
    }
    std::set<std::string> ids, pending;
    for (std::ptrdiff_t i = 0; i < r.messages.size(); ++i) {
        const auto value = r.messages[i]; const auto message = value.object(); const auto role = message["role"].text();
        fields(message, {"role", "content", "tool_calls", "tool_call_id", "reasoning_content", "name"});
        require(value.is_object() && (role == "system" || role == "user" || role == "assistant" || role == "tool"), code,
            "Unsupported conversation role");
        require(!message.contains("content") || message["content"].null() || message["content"].is_text()
            || ((role == "user" || role == "tool") && message["content"].is_array()), code, "Invalid conversation content");
        if (message["content"].is_array()) {
            require(!nativeContent(message["content"].array(), maxCharacters).empty(), code, "Empty native content");
        }
        require(!message.contains("reasoning_content") || (role == "assistant" && message["reasoning_content"].is_text()), code,
            "Only assistant messages may contain string reasoning_content");
        require(!message.contains("name") || (role == "tool" && message["name"].is_text()), code, "Invalid tool result name");
        require(role != "system" || i == 0, code, "System message must be first");
        require(role == "tool" || pending.empty(), code, "Tool results must precede another conversation message");
        require(role == "assistant" || !message.contains("tool_calls"), code, "Only assistant messages may call tools");
        require(role == "tool" || !message.contains("tool_call_id"), code, "Only tool messages may contain a result ID");
        if (role == "tool") {
            const auto id = message["tool_call_id"].text();
            require(pending.erase(id) && (message["content"].is_text() || message["content"].is_array()), code, "Orphan or duplicate tool result");
        } else if (role == "assistant" && message.contains("tool_calls")) {
            require(message["tool_calls"].is_array(), code, "tool_calls must be an array");
            const auto calls = message["tool_calls"].array();
            require(!calls.empty() && calls.size() <= 64, code, "Invalid tool call count");
            for (const auto& call : calls) {
                const auto id = checkCall(call, code);
                require(!ids.contains(id), code, "Duplicate tool call ID");
                ids.insert(id); pending.insert(id);
            }
        } else require(!ii::core::trim_ascii(message["content"].text()).empty() || message["content"].is_array(), code, "Empty conversation message");
    }
    const auto lastRole = r.messages.back().object()["role"].text();
    require(pending.empty() && (lastRole == "user" || lastRole == "tool"), code,
        "Conversation must end in user input or complete tool results");
}
void validateConversationReply(RuntimeConversationReply& reply, const ConversationRequest& request) {
    constexpr auto code = ErrorCode::ProtocolError;
    require(reply.toolCalls.size() <= 64, code, "Runtime returned too many tool calls");
    require(request.parallelToolCalls || reply.toolCalls.size() <= 1, code, "Runtime ignored parallel_tool_calls false");
    require(request.toolChoice != "none" || reply.toolCalls.empty(), code, "Runtime ignored tool_choice none");
    require(request.toolChoice != "required" || !reply.toolCalls.empty(), code, "Runtime ignored required tool choice");
    std::set<std::string> names, ids;
    for (const auto& tool : request.tools) names.insert(tool.object()["function"].object()["name"].text());
    for (const auto& message : request.messages)
        for (const auto& call : message.object()["tool_calls"].array()) ids.insert(call.object()["id"].text());
    for (std::ptrdiff_t i = 0; i < reply.toolCalls.size(); ++i) {
        auto call = reply.toolCalls[i].object();
        if (!call.contains("id") || (call["id"].is_text() && call["id"].text().empty()))
            call["id"] = iiLocalLLM::detail::requestId();
        const auto id = checkCall(call, code);
        require(!ids.contains(id) && names.contains(call["function"].object()["name"].text()), code,
            "Runtime returned an unknown tool or duplicate ID");
        ids.insert(id); reply.toolCalls[i] = call;
    }
}
}
