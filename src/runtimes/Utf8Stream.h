#pragma once
#include <iiSDKCore/Core/Text/Utf8.h>
#include <string>
#include <utility>

namespace iiLocalLLM::detail {
/// Decodes token fragments on one generation thread. Only an incomplete
/// scalar is retained between calls. Invalid input produces U+FFFD rather
/// than leaking ill-formed JSON or splitting a character across callbacks.
class Utf8Stream final {
    std::string pending_;
public:
    [[nodiscard]] std::string operator()(std::string_view bytes) {
        pending_+=bytes;
        std::string out;
        std::size_t offset=0;
        while(offset<pending_.size()){
            const auto lead=static_cast<unsigned char>(pending_[offset]);
            const std::size_t width=lead<128?1:lead>=0xc2 && lead<=0xdf?2:
                lead>=0xe0 && lead<=0xef?3:lead>=0xf0 && lead<=0xf4?4:0;
            const auto part=std::string_view(pending_).substr(offset,width);
            if(width && part.size()<width) {
                bool partial=true;
                for(auto c:part.substr(1)) partial&=(c&0xc0)==0x80;
                if(partial) break;
            }
            if(!width || !ii::core::valid_utf8(part)){out+="\xef\xbf\xbd";++offset;}
            else {out+=part;offset+=width;}
        }
        pending_.erase(0,offset);
        return out;
    }
    /// Final truncation is observable once. Repeated finish calls are empty.
    [[nodiscard]] std::string finish(){
        if(pending_.empty()) return {};
        pending_.clear();
        return "\xef\xbf\xbd";
    }
};
}
