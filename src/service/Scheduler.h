#pragma once
#include "Types.h"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace iiLocalLLM::detail {

/// Serializes backend work. The public owner may retire from inside a callback.
/// The worker keeps its queue and hooks alive through the final cancellation.
class Scheduler {
public:
    using Deadline = std::chrono::steady_clock::time_point;
    explicit Scheduler(int capacity, std::function<void()> onExit = {}, std::function<void()> maintenance = {},
                       std::function<std::optional<Deadline>()> nextDeadline = {});
    ~Scheduler();
    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;
    /// Reject new admissions, cancel outstanding work and join off-worker.
    /// An in-worker call can request shutdown but cannot synchronously join.
    void shutdown();
    // Always settles work: rejected/cancelled items receive an Error in reject().
    void enqueue(CancellationToken cancellation, std::function<void()> run,
                 std::function<void(Error)> reject);
    template<class F> auto submit(F fn) -> std::future<std::invoke_result_t<F, const CancellationToken&>>
    { return submit(CancellationToken{}, std::move(fn)); }
    template<class F> auto submit(CancellationToken token, F fn) -> std::future<std::invoke_result_t<F, const CancellationToken&>>
    {
        using T = std::invoke_result_t<F, const CancellationToken&>;
        auto promise = std::make_shared<std::promise<T>>();
        auto future = promise->get_future();
        enqueue(token, [fn = std::move(fn), promise, token]() mutable {
            try {
                token.throwIfCancelled();
                if constexpr (std::is_void_v<T>) { fn(token); promise->set_value(); }
                else { promise->set_value(fn(token)); }
            } catch (...) { promise->set_exception(std::current_exception()); }
        }, [promise](Error error) { promise->set_exception(std::make_exception_ptr(error)); });
        return future;
    }
private:
    struct State;
    std::shared_ptr<State> state_;
    std::thread worker_;
    static void loop(const std::shared_ptr<State>& state);
};

} // namespace iiLocalLLM::detail
