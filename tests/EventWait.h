#pragma once
#include "CTestSupport.h"
#include <chrono>
#include <thread>

namespace iillm_ctest {
/// Workers run independently. Waiting never enters an application event loop.
inline void processFor(int ms){std::this_thread::sleep_for(std::chrono::milliseconds(ms));}
template<class Predicate>
bool waitFor(Predicate&& ready,int timeoutMs){
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeoutMs);
    while(!ready()){
        if(std::chrono::steady_clock::now()>=deadline)return false;
        processFor(2);
    }
    return true;
}
}


#define CTEST_WAIT_VERIFY(expression, timeout_ms) \
    do { \
        if (!::iillm_ctest::waitFor([&] { return bool(expression); }, (timeout_ms))) \
            ::iillm_ctest::fail(__FILE__, __LINE__, "timed out waiting for " #expression); \
    } while (false)

#define CTEST_WAIT_DEFAULT(expression) CTEST_WAIT_VERIFY(expression, 5000)

#define CTEST_WAIT_COMPARE_TIMEOUT(actual, expected, timeout_ms) \
    CTEST_WAIT_VERIFY(((actual) == (expected)), (timeout_ms))
#define CTEST_WAIT_COMPARE(actual, expected) CTEST_WAIT_COMPARE_TIMEOUT(actual, expected, 5000)
