#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>

#include "Types.h"
#include <optional>

namespace iiLocalLLM {

enum class ComputeBackend { Cpu, Metal, Cuda, Vulkan };
enum class GpuVendor { Unknown, Apple, Nvidia, Amd, Intel };
IILOCALLLM_EXPORT std::string enumName(ComputeBackend backend);
IILOCALLLM_EXPORT std::string enumName(GpuVendor vendor);

// An adapter as observed through an OS/driver API. IDs are opaque and local to this boot.
// The same physical GPU can have several API entries; memory must not be summed across them.
struct GpuInfo {
    std::string id;
    std::string name;
    GpuVendor vendor = GpuVendor::Unknown;
    std::optional<std::uint64_t> vramBytes;
    std::optional<bool> unifiedMemory;
    std::optional<std::uint64_t> recommendedWorkingSetBytes;
    std::vector<ComputeBackend> availableBackends;
};
struct HardwareInfo {
    std::string cpuArchitecture;
    std::optional<std::uint64_t> ramBytes;
    bool appleSilicon = false;
    std::vector<GpuInfo> gpus;
    bool metalAvailable = false;
    bool cudaAvailable = false;
    bool vulkanAvailable = false;
    std::vector<std::string> diagnostics;
};
struct RuntimeDevice {
    ComputeBackend backend = ComputeBackend::Cpu;
    std::string deviceId; // Empty for CPU; otherwise a HardwareInfo GPU id.
    bool operator==(const RuntimeDevice&) const = default;
};
struct ExecutionSelection {
    std::string runtime;
    RuntimeDevice device;
    std::string reason;
    std::vector<std::string> fallbackReasons;
};

// Read-only boot snapshot and deterministic service policy; neither accepts an app override.
IILOCALLLM_EXPORT HardwareInfo detectHardware();
IILOCALLLM_EXPORT std::vector<RuntimeDevice> orderExecutionDevices(
    const HardwareInfo& hardware, const std::vector<RuntimeDevice>& supported);
IILOCALLLM_EXPORT ii::json::Object hardwareObject(const HardwareInfo& hardware);
IILOCALLLM_EXPORT ii::json::Object executionObject(const ExecutionSelection& selection);

} // namespace iiLocalLLM
