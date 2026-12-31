#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>

#include "Types.h"

namespace iiLocalLLM {

struct ModelFile {
    std::string path;
    std::int64_t size = 0;
    std::string sha256;
    bool operator==(const ModelFile&) const = default;
};
struct ModelManifest {
    std::string id;
    std::string architecture;
    std::string format;
    std::string quantization;
    int contextLength = 0;
    std::vector<std::string> capabilities;
    std::string entryPoint;
    std::vector<ModelFile> files;
    std::string projector; // Optional package-relative multimodal projector GGUF.
};
struct ModelRecord {
    std::string uri;
    ModelManifest manifest;
    bool loaded = false;
};
struct CatalogIssue {
    std::string directory; // Relative package directory, for diagnosing an unreadable manifest.
    ErrorCode code = ErrorCode::InvalidManifest;
    std::string message;
};
struct ModelListing {
    std::vector<ModelRecord> models;
    std::vector<CatalogIssue> issues;
};
struct ModelVerification {
    std::string model;
    bool valid = false;
    int checkedFiles = 0;
    std::int64_t checkedBytes = 0;
    std::vector<std::string> issues;
};

IILOCALLLM_EXPORT std::string modelUri(const std::string& id);
IILOCALLLM_EXPORT std::string modelId(const std::string& uri);
IILOCALLLM_EXPORT ModelManifest parseModelManifest(const ii::json::Object& object);
IILOCALLLM_EXPORT ii::json::Object manifestObject(const ModelManifest& manifest, bool includeFiles = true);
IILOCALLLM_EXPORT ii::json::Object modelRecordObject(const ModelRecord& model);
IILOCALLLM_EXPORT ii::json::Object modelListingObject(const ModelListing& listing);
IILOCALLLM_EXPORT ii::json::Object verificationObject(const ModelVerification& verification);

} // namespace iiLocalLLM
