#pragma once
#include <string>

#include "ModelManifest.h"

namespace iiLocalLLM {

// Host-side resolution. Runtime adapters receive these paths; client APIs return ModelRecord.
struct ResolvedModel {
    ModelRecord record;
    std::string directory;
    std::string entryPath;
};

// Engine-independent, serial filesystem owner. One owner per Models directory across processes.
// Source bundles are copied locally; installation never downloads or executes model code.
class IILOCALLLM_EXPORT ModelCatalog {
public:
    explicit ModelCatalog(std::string directory);
    ~ModelCatalog();
    ModelCatalog(const ModelCatalog&) = delete;
    ModelCatalog& operator=(const ModelCatalog&) = delete;
    ModelRecord install(const std::string& packageDirectory, const CancellationToken& cancellation = {});
    void remove(const std::string& uri);
    ModelListing list();
    ResolvedModel resolve(const std::string& uri);
    ModelVerification verify(const std::string& uri, const CancellationToken& cancellation = {});
private:
    class Impl;
    std::unique_ptr<Impl> d;
};
} // namespace iiLocalLLM
