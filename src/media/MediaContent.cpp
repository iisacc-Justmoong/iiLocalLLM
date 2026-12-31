#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <string>
#include "MediaContent.h"
#include <cmath>

namespace iiLocalLLM {
namespace {
void require(bool ok, const char* message) { if (!ok) throw Error(ErrorCode::InvalidArgument, message); }
ii::json::Object media(const ii::json::Object& block) {
    const auto type = block["type"].text(), mime = block["mimeType"].text();
    require((type == "image" && (mime == "image/png" || mime == "image/jpeg" || mime == "image/bmp" || mime == "image/gif"))
        || (type == "audio" && (mime == "audio/wav" || mime == "audio/x-wav" || mime == "audio/mpeg" || mime == "audio/flac")),
        "Unsupported native media type; use PNG/JPEG/BMP/GIF images or WAV/MP3/FLAC audio");
    (void)mediaBytes(block);
    return {{"type", type}, {"mimeType", mime}, {"data", block["data"]}};
}
}
std::string mediaBytes(const ii::json::Object& block) {
    require(block["data"].is_text() && !block["data"].text().empty(), "Media data must be nonempty base64");
    const auto encoded = block["data"].text();
    const auto decoded=ii::core::decode_base64(encoded);
    require(decoded && !decoded->empty() && ii::core::encode_base64(*decoded)==encoded,"Invalid canonical base64 media data");
    return *decoded;
}
ii::json::Array nativeContent(const ii::json::Array& content, int maxCharacters) {
    require(content.size() <= 64 && maxCharacters > 0, "Native content exceeds 64 blocks");
    require(std::string(ii::json::serialize(content)).size() <= maxCharacters, "Native content exceeds input limit");
    ii::json::Array result;
    int mediaCount = 0;
    for (const auto& value : content) {
        require(value.is_object(), "Content block must be an object");
        auto block = value.object(); const auto type = block["type"].text();
        if(type=="image_url") {
            const auto url=block["image_url"].object()["url"].text();const auto split=url.find(";base64,");
            require(url.starts_with("data:")&&split!=std::string::npos&&split>5,"Native image_url requires an inline base64 data URL");
            result.push_back(media({{"type","image"},{"mimeType",url.substr(5,split-5)},{"data",url.substr(split+8)}}));++mediaCount;continue;
        }
        if(type=="input_audio") {
            const auto audio=block["input_audio"].object();const auto format=audio["format"].text();
            require(format=="wav"||format=="mp3"||format=="flac","Unsupported input_audio format");
            result.push_back(media({{"type","audio"},{"mimeType",format=="mp3"?"audio/mpeg":"audio/"+format},{"data",audio["data"]}}));++mediaCount;continue;
        }
        if (type == "text") {
            require(block["text"].is_text(), "Content text must be a string");
            result.push_back(ii::json::Object{{"type", "text"}, {"text", block["text"]}});
        } else if (type == "image" || type == "audio") {
            result.push_back(media(block)); ++mediaCount;
        } else if (type == "video") {
            require(block["frames"].is_array() && !block["frames"].array().empty() && block["frames"].array().size() <= 64,
                "Video requires 1 to 64 timestamped image frames");
            ii::json::Array frames; double previous = -1;
            for (const auto& item : block["frames"].array()) {
                require(item.is_object(), "Video frame must be an object");
                auto frame = item.object(); const auto stamp = frame["timestamp_ms"];
                require(stamp.is_number() && std::isfinite(stamp.number()) && stamp.number() >= 0
                    && stamp.number() <= 9007199254740991.0 && stamp.number() > previous, "Video frame timestamps must strictly increase");
                previous = stamp.number(); frame["type"] = "image";
                auto normalized = media(frame); normalized["timestamp_ms"] = stamp; frames.push_back(normalized); ++mediaCount;
            }
            result.push_back(ii::json::Object{{"type", "video"}, {"frames", frames}});
        } else if (type == "resource") {
            require(block["resource"].is_object(), "Resource must be an object");
            const auto resource = block["resource"].object();
            if (resource.contains("blob")) {
                const auto mime = resource["mimeType"].text();
                result.push_back(media({{"type", mime.starts_with("image/") ? "image" : "audio"}, {"mimeType", mime}, {"data", resource["blob"]}})); ++mediaCount;
            } else {
                require(resource["text"].is_text(), "Resource requires text or supported media bytes");
                result.push_back(ii::json::Object{{"type", "text"}, {"text", resource["text"]}});
            }
        } else if (type == "resource_link") {
            require(block["uri"].is_text(), "Resource link requires a URI");
            result.push_back(ii::json::Object{{"type", "text"}, {"text", std::string(ii::json::serialize(block))}});
        } else throw Error(ErrorCode::RuntimeUnavailable, "Unsupported native content block: " + type);
    }
    require(mediaCount <= 64, "Native content exceeds 64 media items");
    return result;
}
Modalities contentModalities(const ii::json::Array& content) {
    Modalities result = modality(Modality::Text);
    for (const auto& value : nativeContent(content)) {
        const auto type = value.object()["type"].text();
        if (type == "image") result |= modality(Modality::Image);
        else if (type == "audio") result |= modality(Modality::Audio);
        else if (type == "video") result |= modality(Modality::Image) | modality(Modality::Video);
    }
    return result;
}
ii::json::Array mediaEvidence(const ii::json::Array& content) {
    ii::json::Array result;
    auto append=[&](const ii::json::Object& block) {
        const auto bytes=mediaBytes(block);
        ii::json::Object entry{{"type",block["type"]},{"mimeType",block["mimeType"]},{"bytes",bytes.size()},
            {"sha256",std::string(iiFileProvider::native::sha256(bytes))}};
        if(block.contains("timestamp_ms"))entry["timestamp_ms"]=block["timestamp_ms"];
        result.push_back(entry);
    };
    for(const auto& value:nativeContent(content)) {
        const auto block=value.object();const auto type=block["type"].text();
        if(type=="video")for(const auto& frame:block["frames"].array())append(frame.object());
        else if(type=="image"||type=="audio")append(block);
    }
    return result;
}
}
