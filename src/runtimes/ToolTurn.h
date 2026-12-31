#pragma once
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include <algorithm>

#include <optional>

namespace iiLocalLLM::detail {
// A single-call JSON/XML turn yields to its executor at the closed envelope.
// The payload must be a complete JSON object; a delimiter inside a quoted
// argument is not a boundary. Other native template formats keep EOS handling.
inline std::optional<std::ptrdiff_t> completeSingleToolTurn(const std::string& prefill,const std::string& generated,const std::vector<std::string>& tools) {
    static const std::string open="<tool_call>",close="</tool_call>";
    std::ptrdiff_t begin=0;
    if(ii::core::trim_ascii(prefill).ends_with(open)||ii::core::trim_ascii(generated).starts_with('{'))begin=0;
    else {const auto tag=generated.find(open);if(tag==std::string::npos)return {};begin=tag+open.size();}
    for(auto end=generated.find(close,begin);end!=std::string::npos;end=generated.find(close,end+close.size())) {
        const auto document=ii::json::read_document(ii::core::trim_ascii(generated.substr(begin,end-begin))).value_or(ii::json::Item{});
        if(!document.is_object())continue;
        const auto call=document.object();
        if(call.size()==2&&call.field("name").is_text()&&std::ranges::contains(tools, call.field("name").text())&&call.field("arguments").is_object())
            return end+close.size();
    }
    return {};
}
}
