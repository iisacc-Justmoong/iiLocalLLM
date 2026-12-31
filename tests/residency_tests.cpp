#include <algorithm>
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>
#include <chrono>
#include <limits>
#include "service/ModelResidencyManager.h"
#include "service/Scheduler.h"
#include "runtimes/MemoryEstimate.h"
#include "EventWait.h"
#include <atomic>
using namespace iiLocalLLM;
using namespace iiLocalLLM::detail;
using namespace std::chrono_literals;
class ResidencyTests {
public:
    void llamaQuantizedKvReservation()
    {
        // One 128-element K and V head in 32 layers, two contexts of 4096 tokens.
        const auto f16 = llamaKvReservation(32, 1, 128, 128, 4096, 2, LlamaKvCache::F16);
        const auto q8 = llamaKvReservation(32, 1, 128, 128, 4096, 2, LlamaKvCache::Q8_0);
        const auto q4 = llamaKvReservation(32, 1, 128, 128, 4096, 2, LlamaKvCache::Q4_0);
        CTEST_COMPARE(f16, std::uint64_t(32) * 256 * 2 * 4096 * 2);
        CTEST_COMPARE(q8, std::uint64_t(32) * 8 * 34 * 4096 * 2);
        CTEST_COMPARE(q4, std::uint64_t(32) * 8 * 18 * 4096 * 2);
        CTEST_CHECK(q4 < q8 && q8 < f16);
        CTEST_COMPARE(llamaKvReservation(1, 1, 128, 128, 257, 1, LlamaKvCache::Q8_0),
                 llamaKvReservation(1, 1, 128, 128, 512, 1, LlamaKvCache::Q8_0));
        // Unknown dimensions cannot safely justify a reduced reservation.
        CTEST_COMPARE(llamaKvReservation(1, 1, 127, 128, 256, 1, LlamaKvCache::Q8_0),
                 llamaKvReservation(1, 1, 127, 128, 256, 1, LlamaKvCache::F16));
        CTEST_THROWS(Error, llamaKvReservation(std::numeric_limits<std::uint64_t>::max(), 32, 128, 128,
                                                           4096, 2, LlamaKvCache::Q4_0));
    }
    void budgetLruAndActiveProtection()
    {
        ServiceOptions o; o.memoryBudgetBytes = 100; o.memoryReserveBytes = 10;
        ModelResidencyManager m(o, HardwareInfo{});
        CTEST_CHECK(m.fits(60, 100)); CTEST_CHECK(!m.fits(91, 100));
        m.loaded("a", {60, 0, 0, "test"}, -1);
        m.loaded("b", {30, 0, 0, "test"}, -1);
        CTEST_COMPARE(m.bytes(), std::uint64_t(90)); CTEST_CHECK(!m.fits(20, 100));
        CTEST_COMPARE(m.oldestIdle(), std::string("a"));
        m.acquire("a", -1); CTEST_COMPARE(m.oldestIdle(), std::string("b"));
        CTEST_THROWS(Error, m.erased("a", true));
        m.erased("b", true); CTEST_CHECK(m.fits(40, 100));
        m.release("a"); CTEST_COMPARE(m.oldestIdle(), std::string("a"));
        CTEST_COMPARE(m.loads(), std::uint64_t(2)); CTEST_COMPARE(m.evictions(), std::uint64_t(1));
        CTEST_CHECK(!m.fits(101, std::nullopt));
    }
    void expiryAndSmallMachinePolicy()
    {
        HardwareInfo h; h.ramBytes = std::uint64_t(8) << 30;
        ModelResidencyManager small({}, h); CTEST_COMPARE(small.defaultKeepAlive(), std::int64_t(0));
        h.ramBytes = std::uint64_t(32) << 30;
        ModelResidencyManager m({}, h); CTEST_COMPARE(m.defaultKeepAlive(), std::int64_t(300000));
        const auto now = ModelResidencyManager::Clock::now();
        m.loaded("a", {1}, 10, now);
        CTEST_CHECK(m.expired(now + 9ms).empty()); CTEST_COMPARE(m.expired(now + 10ms), std::vector<std::string>{"a"});
        m.acquire("a", 0); CTEST_CHECK(m.expired(now + 1h).empty());
        m.release("a", now); CTEST_COMPARE(m.expired(now), std::vector<std::string>{"a"});
        ServiceOptions o; o.keepAliveMs = 300000; h.ramBytes = std::uint64_t(8) << 30;
        CTEST_COMPARE(ModelResidencyManager(o, h).defaultKeepAlive(), std::int64_t(300000));
    }
    void durationAndOverflow()
    {
        CTEST_COMPARE(parseKeepAlive(ii::json::Item(ii::json::Item{})), std::int64_t(-1));
        CTEST_COMPARE(parseKeepAlive("5m"), std::int64_t(300000));
        CTEST_COMPARE(parseKeepAlive(0), std::int64_t(0));
        CTEST_COMPARE(parseKeepAlive(0.25), std::int64_t(250));
        for (const auto& value : {ii::json::Item(-1), ii::json::Item("forever"), ii::json::Item(true), ii::json::Item(nullptr), ii::json::Item("999999999999h")})
            CTEST_THROWS(Error, parseKeepAlive(value));
        CTEST_THROWS(Error, (MemoryEstimate{std::numeric_limits<std::uint64_t>::max(), 1}.totalBytes()));
        const auto available = availableRamBytes();
#ifdef _WIN32
        CTEST_CHECK(available.has_value());
#endif
        CTEST_CHECK(!available || *available > 0);
    }
    void pinnedModelsAreNeverIdleEvictionCandidates()
    {
        ServiceOptions options; options.memoryBudgetBytes = 100;
        ModelResidencyManager models(options, HardwareInfo{});
        const auto now = ModelResidencyManager::Clock::now();
        models.loaded("resident", {60}, 0, now);
        models.pin("resident");
        CTEST_CHECK(models.get("resident").pinned);
        CTEST_CHECK(models.expired(now + 24h).empty());
        CTEST_CHECK(models.oldestIdle().empty());
        CTEST_CHECK(!models.nextExpiry());
        CTEST_THROWS(Error, models.erased("resident", false));
        models.loaded("other", {30}, 10, now);
        CTEST_COMPARE(*models.nextExpiry(), now + 10ms);
        CTEST_COMPARE(models.oldestIdle(), std::string("other"));
        models.acquire("resident", 0);
        models.release("resident", now);
        CTEST_CHECK(models.get("resident").pinned);
        models.unpin("resident", now);
        CTEST_CHECK(!models.get("resident").pinned);
        CTEST_COMPARE(*models.nextExpiry(), now);
        CTEST_CHECK(std::ranges::contains(models.expired(now),"resident"));
        models.erased("resident", false);
    }
    void idleSchedulerDoesNotPollWithoutADeadline()
    {
        std::atomic<int> maintenance{0};
        Scheduler scheduler(4, {}, [&] { ++maintenance; }, [] { return std::optional<Scheduler::Deadline>{}; });
        iillm_ctest::processFor(250);
        CTEST_COMPARE(maintenance.load(), 0);
        scheduler.submit([](const auto &) {}).get();
        CTEST_WAIT_VERIFY(maintenance.load() == 1, 5000);
        iillm_ctest::processFor(250);
        CTEST_COMPARE(maintenance.load(), 1);
    }
};
int main(int argc, char** argv)
{
    
    iillm_ctest::CTestRunner runner;
    ResidencyTests tests;
    runner.run("llamaQuantizedKvReservation", [&] { tests.llamaQuantizedKvReservation(); });
    runner.run("budgetLruAndActiveProtection", [&] { tests.budgetLruAndActiveProtection(); });
    runner.run("expiryAndSmallMachinePolicy", [&] { tests.expiryAndSmallMachinePolicy(); });
    runner.run("durationAndOverflow", [&] { tests.durationAndOverflow(); });
    runner.run("pinnedModelsAreNeverIdleEvictionCandidates", [&] { tests.pinnedModelsAreNeverIdleEvictionCandidates(); });
    runner.run("idleSchedulerDoesNotPollWithoutADeadline", [&] { tests.idleSchedulerDoesNotPollWithoutADeadline(); });
    return runner.result();
}
