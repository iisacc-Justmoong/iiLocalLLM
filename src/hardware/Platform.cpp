#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <set>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include "Detection.h"
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#elif defined(__unix__)
#include <unistd.h>
#endif

namespace iiLocalLLM::detail {
namespace {
GpuVendor pciVendor(unsigned id)
{
    switch (id) {
    case 0x10de: return GpuVendor::Nvidia;
    case 0x1002: case 0x1022: return GpuVendor::Amd;
    case 0x8086: return GpuVendor::Intel;
    case 0x106b: return GpuVendor::Apple;
    default: return GpuVendor::Unknown;
    }
}
#ifdef __linux__
std::string read(const std::string& path)
{ std::ifstream file(path); std::string line; std::getline(file,line);return ii::core::trim_ascii(line); }
unsigned readHex(const std::string& path){
    auto value=read(path);
    if(value.starts_with("0x"))value.erase(0,2);
    return ii::core::parse_integer<unsigned>(value,16).value_or(0);
}
#endif
}
void probePlatformHardware(HardwareInfo& h)
{
#ifdef _WIN32
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory)) h.ramBytes = memory.ullTotalPhys;
    SYSTEM_INFO system{};
    GetNativeSystemInfo(&system);
    if (system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64) h.cpuArchitecture = std::string("arm64");
    else if (system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64) h.cpuArchitecture = std::string("x86_64");
    else if (system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL) h.cpuArchitecture = std::string("i386");
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        for (UINT index = 0;; ++index) {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(index, &adapter) != S_OK) break;
            DXGI_ADAPTER_DESC1 description{};
            if (FAILED(adapter->GetDesc1(&description)) || (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
            GpuInfo gpu;
            gpu.id="dxgi/"+std::to_string(static_cast<std::uint32_t>(description.AdapterLuid.HighPart))+":"+std::to_string(description.AdapterLuid.LowPart);
            const auto bytes=std::filesystem::path(description.Description).u8string();
            gpu.name.assign(bytes.begin(),bytes.end());
            gpu.vendor = pciVendor(description.VendorId);
            if (description.DedicatedVideoMemory) gpu.vramBytes = description.DedicatedVideoMemory;
            h.gpus.push_back(gpu);
        }
    }
#elif defined(__unix__)
    const auto pages = sysconf(_SC_PHYS_PAGES), pageSize = sysconf(_SC_PAGESIZE);
    if (pages > 0 && pageSize > 0) h.ramBytes = std::uint64_t(pages) * std::uint64_t(pageSize);
#ifdef __linux__
    std::error_code ec;
    std::set<std::string> devices;
    for(const auto& item:std::filesystem::directory_iterator("/sys/bus/pci/devices",ec))devices.insert(item.path().filename().string());
    for(const auto& entry:devices){
        const auto path="/sys/bus/pci/devices/"+entry;
        if((readHex(path+"/class")>>16)!=0x03)continue;
        GpuInfo gpu;
        gpu.id = std::string("pci/") + entry;
        gpu.vendor=pciVendor(readHex(path+"/vendor"));
        gpu.name = enumName(gpu.vendor) + std::string(" PCI ") + entry;
        if(auto vram=ii::core::parse_integer<std::uint64_t>(read(path+"/mem_info_vram_total"));vram && *vram>0)gpu.vramBytes=*vram;
        h.gpus.push_back(gpu);
    }
#endif
#endif
}
} // namespace iiLocalLLM::detail
