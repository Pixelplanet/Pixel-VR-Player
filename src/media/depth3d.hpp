#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pixelvr {

inline constexpr int kDepth3DWidth = 512;
inline constexpr int kDepth3DHeight = 288;

// Default comfort parameters shared between the renderer shaders and tests.
// Strength 0.5 gives ~0.3% of screen width per eye (0.6% total binocular range),
// about half of the original prototype's strength 1.0, mostly pushed behind the
// screen plane (zero-disparity plane at 0.85 of normalized depth).
inline constexpr float kDepth3DDefaultStrength = 0.5f;
inline constexpr float kDepth3DMaxStrength = 2.0f;
inline constexpr float kDepth3DRangePerStrength = 0.006f;  // per-eye UV range at strength 1.0
inline constexpr float kDepth3DZeroPlane = 0.85f;          // depth in [0, 1] sitting at screen plane
inline constexpr float kDepth3DMaxPerEyeUv = 0.006f;       // hard cap: 0.6% per eye (1.2% binocular)
inline constexpr float kDepth3DMaxNearRatio = 0.25f;       // max negative parallax = 25% of maxCap (0.15%/eye)

// Default ncnn backend: CPU on aarch64 (faster than Vulkan on Steam Frame and
// leaves the GPU free for VR rendering), Vulkan elsewhere unless overridden.
bool depth3dDefaultPreferVulkan();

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

// Output of Depth3DWorker: a normalized, comfort-shaped 512x288 depth map ready
// for direct R16_UNORM / R8_UNORM GPU upload (0 = far, 65535 = near).
struct DepthMap {
    int width = kDepth3DWidth;
    int height = kDepth3DHeight;
    std::vector<uint16_t> depth16; // width * height, 0 (far) .. 65535 (near)
    uint64_t serial = 0;
    bool sceneCut = false;
    double depthMs = 0.0;
};

// Reference CPU implementation of the flat-video shader's occlusion-aware
// parallax warp, used by headless tests to verify disparity sign and comfort.
void depth3dReferenceWarp(const RgbImage& src, const uint16_t* depthPrev, const uint16_t* depthCurr,
                          int depthW, int depthH, float blend, float strength, int eye, RgbImage& out);

// ZipDepth ncnn inference runs on a dedicated worker thread. Input/output
// handoffs only hold the mutex long enough to move buffers; the XR frame thread
// never blocks.
class Depth3DWorker {
public:
    explicit Depth3DWorker(std::string modelParam, bool preferVulkan = depth3dDefaultPreferVulkan());
    ~Depth3DWorker();
    Depth3DWorker(const Depth3DWorker&) = delete;
    Depth3DWorker& operator=(const Depth3DWorker&) = delete;

    // Non-blocking check: true when the model is ready and the input slot is free.
    bool canAccept() const;
    // Submit a pre-downscaled 512x288 tightly-packed RGBA8 frame (HW decode GPU readback).
    bool submitRgba512x288(std::vector<uint8_t> rgba, uint64_t serial);
    // Submit an NV12 frame (SW decode); downscaled directly to 512x288 on the worker.
    bool submitNv12(Nv12Frame frame);
    // Non-blocking take of the newest completed depth map.
    bool take(DepthMap& result);
    // Reset temporal smoothing & percentile range (e.g. on seek or clip change).
    void reset();

    uint64_t completed() const;
    bool modelReady() const;
    bool usingVulkan() const;
    std::string modelError() const;

private:
    struct InputJob {
        enum class Kind { None, Rgba512, Nv12 } kind = Kind::None;
        std::vector<uint8_t> rgba;
        Nv12Frame nv12;
        uint64_t serial = 0;
    };

    void run();
    void setModelError(std::string error);

    std::string modelParam_;
    bool preferVulkan_;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> completed_{0};
    std::atomic<bool> modelReady_{false};
    std::atomic<bool> usingVulkan_{false};
    std::atomic<uint64_t> resetEpoch_{0};
    std::atomic<bool> busy_{false};
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool pending_ = false;
    InputJob input_;
    DepthMap result_;
    bool resultReady_ = false;
    std::string modelError_;
    std::thread thread_;
};

} // namespace pixelvr
