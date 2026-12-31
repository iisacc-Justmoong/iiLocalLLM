#include <memory>
#include "Scheduler.h"

namespace iiLocalLLM::detail {

/// The queue lock protects admission and cancellation only. In particular,
/// no extension callback or callable destructor runs while the lock is held.
struct Scheduler::State {
    struct Item {
        CancellationToken token;
        std::function<void()> run;
        std::function<void(Error)> reject;
    };

    State(int limit, std::function<void()> exit, std::function<void()> maintain,
          std::function<std::optional<Deadline>()> deadline)
        : capacity(limit), onExit(std::move(exit)), maintenance(std::move(maintain)),
          nextDeadline(std::move(deadline)) {}

    const int capacity;
    const std::function<void()> onExit;
    const std::function<void()> maintenance;
    const std::function<std::optional<Deadline>()> nextDeadline;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Item> queue;
    std::optional<CancellationToken> active;
    bool stopping = false;
};

namespace {
/// Settlement is attempted only once. Retrying a receiver which threw after
/// publishing would duplicate its notification or satisfy a promise twice.
void rejectOnce(const std::function<void(Error)>& reject, ErrorCode code) noexcept
{
    try { if (reject) reject(Error(code, enumName(code))); }
    catch (...) {}
}
}

Scheduler::Scheduler(int capacity, std::function<void()> onExit, std::function<void()> maintenance,
                     std::function<std::optional<Deadline>()> nextDeadline)
    : state_(std::make_shared<State>(capacity, std::move(onExit), std::move(maintenance), std::move(nextDeadline))),
      worker_([state = state_] { loop(state); }) {}

Scheduler::~Scheduler()
{
    shutdown();
    // Only a final release by this very worker leaves the thread joinable.
    // Neither the loop nor an outstanding item borrows the Scheduler object.
    if (worker_.joinable()) worker_.detach();
}

void Scheduler::shutdown()
{
    auto state = state_;
    std::thread joining;
    {
        std::lock_guard lock(state->mutex);
        state->stopping = true;
        if (state->active) state->active->cancel();
        for (auto& item : state->queue) item.token.cancel();
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id())
            joining = std::move(worker_);
    }
    state->ready.notify_all();
    if (joining.joinable()) joining.join();
}

void Scheduler::enqueue(CancellationToken token, std::function<void()> run, std::function<void(Error)> reject)
{
    auto state = state_;
    State::Item item{std::move(token), std::move(run), std::move(reject)};
    ErrorCode failure = ErrorCode::None;
    try {
        std::lock_guard lock(state->mutex);
        if (state->stopping) failure = ErrorCode::ShuttingDown;
        else if (state->capacity <= 0 || state->queue.size() >= static_cast<size_t>(state->capacity))
            failure = ErrorCode::QueueFull;
        else state->queue.push_back(std::move(item));
    } catch (...) { failure = ErrorCode::ResourceLimit; }
    if (failure != ErrorCode::None) rejectOnce(item.reject, failure);
    else state->ready.notify_one();
}

/// Shutdown drains the queued cancellations before the backend exit hook.
/// If idle maintenance fails on an already expired deadline, wait for the
/// next request instead of retrying the same failing I/O in a busy loop.
void Scheduler::loop(const std::shared_ptr<State>& state)
{
    bool waitForWork = false;
    for (;;) {
        std::optional<State::Item> item;
        std::optional<Deadline> deadline;
        try { if (!waitForWork && state->nextDeadline) deadline = state->nextDeadline(); }
        catch (...) { deadline.reset(); }
        {
            std::unique_lock lock(state->mutex);
            const auto ready = [&] { return state->stopping || !state->queue.empty(); };
            if (deadline) state->ready.wait_until(lock, *deadline, ready);
            else state->ready.wait(lock, ready);
            if (state->queue.empty() && state->stopping) break;
            if (!state->queue.empty()) {
                item.emplace(std::move(state->queue.front()));
                state->queue.pop_front();
                state->active = item->token;
            }
        }
        if (item) {
            if (item->token.isCancelled()) rejectOnce(item->reject, ErrorCode::Cancelled);
            else {
                try { item->run(); }
                catch (const Error& error) { rejectOnce(item->reject, error.code()); }
                catch (...) { rejectOnce(item->reject, ErrorCode::RuntimeFailure); }
            }
            std::lock_guard lock(state->mutex);
            state->active.reset();
        }
        waitForWork = false;
        try { if (state->maintenance) state->maintenance(); }
        catch (...) { waitForWork = !item; }
    }
    try { if (state->onExit) state->onExit(); }
    catch (...) { /* Retirement is terminal, even for a failing adapter. */ }
}
} // namespace iiLocalLLM::detail
