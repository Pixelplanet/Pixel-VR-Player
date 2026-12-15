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
// - Strength 0.40 (0.24%/eye raw range, ~20% gentler overall than the 0.50 prototype)
// - Zero-disparity plane at 0.65 (35% of depth range pops out in front, 65% behind;
//   shifting the plane from 0.85 to 0.65 cuts uncrossed background divergence by ~24%,
//   and combined with lowering Strength from 0.50 to 0.40 cuts far divergence by ~39%:
//   0.156%/eye vs 0.255%/eye, while giving gentle foreground presence of +0.084%/eye)
// - Far cap 0.40%/eye (0.80% binocular, down from 0.60%/eye) and Near cap 0.25%/eye
//   (0.50% binocular, up from 0.15%/eye): hard comfort ceilings that stay non-binding
//   at default Strength 0.40 and actively clamp when Strength (>~1.0) or Screen Plane
//   is pushed higher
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

// Metadata stamp for the ZipDepth .param + .bin files so runtime re-checks can
// detect newly installed or replaced model files without repeatedly retrying a broken file.
struct Depth3DModelStamp {
    bool present = false;
    int64_t paramMtime = 0;
    uint64_t paramSize = 0;
    int64_t binMtime = 0;
    uint64_t binSize = 0;

    bool operator==(const Depth3DModelStamp& o) const = default;
    bool operator!=(const Depth3DModelStamp& o) const = default;
};

inline Depth3DModelStamp depth3dStatModelFiles(const std::string& paramPath) {
    Depth3DModelStamp st;
    if (paramPath.empty()) return st;
    std::error_code ec;
    const std::filesystem::path p(paramPath);
    if (!std::filesystem::is_regular_file(p, ec) || ec) return st;
    std::filesystem::path bin = p;
    bin.replace_extension(".bin");
    if (!std::filesystem::is_regular_file(bin, ec) || ec) return st;
    const auto pTime = std::filesystem::last_write_time(p, ec);
    if (ec) return st;
    const auto pSize = std::filesystem::file_size(p, ec);
    if (ec) return st;
    const auto bTime = std::filesystem::last_write_time(bin, ec);
    if (ec) return st;
    const auto bSize = std::filesystem::file_size(bin, ec);
    if (ec) return st;
    st.present = true;
    st.paramMtime = static_cast<int64_t>(pTime.time_since_epoch().count());
    st.paramSize = static_cast<uint64_t>(pSize);
    st.binMtime = static_cast<int64_t>(bTime.time_since_epoch().count());
    st.binSize = static_cast<uint64_t>(bSize);
    return st;
}

// Returns true when both the ncnn .param and sibling .bin model files exist as regular files.
inline bool depth3dModelFilesPresent(const std::string& paramPath) {
    return depth3dStatModelFiles(paramPath).present;
}

// Renderer-side per-slot 2D-to-3D playback state machine (ping-pong depth blend,
// smooth 0.3 s on/off fade, post-fade map drop, and shader push-constant packing).
// Embedded directly in VulkanRenderer::VideoSlot so headless tests exercise the
// exact production transitions without requiring a Vulkan device.
struct Depth3DSlotState {
    bool enabled = false;
    Depth3DParams params{};
    float fade = 0.0f;
    bool hasMap = false;
    int currIdx = 0;
    float blend = 1.0f;
    float blendDuration = 0.050f;

    bool isActive() const {
        return hasMap && params.strength > 1e-4f && fade > 1e-4f;
    }

    bool hasDepth() const {
        return hasMap || fade > 1e-4f;
    }

    // Returns true when config changed (caller should redraw / bump frame serial).
    bool setConfig(bool nextEnabled, const Depth3DParams& nextParams) {
        const Depth3DParams clamped = depth3dClampParams(nextParams);
        const bool changed = (enabled != nextEnabled) ||
                             (std::abs(params.strength - clamped.strength) > 1e-5f) ||
                             (std::abs(params.zeroPlane - clamped.zeroPlane) > 1e-5f) ||
                             (std::abs(params.maxFarUv - clamped.maxFarUv) > 1e-6f) ||
                             (std::abs(params.maxNearUv - clamped.maxNearUv) > 1e-6f) ||
                             (std::abs(params.smoothing - clamped.smoothing) > 1e-5f) ||
                             (std::abs(params.edgeGuard - clamped.edgeGuard) > 1e-5f);
        enabled = nextEnabled;
        params = clamped;
        return changed;
    }

    // Returns true if an active depth state was cleared (caller should redraw).
    bool clear() {
        const bool wasActive = hasDepth();
        hasMap = false;
        fade = 0.0f;
        currIdx = 0;
        blend = 1.0f;
        blendDuration = 0.050f;
        return wasActive;
    }

    // Returns the ping-pong texture index that the next depth map upload should target.
    int nextUploadTargetIndex() const {
        return !hasMap ? 0 : (1 - currIdx);
    }

    // Updates ping-pong index, blend factor, and smoothed blend duration after a depth map upload.
    // Pass `intervalSec > 0` when a previous upload timestamp is available.
    void onMapUploaded(bool sceneCut, float intervalSec) {
        const bool firstMap = !hasMap;
        const int targetIdx = nextUploadTargetIndex();
        if (!firstMap && intervalSec > 0.0f && std::isfinite(intervalSec)) {
            const float scale = depth3dBlendDurationScale(params.smoothing);
            const float targetDur = std::clamp(intervalSec * 0.85f * scale, 0.015f, 0.220f);
            blendDuration = blendDuration * 0.7f + targetDur * 0.3f;
        }
        currIdx = targetIdx;
        blend = (firstMap || sceneCut) ? 1.0f : 0.0f;
        hasMap = true;
    }

    // Advances the 0.3 s fade and depth cross-fade by `dt` seconds.
    // Returns true when visual state changed; sets `droppedMapOut` if fade-out completed
    // and cleared the depth map (so the renderer can reset its upload timestamp).
    bool advance(float dt, bool* droppedMapOut = nullptr) {
        if (droppedMapOut != nullptr) *droppedMapOut = false;
        if (!hasMap && fade <= 0.0f) return false;
        bool dirty = false;
        const bool targetOn = enabled && hasMap && params.strength > 1e-4f;
        const float nextFade = depth3dAdvanceFade(fade, targetOn, dt);
        if (std::abs(nextFade - fade) > 1e-6f) {
            fade = nextFade;
            dirty = true;
        }
        if (!enabled && fade <= 1e-5f && hasMap) {
            fade = 0.0f;
            hasMap = false;
            currIdx = 0;
            blend = 1.0f;
            blendDuration = 0.050f;
            if (droppedMapOut != nullptr) *droppedMapOut = true;
            dirty = true;
        }
        if (hasMap && blend < 1.0f) {
            blend = std::min(1.0f, blend + std::max(0.0f, dt) / std::max(0.015f, blendDuration));
            dirty = true;
        }
        return dirty;
    }

    // Populates shader push constants `extra[4]` and `rangeW`.
    void fillPush(bool active, float extra[4], float& rangeW) const {
        if (!active || !isActive()) {
            extra[0] = extra[1] = extra[2] = extra[3] = 0.0f;
            rangeW = 0.0f;
            return;
        }
        const float f = std::clamp(fade, 0.0f, 1.0f);
        extra[0] = kDepth3DRangePerStrength * params.strength * f;
        extra[1] = (currIdx == 1) ? blend : (1.0f - blend);
        extra[2] = params.zeroPlane;
        extra[3] = params.maxFarUv * f;
        rangeW = depth3dPackNearAndGuard(params.maxNearUv * f, params.edgeGuard);
    }
};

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
