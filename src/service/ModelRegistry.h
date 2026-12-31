#pragma once
#include <string>
#include <vector>

#include "ModelCatalog.h"
#include "ModelPull.h"

#include <map>

namespace iiLocalLLM::detail {
class ModelRegistry {
public:
    explicit ModelRegistry(const std::string& file);
    std::string canonical(const std::string& reference) const;
    ModelRecord pull(const std::string& reference, ModelCatalog& catalog, const std::string& root,
                     const CancellationToken& token, const PullCallback& progress) const;
private:
    struct Package { ModelManifest manifest; std::vector<std::string> urls; };
    std::map<std::string, Package> packages_;
    std::map<std::string, std::string> aliases_;
};
} // namespace iiLocalLLM::detail
