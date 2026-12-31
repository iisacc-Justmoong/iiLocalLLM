#pragma once
#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <memory>

#include "Managers.h"
#include "ModelCatalog.h"
#include "ModelInfo.h"
#include "ModelResidencyManager.h"
#include "ModelRegistry.h"

namespace iiLocalLLM::detail {

class ModelManager {
public:
    ModelManager(const ServiceOptions& options, HardwareInfo hardware);
    void addRuntime(std::shared_ptr<Runtime> runtime);
    ModelRecord install(const std::string& directory, const CancellationToken& token);
    ModelRecord pull(const std::string& reference, const CancellationToken& token, const PullCallback& progress);
    std::string canonical(const std::string& reference) const { return registry_.canonical(reference); }
    void remove(const std::string& uri);
    ModelListing list();
    ModelRecord resolve(const std::string& uri);
    ModelVerification verify(const std::string& uri, const CancellationToken& token);
    ModelInfo load(const ModelLoadRequest& request, const CancellationToken& token);
    ModelInfo pin(const ModelLoadRequest& request, const CancellationToken& token);
    void unpin(const std::string& uri);
    bool isPinned(const std::string& uri) const;
    std::optional<ModelResidencyManager::Time> nextExpiry() const { return residency_.nextExpiry(); }
    LoadedModel& acquire(const std::string& id, std::int64_t keepAlive, const CancellationToken& token);
    void release(const std::string& id);
    void maintain();
    void describe(ServiceStats& stats) const;
    void setBeforeUnload(std::function<void(const std::string&)> callback) { beforeUnload_ = std::move(callback); }
    void setChanged(std::function<void(std::vector<ModelInfo>)> callback) { changed_ = std::move(callback); }
    void unload(const std::string& uri);
    std::vector<ModelInfo> loaded() const;
    ModelInfo loadedInfo(const std::string& id) const;
    LoadedModel& get(const std::string& id);
private:
    ServiceOptions options_;
    ModelCatalog catalog_;
    ModelRegistry registry_;
    RuntimeManager runtimes_;
    ModelResidencyManager residency_;
    std::map<std::string, ModelInfo> loaded_;
    std::map<std::string, ModelLoadRequest> remembered_;
    std::function<void(const std::string&)> beforeUnload_;
    std::function<void(std::vector<ModelInfo>)> changed_;
    void publish() const { if (changed_) changed_(loaded()); }
    void evict(const std::string& id, bool automatic);
};
} // namespace iiLocalLLM::detail
