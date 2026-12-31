#pragma once
// Windows CRT <memory.h> can find this header through a case-insensitive path.
// This API always has C++ linkage, including when reached from an extern-C block.
extern "C++" {
#include "Types.h"
#include <optional>

namespace iiLocalLLM {
// Admission reservations, not measured per-model RSS. Includes all permitted cached contexts.
struct IILOCALLLM_EXPORT MemoryEstimate {
    std::uint64_t weightsBytes = 0;
    std::uint64_t contextBytes = 0;
    std::uint64_t overheadBytes = 0;
    std::string basis;
    std::uint64_t totalBytes() const;
};
IILOCALLLM_EXPORT std::optional<std::uint64_t> availableRamBytes();
// JSON number = seconds; strings accept ms/s/m/h, e.g. "5m". Missing = service policy.
IILOCALLLM_EXPORT std::int64_t parseKeepAlive(const ii::json::Item& value);
IILOCALLLM_EXPORT ii::json::Object memoryEstimateObject(const MemoryEstimate& estimate);
} // namespace iiLocalLLM
}
