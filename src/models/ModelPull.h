#pragma once
#include <string>
#include <cstdint>

#include "ModelManifest.h"
namespace iiLocalLLM {
struct PullProgress {
    std::string model;
    std::string file;
    std::int64_t receivedBytes = 0;
    std::int64_t totalBytes = 0;
};
using PullCallback = std::function<void(const PullProgress&)>;
struct ModelPullHandle {
    std::string requestId;
    CancellationToken cancellation;
    std::shared_future<ModelRecord> result;
    void cancel() const noexcept { cancellation.cancel(); }
};
} // namespace iiLocalLLM
