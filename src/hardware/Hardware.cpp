#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include <cstdint>
#include "Hardware.h"
#include "hardware/Detection.h"
#include <algorithm>

namespace iiLocalLLM {
std::string enumName(ComputeBackend backend)
{
    switch (backend) {
    case ComputeBackend::Cpu: return "cpu";
    case ComputeBackend::Metal: return "metal";
    case ComputeBackend::Cuda: return "cuda";
    case ComputeBackend::Vulkan: return "vulkan";
    }
    return {};
}
std::string enumName(GpuVendor vendor)
{
    switch (vendor) {
    case GpuVendor::Apple: return "apple";
    case GpuVendor::Nvidia: return "nvidia";
    case GpuVendor::Amd: return "amd";
    case GpuVendor::Intel: return "intel";
    case GpuVendor::Unknown: return "unknown";
    }
    return {};
}
namespace detail {
GpuVendor gpuVendor(const std::string& name)
{
    if (ii::core::ascii_lower(name).contains(ii::core::ascii_lower("Apple"))) return GpuVendor::Apple;
    if (ii::core::ascii_lower(name).contains(ii::core::ascii_lower("NVIDIA"))) return GpuVendor::Nvidia;
    if (ii::core::ascii_lower(name).contains(ii::core::ascii_lower("AMD"))
        || ii::core::ascii_lower(name).contains(ii::core::ascii_lower("Radeon"))) return GpuVendor::Amd;
    if (ii::core::ascii_lower(name).contains(ii::core::ascii_lower("Intel"))) return GpuVendor::Intel;
    return GpuVendor::Unknown;
}
}
HardwareInfo detectHardware()
{
    // Driver initialization and the immutable inventory are shared by services in this process.
    static const HardwareInfo snapshot = [] {
        HardwareInfo h;
#if defined(__aarch64__) || defined(_M_ARM64)
        h.cpuArchitecture="arm64";
#elif defined(__x86_64__) || defined(_M_X64)
        h.cpuArchitecture="x86_64";
#elif defined(__i386__) || defined(_M_IX86)
        h.cpuArchitecture="i386";
#elif defined(__arm__) || defined(_M_ARM)
        h.cpuArchitecture="arm";
#else
        h.cpuArchitecture="unknown";
#endif
        detail::probePlatformHardware(h);
        detail::probeLlamaHardware(h);
        for (const auto& gpu : h.gpus) {
            h.metalAvailable |= std::ranges::contains(gpu.availableBackends, ComputeBackend::Metal);
            h.cudaAvailable |= std::ranges::contains(gpu.availableBackends, ComputeBackend::Cuda);
            h.vulkanAvailable |= std::ranges::contains(gpu.availableBackends, ComputeBackend::Vulkan);
        }
        return h;
    }();
    return snapshot;
}
std::vector<RuntimeDevice> orderExecutionDevices(const HardwareInfo& h, const std::vector<RuntimeDevice>& supported)
{
    struct Ranked { RuntimeDevice device; int rank; std::uint64_t memory; };
    std::vector<Ranked> ranked;
    for (const auto& device : supported) {
        if (std::any_of(ranked.begin(), ranked.end(), [&](const auto& item) { return item.device == device; })) continue;
        if (device.backend == ComputeBackend::Cpu) {
            if (device.deviceId.empty()) ranked.push_back({device, 3, 0});
            continue;
        }
        const auto gpu = std::find_if(h.gpus.begin(), h.gpus.end(), [&](const auto& g) { return g.id == device.deviceId; });
        if (gpu == h.gpus.end() || !std::ranges::contains(gpu->availableBackends, device.backend)) continue;
        int rank = -1;
        if (h.appleSilicon && h.metalAvailable && gpu->vendor == GpuVendor::Apple && device.backend == ComputeBackend::Metal) rank = 0;
        else if (h.cudaAvailable && gpu->vendor == GpuVendor::Nvidia && device.backend == ComputeBackend::Cuda) rank = 1;
        else if (h.vulkanAvailable && (gpu->vendor == GpuVendor::Amd || gpu->vendor == GpuVendor::Intel)
                 && device.backend == ComputeBackend::Vulkan) rank = 2;
        if (rank >= 0) ranked.push_back({device, rank, gpu->vramBytes.value_or(gpu->recommendedWorkingSetBytes.value_or(0))});
    }
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        if (a.memory != b.memory) return a.memory > b.memory;
        return a.device.deviceId < b.device.deviceId;
    });
    std::vector<RuntimeDevice> result;
    for (const auto& item : ranked) result.push_back(item.device);
    return result;
}
namespace {
ii::json::Item bytes(const std::optional<std::uint64_t>& n)
{ return n ? ii::json::Item(std::int64_t(*n)) : ii::json::Item(nullptr); }
}
ii::json::Object hardwareObject(const HardwareInfo& h)
{
    ii::json::Array gpus;
    for (const auto& gpu : h.gpus) {
        ii::json::Array backends;
        for (const auto backend : gpu.availableBackends) backends.push_back(enumName(backend));
        gpus.push_back(ii::json::Object{{"id", gpu.id}, {"name", gpu.name},
            {"vendor", enumName(gpu.vendor)}, {"vram_bytes", bytes(gpu.vramBytes)},
            {"unified_memory", gpu.unifiedMemory ? ii::json::Item(*gpu.unifiedMemory) : ii::json::Item(nullptr)},
            {"recommended_working_set_bytes", bytes(gpu.recommendedWorkingSetBytes)},
            {"available_backends", backends}});
    }
    return {{"cpu_architecture", h.cpuArchitecture}, {"ram_bytes", bytes(h.ramBytes)},
        {"apple_silicon", h.appleSilicon}, {"gpus", gpus},
        {"metal_available", h.metalAvailable}, {"cuda_available", h.cudaAvailable},
        {"vulkan_available", h.vulkanAvailable}, {"diagnostics", ii::json::string_array(h.diagnostics)}};
}
ii::json::Object executionObject(const ExecutionSelection& s)
{
    return {{"runtime", s.runtime}, {"backend", enumName(s.device.backend)},
        {"device_id", s.device.deviceId}, {"reason", s.reason},
        {"fallback_reasons", ii::json::string_array(s.fallbackReasons)}};
}
} // namespace iiLocalLLM
