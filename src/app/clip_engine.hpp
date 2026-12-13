#pragma once
// One slideshow clip's own MediaEngine, and the lifetime rules that keep the frame thread off it
// (docs/PICTURE_VIEWER.md section 6.4).
//
// Why each clip gets its own engine: MediaEngine::close() joins the clip's decode / read-ahead threads
// and closes its decoder (on the headset the V4L2 hardware one, which can block in the driver). While a
// "Play Folder" slideshow stepped from one .webm to the next that close ran on the frame thread, on the
// very engine the next clip was about to open, so a clip whose hardware decoder did not let go froze
// the whole player (owner report, headset log: the frame loop's heartbeat stopped and never returned).
//
// Now the frame thread talks to a clip's engine only through this class:
//   * startOpen() makes a fresh engine and starts open() on a worker thread, and returns at once;
//   * pollOpen() joins that thread only after its open() has returned (never while it works);
//   * stop() hands the engine to a reaper thread (close() runs there) or, while an open is still
//     running, marks it abandoned: the engine is reaped when the open returns.
// So a step, an end of clip or a close never calls close(), open() or a blocking join on the frame
// thread. Closing the previous engine is still finished before the next clip's decoder opens (the worker
// waits for the reaper's promise, with a timeout) so the one hardware decoder session stays free.
//
// Headless-tested with a fake engine (tools/picture_test): open() / close() never run on the stepping
// thread, and a stop never waits for the close.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace pixelvr {

// The background thread that closes retired clip engines: one at a time, in the order they were
// retired. `retire` never blocks the caller; the returned future becomes ready when the close has run.
class ClipEngineReaper {
public:
    ClipEngineReaper() = default;
    ~ClipEngineReaper();
    ClipEngineReaper(const ClipEngineReaper&) = delete;
    ClipEngineReaper& operator=(const ClipEngineReaper&) = delete;

    std::shared_future<void> retire(std::function<void()> closeIt);
    // Runs what is queued and waits for it (app exit, tests). A close stuck in a driver would block
    // here, exactly as it blocked the frame thread before; the app calls it only on the way out.
    void drain();
    std::size_t pending() const;  // queued or running
    uint64_t closed() const { return closed_.load(std::memory_order_relaxed); }

private:
    void loop();
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::packaged_task<void()>> queue_;
    std::thread thread_;
    bool stop_ = false;
    std::size_t busy_ = 0;          // tasks queued or running (a finished one is done)
    std::atomic<uint64_t> closed_{0};
};

// The player's one reaper (started with the first retired engine, never on the frame thread).
ClipEngineReaper& clipEngineReaper();

// One screen's slideshow clip engine. `Engine` needs open(path), close() (MediaEngine; a fake in the
// tests may add abortOpen()).
// Slideshow clips never use the hardware decoder (see startOpen): any size is decoded in software.
inline constexpr long long kClipSoftwareDecodePixels = 1LL << 40;

// Where a slideshow clip's timeline seek lands: inside the clip and a moment before its end (a seek onto
// the end would make a running slideshow advance at once).
inline double clipSeekTarget(double t, double duration) {
    const double last = duration > 0.25 ? duration - 0.25 : 0.0;
    return t < 0.0 ? 0.0 : (t > last ? last : t);
}

template <class Engine>
class ClipEngineSession {
public:
    explicit ClipEngineSession(ClipEngineReaper* reaper = nullptr)
        : reaper_(reaper != nullptr ? reaper : &clipEngineReaper()) {}
    ~ClipEngineSession() { release(); }

    ClipEngineSession(const ClipEngineSession&) = delete;
    ClipEngineSession& operator=(const ClipEngineSession&) = delete;

    // Starts open(path) on a worker thread with a new engine. False while an earlier open is still
    // running (the caller then waits for it, as the slideshow always has). `waitCloseMs`: how long the
    // worker lets the engine retired before it finish closing (so the hardware decoder is free again),
    // giving up after that rather than never opening.
    bool startOpen(std::string path, unsigned waitCloseMs = 8000) {
        if (opening_ || abandoned_) return false;
        retireEngine();  // (an engine whose open failed was kept for lastError(): its close goes to the reaper)
        auto engine = std::make_shared<Engine>();
        // A clip is decoded in software (MediaEngine::setSoftwareDecodeUpTo: the hardware decoder's quick
        // open / close per clip crashed the headset's kernel). (A test's fake engine has no decoder.)
        if constexpr (requires { engine->setSoftwareDecodeUpTo(0LL); }) {
            engine->setSoftwareDecodeUpTo(kClipSoftwareDecodePixels);
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            engine_ = engine;
        }
        ready_ = false;
        stopRequested_.store(false, std::memory_order_relaxed);
        openDone_.store(false, std::memory_order_relaxed);
        openOk_.store(false, std::memory_order_relaxed);
        opening_ = true;
        const std::shared_future<void> previous = previousClose_;
        previousClose_ = {};
        opener_ = std::thread([this, engine, path = std::move(path), previous, waitCloseMs] {
            if (previous.valid()) previous.wait_for(std::chrono::milliseconds(waitCloseMs));
            const bool ok = !stopRequested_.load(std::memory_order_acquire) && engine->open(path);
            openOk_.store(ok, std::memory_order_release);
            openDone_.store(true, std::memory_order_release);
        });
        return true;
    }

    bool busy() const { return opening_ || abandoned_; }
    bool opening() const { return opening_; }
    bool abandoned() const { return abandoned_; }
    bool ready() const { return ready_; }

    // The reaper's promise for the engine retired last: ready when its close() has finished. The frame
    // thread only hands it on (a video that replaces the picture waits on it in its own open thread, so
    // the single hardware decoder session is free before that video's decoder opens); it never waits on
    // it itself.
    std::shared_future<void> previousClose() const { return previousClose_; }

    // The engine in use (a ready clip), else null. The frame thread only: the engine is retired on this
    // same thread, and nothing else frees it while a frame is using it.
    Engine* engine() { return ready_ ? enginePtr() : nullptr; }
    const Engine* engine() const { return ready_ ? enginePtr() : nullptr; }
    // The engine being opened (frame thread, right after startOpen: mute it before it can make a sound).
    Engine* pending() { return opening_ ? enginePtr() : nullptr; }
    // The engine of the last open, also one whose open failed (its lastError() is worth reading before
    // stop() retires it).
    Engine* lastEngine() { return enginePtr(); }

    // The open returned: joins its (finished) thread and retires an engine whose clip was stopped
    // meanwhile. `ok` says open() succeeded and the clip was not stopped. False while the open runs.
    bool pollOpen(bool& ok) {
        if (!opening_) {
            ok = ready_;
            return true;
        }
        if (!openDone_.load(std::memory_order_acquire)) return false;
        if (opener_.joinable()) opener_.join();  // (its work is over: openDone_ was set last)
        opening_ = false;
        const bool succeeded = openOk_.load(std::memory_order_acquire);
        const bool stopped = stopRequested_.load(std::memory_order_acquire);
        if (stopped || abandoned_) {
            retireEngine();  // (a stopped clip's engine: close() on the reaper)
            abandoned_ = false;
            ready_ = false;
            ok = false;
            return true;
        }
        // A plain failure keeps its engine until stop(): lastError() says why (and stop() retires it).
        ready_ = succeeded;
        ok = succeeded;
        return true;
    }

    // Stops the clip: a ready engine goes to the reaper now, an open still running is asked to abort
    // and its engine is retired when it returns. Never waits. True when there was an engine.
    bool stop() {
        const bool had = ready_ || opening_ || engine_ != nullptr;
        if (opening_) {
            stopRequested_.store(true, std::memory_order_release);
            if (Engine* e = enginePtr()) {
                if constexpr (requires(Engine& x) { x.abortOpen(); }) e->abortOpen();
            }
            abandoned_ = true;
        } else {
            retireEngine();  // (the ready clip, or one whose open failed: close() on the reaper)
            ready_ = false;
        }
        return had;
    }

    // The app is going away: give the open thread its answer (it may be in a network call, as the
    // old exit path waited for it), then retire what is left.
    void shutdown() {
        if (opening_) {
            stopRequested_.store(true, std::memory_order_release);
            if (Engine* e = enginePtr()) {
                if constexpr (requires(Engine& x) { x.abortOpen(); }) e->abortOpen();
            }
            if (opener_.joinable()) opener_.join();
            opening_ = false;
            abandoned_ = false;
            retireEngine();
            ready_ = false;
            return;
        }
        release();
    }

    // Used off the frame thread (the watchdog's pause-on-removal): applies to the engine in use, under
    // a lock that keeps it alive while the call runs (a concurrent retire only moves the shared_ptr).
    void setPausedAnyThread(bool paused) {
        std::shared_ptr<Engine> e;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            e = engine_;
        }
        if (e) e->setPaused(paused);  // (an engine still opening only stores an atomic: harmless)
    }

private:
    Engine* enginePtr() const { return engine_.get(); }

    void release() {  // stop() + forget: the destructor and a closed picture screen
        if (opening_ && opener_.joinable()) {  // (a thread nobody asked about: do not leave it running)
            stopRequested_.store(true, std::memory_order_release);
            if (Engine* e = enginePtr()) {
                if constexpr (requires(Engine& x) { x.abortOpen(); }) e->abortOpen();
            }
            opener_.join();
            opening_ = false;
        }
        abandoned_ = false;
        ready_ = false;
        retireEngine();
    }

    void retireEngine() {
        std::shared_ptr<Engine> engine;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            engine.swap(engine_);
        }
        if (!engine) return;
        previousClose_ = reaper_->retire([engine] { engine->close(); });
    }

    ClipEngineReaper* reaper_ = nullptr;
    mutable std::mutex mutex_;       // engine_ (setPausedAnyThread, retireEngine)
    std::shared_ptr<Engine> engine_;  // the clip's engine (kept until it is closed or reaped)
    std::thread opener_;
    std::atomic<bool> openDone_{true};
    std::atomic<bool> openOk_{false};
    std::atomic<bool> stopRequested_{false};
    std::shared_future<void> previousClose_;  // the reaper's promise for the last retired engine
    bool opening_ = false;
    bool abandoned_ = false;
    bool ready_ = false;
};

}  // namespace pixelvr
