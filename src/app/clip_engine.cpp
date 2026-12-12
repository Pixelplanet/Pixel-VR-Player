#include "app/clip_engine.hpp"

namespace pixelvr {

ClipEngineReaper::~ClipEngineReaper() {
    drain();
}

std::shared_future<void> ClipEngineReaper::retire(std::function<void()> closeIt) {
    std::packaged_task<void()> task([this, closeIt = std::move(closeIt)] {
        closeIt();
        closed_.fetch_add(1, std::memory_order_relaxed);
    });
    std::shared_future<void> done = task.get_future().share();
    {
        std::lock_guard<std::mutex> lock(m_);
        queue_.push_back(std::move(task));
        ++busy_;
        if (!thread_.joinable()) {
            stop_ = false;  // (after a drain(): a later retire starts it again)
            thread_ = std::thread([this] { loop(); });
        }
    }
    cv_.notify_one();
    return done;
}

void ClipEngineReaper::loop() {
    for (;;) {
        std::packaged_task<void()> task;
        {
            std::unique_lock<std::mutex> lock(m_);
            cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) return;  // (stop_ and nothing left: the thread ends, drain() waits on it)
            task = std::move(queue_.front());
            queue_.pop_front();
        }
        task();  // (an exception cannot leave a clip engine half closed: close() does not throw)
        {
            std::lock_guard<std::mutex> lock(m_);
            --busy_;
        }
        cv_.notify_all();
    }
}

void ClipEngineReaper::drain() {
    {
        std::lock_guard<std::mutex> lock(m_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    // A close that was still running when stop_ was set ends the loop after it; anything never started
    // (queued behind it) runs here, on the caller's thread, which is the way out of the app anyway.
    std::deque<std::packaged_task<void()>> left;
    {
        std::lock_guard<std::mutex> lock(m_);
        left.swap(queue_);
    }
    for (auto& task : left) {
        task();
        std::lock_guard<std::mutex> lock(m_);
        --busy_;
    }
}

std::size_t ClipEngineReaper::pending() const {
    std::lock_guard<std::mutex> lock(m_);
    return busy_;
}

ClipEngineReaper& clipEngineReaper() {
    static ClipEngineReaper reaper;
    return reaper;
}

}  // namespace pixelvr
