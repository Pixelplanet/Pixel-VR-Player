#include <unistd.h>
#include "app/app.hpp"
#include "app/bundled_ffmpeg.hpp"
#include "app/vault_manager.hpp"
#include "util/logging.hpp"
#include "xr/vr_app_manifest.hpp"
#include "xr/openxr_headers.hpp"
#include "xr/xr_result.hpp"

#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef PIXELVR_HAVE_MEDIA
#include "media/media_engine.hpp"
#ifdef PIXELVR_ENABLE_DEPTH3D
#include "media/depth3d.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
}
#endif

namespace {

pixelvr::App* g_app = nullptr;

void on_signal(int) {
    if (g_app != nullptr) {
        g_app->requestExit();
    }
}

// Name of an XrResult for the xrext report. With a live instance the runtime
// names the result (xrResultToString); without one (loader-level failures,
// e.g. no active runtime at all) a table covers the codes the loader itself
// returns, falling back to the numeric value.
const char* xrResultName(XrInstance instance, XrResult result, char* buffer) {
    if (instance != XR_NULL_HANDLE) {
        return pixelvr::xr_result_string(instance, result, buffer);
    }
    switch (result) {
        case XR_SUCCESS: return "XR_SUCCESS";
        case XR_TIMEOUT_EXPIRED: return "XR_TIMEOUT_EXPIRED";
        case XR_SESSION_LOSS_PENDING: return "XR_SESSION_LOSS_PENDING";
        case XR_EVENT_UNAVAILABLE: return "XR_EVENT_UNAVAILABLE";
        case XR_SPACE_BOUNDS_UNAVAILABLE: return "XR_SPACE_BOUNDS_UNAVAILABLE";
        case XR_SESSION_NOT_FOCUSED: return "XR_SESSION_NOT_FOCUSED";
        case XR_FRAME_DISCARDED: return "XR_FRAME_DISCARDED";
        case XR_ERROR_VALIDATION_FAILURE: return "XR_ERROR_VALIDATION_FAILURE";
        case XR_ERROR_RUNTIME_FAILURE: return "XR_ERROR_RUNTIME_FAILURE";
        case XR_ERROR_OUT_OF_MEMORY: return "XR_ERROR_OUT_OF_MEMORY";
        case XR_ERROR_API_VERSION_UNSUPPORTED: return "XR_ERROR_API_VERSION_UNSUPPORTED";
        case XR_ERROR_INITIALIZATION_FAILED: return "XR_ERROR_INITIALIZATION_FAILED";
        case XR_ERROR_FUNCTION_UNSUPPORTED: return "XR_ERROR_FUNCTION_UNSUPPORTED";
        case XR_ERROR_FEATURE_UNSUPPORTED: return "XR_ERROR_FEATURE_UNSUPPORTED";
        case XR_ERROR_EXTENSION_NOT_PRESENT: return "XR_ERROR_EXTENSION_NOT_PRESENT";
        case XR_ERROR_LIMIT_REACHED: return "XR_ERROR_LIMIT_REACHED";
        case XR_ERROR_SIZE_INSUFFICIENT: return "XR_ERROR_SIZE_INSUFFICIENT";
        case XR_ERROR_HANDLE_INVALID: return "XR_ERROR_HANDLE_INVALID";
        case XR_ERROR_INSTANCE_LOST: return "XR_ERROR_INSTANCE_LOST";
        case XR_ERROR_SESSION_RUNNING: return "XR_ERROR_SESSION_RUNNING";
        case XR_ERROR_SESSION_NOT_RUNNING: return "XR_ERROR_SESSION_NOT_RUNNING";
        case XR_ERROR_SESSION_LOST: return "XR_ERROR_SESSION_LOST";
        case XR_ERROR_SYSTEM_INVALID: return "XR_ERROR_SYSTEM_INVALID";
        case XR_ERROR_PATH_INVALID: return "XR_ERROR_PATH_INVALID";
        case XR_ERROR_PATH_COUNT_EXCEEDED: return "XR_ERROR_PATH_COUNT_EXCEEDED";
        case XR_ERROR_PATH_FORMAT_INVALID: return "XR_ERROR_PATH_FORMAT_INVALID";
        case XR_ERROR_PATH_UNSUPPORTED: return "XR_ERROR_PATH_UNSUPPORTED";
        case XR_ERROR_LAYER_INVALID: return "XR_ERROR_LAYER_INVALID";
        case XR_ERROR_LAYER_LIMIT_EXCEEDED: return "XR_ERROR_LAYER_LIMIT_EXCEEDED";
        case XR_ERROR_SWAPCHAIN_RECT_INVALID: return "XR_ERROR_SWAPCHAIN_RECT_INVALID";
        case XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED: return "XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED";
        case XR_ERROR_ACTION_TYPE_MISMATCH: return "XR_ERROR_ACTION_TYPE_MISMATCH";
        case XR_ERROR_SESSION_NOT_READY: return "XR_ERROR_SESSION_NOT_READY";
        case XR_ERROR_SESSION_NOT_STOPPING: return "XR_ERROR_SESSION_NOT_STOPPING";
        case XR_ERROR_TIME_INVALID: return "XR_ERROR_TIME_INVALID";
        case XR_ERROR_REFERENCE_SPACE_UNSUPPORTED: return "XR_ERROR_REFERENCE_SPACE_UNSUPPORTED";
        case XR_ERROR_FILE_ACCESS_ERROR: return "XR_ERROR_FILE_ACCESS_ERROR";
        case XR_ERROR_FILE_CONTENTS_INVALID: return "XR_ERROR_FILE_CONTENTS_INVALID";
        case XR_ERROR_FORM_FACTOR_UNSUPPORTED: return "XR_ERROR_FORM_FACTOR_UNSUPPORTED";
        case XR_ERROR_FORM_FACTOR_UNAVAILABLE: return "XR_ERROR_FORM_FACTOR_UNAVAILABLE";
        case XR_ERROR_API_LAYER_NOT_PRESENT: return "XR_ERROR_API_LAYER_NOT_PRESENT";
        case XR_ERROR_CALL_ORDER_INVALID: return "XR_ERROR_CALL_ORDER_INVALID";
        case XR_ERROR_GRAPHICS_DEVICE_INVALID: return "XR_ERROR_GRAPHICS_DEVICE_INVALID";
        case XR_ERROR_POSE_INVALID: return "XR_ERROR_POSE_INVALID";
        case XR_ERROR_INDEX_OUT_OF_RANGE: return "XR_ERROR_INDEX_OUT_OF_RANGE";
        case XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED: return "XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED";
        case XR_ERROR_ENVIRONMENT_BLEND_MODE_UNSUPPORTED: return "XR_ERROR_ENVIRONMENT_BLEND_MODE_UNSUPPORTED";
        case XR_ERROR_NAME_DUPLICATED: return "XR_ERROR_NAME_DUPLICATED";
        case XR_ERROR_NAME_INVALID: return "XR_ERROR_NAME_INVALID";
        case XR_ERROR_ACTIONSET_NOT_ATTACHED: return "XR_ERROR_ACTIONSET_NOT_ATTACHED";
        case XR_ERROR_ACTIONSETS_ALREADY_ATTACHED: return "XR_ERROR_ACTIONSETS_ALREADY_ATTACHED";
        case XR_ERROR_LOCALIZED_NAME_DUPLICATED: return "XR_ERROR_LOCALIZED_NAME_DUPLICATED";
        case XR_ERROR_LOCALIZED_NAME_INVALID: return "XR_ERROR_LOCALIZED_NAME_INVALID";
        case XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING: return "XR_ERROR_GRAPHICS_REQUIREMENTS_CALL_MISSING";
        case XR_ERROR_RUNTIME_UNAVAILABLE: return "XR_ERROR_RUNTIME_UNAVAILABLE";
        default:
            std::snprintf(buffer, XR_MAX_RESULT_STRING_SIZE, "XrResult(%d)",
                          static_cast<int>(result));
            return buffer;
    }
}

// Name of an environment blend mode for the xrext report: "OPAQUE",
// "ADDITIVE", "ALPHA_BLEND", or the numeric value for anything unknown.
const char* blendModeName(XrEnvironmentBlendMode mode, char* buffer, std::size_t size) {
    switch (mode) {
        case XR_ENVIRONMENT_BLEND_MODE_OPAQUE: return "OPAQUE";
        case XR_ENVIRONMENT_BLEND_MODE_ADDITIVE: return "ADDITIVE";
        case XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND: return "ALPHA_BLEND";
        default:
            std::snprintf(buffer, size, "unknown value %d", static_cast<int>(mode));
            return buffer;
    }
}

// Destroys the OpenXR instance when the scope ends, so every return path of
// run_xrext releases it.
struct XrInstanceGuard {
    XrInstance handle = XR_NULL_HANDLE;
    XrInstanceGuard() = default;
    ~XrInstanceGuard() {
        if (handle != XR_NULL_HANDLE) xrDestroyInstance(handle);
    }
    XrInstanceGuard(const XrInstanceGuard&) = delete;
    XrInstanceGuard& operator=(const XrInstanceGuard&) = delete;
};

// Headless: lists the OpenXR runtime's instance extensions and reports what
// the runtime offers for passthrough — the environment blend modes of the
// primary stereo view, the passthrough-related extensions, and the stereo
// view sizes. No session, no swapchains, no rendering: a minimal instance
// without any graphics binding extension is enough to enumerate all of this.
//
// Every failure is logged with its XrResult name and the report continues
// where it can. Exit code 0 when the instance could be created, non-zero
// otherwise (e.g. no active OpenXR runtime). The instance is destroyed on
// every path. The last line of a run that got an instance is the verdict:
// "passthrough: possible (ALPHA_BLEND offered)" when the runtime offers the
// ALPHA_BLEND environment blend mode, else "passthrough: not offered by this
// runtime" (passthrough extensions, if any, are reported in their own lines).
int run_xrext() {
    char resultBuf[XR_MAX_RESULT_STRING_SIZE];

    // --- Instance extensions (no instance needed for this) ------------------
    uint32_t count = 0;
    XrResult res = xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
    if (XR_FAILED(res)) {
        PIXELVR_LOG_ERROR("xrext: xrEnumerateInstanceExtensionProperties failed: %s"
                          " (no active OpenXR runtime? Start SteamVR once, or point"
                          " XR_RUNTIME_JSON at the runtime's JSON)",
                          xrResultName(XR_NULL_HANDLE, res, resultBuf));
        return 1;
    }
    std::vector<XrExtensionProperties> props(count, {XR_TYPE_EXTENSION_PROPERTIES});
    res = xrEnumerateInstanceExtensionProperties(nullptr, count, &count, props.data());
    if (XR_FAILED(res)) {
        PIXELVR_LOG_ERROR("xrext: xrEnumerateInstanceExtensionProperties(2) failed: %s",
                          xrResultName(XR_NULL_HANDLE, res, resultBuf));
        return 1;
    }
    PIXELVR_LOG_INFO("xrext: %u extensions", count);
    for (const auto& p : props) {
        PIXELVR_LOG_INFO("xrext: %s v%u", p.extensionName, p.extensionVersion);
    }

    auto hasExt = [&](const char* name) {
        for (const auto& p : props) {
            if (std::strcmp(p.extensionName, name) == 0) return true;
        }
        return false;
    };

    // --- Passthrough-related extensions offered (public names only) ---------
    // XR_META_passthrough_* is matched by prefix so new Meta passthrough
    // extensions show up without a code change.
    PIXELVR_LOG_INFO("xrext: passthrough-related extensions:");
    for (const char* name : {"XR_FB_passthrough", "XR_HTC_passthrough",
                             "XR_EXT_composition_layer_inverted_alpha",
                             "XR_FB_composition_layer_alpha_blend"}) {
        PIXELVR_LOG_INFO("xrext:   %s: %s", name, hasExt(name) ? "yes" : "no");
    }
    static constexpr char kMetaPassthroughPrefix[] = "XR_META_passthrough_";
    bool anyMetaPassthrough = false;
    for (const auto& p : props) {
        if (std::strncmp(p.extensionName, kMetaPassthroughPrefix,
                         sizeof(kMetaPassthroughPrefix) - 1) == 0) {
            anyMetaPassthrough = true;
            PIXELVR_LOG_INFO("xrext:   %s: yes", p.extensionName);
        }
    }
    if (!anyMetaPassthrough) {
        PIXELVR_LOG_INFO("xrext:   XR_META_passthrough_*: no");
    }

    // --- Minimal instance: enumerating systems, views and blend modes needs
    // no extension, so none (in particular no graphics binding) is enabled. --
    XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strncpy(createInfo.applicationInfo.applicationName, "pixelvr-xrext",
                 XR_MAX_APPLICATION_NAME_SIZE - 1);
    createInfo.applicationInfo.applicationVersion = 1;
    std::strncpy(createInfo.applicationInfo.engineName, "PixelVR",
                 XR_MAX_ENGINE_NAME_SIZE - 1);
    createInfo.applicationInfo.engineVersion = 1;
    // SteamVR rejects a 1.1 apiVersion with XR_ERROR_INITIALIZATION_FAILED
    // (see XrContext::createInstanceAndSystem), so request 1.0.
    createInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    createInfo.enabledExtensionCount = 0;
    createInfo.enabledExtensionNames = nullptr;

    XrInstanceGuard instance;
    res = xrCreateInstance(&createInfo, &instance.handle);
    if (XR_FAILED(res)) {
        PIXELVR_LOG_ERROR("xrext: xrCreateInstance failed: %s"
                          " (no active OpenXR runtime? Start SteamVR once, or point"
                          " XR_RUNTIME_JSON at the runtime's JSON)",
                          xrResultName(XR_NULL_HANDLE, res, resultBuf));
        return 1;
    }

    // The verdict line, printed once at the end of every run that got an
    // instance. "not offered" only when the runtime actually reported its blend
    // modes; when it could not be asked (no HMD system, a failed enumeration)
    // the verdict is "unknown" and the exit code 2.
    bool blendModesKnown = false;
    bool alphaBlendOffered = false;
    auto printVerdict = [&]() {
        std::fprintf(stderr, "%s\n", !blendModesKnown   ? "passthrough: unknown (blend modes not reported)"
                                     : alphaBlendOffered ? "passthrough: possible (ALPHA_BLEND offered)"
                                                         : "passthrough: not offered by this runtime");
        return blendModesKnown ? 0 : 2;
    };

    XrInstanceProperties instanceProps{XR_TYPE_INSTANCE_PROPERTIES};
    res = xrGetInstanceProperties(instance.handle, &instanceProps);
    if (XR_FAILED(res)) {
        PIXELVR_LOG_ERROR("xrext: xrGetInstanceProperties failed: %s",
                          xrResultName(instance.handle, res, resultBuf));
    } else {
        PIXELVR_LOG_INFO("xrext: runtime: %s %u.%u.%u", instanceProps.runtimeName,
                         XR_VERSION_MAJOR(instanceProps.runtimeVersion),
                         XR_VERSION_MINOR(instanceProps.runtimeVersion),
                         XR_VERSION_PATCH(instanceProps.runtimeVersion));
    }

    // --- HMD system -----------------------------------------------------------
    XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    res = xrGetSystem(instance.handle, &systemInfo, &systemId);
    if (XR_FAILED(res)) {
        PIXELVR_LOG_ERROR("xrext: xrGetSystem (head-mounted display) failed: %s",
                          xrResultName(instance.handle, res, resultBuf));
        return printVerdict();  // (unknown: there is no HMD system to ask)
    }

    XrSystemProperties systemProps{XR_TYPE_SYSTEM_PROPERTIES};
    res = xrGetSystemProperties(instance.handle, systemId, &systemProps);
    if (XR_FAILED(res)) {
        PIXELVR_LOG_ERROR("xrext: xrGetSystemProperties failed: %s",
                          xrResultName(instance.handle, res, resultBuf));
    } else {
        PIXELVR_LOG_INFO("xrext: system: %s (vendor id 0x%04X)", systemProps.systemName,
                         systemProps.vendorId);
    }

    // --- View configuration views for primary stereo (recommended size) ------
    uint32_t viewCount = 0;
    res = xrEnumerateViewConfigurationViews(instance.handle, systemId,
                                            XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                            0, &viewCount, nullptr);
    if (XR_FAILED(res)) {
        PIXELVR_LOG_ERROR("xrext: xrEnumerateViewConfigurationViews failed: %s",
                          xrResultName(instance.handle, res, resultBuf));
    } else {
        std::vector<XrViewConfigurationView> views(viewCount,
                                                   {XR_TYPE_VIEW_CONFIGURATION_VIEW});
        res = xrEnumerateViewConfigurationViews(instance.handle, systemId,
                                                XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                viewCount, &viewCount, views.data());
        if (XR_FAILED(res)) {
            PIXELVR_LOG_ERROR("xrext: xrEnumerateViewConfigurationViews(2) failed: %s",
                              xrResultName(instance.handle, res, resultBuf));
        } else {
            for (uint32_t i = 0; i < viewCount; ++i) {
                PIXELVR_LOG_INFO("xrext: view %u: recommended %ux%u, max %ux%u", i,
                                 views[i].recommendedImageRectWidth,
                                 views[i].recommendedImageRectHeight,
                                 views[i].maxImageRectWidth, views[i].maxImageRectHeight);
            }
        }
    }

    // --- Environment blend modes for primary stereo ---------------------------
    uint32_t blendCount = 0;
    res = xrEnumerateEnvironmentBlendModes(instance.handle, systemId,
                                           XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                           0, &blendCount, nullptr);
    if (XR_FAILED(res)) {
        PIXELVR_LOG_ERROR("xrext: xrEnumerateEnvironmentBlendModes failed: %s",
                          xrResultName(instance.handle, res, resultBuf));
    } else {
        std::vector<XrEnvironmentBlendMode> modes(blendCount);
        res = xrEnumerateEnvironmentBlendModes(instance.handle, systemId,
                                               XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                               blendCount, &blendCount, modes.data());
        if (XR_FAILED(res)) {
            PIXELVR_LOG_ERROR("xrext: xrEnumerateEnvironmentBlendModes(2) failed: %s",
                              xrResultName(instance.handle, res, resultBuf));
        } else {
            blendModesKnown = true;
            for (uint32_t i = 0; i < blendCount; ++i) {
                char nameBuf[32];
                PIXELVR_LOG_INFO("xrext: environment blend mode: %s",
                                 blendModeName(modes[i], nameBuf, sizeof(nameBuf)));
                if (modes[i] == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) {
                    alphaBlendOffered = true;
                }
            }
        }
    }

    return printVerdict();
}

#ifdef PIXELVR_HAVE_MEDIA
// Writes a subtitle picture as a .ppm (laid over mid grey, so white letters and their dark outline both
// show) for looking at what was drawn. `covered` gets the number of pixels that are not transparent.
bool dumpSubtitlePicture(const pixelvr::MediaEngine::SubtitlePicture& pic, const std::string& file, size_t& covered) {
    covered = 0;
    const size_t n = static_cast<size_t>(pic.w) * pic.h;
    std::vector<std::uint8_t> rgb(n * 3);
    for (size_t i = 0; i < n && i * 4 + 3 < pic.rgba.size(); ++i) {
        const unsigned a = pic.rgba[i * 4 + 3];
        if (a > 0) ++covered;
        for (int c = 0; c < 3; ++c) rgb[i * 3 + c] = static_cast<std::uint8_t>((pic.rgba[i * 4 + c] * a + 128u * (255 - a)) / 255);
    }
    if (file.empty()) return true;
    std::FILE* f = std::fopen(file.c_str(), "wb");
    if (f == nullptr) return false;
    std::fprintf(f, "P6\n%d %d\n255\n", pic.w, pic.h);
    const bool ok = std::fwrite(rgb.data(), 1, rgb.size(), f) == rgb.size();
    std::fclose(f);
    return ok;
}

// A DRM fourcc as text ("NV12", "P010"), for the log.
std::string fourccText(std::uint32_t fourcc) {
    std::string s(4, '?');
    for (int i = 0; i < 4; ++i) {
        const char c = static_cast<char>((fourcc >> (8 * i)) & 0xFF);
        if (c >= 0x20 && c < 0x7F) s[static_cast<std::size_t>(i)] = c;
    }
    return s;
}

// Gives back a zero-copy frame the probe has looked at, the way the renderer does once it is done
// with one: the dma-buf fd is ours to close, and dropping keepAlive lets the decoder reuse the capture
// buffer (fd -1 too: latestDrmFrame closes a handle it finds still set).
void releaseDrmFrame(pixelvr::DrmVideoFrame& drm) {
    if (drm.fd >= 0) ::close(drm.fd);
    drm.fd = -1;
    drm.keepAlive.reset();
}

// Headless decode probe: opens the media (including smb:// streams) and samples
// a few decoded frames, reporting chroma statistics (copy path) or the dma-buf's
// format (zero-copy path). Runs without OpenXR so the decode/streaming path can
// be verified on-device without the headset.
// PIXELVR_PROBE_SECONDS=<n>: then plays n seconds and compares the frames
// delivered against the file's frame rate (hardware vs software throughput).
int run_probe(const std::string& path) {
    pixelvr::MediaEngine media;
    if (!media.open(path)) {
        PIXELVR_LOG_ERROR("probe: open failed: %s", path.c_str());
        return 1;
    }
    PIXELVR_LOG_INFO("probe: opened %s  %dx%d  %.1fs", path.c_str(), media.width(),
                     media.height(), media.duration());
    PIXELVR_LOG_INFO("probe: codec %s, file %.3f fps", media.codecName().c_str(), media.frameRate());
    // PIXELVR_PROBE_SEEK=<seconds>: jump there first (as a resumed film does).
    if (const char* seekEnv = std::getenv("PIXELVR_PROBE_SEEK")) media.seek(std::atof(seekEnv));
    pixelvr::VideoFrame frame;
    pixelvr::DrmVideoFrame drmFrame;
    int got = 0;
    for (int i = 0; i < 600 && got < 5; ++i) {
        // (The engine asks before a seek or a decoder change; the probe holds no frame by then.)
        if (media.needsFrameRelease()) media.confirmFrameRelease();
        if (media.drmActive()) {
            if (media.latestDrmFrame(drmFrame) && drmFrame.fd >= 0) {
                ++got;
                PIXELVR_LOG_INFO(
                    "probe: frame %d  dma-buf %s mod=0x%llx  %dx%d pitch=%d/%d offset=%d/%d crop=%d,%d,%d,%d "
                    "%lld bytes  cs=%d range=%d",
                    got, fourccText(drmFrame.fourcc).c_str(), static_cast<unsigned long long>(drmFrame.modifier),
                    drmFrame.width, drmFrame.height, drmFrame.pitch[0], drmFrame.pitch[1], drmFrame.offset[0],
                    drmFrame.offset[1], drmFrame.crop[0], drmFrame.crop[1], drmFrame.crop[2], drmFrame.crop[3],
                    static_cast<long long>(drmFrame.size), drmFrame.colorspace, static_cast<int>(drmFrame.fullRange));
            }
            releaseDrmFrame(drmFrame);
        } else if (media.latestFrame(frame) && !frame.uv.empty()) {
            unsigned long sum = 0;
            unsigned mn = 255, mx = 0;
            std::size_t near0 = 0;
            for (std::uint8_t b : frame.uv) {
                sum += b;
                if (b < mn) mn = b;
                if (b > mx) mx = b;
                if (b < 8) ++near0;
            }
            ++got;
            PIXELVR_LOG_INFO(
                "probe: frame %d  %dx%d cs=%d range=%d  chroma min/max/mean=%u/%u/"
                "%.1f near0=%.2f",
                got, frame.width, frame.height, frame.colorspace,
                static_cast<int>(frame.fullRange), mn, mx,
                static_cast<double>(sum) / frame.uv.size(),
                static_cast<double>(near0) / frame.uv.size());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    // Throughput: frames taken as the screen would take them (polled far more often than a frame lasts),
    // the decoder's own count, and how far the picture moved on, against the time that passed.
    if (const char* secEnv = std::getenv("PIXELVR_PROBE_SECONDS"); secEnv != nullptr && std::atof(secEnv) > 0.0) {
        const double want = std::atof(secEnv);
        const std::uint64_t decoded0 = media.decodedFrames();
        const std::uint64_t late0 = media.lateFrames();
        const std::uint64_t waits0 = media.clockWaits();
        std::uint64_t shown = 0;
        double firstPts = -1.0, lastPts = -1.0;
        const auto t0 = std::chrono::steady_clock::now();
        double elapsed = 0.0;
        while (elapsed < want && !media.eof() && !media.decoderFailed()) {
            if (media.needsFrameRelease()) media.confirmFrameRelease();
            bool fresh = false;
            double pts = 0.0;
            if (media.drmActive()) {
                if (media.latestDrmFrame(drmFrame) && drmFrame.fd >= 0) {
                    fresh = true;
                    pts = drmFrame.pts;
                }
                releaseDrmFrame(drmFrame);
            } else if (media.latestFrame(frame)) {
                fresh = true;
                pts = frame.pts;
            }
            if (fresh) {
                ++shown;
                if (firstPts < 0.0) firstPts = pts;
                lastPts = pts;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        }
        const double secs = std::max(elapsed, 1e-3);
        const std::uint64_t decoded = media.decodedFrames() - decoded0;
        const double fileFps = media.frameRate();
        const double shownFps = static_cast<double>(shown) / secs;
        PIXELVR_LOG_INFO("probe: %.1f s with %s: %llu frames shown = %.2f fps (file %.3f fps: %.0f %%), "
                         "%llu decoded = %.2f fps, %llu late, %llu clock waits, picture moved %.2f s%s",
                         elapsed, media.codecName().c_str(), static_cast<unsigned long long>(shown), shownFps, fileFps,
                         fileFps > 0.0 ? 100.0 * shownFps / fileFps : 0.0, static_cast<unsigned long long>(decoded),
                         static_cast<double>(decoded) / secs,
                         static_cast<unsigned long long>(media.lateFrames() - late0),
                         static_cast<unsigned long long>(media.clockWaits() - waits0),
                         lastPts >= firstPts && firstPts >= 0.0 ? lastPts - firstPts : 0.0,
                         media.eof() ? " (end of file)" : media.decoderFailed() ? " (decoder gave up)" : "");
        if (media.decoderFailed()) PIXELVR_LOG_WARN("probe: %s", media.lastError().c_str());
    }
    // Subtitle files outside the file (next to a video on a network share): read here at once, the way
    // the player's worker does after the start. PIXELVR_PROBE_SUB_URL=<http address>: one more, fetched
    // like a media server's external subtitle (PIXELVR_PROBE_SUB_CODEC: its format, srt when not given).
    {
        std::vector<pixelvr::SubtitleSource> extra = pixelvr::subsources::findNextTo(path);
        if (const char* url = std::getenv("PIXELVR_PROBE_SUB_URL")) {
            pixelvr::ServerSubtitle s;
            s.id = 1;
            s.url = url;
            const char* codec = std::getenv("PIXELVR_PROBE_SUB_CODEC");
            s.codec = codec ? codec : "srt";
            for (auto& f : pixelvr::subsources::fetchFromServer({s}, 1)) extra.push_back(std::move(f));
        }
        for (const auto& s : extra) {
            pixelvr::MediaEngine::StreamInfo info;
            info.label = s.label;
            info.language = s.language;
            info.flags = s.flags;
            const int index = media.addSubtitleData(info, s.fileName, s.data);
            PIXELVR_LOG_INFO("probe: subtitle file from outside: %zu bytes -> track %d", s.data ? s.data->size() : 0, index);
        }
    }
    // Subtitles: every track, and the first line each usable one shows within the first seconds.
    for (const auto& st : media.subtitleStreams()) {
        PIXELVR_LOG_INFO("probe: subtitle track %d  [%s] %s%s", st.index, st.language.c_str(), st.label.c_str(),
                         st.usable ? "" : "  (not usable)");
        if (!st.usable) continue;
        media.setSubtitleStream(st.index);
        // PIXELVR_PROBE_SUB_AT=<seconds>: look there instead of at the start (films start without lines).
        const char* atEnv = std::getenv("PIXELVR_PROBE_SUB_AT");
        const double base = atEnv ? std::atof(atEnv) : 0.0;
        // PIXELVR_PROBE_SUB_FRAME=<width>x<height>: the visible picture text subtitles are laid out in.
        int frameW = 0, frameH = 0;
        if (const char* fr = std::getenv("PIXELVR_PROBE_SUB_FRAME"); fr && std::sscanf(fr, "%dx%d", &frameW, &frameH) == 2) {
            media.setSubtitleFrame(frameW, frameH);
        }
        // PIXELVR_PROBE_SUB_DUMP=<folder>: every picture found below is written there as a .ppm.
        const char* dumpDir = std::getenv("PIXELVR_PROBE_SUB_DUMP");
        media.seek(base);
        // Let it play for a few seconds (frames are taken and dropped), then ask for some moments.
        pixelvr::DrmVideoFrame drm;
        for (int i = 0; i < 280; ++i) {
            media.latestFrame(frame);
            if (media.latestDrmFrame(drm) && drm.fd >= 0) {
                ::close(drm.fd);
                drm.fd = -1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        // (0.0: what began before the seek target and is still on there)
        for (double off : {0.0, 1.7, 2.5, 3.5, 4.5, 5.5, 6.5}) {
            const double t = base + off;
            std::string text;
            media.subtitleAt(t, text, true);
            if (const auto pic = media.subtitlePictureAt(t, true)) {
                // A text track drawn by libass gives both: the picture's size and place, and the plain words.
                std::string what = "picture " + std::to_string(pic->w) + "x" + std::to_string(pic->h) + " at " +
                                   std::to_string(pic->x) + "," + std::to_string(pic->y) + " on " + std::to_string(pic->canvasW) +
                                   "x" + std::to_string(pic->canvasH);
                size_t covered = 0;
                std::string file;
                if (dumpDir != nullptr) {
                    char name[96];
                    std::snprintf(name, sizeof(name), "/sub-%d-%07d.ppm", st.index, static_cast<int>(t * 1000.0));
                    file = std::string(dumpDir) + name;
                }
                const bool wrote = dumpSubtitlePicture(*pic, file, covered);
                what += ", " + std::to_string(covered) + " px drawn";
                if (!file.empty()) what += wrote ? " -> " + file : " (could not write " + file + ")";
                text = text.empty() ? what : what + "  \"" + text + "\"";
            }
            for (char& c : text) {
                if (c == '\n') c = '|';
            }
            PIXELVR_LOG_INFO("probe:   at %.1f s (playing %.1f s): %s", t, media.position(), text.empty() ? "-" : text.c_str());
        }
    }
    media.close();
    PIXELVR_LOG_INFO("probe: done (%d frames sampled)", got);
    return got > 0 ? 0 : 2;
}
#endif

} // namespace

#ifdef PIXELVR_HAVE_BROWSER_HELPER
int pvrBrowserMain(int argc, char** argv);  // browser/pvr_browser.cpp
#endif

int main(int argc, char** argv) {
    const std::string first = (argc > 1) ? argv[1] : "";
#ifdef PIXELVR_HAVE_BROWSER_HELPER
    // The browser-screen helper runs as this same executable (see BrowserHost).
    if (first == "--pvr-browser") return pvrBrowserMain(argc - 1, argv + 1);
#endif
    // Short-lived helper started by App::init (see vr_app_manifest.hpp).
    if (first == "--steamvr-prelaunch") return pixelvr::runSteamVrPrelaunchHelper();
    if (first == "--steamvr-unregister") return pixelvr::runSteamVrUnregister();
    // install.sh --uninstall: where the vault is and how big; decrypting it into a normal folder.
    if (first == "--vault-info") return pixelvr::VaultManager::runCli("info", "");
    if (first == "--vault-export") return pixelvr::VaultManager::runCli("export", argc > 2 ? argv[2] : "");
    // Release builds: restart on the bundled, patched FFmpeg (zero-copy decode).
    pixelvr::useBundledFfmpeg(argv);

    if (first == "--xrext") {
        return run_xrext();
    }

#ifdef PIXELVR_HAVE_MEDIA
    if (first == "--probe") {
        return run_probe(argc > 2 ? argv[2] : "");
    }
    if (first == "--ffmpeg-info") {  // which FFmpeg this process runs on
        const AVCodec* hw = avcodec_find_decoder_by_name("h264_v4l2m2m");
        const AVClass* cls = hw ? hw->priv_class : nullptr;
        const bool zeroCopy = cls && av_opt_find(&cls, "drm_prime", nullptr, 0, AV_OPT_SEARCH_FAKE_OBJ);
        std::printf("libavcodec %u.%u.%u%s, zero-copy (drm_prime): %s, AV1 (dav1d): %s\n",
                    avcodec_version() >> 16, (avcodec_version() >> 8) & 0xFF, avcodec_version() & 0xFF,
                    pixelvr::usingBundledFfmpeg() ? " (bundled)" : "", zeroCopy ? "yes" : "no",
                    avcodec_find_decoder_by_name("libdav1d") ? "yes" : "no");
        // AV1 plays on the hardware only through a wrapper with drm_prime (the bundled FFmpeg).
        for (const char* name : {"av1_v4l2m2m", "vp9_v4l2m2m"}) {
            const AVCodec* dec = avcodec_find_decoder_by_name(name);
            std::printf("%s hardware (%s): %s (drm_prime %s)\n", name[0] == 'a' ? "AV1" : "VP9", name,
                        dec ? "yes" : "no", pixelvr::decoderHasDrmPrime(dec) ? "yes" : "no");
        }
        return 0;
    }
#endif

    // --bench <script>: a fixed, repeatable sequence with the Power Log on (App::updateBench).
    const bool bench = first == "--bench";
    if (bench && argc < 3) {
        std::fprintf(stderr, "usage: pixelvr --bench <script>\n");
        return 2;
    }
    const std::string mediaPath = bench ? std::string() : first;
    if (pixelvr::usingBundledFfmpeg()) PIXELVR_LOG_INFO("Using the bundled FFmpeg (zero-copy decode)");

#ifdef PIXELVR_ENABLE_DEPTH3D
    // The 2D-to-3D model shipped next to the binary, unless the user has their own.
    if (pixelvr::depth3dUseShippedModel()) PIXELVR_LOG_INFO("2D3D: using the shipped depth model");
#endif
    // (Destroyed after the app: says in the log how long taking everything down took.)
    struct CloseTimer {
        std::chrono::steady_clock::time_point t0{};
        ~CloseTimer() {
            if (t0.time_since_epoch().count() == 0) return;
            PIXELVR_LOG_INFO("Closed: %d ms after shutting down", static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                      std::chrono::steady_clock::now() - t0).count()));
        }
    } closeTimer;
    pixelvr::App app;
    g_app = &app;
    if (bench) app.setBenchScript(argv[2]);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    if (!app.init(mediaPath)) {
        PIXELVR_LOG_ERROR("Initialization failed");
        return 1;
    }
    const int rc = app.run();
    closeTimer.t0 = std::chrono::steady_clock::now();
    return rc;
}
