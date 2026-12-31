#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <set>
#include <regex>
#include <algorithm>
#include "ModelManifest.h"
#include <cmath>

namespace iiLocalLLM {
namespace {
void require(bool condition, const std::string& message)
{ if (!condition) throw Error(ErrorCode::InvalidManifest, message); }
bool validId(const std::string& id)
{
    static const std::regex syntax(std::string("^[a-z0-9](?:[a-z0-9._-]{0,126}[a-z0-9])?$"));
    static const std::regex reserved(std::string("^(con|prn|aux|nul|com[1-9]|lpt[1-9])(?:\\.|$)"));
    return std::regex_search(id, syntax) && !std::regex_search(id, reserved);
}
std::string text(const ii::json::Object& o, const char* field, int limit = 128)
{
    const auto value = o.field(std::string(field));
    require(value.is_text() && !ii::core::trim_ascii(value.text()).empty() && value.text().size() <= limit,
            std::string(field) + std::string(" must be a nonempty bounded string"));
    return value.text();
}
bool relativeFile(const std::string& path)
{
    if (path.empty() || path.size() > 1024 || path.starts_with('/') || path.contains('\\') || path.contains(':') || path.contains('\0')) return false;
    for (const auto& part : ii::core::split_fields(path, '/')) {
        if (part.empty() || part == std::string(".") || part == std::string("..") || part.ends_with('.') || part.ends_with(' ')) return false;
    }
    return true;
}
}
std::string modelUri(const std::string& id)
{
    if (!validId(id)) throw Error(ErrorCode::InvalidArgument, std::string("Invalid portable model id"));
    return "model://" + id;
}
std::string modelId(const std::string& uri)
{
    if (!uri.starts_with("model://") || !validId(uri.substr(8)))
        throw Error(ErrorCode::InvalidArgument, std::string("Expected a canonical model://id without paths, query, fragment or escaping"));
    return uri.substr(8);
}
ModelManifest parseModelManifest(const ii::json::Object& o)
{
    static const std::set<std::string> fields{"schema_version", "id", "architecture", "format", "quantization", "context_length", "capabilities", "entry_point", "files", "projector"};
    for (auto it = o.begin(); it != o.end(); ++it) require(fields.contains(it->first), std::string("Unknown manifest field: ") + it->first);
    const auto version = o.field("schema_version");
    require(version.missing() || (version.is_number() && version.number() == 1), std::string("Unsupported manifest schema_version"));
    ModelManifest m;
    m.id = text(o, "id");
    require(validId(m.id), std::string("Invalid portable manifest id"));
    m.architecture = text(o, "architecture");
    m.format = text(o, "format", 32);
    require(std::regex_search(m.format, std::regex(std::string("^[a-z][a-z0-9-]*$"))), std::string("Invalid format name"));
    require(m.format != "onnx", std::string("ONNX models are not supported"));
    m.quantization = text(o, "quantization", 64);
    const auto context = o.field("context_length");
    require(context.is_number() && context.number() == context.int32() && context.int32() >= 2 && context.int32() <= 1024 * 1024,
            std::string("context_length must be an integer in [2, 1048576]"));
    m.contextLength = context.int32();
    const auto capabilities = o.field("capabilities");
    require(capabilities.is_array() && !capabilities.array().empty() && capabilities.array().size() <= 32,
            std::string("capabilities must contain 1 to 32 names"));
    for (const auto& value : capabilities.array()) {
        require(value.is_text() && std::regex_search(value.text(), std::regex(std::string("^[a-z][a-z0-9-]{0,63}$")))
                && !std::ranges::contains(m.capabilities, value.text()), std::string("Invalid or duplicate capability"));
        m.capabilities.push_back(value.text());
    }
    if (o.contains("entry_point")) m.entryPoint = text(o, "entry_point", 1024);
    else if (m.format == std::string("gguf")) m.entryPoint = std::string("model.gguf");
    else if (m.format == std::string("mlx")) m.entryPoint = std::string(".");
    else throw Error(ErrorCode::InvalidManifest, std::string("Custom formats require an explicit entry_point"));
    require((m.entryPoint == std::string(".") && m.format == std::string("mlx")) || relativeFile(m.entryPoint),
            std::string("entry_point must remain inside the model package"));
    require(!ii::core::ascii_lower(m.entryPoint).ends_with(".onnx"), std::string("ONNX models are not supported"));
    if (o.contains("projector")) {
        m.projector = text(o, "projector", 1024);
        require(!ii::core::ascii_lower(m.projector).ends_with(".onnx"), std::string("ONNX models are not supported"));
        require(m.format == "gguf" && relativeFile(m.projector) && m.projector != m.entryPoint,
            "projector must be a separate GGUF inside the model package");
    }
    const auto files = o.field("files");
    require(files.missing() || files.is_array(), std::string("files must be an array"));
    require(files.array().size() <= 10000, std::string("Too many manifest files"));
    std::set<std::string> seen;
    for (const auto& value : files.array()) {
        require(value.is_object(), std::string("Each file record must be an object"));
        const auto file = value.object();
        require(file.size() == 3, std::string("File records require only path, size and sha256"));
        ModelFile f;
        f.path = text(file, "path", 1024);
        require(!ii::core::ascii_lower(f.path).ends_with(".onnx"), std::string("ONNX models are not supported"));
        require(relativeFile(f.path) && f.path != std::string("manifest.json") && !seen.contains(ii::core::ascii_lower(f.path)),
                std::string("Invalid or colliding file path: ") + f.path);
        const auto size = file.field("size");
        require(size.is_number() && size.number() >= 0 && size.number() <= 9007199254740991.0
                && std::trunc(size.number()) == size.number(), std::string("Invalid file size"));
        f.size = size.integer();
        f.sha256 = ii::core::ascii_lower(text(file, "sha256", 64));
        require(std::regex_search(f.sha256, std::regex(std::string("^[0-9a-f]{64}$"))), std::string("Invalid SHA-256"));
        seen.insert(ii::core::ascii_lower(f.path));
        m.files.push_back(f);
    }
    return m;
}
ii::json::Object manifestObject(const ModelManifest& m, bool includeFiles)
{
    ii::json::Object out{{"schema_version", 1}, {"id", m.id}, {"architecture", m.architecture}, {"format", m.format},
        {"quantization", m.quantization}, {"context_length", m.contextLength}, {"capabilities", ii::json::string_array(m.capabilities)},
        {"entry_point", m.entryPoint}};
    if (!m.projector.empty()) out["projector"] = m.projector;
    if (includeFiles) {
        ii::json::Array files;
        for (const auto& file : m.files) files.push_back(ii::json::Object{{"path", file.path}, {"size", file.size}, {"sha256", file.sha256}});
        out.set("files", files);
    }
    return out;
}
ii::json::Object modelRecordObject(const ModelRecord& m)
{ return {{"model", m.uri}, {"manifest", manifestObject(m.manifest, false)}, {"loaded", m.loaded}}; }
ii::json::Object modelListingObject(const ModelListing& listing)
{
    ii::json::Array models, issues;
    for (const auto& model : listing.models) models.push_back(modelRecordObject(model));
    for (const auto& issue : listing.issues) issues.push_back(ii::json::Object{{"directory", issue.directory}, {"code", enumName(issue.code)}, {"message", issue.message}});
    return {{"models", models}, {"issues", issues}};
}
ii::json::Object verificationObject(const ModelVerification& v)
{
    return {{"model", v.model}, {"valid", v.valid}, {"checked_files", v.checkedFiles}, {"checked_bytes", v.checkedBytes},
        {"issues", ii::json::string_array(v.issues)}};
}
} // namespace iiLocalLLM
