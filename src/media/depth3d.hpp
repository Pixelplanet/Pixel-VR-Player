#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace pixelvr {

struct RgbImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels; // tightly packed RGB8
};

struct StereoImage {
    RgbImage left;
    RgbImage right;
    std::vector<float> depth;
    double depthMs = 0.0;
    double warpMs = 0.0;
};

// First pipeline prototype. The lightweight CPU depth estimator is a
// deterministic monocular cue baseline; it is deliberately not represented
// as a learned model. The pipeline API allows a model backend to replace it.
bool makeStereo(const RgbImage& input, float strength, StereoImage& output);

// One-slot asynchronous worker: submit never waits for inference, and take
// returns immediately when no completed result is available.
class Depth3DWorker {
public:
    explicit Depth3DWorker(float strength = 1.0f);
    ~Depth3DWorker();
    Depth3DWorker(const Depth3DWorker&) = delete;
    Depth3DWorker& operator=(const Depth3DWorker&) = delete;
    bool submit(RgbImage frame);
    bool take(StereoImage& result);
    uint64_t completed() const;
private:
    void run();
    float strength_;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> completed_{0};
    std::mutex mutex_;
    std::condition_variable cv_;
    bool pending_ = false;
    RgbImage input_;
    StereoImage result_;
    bool resultReady_ = false;
    std::thread thread_;
};

} // namespace pixelvr
