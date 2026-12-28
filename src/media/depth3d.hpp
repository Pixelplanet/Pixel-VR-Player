#pragma once

#include "media/hdr_tone.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ncnn { class Mat; }

namespace pixelvr {

inline constexpr int kDepth3DWidth = 512;
inline constexpr int kDepth3DHeight = 288;

// Default comfort parameters shared between Settings, the renderer shaders, and tests.
// Current comfort defaults are shared by Settings, the dock panel, renderer, and tests.
inline constexpr float kDepth3DDefaultStrength = 0.30f;  // owner test 2026-12-15
inline constexpr float kDepth3DMaxStrength = 2.0f;
inline constexpr float kDepth3DRangePerStrength = 0.006f;   // per-eye UV range at strength 1.0
inline constexpr float kDepth3DMinZeroPlane = 0.30f;        // 70% pops out in front
inline constexpr float kDepth3DMaxZeroPlane = 0.95f;        // 5% pops out in front
inline constexpr float kDepth3DDefaultZeroPlane = 0.65f;    // 35% pops out in front
inline constexpr float kDepth3DDefaultMaxFarUv = 0.0040f;   // 0.40% per eye behind screen
inline constexpr float kDepth3DDefaultMaxNearUv = 0.0015f;  // 0.15% per eye in front of screen (owner test 2026-12-15)
inline constexpr float kDepth3DMaxCapUv = 0.0150f;          // 1.50% per eye upper safety clamp
inline constexpr float kDepth3DDefaultSmoothing = 0.65f;    // 0..1 temporal smoothing (owner test 2026-12-15)
inline constexpr float kDepth3DDefaultEdgeGuard = 0.75f;    // owner test 2026-12-15; 0..1 occlusion cliff guard & border softness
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

// Linear for far-to-midground [0, 0.70]; smooth C1 shoulder above 0.70
// asymptotically approaching 1.0 so extreme near outliers are damped instead
// of causing uncomfortable pop-out.
inline float depth3dDampNear(float x) {
    if (x <= 0.0f) return 0.0f;
    constexpr float kKnee = 0.70f;
    if (x <= kKnee) return x;
    constexpr float kSpan = 1.0f - kKnee;
    return kKnee + kSpan * (1.0f - std::exp(-(x - kKnee) / kSpan));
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

// File name of the converted model (the weights are next to it, .bin instead of .param).
inline constexpr const char* kDepth3DModelFile = "zipdepth-512x288.ncnn.param";

// Which model the player uses (the .param path): `envPath` (PIXELVR_2D3D_MODEL) when set, whether or not it
// exists; then the user's own ~/.local/share/pixelvr/depth3d under `home`; then the one shipped in depth3d/
// next to the binary (`exeDir`). A folder counts only with both files in it. With none of them: the user's
// folder, where a model that is added later is picked up. Any argument may be empty.
std::string depth3dFindModel(const std::string& envPath, const std::string& home, const std::string& exeDir);

// Call before the App is created (it reads PIXELVR_2D3D_MODEL, else the user's folder): when the search ends
// at the shipped model, that variable is set to it. Returns true in that case.
bool depth3dUseShippedModel();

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
    bool blendAfterResume = false;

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
        if (nextEnabled && !enabled && isActive()) blendAfterResume = true;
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
        blendAfterResume = false;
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
        // A fresh worker epoch reports a scene cut on its first map. When
        // resuming a visible map, cross-fade into the fresh map from this screen.
        blend = (firstMap || (sceneCut && !blendAfterResume)) ? 1.0f : 0.0f;
        blendAfterResume = false;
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
            clear();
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

// Which half of a side-by-side (or top / bottom) image an eye sees. The swap (3D / VR Format menu) is for files that hold
// their views the wrong way round; views generated from a depth map are always in order.
inline int depth3dEyeHalf(int eye, bool swapEyes, bool generated) {
    return ((eye == 0) != (swapEyes && !generated)) ? 0 : 1;
}

// Pure screen ownership policy shared by the app and headless tests. A saved
// enabled setting is a request; at most one eligible screen owns the worker.
struct Depth3DScreenOwnership {
    int activeScreen = -1;

    // `picture`: a still is on show (a slideshow's clip counts as the video it is).
    static bool eligible(bool open, bool web, bool picture, bool audioOnly,
                         int projection, int stereo, bool modelUsable) {
        return open && modelUsable && !web && !picture && !audioOnly &&
               projection == 0 && stereo == 0;
    }

    // Opening a screen may claim a free worker, but never displaces an owner.
    bool onOpen(int screen, bool wanted, bool canOwn, bool sameFile = false) {
        if (sameFile || screen < 0 || !wanted || !canOwn || activeScreen >= 0) return false;
        activeScreen = screen;
        return true;
    }

    // Tapping an eligible screen turns off its own 3D or moves ownership to it.
    int toggle(int screen, bool canOwn) {
        if (screen < 0 || !canOwn) return activeScreen;
        activeScreen = (activeScreen == screen) ? -1 : screen;
        return activeScreen;
    }

    // `keep`: the screen shows no flat video right now but will again (the same file reopens; a picture between
    // two clips of a slideshow), so the worker is not free for another screen meanwhile.
    bool releaseIfIneligible(bool canOwn, bool keep = false) {
        if (activeScreen < 0 || canOwn || keep) return false;
        activeScreen = -1;
        return true;
    }
};

// ---------------------------------------------------------------------------
// Shared 2D-to-3D tuning slider definitions (single source of truth for both
// Settings > Screens > 2D to 3D and the dock settings panel).
// ---------------------------------------------------------------------------
enum class Depth3DSliderId : int {
    Strength = 0,
    ScreenPlane = 1,
    PopOutLimit = 2,
    BackgroundLimit = 3,
    Smoothing = 4,
    EdgeSoftness = 5,
    Count = 6,
};
inline constexpr int kDepth3DSliderCount = static_cast<int>(Depth3DSliderId::Count);

// Each slider has <= 10 discrete steps so Settings and the dock panel snap to
// exactly the same values.
inline constexpr float kDepth3DStrengthVals[] = {0.00f, 0.20f, 0.30f, 0.40f, 0.50f, 0.70f, 1.00f, 1.30f, 1.60f, 2.00f};
inline constexpr const char* kDepth3DStrengthNames[] = {
    "0.00", "0.20", "0.30", "0.40", "0.50", "0.70", "1.00", "1.30", "1.60", "2.00"};
inline constexpr int kDepth3DStrengthCount = 10;

// Screen plane: left = mostly behind (old 0.85 = 15% front), right = more pops out in front.
inline constexpr float kDepth3DZeroPlaneVals[] = {0.90f, 0.85f, 0.75f, 0.65f, 0.55f, 0.50f, 0.40f, 0.30f};
inline constexpr const char* kDepth3DZeroPlaneNames[] = {
    "10% front", "15% front", "25% front", "35% front", "45% front", "50% front", "60% front", "70% front"};
inline constexpr int kDepth3DZeroPlaneCount = 8;

inline constexpr float kDepth3DNearCapVals[] = {
    0.0000f, 0.0005f, 0.0010f, 0.0015f, 0.0025f, 0.0035f, 0.0050f, 0.0070f, 0.0100f};
inline constexpr const char* kDepth3DNearCapNames[] = {
    "0.00%", "0.05%", "0.10%", "0.15%", "0.25%", "0.35%", "0.50%", "0.70%", "1.00%"};
inline constexpr int kDepth3DNearCapCount = 9;

inline constexpr float kDepth3DFarCapVals[] = {
    0.0005f, 0.0010f, 0.0015f, 0.0025f, 0.0040f, 0.0050f, 0.0060f, 0.0080f, 0.0100f};
inline constexpr const char* kDepth3DFarCapNames[] = {
    "0.05%", "0.10%", "0.15%", "0.25%", "0.40%", "0.50%", "0.60%", "0.80%", "1.00%"};
inline constexpr int kDepth3DFarCapCount = 9;

inline constexpr float kDepth3DSmoothVals[] = {0.00f, 0.20f, 0.35f, 0.50f, 0.65f, 0.80f, 1.00f};
inline constexpr const char* kDepth3DSmoothNames[] = {
    "Off", "Fast", "Light", "Medium", "Smooth", "Heavy", "Max"};
inline constexpr int kDepth3DSmoothCount = 7;

inline constexpr float kDepth3DEdgeGuardVals[] = {0.00f, 0.25f, 0.50f, 0.75f, 1.00f};
inline constexpr const char* kDepth3DEdgeGuardNames[] = {
    "Off", "Light", "Medium", "Strong", "Max"};
inline constexpr int kDepth3DEdgeGuardCount = 5;

struct Depth3DSliderSpec {
    Depth3DSliderId id;
    const char* label;
    const char* explanation;
    const float* values;
    const char* const* names;
    int count;
    float defaultValue;
};

inline const Depth3DSliderSpec& depth3dSliderSpec(int idx) {
    static constexpr Depth3DSliderSpec kSpecs[kDepth3DSliderCount] = {
        {Depth3DSliderId::Strength, "Depth", "How strong the 3D effect looks overall.", kDepth3DStrengthVals, kDepth3DStrengthNames,
         kDepth3DStrengthCount, kDepth3DDefaultStrength},
        {Depth3DSliderId::ScreenPlane, "Screen distance", "Higher percentages bring more of the picture in front.", kDepth3DZeroPlaneVals, kDepth3DZeroPlaneNames,
         kDepth3DZeroPlaneCount, kDepth3DDefaultZeroPlane},
        {Depth3DSliderId::PopOutLimit, "Pop-out limit", "How far things may come out; lower it if your eyes feel strained.", kDepth3DNearCapVals, kDepth3DNearCapNames,
         kDepth3DNearCapCount, kDepth3DDefaultMaxNearUv},
        {Depth3DSliderId::BackgroundLimit, "Background depth", "How far the background sits behind the screen.", kDepth3DFarCapVals, kDepth3DFarCapNames,
         kDepth3DFarCapCount, kDepth3DDefaultMaxFarUv},
        {Depth3DSliderId::Smoothing, "Smoothness", "Higher calms flicker but reacts slower to cuts.", kDepth3DSmoothVals, kDepth3DSmoothNames,
         kDepth3DSmoothCount, kDepth3DDefaultSmoothing},
        {Depth3DSliderId::EdgeSoftness, "Edge softness", "Softens object outlines to hide doubled edges.", kDepth3DEdgeGuardVals, kDepth3DEdgeGuardNames,
         kDepth3DEdgeGuardCount, kDepth3DDefaultEdgeGuard},
    };
    const int clamped = std::clamp(idx, 0, kDepth3DSliderCount - 1);
    return kSpecs[clamped];
}

inline int depth3dNearestStepIndex(float val, const float* vals, int count) {
    int best = 0;
    float bestDist = std::fabs(val - vals[0]);
    for (int i = 1; i < count; ++i) {
        const float d = std::fabs(val - vals[i]);
        if (d < bestDist) {
            bestDist = d;
            best = i;
        }
    }
    return best;
}

inline float depth3dSliderGetValue(const Depth3DParams& p, int idx) {
    switch (static_cast<Depth3DSliderId>(std::clamp(idx, 0, kDepth3DSliderCount - 1))) {
        case Depth3DSliderId::Strength: return p.strength;
        case Depth3DSliderId::ScreenPlane: return p.zeroPlane;
        case Depth3DSliderId::PopOutLimit: return p.maxNearUv;
        case Depth3DSliderId::BackgroundLimit: return p.maxFarUv;
        case Depth3DSliderId::Smoothing: return p.smoothing;
        case Depth3DSliderId::EdgeSoftness: return p.edgeGuard;
        default: return p.strength;
    }
}

inline void depth3dSliderSetValue(Depth3DParams& p, int idx, float val) {
    switch (static_cast<Depth3DSliderId>(std::clamp(idx, 0, kDepth3DSliderCount - 1))) {
        case Depth3DSliderId::Strength: p.strength = val; break;
        case Depth3DSliderId::ScreenPlane: p.zeroPlane = val; break;
        case Depth3DSliderId::PopOutLimit: p.maxNearUv = val; break;
        case Depth3DSliderId::BackgroundLimit: p.maxFarUv = val; break;
        case Depth3DSliderId::Smoothing: p.smoothing = val; break;
        case Depth3DSliderId::EdgeSoftness: p.edgeGuard = val; break;
        default: break;
    }
}

inline int depth3dSliderStepForParams(const Depth3DParams& p, int idx) {
    const Depth3DSliderSpec& s = depth3dSliderSpec(idx);
    return depth3dNearestStepIndex(depth3dSliderGetValue(p, idx), s.values, s.count);
}

inline int depth3dSliderStepFromFraction(int idx, float frac01) {
    const Depth3DSliderSpec& s = depth3dSliderSpec(idx);
    if (s.count <= 1) return 0;
    const float f = std::clamp(frac01, 0.0f, 1.0f);
    return std::clamp(static_cast<int>(std::lround(f * static_cast<float>(s.count - 1))), 0, s.count - 1);
}

inline float depth3dSliderFractionForStep(int idx, int step) {
    const Depth3DSliderSpec& s = depth3dSliderSpec(idx);
    if (s.count <= 1) return 0.0f;
    return static_cast<float>(std::clamp(step, 0, s.count - 1)) / static_cast<float>(s.count - 1);
}

inline std::string depth3dSliderFormatValue(const Depth3DParams& p, int idx) {
    char buf[32];
    switch (static_cast<Depth3DSliderId>(std::clamp(idx, 0, kDepth3DSliderCount - 1))) {
        case Depth3DSliderId::Strength:
            std::snprintf(buf, sizeof(buf), "%.2f", static_cast<double>(p.strength));
            return buf;
        case Depth3DSliderId::ScreenPlane: {
            const int frontPct = static_cast<int>(std::lround((1.0f - p.zeroPlane) * 100.0f));
            std::snprintf(buf, sizeof(buf), "%d%% front", frontPct);
            return buf;
        }
        case Depth3DSliderId::PopOutLimit:
            std::snprintf(buf, sizeof(buf), "%.2f%%", static_cast<double>(p.maxNearUv * 100.0f));
            return buf;
        case Depth3DSliderId::BackgroundLimit:
            std::snprintf(buf, sizeof(buf), "%.2f%%", static_cast<double>(p.maxFarUv * 100.0f));
            return buf;
        case Depth3DSliderId::Smoothing: {
            const Depth3DSliderSpec& s = depth3dSliderSpec(idx);
            return s.names[depth3dNearestStepIndex(p.smoothing, s.values, s.count)];
        }
        case Depth3DSliderId::EdgeSoftness: {
            const Depth3DSliderSpec& s = depth3dSliderSpec(idx);
            return s.names[depth3dNearestStepIndex(p.edgeGuard, s.values, s.count)];
        }
        default:
            return std::string();
    }
}

// ---------------------------------------------------------------------------
// Pure layout & hit-test geometry for the dock 3D settings panel and pill gear.
// Coordinates are panel-local metres.
// ---------------------------------------------------------------------------
struct Depth3DTuningRect {
    float cx = 0.0f;
    float cy = 0.0f;
    float hw = 0.0f;
    float hh = 0.0f;
    bool contains(float x, float y, float padX = 0.0f, float padY = 0.0f) const {
        return std::fabs(x - cx) <= hw + padX && std::fabs(y - cy) <= hh + padY;
    }
};

struct Depth3DTuningSliderGeom {
    Depth3DTuningRect card;
    float trackX0 = 0.0f;
    float trackX1 = 0.0f;
    float trackY = 0.0f;
    float labelY = 0.0f;
    float textX0 = 0.0f;
    float textX1 = 0.0f;
    float explanationTopY = 0.0f;
};

struct Depth3DTuningLayout {
    Depth3DTuningRect panel;
    Depth3DTuningSliderGeom sliders[kDepth3DSliderCount];
    Depth3DTuningRect resetBtn;
    Depth3DTuningRect closeBtn;
    float titleY = 0.0f;
    float hintY = 0.0f;
    float badgeY = 0.0f;
    float roomY = 0.0f;  // height + gap reserved above the anchor edge
};

struct Depth3DTuningHit {
    bool onPanel = false;
    int slider = -1;       // 0..kDepth3DSliderCount-1 when hovering a slider card
    int step = -1;         // discrete step under the laser on that slider
    float frac = 0.0f;     // clamped 0..1 position along that slider's track
    bool onReset = false;
    bool onClose = false;
};

struct Depth3DPillHit { bool body = false; bool gear = false; };
inline Depth3DPillHit depth3dHitTestPill(float x, float y, float cx, float cy, float hw, float hh) {
    Depth3DPillHit hit{};
    if (std::fabs(y - cy) > hh + 0.010f || std::fabs(x - cx) > hw + 0.010f) return hit;
    // The gear gets a generous 5 cm target at the right edge; the remaining pill body toggles 3D.
    const float gearCx = cx + hw - 0.034f;
    hit.gear = std::fabs(x - gearCx) <= 0.030f;
    hit.body = !hit.gear;
    return hit;
}

inline bool depth3dPanelShouldClose(bool requestedOpen, bool dockVisible, bool eligible, bool sameMedia = true) {
    return requestedOpen && (!dockVisible || !eligible || !sameMedia);
}

// Three compact rows: title + value line, up to two caption lines, the track (owner: no dead space).
inline constexpr float kDepth3DTuningPanelH = 0.500f;
inline constexpr float kDepth3DTuningHoverKnobHalfH = 0.0175f;

// Panel height for a Text Size: the compact minimum above, taller only when a card's title, two caption lines
// and the slider (with its hover knob) need it. bodyH / captionH are the UI body and caption line heights.
inline float depth3dTuningPanelHeight(float textScale, float bodyH, float captionH) {
    const float rowNeed = 0.024f + 0.020f + std::max(0.027f, 0.5f * bodyH * textScale) + 2.0f * captionH * textScale +
                          kDepth3DTuningHoverKnobHalfH + 0.002f;
    return std::max(kDepth3DTuningPanelH, 0.090f + 0.020f + 2.0f * 0.008f + 3.0f * rowNeed);
}

// `anchorBottomY` is the bottom edge where the panel sits:
//   dockTop + gapY                    (when the filmstrip is hidden)
//   dockTop + stripRoomY              (when the filmstrip is visible; stacks above it)
inline Depth3DTuningLayout depth3dComputeTuningLayout(float anchorBottomY, float dockHalfW, float gapY,
                                                      float panelH = kDepth3DTuningPanelH) {
    Depth3DTuningLayout out{};
    constexpr float kPadX = 0.025f;
    constexpr float kHeaderH = 0.090f;
    constexpr float kBottomPad = 0.020f;
    constexpr float kRowGap = 0.008f;
    constexpr float kColGap = 0.020f;
    constexpr float kResetW = 0.160f;
    constexpr int kRows = kDepth3DSliderCount / 2;
    const float kRowH = (panelH - kHeaderH - kBottomPad - (kRows - 1) * kRowGap) / kRows;
    const float panelHh = 0.5f * panelH;
    const float panelCy = anchorBottomY + panelHh;
    out.panel = {0.0f, panelCy, dockHalfW, panelHh};
    out.roomY = panelH + gapY;

    const float innerL = -dockHalfW + kPadX;
    const float innerR = dockHalfW - kPadX;
    out.titleY = panelCy + panelH * 0.5f - 0.034f;
    out.hintY = out.titleY - 0.036f;
    out.resetBtn = {innerR - 0.5f * (kResetW + 0.120f), out.titleY, 0.5f * kResetW, 0.025f};
    out.closeBtn = {innerR - 0.024f, out.titleY, 0.022f, 0.022f};
    out.badgeY = out.hintY;

    const float slidersR = innerR;
    const float gridW = std::max(0.1f, slidersR - innerL);
    const float colW = (gridW - kColGap) / 2.0f;
    const float cardHw = 0.5f * colW;
    const float cardHh = 0.5f * kRowH;
    const float firstRowCy = panelCy + panelHh - kHeaderH - cardHh;

    for (int i = 0; i < kDepth3DSliderCount; ++i) {
        const int row = i / 2;
        const int col = i % 2;
        const float cx = innerL + cardHw + static_cast<float>(col) * (colW + kColGap);
        const float cy = firstRowCy - static_cast<float>(row) * (kRowH + kRowGap);
        Depth3DTuningSliderGeom& g = out.sliders[i];
        g.card = {cx, cy, cardHw, cardHh};
        g.labelY = cy + cardHh - 0.024f;
        g.explanationTopY = g.labelY - 0.027f;  // clears half a title line up to 175 % Text Size
        g.trackY = cy - cardHh + 0.020f;
        g.trackX0 = cx - cardHw + 0.045f;
        g.trackX1 = cx + cardHw - 0.045f;
        g.textX0 = cx - cardHw + 0.022f;
        g.textX1 = cx + cardHw - 0.022f;
    }
    return out;
}

// The shared copy is a sentence with single spaces. Wrap it at measured word boundaries.
template <typename MeasureWidth>
std::vector<std::string> depth3dWrapTuningExplanation(const std::string& text, float maxWidth,
                                                     MeasureWidth measureWidth) {
    if (measureWidth(text) <= maxWidth) return {text};

    std::vector<std::string> lines;
    std::size_t start = 0;
    std::size_t end = 0;
    while (end < text.size()) {
        const std::size_t nextEnd = std::min(text.find(' ', end + 1), text.size());
        if (end > start && measureWidth(text.substr(start, nextEnd - start)) > maxWidth) {
            lines.push_back(text.substr(start, end - start));
            start = end + 1;
        }
        end = nextEnd;
    }
    lines.push_back(text.substr(start));
    return lines;
}

inline int depth3dTuningDragStep(const Depth3DTuningLayout& layout, int sliderIdx, float hx, float* fracOut = nullptr) {
    if (sliderIdx < 0 || sliderIdx >= kDepth3DSliderCount) return -1;
    const Depth3DTuningSliderGeom& g = layout.sliders[sliderIdx];
    const float span = std::max(g.trackX1 - g.trackX0, 1e-4f);
    const float frac = std::clamp((hx - g.trackX0) / span, 0.0f, 1.0f);
    if (fracOut != nullptr) *fracOut = frac;
    return depth3dSliderStepFromFraction(sliderIdx, frac);
}

inline Depth3DTuningHit depth3dHitTestTuning(const Depth3DTuningLayout& layout, float hx, float hy) {
    Depth3DTuningHit hit{};
    if (!layout.panel.contains(hx, hy, 0.008f, 0.008f)) return hit;
    hit.onPanel = true;
    if (layout.resetBtn.contains(hx, hy, 0.008f, 0.008f)) {
        hit.onReset = true;
        return hit;
    }
    if (layout.closeBtn.contains(hx, hy, 0.008f, 0.008f)) {
        hit.onClose = true;
        return hit;
    }
    for (int i = 0; i < kDepth3DSliderCount; ++i) {
        if (layout.sliders[i].card.contains(hx, hy, 0.006f, 0.006f)) {
            hit.slider = i;
            hit.step = depth3dTuningDragStep(layout, i, hx, &hit.frac);
            return hit;
        }
    }
    return hit;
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
    HdrInfo hdr;  // HDR tags (docs/HDR_TO_SDR.md); default none: never converted
    float hdrGain = 1.0f;  // the brightness setting (1 = normal); stamped by the app
    double pts = 0.0;
    uint64_t serial = 0;
};

// The software 2D-to-3D input: one pass from NV12 to the model's 512x288 planar RGB float [0, 1]
// plus the luma buffer for scene-cut detection. HDR frames (hdr.active()) go through the conversion
// curves per model pixel at hdrGain, so the model sees the picture the screen shows
// (docs/HDR_TO_SDR.md); SDR frames are untouched. Defined only with PIXELVR_HAVE_NCNN_DEPTH.
bool nv12ToModelInput(const Nv12Frame& frame, ncnn::Mat& in, std::vector<float>& luma);

// Output of Depth3DWorker: a normalized, comfort-shaped depth map ready for direct
// R16_UNORM / R8_UNORM GPU upload (0 = far, 65535 = near). 512x288 for video; about
// four times the pixels, in the picture's own shape, for a still.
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

// One picture for the still path. The pixels are shared with the decoded picture (no copy on the frame thread).
struct Depth3DStillInput {
    std::shared_ptr<const std::vector<uint8_t>> rgba;  // tightly packed RGBA8, width * height * 4
    int width = 0;
    int height = 0;
    uint64_t id = 0;  // comes back as DepthMap::serial
};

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
    bool submitNv12(std::shared_ptr<const Nv12Frame> frame);
    bool submitNv12(Nv12Frame frame) { return submitNv12(std::make_shared<const Nv12Frame>(std::move(frame))); }
    // Non-blocking take of the newest completed depth map.
    bool take(DepthMap& result);
    // Reset temporal smoothing & percentile range (e.g. on seek or clip change).
    void reset();
    // Still pictures (media/depth3d_still.hpp): one job at a time plus one waiting; a new one replaces the
    // waiting one. Video frames go first: a still is worked on in steps between them. Nothing runs once the
    // map is made. dropStills() forgets both, and a map that was not taken yet. When the model could not be
    // loaded (modelError() without modelReady()) pictures are let go at once: no map, not busy.
    void submitStill(Depth3DStillInput input);
    bool takeStill(DepthMap& result);
    void dropStills();
    bool stillBusy() const;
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
        std::shared_ptr<const Nv12Frame> nv12;  // shared with the App (a held frame may be sent again)
        uint64_t serial = 0;
        uint64_t resetEpoch = 0;
    };

    void run();
    void setModelError(std::string error);
    void failLoad(const std::string& error);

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
    uint64_t resultEpoch_ = 0;
    // Stills, all under mutex_.
    Depth3DStillInput stillInput_;
    bool stillPending_ = false;
    bool stillActive_ = false;       // the worker holds one between its steps
    bool stillsRefused_ = false;     // the model could not be loaded
    uint64_t stillEpoch_ = 0;        // changed by dropStills()
    std::vector<DepthMap> stillResults_;
    std::string modelError_;
    std::thread thread_;
};

} // namespace pixelvr
