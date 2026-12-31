#pragma once
#include <iiJson/Document.h>
#include <cstdint>

#include "ModelManifest.h"
#include "Hardware.h"
#include "Memory.h"

namespace iiLocalLLM {
struct ModelInfo {
    ModelRecord model;
    int contextTokens = 0;
    ii::json::Object options;
    ExecutionSelection execution;
    MemoryEstimate memory;
    std::int64_t keepAliveMs = 0;
    std::int64_t expiresInMs = 0; // -1 while a generation holds the model or the host pins it.
    int activeRequests = 0;
};
} // namespace iiLocalLLM
