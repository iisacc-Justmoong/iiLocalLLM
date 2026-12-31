#include "EventWait.h"
#include <atomic>
int main(){
    iillm_ctest::CTestRunner runner;
    runner.run("waitsForTimer",[]{
        std::atomic<bool> ready=false;
        std::jthread thread([&]{ready=true;});
        CTEST_WAIT_VERIFY(ready.load(),1000);
    });
    runner.run("waitsForComparisonAndReportsTimeout",[]{
        std::atomic<int> value=0;
        std::jthread thread([&]{value=2;});
        CTEST_WAIT_COMPARE(value.load(),2);
        CTEST_THROWS(std::runtime_error,([&]{CTEST_WAIT_COMPARE_TIMEOUT(value.load(),3,0);}()));
    });
    runner.run("reportsTimeout",[]{CTEST_CHECK(!iillm_ctest::waitFor([]{return false;},0));});
    runner.run("processesEventsForTheRequestedDuration",[]{
        std::atomic<bool> delivered=false;
        const auto start=std::chrono::steady_clock::now();
        std::jthread thread([&]{delivered=true;});
        iillm_ctest::processFor(15);
        thread.join();
        CTEST_CHECK(delivered.load());
        CTEST_CHECK(std::chrono::steady_clock::now()-start>=std::chrono::milliseconds(15));
    });
    return runner.result();
}
