#include <iiJson/Document.h>
#include <FileOperations.h>
#include <string>
#include <cstdint>
#include <regex>
#include <filesystem>
#include <fstream>
#include <sstream>
#include "Memory.h"
#include "Runtime.h"
#include <cmath>
#include <limits>
#ifdef __APPLE__
#include <mach/mach.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace iiLocalLLM {
std::uint64_t MemoryEstimate::totalBytes() const
{
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    if (contextBytes > max - weightsBytes || overheadBytes > max - weightsBytes - contextBytes)
        throw Error(ErrorCode::ResourceLimit, std::string("Model memory estimate overflows"));
    return weightsBytes + contextBytes + overheadBytes;
}
std::optional<std::uint64_t> availableRamBytes()
{
#ifdef __APPLE__
    const auto host = mach_host_self();
    vm_size_t page = 0;
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    const auto result = host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count);
    const auto pageResult = host_page_size(host, &page);
    mach_port_deallocate(mach_task_self(), host);
    // speculative_count is already included in free_count. Do not count it twice.
    if (result == KERN_SUCCESS && pageResult == KERN_SUCCESS)
        return (std::uint64_t(vm.free_count) + std::uint64_t(vm.inactive_count)) * page;
#elif defined(_WIN32)
    MEMORYSTATUSEX memory{}; memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory)) return memory.ullAvailPhys;
#elif defined(__linux__)
    std::ifstream input("/proc/meminfo");
    for(std::string line;std::getline(input,line);) {
        if(!line.starts_with("MemAvailable:"))continue;
        std::istringstream field(line.substr(13));
        std::uint64_t kb{};
        if(field>>kb && kb<=std::numeric_limits<std::uint64_t>::max()/1024) return kb*1024;
    }
#endif
    return std::nullopt;
}
std::int64_t parseKeepAlive(const ii::json::Item& value)
{
    if (value.missing()) return -1;
    double ms = -1;
    if (value.is_number()) ms = value.number() * 1000;
    else if (value.is_text()) {
        static const std::regex pattern(std::string("^([0-9]+(?:\\.[0-9]+)?)(ms|s|m|h)?$"));
        const auto source=value.text();
        std::smatch m;
        if(std::regex_match(source,m,pattern)){
            const auto unit=m[2].str();
            try { ms=std::stod(m[1].str())*(unit=="ms"?1:unit=="m"?60000:unit=="h"?3600000:1000); }
            catch(const std::exception&) { ms=-1; }
        }
    }
    if (!std::isfinite(ms) || ms < 0 || ms > 7.0 * 86400000 || ms != std::floor(ms))
        throw Error(ErrorCode::InvalidArgument, std::string("keep_alive must be 0..7 days in seconds or ms/s/m/h, with millisecond precision"));
    return std::int64_t(ms);
}
ii::json::Object memoryEstimateObject(const MemoryEstimate& e)
{
    return {{"estimated_bytes", double(e.totalBytes())}, {"weights_bytes", double(e.weightsBytes)},
        {"context_bytes", double(e.contextBytes)}, {"overhead_bytes", double(e.overheadBytes)}, {"basis", e.basis}};
}
MemoryEstimate Runtime::estimateMemory(const ModelSpec& spec, int contextSlots) const
{
    std::uint64_t weights = 0;
    std::error_code ec;
    const auto entry=iiFileProvider::fsio::path(spec.path);
    if (std::filesystem::is_regular_file(entry,ec)) weights=std::filesystem::file_size(entry);
    else if (std::filesystem::is_directory(entry,ec)) {
        for (const auto& file:std::filesystem::recursive_directory_iterator(entry)) {
            if(!std::filesystem::is_regular_file(file.symlink_status()))continue;
            const auto size=file.file_size();
            if(size>std::numeric_limits<std::uint64_t>::max()-weights)
                throw Error(ErrorCode::ResourceLimit,"Model directory is too large");
            weights+=size;
        }
    }
    // Unknown architectures reserve 256 KiB per token per context. Adapters refine this using metadata.
    return {weights, std::uint64_t(spec.contextTokens) * std::uint64_t(contextSlots) * 256 * 1024,
        std::max(std::uint64_t(256 * 1024 * 1024), weights / 4), "file sizes + conservative unknown-architecture context reserve"};
}
} // namespace iiLocalLLM
