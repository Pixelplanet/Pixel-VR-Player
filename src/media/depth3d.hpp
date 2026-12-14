#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

namespace pixelvr {

struct RgbImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels; // tightly packed RGB8
};

struct Nv12Frame {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> y;
    std::vector<uint8_t> uv;
    int colorspace = 1;
    bool fullRange = false;
    double pts = 0.0;
    uint64_t serial = 0;
};

struct StereoImage {
    int width = 0;  // packed SBS dimensions: 2 * source width
    int height = 0;
    std::vector<uint8_t> y;
    std::vector<uint8_t> uv;
    uint64_t serial = 0;
    int colorspace = 1;
    bool fullRange = false;
    bool depthUpdated = false;
    std::vector<uint8_t> depthGray;
    double depthMs = 0.0;
    double warpMs = 0.0;
};

// ZipDepth ncnn inference runs on the worker thread. Input and output queue
// operations only hold the mutex long enough to exchange vector ownership.
class Depth3DWorker {
public:
    explicit Depth3DWorker(std::string modelParam, float strength = 1.0f, bool preferVulkan = true);
    ~Depth3DWorker();
    Depth3DWorker(const Depth3DWorker&) = delete;
    Depth3DWorker& operator=(const Depth3DWorker&) = delete;
    bool submit(Nv12Frame frame);
    bool take(StereoImage& result);
    uint64_t completed() const;
    bool modelReady() const;
    std::string modelError() const;
private:
    void run();
    void setModelError(std::string error);
    std::string modelParam_;
    float strength_;
    bool preferVulkan_;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> completed_{0};
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool pending_ = false;
    Nv12Frame input_;
    StereoImage result_;
    bool resultReady_ = false;
    std::atomic<bool> modelReady_{false};
    std::string modelError_;
    std::thread thread_;
};

} // namespace pixelvr
