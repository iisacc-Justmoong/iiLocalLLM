#include <string>
#include <vector>
#include <cstdint>
#include <chrono>
#include "ModelResidencyManager.h"
#include <algorithm>

namespace iiLocalLLM::detail {
namespace { constexpr std::uint64_t GiB = std::uint64_t(1) << 30; }
ModelResidencyManager::ModelResidencyManager(const ServiceOptions& o, const HardwareInfo& hardware) : limit_(o.maxModels)
{
    const auto total = hardware.ramBytes.value_or(4 * GiB);
    const auto system = std::max(2 * GiB, total / 4);
    const auto automatic = total > system ? total - system : total / 2;
    budget_ = o.memoryBudgetBytes ? std::min(o.memoryBudgetBytes, total) : automatic;
    reserve_ = o.memoryReserveBytes;
    keepAlive_ = o.keepAliveMs < 0 ? (total <= 8 * GiB ? 0 : 300000) : o.keepAliveMs;
}
std::uint64_t ModelResidencyManager::bytes() const
{
    std::uint64_t result = 0;
    for (const auto& [id, e] : entries_) result += e.memory.totalBytes();
    return result;
}
bool ModelResidencyManager::fits(std::uint64_t required, std::optional<std::uint64_t> available) const
{
    const auto used = bytes();
    return entries_.size() < size_t(limit_) && used <= budget_ && required <= budget_ - used
        && (!available || (*available >= reserve_ && required <= *available - reserve_));
}
std::string ModelResidencyManager::oldestIdle() const
{
    const Entry* oldest = nullptr;
    std::string result;
    for (const auto& [id, e] : entries_)
        if (e.active == 0 && !e.pinned && (!oldest || e.access < oldest->access)) { oldest = &e; result = id; }
    return result;
}
std::vector<std::string> ModelResidencyManager::expired(Time now) const
{
    std::vector<std::string> result;
    for (const auto& [id, e] : entries_) if (e.active == 0 && !e.pinned && now >= e.expires) result.push_back(id);
    return result;
}
std::optional<ModelResidencyManager::Time> ModelResidencyManager::nextExpiry() const
{
    std::optional<Time> result;
    for (const auto& [id, e] : entries_)
        if (!e.active && !e.pinned && (!result || e.expires < *result)) result = e.expires;
    return result;
}
void ModelResidencyManager::loaded(const std::string& id, MemoryEstimate memory, std::int64_t keepAlive, Time now)
{
    if (entries_.contains(id)) throw Error(ErrorCode::AlreadyExists, std::string("Residency already registered"));
    if (!fits(memory.totalBytes(), std::nullopt)) throw Error(ErrorCode::ResourceLimit, std::string("Model exceeds residency budget"));
    const auto ttl = keepAlive < 0 ? keepAlive_ : keepAlive;
    entries_.emplace(id, Entry{std::move(memory), ttl, now + std::chrono::milliseconds(ttl), ++clock_});
    ++loads_;
}
void ModelResidencyManager::touch(const std::string& id, std::int64_t keepAlive, Time now)
{
    auto& e = entries_.at(id);
    if (keepAlive >= 0) e.keepAliveMs = keepAlive;
    e.access = ++clock_;
    e.expires = now + std::chrono::milliseconds(e.keepAliveMs);
}
void ModelResidencyManager::acquire(const std::string& id, std::int64_t keepAlive) { touch(id, keepAlive); ++entries_.at(id).active; }
void ModelResidencyManager::pin(const std::string& id) { entries_.at(id).pinned = true; }
void ModelResidencyManager::unpin(const std::string& id, Time now)
{
    auto& e = entries_.at(id);
    if (!e.pinned) return;
    e.pinned = false;
    touch(id, -1, now);
}
void ModelResidencyManager::release(const std::string& id, Time now)
{
    auto& e = entries_.at(id);
    if (e.active <= 0) throw Error(ErrorCode::RuntimeFailure, std::string("Unbalanced model lease"));
    --e.active;
    touch(id, -1, now);
}
void ModelResidencyManager::erased(const std::string& id, bool eviction)
{
    const auto it = entries_.find(id);
    if (it == entries_.end()) return;
    if (it->second.active || it->second.pinned) throw Error(ErrorCode::ModelInUse, std::string("Active or pinned model cannot be evicted"));
    entries_.erase(it);
    if (eviction) ++evictions_;
}
const ModelResidencyManager::Entry& ModelResidencyManager::get(const std::string& id) const { return entries_.at(id); }
} // namespace iiLocalLLM::detail
