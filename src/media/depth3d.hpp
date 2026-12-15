#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pixelvr {

inline constexpr int kDepth3DWidth = 512;
inline constexpr int kDepth3DHeight = 288;

// Default comfort parameters shared between Settings, the renderer shaders, and tests.
// Tuned for relaxed viewing on Steam Frame:
// - Strength 0.40 (~0.24%/eye range, ~20% gentler overall than the 0.50 prototype)
// - Zero-disparity plane at 0.65 (35% of depth range pops out in front, 65% behind;
//   compared to 0.85 this cuts uncrossed background divergence by ~39% while giving
//   a gentle, natural foreground presence)
// - Far cap 0.40%/eye (0.80% binocular, down from 0.60%/eye)
// - Near cap 0.25%/eye (0.50% binocular, up from 0.15%/eye)
// - Smoothing 0.50 (matches the prototype's IIR alpha 0.55 and blend cadence)
// - Edge guard 0.50 (matches the prototype's 0.15 disocclusion cliff guard and 2% border fade)
inline constexpr float kDepth3DDefaultStrength = 0.40f;
inline constexpr float kDepth3DMaxStrength = 2.0f;
inline constexpr float kDepth3DRangePerStrength = 0.006f;   // per-eye UV range at strength 1.0
inline constexpr float kDepth3DMinZeroPlane = 0.30f;        // 70% pops out in front
inline constexpr float kDepth3DMaxZeroPlane = 0.95f;        // 5% pops out in front
inline constexpr float kDepth3DDefaultZeroPlane = 0.65f;    // 35% pops out in front
inline constexpr float kDepth3DDefaultMaxFarUv = 0.0040f;   // 0.40% per eye behind screen
inline constexpr float kDepth3DDefaultMaxNearUv = 0.0025f;  // 0.25% per eye in front of screen
inline constexpr float kDepth3DMaxCapUv = 0.0150f;          // 1.50% per eye upper safety clamp
inline constexpr float kDepth3DDefaultSmoothing = 0.50f;    // 0..1 temporal smoothing
inline constexpr float kDepth3DDefaultEdgeGuard = 0.50f;    // 0..1 occlusion cliff guard & border softness
inline constexpr float kDepth3DFadeSeconds = 0.30f;         // smooth on/off disparity fade duration

struct Depth3DParams {
    float strength = kDepth3DDefaultStrength;      // 0..2 overall disparity
    float zeroPlane = kDepth3DDefaultZeroPlane;    // 0.30..0.95 depth sitting at screen (lower = more pop-out)
    float maxFarUv = kDepth3DDefaultMaxFarUv;      // per-eye far cap (UV fraction of screen width)
    float maxNearUv = kDepth3DDefaultMaxNearUv;    // per-eye near cap (UV fraction of screen width)
    float smoothing = kDepth3DDefaultSmoothing;    // 0..1 temporal IIR + cross-fade smoothing
    float edgeGuard = kDepth3DDefaultEdgeGuard;    // 0..1 disocclusion cliff guard & border fade
};

inline Depth3DParams depth3dClampParams(const Depth3DParams& p) {
    Depth3DParams out;
    out.strength = std::isfinite(p.strength) ? std::clamp(p.strength, 0.0f, kDepth3DMaxStrength) : kDepth3DDefaultStrength;
    out.zeroPlane = std::isfinite(p.zeroPlane) ? std::clamp(p.zeroPlane, kDepth3DMinZeroPlane, kDepth3DMaxZeroPlane) : kDepth3DDefaultZeroPlane;
    out.maxFarUv = std::isfinite(p.maxFarUv) ? std::clamp(p.maxFarUv, 0.0f, kDepth3DMaxCapUv) : kDepth3DDefaultMaxFarUv;
    out.maxNearUv = std::isfinite(p.maxNearUv) ? std::clamp(p.maxNearUv, 0.0f, kDepth3DMaxCapUv) : kDepth3DDefaultMaxNearUv;
    out.smoothing = std::isfinite(p.smoothing) ? std::clamp(p.smoothing, 0.0f, 1.0f) : kDepth3DDefaultSmoothing;
    out.edgeGuard = std::isfinite(p.edgeGuard) ? std::clamp(p.edgeGuard, 0.0f, 1.0f) : kDepth3DDefaultEdgeGuard;
    return out;
}

// Per-eye UV parallax shift for normalized depth d in [0, 1] (0 = far, 1 = near).
// Negative = behind screen (uncrossed); positive = in front of screen (crossed).
inline float depth3dComfortShift(float d, float range, float dZero, float maxFarCap, float maxNearCap) {
    const float raw = (d - dZero) * range;
    return std::clamp(raw, -maxFarCap, maxNearCap);
}

// Evaluates the per-eye UV disparity for normalized depth d under `params` and
// a 0..1 on/off `fade` multiplier (scales both range and caps so fade is linear
// even when a cap is active).
inline float depth3dEvalDisparityUv(float d, const Depth3DParams& params, float fade = 1.0f) {
    const Depth3DParams c = depth3dClampParams(params);
    const float f = std::clamp(fade, 0.0f, 1.0f);
    const float range = kDepth3DRangePerStrength * c.strength * f;
    return depth3dComfortShift(d, range, c.zeroPlane, c.maxFarUv * f, c.maxNearUv * f);
}

// Advances the 0..1 on/off fade linearly toward targetOn over durationSec (~0.3 s).
inline float depth3dAdvanceFade(float current, bool targetOn, float dt, float durationSec = kDepth3DFadeSeconds) {
    const float cur = std::clamp(current, 0.0f, 1.0f);
    if (!std::isfinite(dt) || dt <= 0.0f) return cur;
    const float dur = std::max(0.01f, durationSec);
    const float step = dt / dur;
    return targetOn ? std::min(1.0f, cur + step) : std::max(0.0f, cur - step);
}

// Maps 0..1 smoothing slider to worker IIR alpha (higher alpha = faster reaction, less smoothing).
// 0.0 -> 1.0 (off), 0.5 -> 0.55 (balanced default), 1.0 -> 0.18 (max smoothing).
inline float depth3dTemporalAlpha(float smoothing) {
    const float s = std::clamp(smoothing, 0.0f, 1.0f);
    if (s <= 0.5f) return 1.0f - (s / 0.5f) * 0.45f;
    return 0.55f - ((s - 0.5f) / 0.5f) * 0.37f;
}

// Maps 0..1 smoothing slider to renderer depth cross-fade duration multiplier.
// 0.0 -> 0.35 (snappy), 0.5 -> 1.0 (default), 1.0 -> 1.8 (extra smooth).
inline float depth3dBlendDurationScale(float smoothing) {
    const float s = std::clamp(smoothing, 0.0f, 1.0f);
    if (s <= 0.5f) return 0.35f + (s / 0.5f) * 0.65f;
    return 1.0f + ((s - 0.5f) / 0.5f) * 0.80f;
}

// Maps 0..1 edgeGuard slider to shader disocclusion cliff threshold and horizontal border fade.
// 0.0 -> cliffThresh=1.0 (guard off), borderFade=0.01
// 0.5 -> cliffThresh=0.15, borderFade=0.02 (prototype default)
// 1.0 -> cliffThresh=0.02 (strict guard), borderFade=0.03
inline void depth3dEdgeGuardTerms(float edgeGuard, float& cliffThresh, float& borderFade) {
    const float g = std::clamp(edgeGuard, 0.0f, 1.0f);
    borderFade = 0.01f + 0.02f * g;
    cliffThresh = (g <= 0.01f) ? 1.0f : (0.28f - 0.26f * g);
}

// Exact integer packing of (maxNearUv in [0, 0.04], edgeGuard in [0, 1]) into a single
// IEEE 754 float32 (< 2^24) so quad.frag / video_quad.frag stay within 128-byte push constants.
inline float depth3dPackNearAndGuard(float maxNearUv, float edgeGuard) {
    const int nearInt = std::clamp(static_cast<int>(std::lround(std::max(0.0f, maxNearUv) * 100000.0f)), 0, 4095);
    const int guardInt = std::clamp(static_cast<int>(std::lround(std::clamp(edgeGuard, 0.0f, 1.0f) * 1000.0f)), 0, 1000);
    return static_cast<float>(guardInt * 4096 + nearInt);
}

inline void depth3dUnpackNearAndGuard(float packed, float& maxNearUv, float& edgeGuard) {
    const float p = std::max(0.0f, packed);
    const float hi = std::floor(p * (1.0f / 4096.0f));
    const float lo = p - hi * 4096.0f;
    maxNearUv = lo * 1e-5f;
    edgeGuard = std::clamp(hi * 1e-3f, 0.0f, 1.0f);
}

// Returns true when both the ncnn .param and sibling .bin model files exist as regular files.
inline bool depth3dModelFilesPresent(const std::string& paramPath) {
    if (paramPath.empty()) return false;
    std::error_code ec;
    const std::filesystem::path p(paramPath);
    if (!std::filesystem::is_regular_file(p, ec)) return false;
    std::filesystem::path bin = p;
    bin.replace_extension(".bin");
    return std::filesystem::is_regular_file(bin, ec);
}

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
                          int depthW, int depthH, float blend, const Depth3DParams& params, float fade,
                          int eye, RgbImage& out);
inline void depth3dReferenceWarp(const RgbImage& src, const uint16_t* depthPrev, const uint16_t* depthCurr,
                                 int depthW, int depthH, float blend, float strength, int eye, RgbImage& out) {
    Depth3DParams params;
    params.strength = strength;
    depth3dReferenceWarp(src, depthPrev, depthCurr, depthW, depthH, blend, params, 1.0f, eye, out);
}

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
    // Live temporal smoothing adjustment (0..1, lock-free).
    void setTemporalSmoothing(float smoothing);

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
    std::atomic<float> smoothing_{kDepth3DDefaultSmoothing};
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
