#pragma once
#include <string>
#include <vector>
#include <cstdint>

#include "Hardware.h"
#include "Memory.h"
#include <chrono>
#include <map>

namespace iiLocalLLM::detail {
// Worker-confined policy. ModelManager owns eviction execution and runtime lifetimes.
class ModelResidencyManager {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    struct Entry {
        MemoryEstimate memory;
        std::int64_t keepAliveMs;
        Time expires;
        std::uint64_t access;
        int active = 0;
        bool pinned = false;
    };
    ModelResidencyManager(const ServiceOptions& options, const HardwareInfo& hardware);
    bool fits(std::uint64_t bytes, std::optional<std::uint64_t> available) const;
    std::string oldestIdle() const;
    std::vector<std::string> expired(Time now = Clock::now()) const;
    std::optional<Time> nextExpiry() const;
    void loaded(const std::string& id, MemoryEstimate memory, std::int64_t keepAlive, Time now = Clock::now());
    void acquire(const std::string& id, std::int64_t keepAlive);
    void release(const std::string& id, Time now = Clock::now());
    void touch(const std::string& id, std::int64_t keepAlive, Time now = Clock::now());
    void pin(const std::string& id);
    void unpin(const std::string& id, Time now = Clock::now());
    void erased(const std::string& id, bool eviction);
    const Entry& get(const std::string& id) const;
    std::uint64_t bytes() const;
    std::uint64_t budget() const { return budget_; }
    std::uint64_t reserve() const { return reserve_; }
    std::int64_t defaultKeepAlive() const { return keepAlive_; }
    std::uint64_t loads() const { return loads_; }
    std::uint64_t evictions() const { return evictions_; }
private:
    int limit_;
    std::uint64_t budget_, reserve_, clock_ = 0, loads_ = 0, evictions_ = 0;
    std::int64_t keepAlive_;
    std::map<std::string, Entry> entries_;
};
} // namespace iiLocalLLM::detail
