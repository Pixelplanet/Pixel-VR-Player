#include "app/app.hpp"
#include "app/file_ops.hpp"
#include "gfx/screen_picker_layout.hpp"
#include "app/folder_media.hpp"
#include "app/folder_prefs.hpp"
#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "app/subtitle_pick.hpp"
#ifdef PIXELVR_HAVE_MEDIA
#include "app/subtitle_auto.hpp"
#endif
#include "util/sdcard.hpp"
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"
#include "xr/vr_keyboard.hpp"
#include "util/ipv4.hpp"

#include "util/logging.hpp"
#include "util/vr_names.hpp"
#include "util/media_files.hpp"

#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <random>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace pixelvr {

namespace {

// Quaternion/pose helpers (xyzw) for composing controller-model placement.
void quatRotate(const float q[4], const float v[3], float o[3]) {
    const float ux = q[0], uy = q[1], uz = q[2], w = q[3];
    const float c1x = uy * v[2] - uz * v[1] + w * v[0];
    const float c1y = uz * v[0] - ux * v[2] + w * v[1];
    const float c1z = ux * v[1] - uy * v[0] + w * v[2];
    o[0] = v[0] + 2.0f * (uy * c1z - uz * c1y);
    o[1] = v[1] + 2.0f * (uz * c1x - ux * c1z);
    o[2] = v[2] + 2.0f * (ux * c1y - uy * c1x);
}
void quatMul(const float a[4], const float b[4], float o[4]) {
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
// out = A ∘ B composed as q = qA*qB, t = qA*tB + tA.
void composePose(const float pa[3], const float qa[4], const float pb[3],
                 const float qb[4], float po[3], float qo[4]) {
    quatMul(qa, qb, qo);
    float r[3];
    quatRotate(qa, pb, r);
    po[0] = r[0] + pa[0];
    po[1] = r[1] + pa[1];
    po[2] = r[2] + pa[2];
}

// Normalized lerp between quaternions (shortest path) for pose smoothing.
void quatNlerp(const float a[4], const float b[4], float t, float o[4]) {
    const float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    const float s = dot < 0.0f ? -1.0f : 1.0f;
    float len = 0.0f;
    for (int i = 0; i < 4; ++i) {
        o[i] = a[i] * (1.0f - t) + b[i] * s * t;
        len += o[i] * o[i];
    }
    len = std::sqrt(len);
    if (len > 1e-6f)
        for (int i = 0; i < 4; ++i) o[i] /= len;
}

// Format hints come from the file name only, never from an URL's query (token).
std::string formatName(const std::string& path) {
    if (path.rfind("http", 0) == 0) return path.substr(0, path.find('?'));
    // Encrypted vault file: the original name (stored inside it) carries the hints.
    if (path.size() > 5 && path.compare(path.size() - 5, 5, vaultcrypto::kExtension) == 0) {
        const std::string n = vaultcrypto::storedName(path);
        if (!n.empty()) return path.substr(0, path.find_last_of('/') + 1) + n;
    }
    return path;
}

// "vr" or "3d" somewhere in the file's name, or as a word of its own in a folder's ("VR Clips", not "PixelVRPlayer").
bool hasVrOr3dMark(const std::string& lower) {
    const std::size_t name = lower.find_last_of('/') + 1;  // (0 without a folder)
    for (const char* mark : {"vr", "3d"}) {
        for (std::size_t at = lower.find(mark); at != std::string::npos; at = lower.find(mark, at + 1)) {
            const auto wordChar = [&](std::size_t i) { return i < lower.size() && (std::isalnum(static_cast<unsigned char>(lower[i])) || (lower[i] & 0x80)); };
            if (at >= name || (!(at > 0 && wordChar(at - 1)) && !wordChar(at + 2))) return true;
        }
    }
    return false;
}

// (`stereo`: the 3D layout found in the file or its picture, when known.)
bool is_vr180_media(const std::string& pathOrName, int w, int h, int stereo = -1) {
    const std::string lower = to_lower(pathOrName);
    if (is_vr180_text(lower)) return true;

    // Check dimensions if probed (dual fisheye SBS aspect ~2.0:1)
    if (w > 0 && h > 0) {
        const float ar = static_cast<float>(w) / static_cast<float>(h);
        const bool is360 = is_vr360_text(lower);
        if (!is360) {
            // Exact signature VR180 dual fisheye resolutions
            if ((w == 7200 && h == 3600) || (w == 5760 && h == 2880) ||
                (w == 5400 && h == 2700) || (w == 6000 && h == 3000) ||
                (w == 4800 && h == 2400) || (w == 6144 && h == 3344) || (w == 7680 && h == 3840 && (contains(lower, "vr") || contains(lower, "180")))) {
                return true;
            }
            if (vr180PairShape(w, h, stereo)) return true;
            // General 2:1 dual fisheye with vertical resolution >= 2600 (not standard flat)
            if (h >= 2600 && ar >= 1.90f && ar <= 2.10f) {
                return true;
            }
            // If name has any vr marker or 3d and ar is ~2.0 (1.85 is also a common shape of flat films)
            if (ar >= 1.85f && ar <= 2.15f && hasVrOr3dMark(lower)) {
                return true;
            }
        }
    }
    return false;
}

bool is_vr360_media(const std::string& pathOrName, int w, int h) {
    const std::string lower = to_lower(pathOrName);
    if (is_vr180_media(pathOrName, w, h)) return false;
    return is_vr360_text(lower);
}

// Infers projection and stereo layout from common filename conventions, e.g.
// "clip_360_tb.mp4", "movie_180_sbs.mkv", "trailer_vr180.mp4". `stereoFromName`
// reports whether the stereo layout was stated explicitly (so the caller can
// refine it from the frame aspect ratio otherwise). A lens word in the name
// (docs/VR_FISHEYE.md section 3) makes it a fisheye of that angle and wins over
// the 180 / 360 words in the same name.
void detect_format(const std::string& path, VulkanRenderer::ProjectionMode& proj,
                   VulkanRenderer::StereoMode& stereo, bool& stereoFromName, LensShape& lens) {
    const std::string p = to_lower(path);

    lens = LensShape{};
    const int lensAngle = lensFromName(p);
    if (lensAngle > 0) {
        proj = VulkanRenderer::ProjectionMode::Equirect180;
        lens.fisheye = true;
        lens.hAngle = lensAngle;
    } else if (is_vr180_text(p)) {
        proj = VulkanRenderer::ProjectionMode::Equirect180;
    } else if (is_vr360_text(p)) {
        proj = VulkanRenderer::ProjectionMode::Equirect360;
    } else {
        proj = VulkanRenderer::ProjectionMode::Flat;
    }

    stereoFromName = true;
    if (contains(p, "_tb") || contains(p, "-tb") || contains(p, "_ou") ||
        contains(p, "overunder") || contains(p, "over-under") ||
        contains(p, "htab") || contains(p, "h-tab") || nameSays3dVertical(p)) {
        stereo = VulkanRenderer::StereoMode::TopBottom;
    } else if (contains(p, "sbs") || contains(p, "_lr") ||
               contains(p, "sidebyside") || contains(p, "side-by-side") ||
               contains(p, "hsbs") || contains(p, "half-sbs")) {
        stereo = VulkanRenderer::StereoMode::SideBySide;  // incl. HSBS / half-SBS
    } else if (contains(p, "3d")) {
        // Bare "3D" with no explicit layout: half-SBS dominates movie rips.
        stereo = VulkanRenderer::StereoMode::SideBySide;
    } else if (proj == VulkanRenderer::ProjectionMode::Equirect180) {
        // VR180 almost universally defaults to SideBySide 3D
        stereo = VulkanRenderer::StereoMode::SideBySide;
        stereoFromName = false;  // allow refining from aspect ratio once frame is opened
    } else {
        stereo = VulkanRenderer::StereoMode::Mono;
        stereoFromName = false;  // no explicit layout; refine from aspect ratio
    }
}

// The app's stereo values: 0 mono, 1 SBS, 2 TB, 3 frame-sequential (FS3D). FS3D frames reach the
// renderer already paired into full side-by-side frames, so it draws them as SBS.
VulkanRenderer::StereoMode rendererStereo(int s) {
    return s == 3 ? VulkanRenderer::StereoMode::SideBySide : static_cast<VulkanRenderer::StereoMode>(std::clamp(s, 0, 2));
}

constexpr float kArrangeGap = 0.04f;  // metres between arranged screens when not snapped

// Size of a screen as quad.vert draws it: the 3.2 x 1.8 quad bent into an arc of
// curvature * 1.75 rad, then scaled by (widthScale * scale, scale, widthScale * scale).
struct ScreenExtent {
    float hx = 0.0f;  // half the chord width
    float hy = 0.0f;  // half height
    float ez = 0.0f;  // how far the side edges come toward the viewer
};
ScreenExtent screenExtent(float eyeAspect, float scale, float curvature) {
    const float widthScale = eyeAspect / (16.0f / 9.0f);
    ScreenExtent e;
    e.hx = 1.6f * widthScale * scale;
    e.hy = 0.9f * scale;
    if (curvature > 0.005f) {
        const float a = curvature * 1.75f;
        const float r = 3.2f / a;
        e.hx = widthScale * scale * r * std::sin(0.5f * a);
        e.ez = widthScale * scale * r * (1.0f - std::cos(0.5f * a));
    }
    return e;
}

float wrapAngle(float a) { return std::atan2(std::sin(a), std::cos(a)); }

// The file browser's six orders by mode * 2 + reversed (the action menu's "Sort:" row).
// (maybe_unused: both users are FreeType-only code.)
[[maybe_unused]] constexpr const char* kBrowserSortNames[6] = {"Name A-Z", "Name Z-A", "Newest", "Oldest", "Largest", "Smallest"};

#ifdef PIXELVR_HAVE_MEDIA
bool frameStepEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("PIXELVR_FRAME_STEP");
        // On by default; PIXELVR_FRAME_STEP=0 hides the controls.
        return !(value && std::strcmp(value, "0") == 0);
    }();
    return enabled;
}
#endif

} // namespace

#ifdef PIXELVR_ENABLE_DEPTH3D
App::App() {
    const char* enabled = std::getenv("PIXELVR_2D3D");
    const bool envForceOn = enabled != nullptr && std::strcmp(enabled, "1") == 0;
    float envStrength = -1.0f;
    const char* strength = std::getenv("PIXELVR_2D3D_STRENGTH");
    if (strength != nullptr && *strength != '\0') {
        char* end = nullptr;
        const float parsed = std::strtof(strength, &end);
        if (end != strength && *end == '\0' && std::isfinite(parsed)) {
            envStrength = std::clamp(parsed, 0.0f, kDepth3DMaxStrength);
        }
    }
    settings_.setDepth3dSessionOverrides(envForceOn, envStrength);
    depth3dPreferVulkan_ = depth3dDefaultPreferVulkan();
    if (const char* gpu = std::getenv("PIXELVR_2D3D_GPU"); gpu != nullptr && *gpu != '\0') {
        if (std::strcmp(gpu, "1") == 0) depth3dPreferVulkan_ = true;
        else if (std::strcmp(gpu, "0") == 0) depth3dPreferVulkan_ = false;
    }
    const char* home = std::getenv("HOME");
    depth3dUserModelParam_ = depth3dFindModel("", home != nullptr ? home : "", "");
    const char* model = std::getenv("PIXELVR_2D3D_MODEL");
    depth3dModelParam_ = model != nullptr && *model != '\0' ? model : depth3dUserModelParam_;
    refreshDepth3dModelStatus(std::chrono::steady_clock::now(), true);
    const Depth3DParams p = depth3dEffectiveParams();
    PIXELVR_LOG_INFO("2D3D: model %s (backend=%s, state=%s, str=%.2f, plane=%.2f, near=%.2f%%, far=%.2f%%)",
                     depth3dModelPresent_ ? "present" : "not found",
                     depth3dPreferVulkan_ ? "vulkan" : "cpu",
                     depth3dEffectiveEnabled() ? "on" : "off",
                     p.strength, p.zeroPlane, p.maxNearUv * 100.0f, p.maxFarUv * 100.0f);
}

void App::refreshDepth3dModelStatus(std::chrono::steady_clock::time_point now, bool force) {
    if (!force && depth3dLastModelCheck_.time_since_epoch().count() > 0 &&
        (now - depth3dLastModelCheck_) < std::chrono::seconds(2)) {
        return;
    }
    const bool firstCheck = depth3dLastModelCheck_.time_since_epoch().count() == 0;
    depth3dLastModelCheck_ = now;
    const Depth3DModelStamp st = depth3dStatModelFiles(depth3dModelParam_);
#ifdef PIXELVR_HAVE_MEDIA
    auto& worker = depth3dWorker_;
    if (worker && !worker->modelReady() && !worker->modelError().empty() && !depth3dLoadFailed_) {
        depth3dLoadFailed_ = true;
        depth3dFailedStamp_ = depth3dModelStamp_;
    }
    if (depth3dLoadFailed_ && (!st.present || st != depth3dFailedStamp_)) {
        depth3dLoadFailed_ = false;
        depth3dFailedStamp_ = {};
        if (worker && !worker->modelReady()) {
            worker.reset();
        }
        if (st.present) {
            PIXELVR_LOG_INFO("2D3D: model files updated; retrying on next enable");
        }
    }
#else
    if (depth3dLoadFailed_ && (!st.present || st != depth3dFailedStamp_)) {
        depth3dLoadFailed_ = false;
        depth3dFailedStamp_ = {};
    }
#endif
    const bool wasPresent = depth3dModelPresent_;
    depth3dModelStamp_ = st;
    depth3dModelPresent_ = st.present;
    depth3dModelSeen_ = depth3dModelSeen_ || st.present;
    if (!firstCheck && !wasPresent && st.present && !depth3dLoadFailed_) {
        PIXELVR_LOG_INFO("2D3D: model files detected");
    }
    settings_.setDepth3dModelPresent(depth3dModelUsable(), depth3dUserModelInUse());
}

bool App::depth3dEffectiveEnabled() const {
    return settings_.depth3dEnabled();
}

Depth3DParams App::depth3dEffectiveParams() const {
    return settings_.depth3dParams();
}

bool App::depth3dModelUsable() const {
    if (!depth3dModelPresent_ || depth3dLoadFailed_) return false;
#ifdef PIXELVR_HAVE_MEDIA
    const auto& w = depth3dWorker_;
    if (w && !w->modelReady() && !w->modelError().empty()) return false;
#endif
    return true;
}

bool App::depth3dEligibleForScreen(int slot) const {
#ifdef PIXELVR_HAVE_MEDIA
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) return false;
    const ScreenState& sc = screens_[slot];
    if (!sc.open || sc.opening || sc.openAbandoned) return false;
    if (sc.picture) {
        // A slideshow: its clips (software decoded, on their own engine) are videos like any other.
        const MediaEngine* clip = sc.picClip && sc.picClipReady && !sc.clip.busy() ? sc.clip.engine() : nullptr;
        return sc.picDepth == Depth3DSlide::Clip &&
               Depth3DScreenOwnership::eligible(true, false, clip == nullptr, clip != nullptr && clip->audioOnly(), 0, 0,
                                                depth3dModelUsable());
    }
    return Depth3DScreenOwnership::eligible(
        true, sc.web, false, !sc.web && sc.engine.audioOnly(),
        sc.projection, sc.stereo, depth3dModelUsable());
#else
    (void)slot;
    return false;
#endif
}

bool App::depth3dReopeningScreen(int slot) const {
    const ScreenState& sc = screens_[slot];
    return sc.opening && sc.openSameFile && !sc.openAbandoned && !sc.web && !sc.picture &&
           depth3dModelUsable();
}

bool App::depth3dHeldBySlideshow(int slot) const {
    const ScreenState& sc = screens_[slot];
    return sc.open && sc.picture && sc.picDepthClipShown && depth3dModelUsable();
}

bool App::depth3dClipFrameHeld(int slot) const {
    return depth3dHeldBySlideshow(slot) && screens_[slot].picDepth == Depth3DSlide::Clip &&
           !depth3dEligibleForScreen(slot);
}

Depth3DSlide App::depth3dDockMode(int slot) const {
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) return Depth3DSlide::None;
    const ScreenState& sc = screens_[slot];
    if (!sc.picture) return depth3dEligibleForScreen(slot) ? Depth3DSlide::Clip : Depth3DSlide::None;
    return sc.open && depth3dModelUsable() ? sc.picDepth : Depth3DSlide::None;
}

std::string App::depth3dPanelMedia() const {
    // (Tuning goes on over a slideshow's pictures; for a video it closes with the video.)
    const ScreenState& sc = screens_[selectedScreen_];
    return sc.picture ? "picture " + std::to_string(selectedScreen_) : sc.path;
}

#ifdef PIXELVR_HAVE_MEDIA
bool App::ensureDepth3DWorker() {
    if (!depth3dWorker_) {
        depth3dWorker_ = std::make_unique<Depth3DWorker>(depth3dModelParam_, depth3dPreferVulkan_);
    }
    if (!depth3dWorker_->modelReady() && !depth3dWorker_->modelError().empty()) {
        if (!depth3dLoadFailed_) {
            depth3dLoadFailed_ = true;
            depth3dFailedStamp_ = depth3dModelStamp_;
        }
        settings_.setDepth3dModelPresent(false, depth3dUserModelInUse());
        return false;
    }
    return true;
}

void App::depth3dNoteSeek(int slot, const MediaEngine& engine) {
    ScreenState& sc = screens_[slot];
    const bool seekNow = engine.seekPending();
    if (seekNow && !sc.depth3dWasSeekPending) {
        if (depth3dOwnership_.activeScreen == slot && depth3dWorker_) depth3dWorker_->reset();
        sc.depth3dLastSubmitAt = {};
    }
    sc.depth3dWasSeekPending = seekNow;
}

// A finished map goes up.
void App::depth3dTakeMap(int slot, float smoothing) {
    ensureDepth3DWorker();
    depth3dWorker_->setTemporalSmoothing(smoothing);
    DepthMap dmap;
    if (depth3dWorker_->take(dmap)) {
        double uploadMs = 0.0;
        if (renderer_.updateVideoDepth(slot, dmap.width, dmap.height, dmap.depth16.data(), dmap.sceneCut, &uploadMs)) {
            ++depth3dPerfCount_;
            depth3dPerfDepthMs_ += dmap.depthMs;
            depth3dPerfUploadMs_ += uploadMs;
        }
    }
}

// The owner's part of a frame before its new picture is shown: a finished map goes up, and for zero-copy
// video the next small copy is asked for.
void App::depth3dFeedEngine(int slot, MediaEngine& engine, const Depth3DParams& params,
                            std::chrono::steady_clock::time_point now) {
    ScreenState& sc = screens_[slot];
    // Paused (incl. frame stepping): each new picture gets its own full depth map instead of
    // a blend with the previous frame's, which would never settle without further frames.
    // (A live scrub's previews too: each is a different scene, every second or more apart.)
    depth3dTakeMap(slot, engine.paused() || engine.scrubbing() ? 0.0f : params.smoothing);
    if (engine.drmActive()) {
        uint64_t grabSerial = 0;
        if (depth3dWorker_->canAccept() && renderer_.takeDepthGrab(slot, sc.depth3dGrabRgba, grabSerial)) {
            if (depth3dWorker_->submitRgba512x288(std::move(sc.depth3dGrabRgba), grabSerial)) {
                sc.depth3dLastSubmitAt = now;
            }
        }
        const bool paceOk = sc.depth3dLastSubmitAt.time_since_epoch().count() == 0 ||
                            (now - sc.depth3dLastSubmitAt) >= std::chrono::milliseconds(45);
        renderer_.setDepthGrabWanted(slot, paceOk && depth3dWorker_->canAccept());
    } else {
        renderer_.setDepthGrabWanted(slot, false);
    }
}

// The software frame on show, unless the worker had it already (since the last resetDepth3DInput). Its pixels
// (already on the GPU) move out of sc.frame and are kept, so that the same frame can be sent again.
std::shared_ptr<const Nv12Frame> App::depth3dNextInput(int slot) {
    ScreenState& sc = screens_[slot];
    VideoFrame& f = sc.frame;
    if (f.width < 2 || f.height < 2 || (f.width & 1) != 0 || (f.height & 1) != 0 ||
        f.serial == sc.depth3dLastSubmittedSerial) {
        return nullptr;
    }
    if (!f.y.empty()) {
        auto input = std::make_shared<Nv12Frame>();
        input->width = f.width;
        input->height = f.height;
        input->y = std::move(f.y);
        input->uv = std::move(f.uv);
        f.y.clear();  // (a moved-from buffer)
        f.uv.clear();
        input->colorspace = f.colorspace;
        input->fullRange = f.fullRange;
        // The depth model sees the picture the screen shows: the conversion follows the setting.
        input->hdr = settings_.hdrVideos() ? f.hdr : HdrInfo{};
        input->hdrGain = settings_.hdrBrightnessGain();
        input->pts = f.pts;
        input->serial = f.serial;
        sc.depth3dHeldFrame = std::move(input);
    }
    return sc.depth3dHeldFrame && sc.depth3dHeldFrame->serial == f.serial ? sc.depth3dHeldFrame : nullptr;
}

void App::depth3dDropHeldFrame(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.depth3dHeldFrame) return;
    const bool video = sc.open && !sc.web && (!sc.picture || sc.picDepth == Depth3DSlide::Clip);
    if (!video || sc.depth3dHeldFrame->serial != sc.frame.serial) sc.depth3dHeldFrame.reset();
}

// Software frames: hands the frame on show to the worker when it is free.
void App::depth3dSubmitFrame(int slot, std::chrono::steady_clock::time_point now) {
    ScreenState& sc = screens_[slot];
    if (!depth3dWorker_ || !depth3dWorker_->canAccept()) return;
    const bool paceOk = sc.depth3dLastSubmitAt.time_since_epoch().count() == 0 ||
                        (now - sc.depth3dLastSubmitAt) >= std::chrono::milliseconds(45);
    if (!paceOk) return;
    const std::shared_ptr<const Nv12Frame> input = depth3dNextInput(slot);
    if (input && depth3dWorker_->submitNv12(input)) {
        sc.depth3dLastSubmittedSerial = input->serial;
        sc.depth3dLastSubmitAt = now;
    }
}
#endif

void App::resetDepth3DInput(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    if (depth3dWorker_) depth3dWorker_->reset();
    screens_[slot].depth3dLastSubmittedSerial = 0;
    screens_[slot].depth3dLastSubmitAt = {};
#endif
    renderer_.discardDepthGrab(slot);
}

void App::releaseIneligibleDepth3DOwner() {
    const int owner = depth3dOwnership_.activeScreen;
    if (owner >= 0 && depth3dOwnership_.releaseIfIneligible(
            depth3dEligibleForScreen(owner), depth3dReopeningScreen(owner) || depth3dHeldBySlideshow(owner))) {
        resetDepth3DInput(owner);
        renderer_.clearVideoDepth(owner);
    }
}

bool App::updateDepth3DScreen(int slot, float dt, const Depth3DParams& params) {
    const bool eligible = depth3dEligibleForScreen(slot);
    const bool enabled = depth3dEffectiveEnabled() && depth3dOwnership_.activeScreen == slot;
    if (eligible || depth3dReopeningScreen(slot) || depth3dClipFrameHeld(slot)) {
        renderer_.setVideoDepthConfig(slot, enabled, params);
        renderer_.advanceVideoDepth(slot, dt);
    } else {
        renderer_.clearVideoDepth(slot);
    }
    return enabled && eligible;
}

bool App::depth3dDockToggleActive() const {
    return depth3dDockMode(selectedScreen_) != Depth3DSlide::None;
}

void App::toggleDepth3DPictures() {
    const bool next = !settings_.depth3dPicturesEnabled();
    settings_.setDepth3dPicturesEnabled(next);
    renderer_.setScreenTitle(selectedScreen_, next ? "2D to 3D for pictures on" : "2D to 3D for pictures off", 2.0f);
    const int pH = renderer_.pointerHand();
    xr_.triggerHaptic((pH >= 0 && pH <= 1) ? pH : 1, 0.020f, 0.0f, 0.45f);
    PIXELVR_LOG_INFO("2D3D: pictures %s", next ? "on" : "off");
}

void App::toggleDepth3D() {
    // (Whenever the pill shows: also over a clip's last frame. The slideshow then holds the worker for its next clip.)
    if (depth3dDockMode(selectedScreen_) != Depth3DSlide::Clip) return;
    const int oldOwner = depth3dOwnership_.activeScreen;
    const int newOwner = depth3dOwnership_.toggle(selectedScreen_, true);
    const bool next = newOwner >= 0;
    settings_.setDepth3dEnabled(next);
    resetDepth3DInput(next ? newOwner : oldOwner);
    renderer_.setScreenTitle(selectedScreen_, next ? "2D to 3D on" : "2D to 3D off", 2.0f);
    const int pH = renderer_.pointerHand();
    xr_.triggerHaptic((pH >= 0 && pH <= 1) ? pH : 1, 0.020f, 0.0f, 0.45f);
    if (oldOwner >= 0 && next) {
        PIXELVR_LOG_INFO("2D3D: active screen %d -> %d", oldOwner + 1, newOwner + 1);
    } else {
        PIXELVR_LOG_INFO("2D3D: toggled %s", next ? "on" : "off");
    }
}

void App::toggleDepth3DPanel() {
    depth3dPanelOpen_ = !depth3dPanelOpen_;
    if (depth3dPanelOpen_) depth3dPanelMediaPath_ = depth3dPanelMedia();
    depth3dTuningDragSlider_ = -1;
}

void App::syncDepth3DPreference() {
    if (!depth3dEffectiveEnabled()) {
        if (depth3dOwnership_.activeScreen >= 0) resetDepth3DInput(depth3dOwnership_.activeScreen);
        depth3dOwnership_.activeScreen = -1;
        return;
    }
    if (depth3dOwnership_.onOpen(selectedScreen_, true, depth3dDockMode(selectedScreen_) == Depth3DSlide::Clip)) {
        resetDepth3DInput(selectedScreen_);
    }
}
#else
App::App() = default;
#endif

App::~App() {
    // (What takes how long when the player closes: the headset no longer shows it, the log does.)
    const bool ran = closeT0_.time_since_epoch().count() != 0;
    auto lastT = std::chrono::steady_clock::now();
    auto lap = [&lastT] {
        const auto t = std::chrono::steady_clock::now();
        const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(t - lastT).count());
        lastT = t;
        return ms;
    };
    int mediaMs = 0;
    watchdogRunning_.store(false);
    if (watchdogThread_.joinable()) {
        watchdogThread_.join();
    }
#ifdef PIXELVR_HAVE_MEDIA
    stopBackgroundMusic();
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        cancelPendingOpen(slot, true);  // exit: wait for the thread (the engine goes away next)
        screens_[slot].clip.shutdown();  // a slideshow clip's own engine (app_picture.cpp)
    }
    clipEngineReaper().drain();  // the clip engines retired on the way out are closed before the exit
    mediaMs = lap();
#endif
    plugins_.shutdownAll();  // plugins stop their devices before anything else goes away
    if (ran) PIXELVR_LOG_INFO("Closing: opens and clips %d ms, plugins %d ms", mediaMs, lap());
}

void App::pauseMediaForAbsence() {
    if (!pauseOnRemoval_.load(std::memory_order_relaxed)) return;
    bool web[VulkanRenderer::kMaxVideoSlots] = {};
    {
        std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
        for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
            const int kind = screenKind_[slot].load(std::memory_order_acquire);
            web[slot] = (kind == 2);
#ifdef PIXELVR_HAVE_MEDIA
            ScreenState& sc = screens_[slot];
            if (kind == 1) {
                sc.engine.setPaused(true);
                // A just-restored player may still be waiting for a video to finish.
                // The video finishing must no longer resume it after headset removal.
                if (sc.musicPausedForVideo) {
                    sc.musicPausedForVideo = false;
                    sc.musicPausedForHeadset = true;
                }
            } else if (kind == 3) {
                sc.clip.setPausedAnyThread(true);
            }
#endif
        }
#ifdef PIXELVR_HAVE_MEDIA
        if (backgroundRestoreSlot_ >= 0) {
            ScreenState& bg = screens_[kBackgroundMusicSlot];
            bg.engine.setPaused(true);
            bg.musicPausedForHeadset = true;
            bg.musicPausedForVideo = false;
        }
#endif
    }
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        if (web[slot]) webHosts_[slot].pauseMedia(pauseLivestreams_.load(std::memory_order_relaxed));
    }
    playbackPausedForAbsence_.store(true, std::memory_order_release);
}

// Which file a source of the real-room button plays (look::Source::key).
[[maybe_unused]] static std::uint64_t lookKey(const std::string& path) { return std::hash<std::string>{}(path); }

look::Source App::lookSource(int i) {
    look::Source s;
#ifdef PIXELVR_HAVE_MEDIA
    if (i == kBackgroundMusicSlot && backgroundRestoreSlot_ < 0) return s;
    const ScreenState& sc = screens_[i];
    if (!sc.open || sc.opening || sc.openAbandoned || sc.picture || sc.musicNetworkPaused) return s;
    if (sc.web) {
        // (A livestream that Pause Livestreams Too leaves alone plays on here as well.)
        const BrowserHost::Media& m = webHosts_[i].media();
        s.present = m.present && (!m.live || settings_.pauseLivestreams());
        s.playing = s.present && !m.paused;
        s.plays = m.present && !m.paused;
        s.late = true;
        s.key = 1;
        return s;
    }
    s.present = true;
    s.playing = !sc.engine.paused() && !sc.engine.eof();
    s.key = lookKey(sc.path);
#else
    (void)i;
#endif
    return s;
}

// Everything but Main Menu, the grips and the vault combo's own symbols: a press while looking around
// must not seek, click or resize something that can hardly be seen.
void App::quietForLook(XrInputState& in) {
    const bool menu = in.mainMenu;
    in.clearButtons();
    in.mainMenu = menu;
    in.select = in.selectHeld = false;
    in.thumbstickX = in.thumbstickY = in.thumbstickLX = in.thumbstickLY = in.thumbstickRX = in.thumbstickRY = 0.0f;
}

void App::updateLookAround(const XrInputState& raw, bool gated, std::chrono::steady_clock::time_point now,
                           XrInputState& in) {
    static_assert(look::kSources == kBackgroundMusicSlot + 1);
    const bool musicOnly = musicOnlyDock();
    look::Input li;
    li.press = raw.options && !gated && movingScreen_ < 0 && !screensUnlocked_;
    li.play = raw.togglePlay && !gated;
    li.wanted = settings_.passthroughButton();
    li.offered = xr_.alphaBlendOffered();
    li.pause = settings_.passthroughPause();
    li.anything = musicOnly;
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) li.anything = li.anything || slotActive(i);
    li.menu = settings_.isOpen() || downloadsWindow_ || actionMenu_.visible || smbModal_.active || shareLogin_.active ||
              textEntry_.active;
#ifdef PIXELVR_HAVE_FREETYPE
    li.menu = li.menu || browser_.isOpen();
#endif
    li.away = playbackPausedForAbsence_.load(std::memory_order_relaxed) || !xr_.userPresent();
    li.selected = musicOnly ? kBackgroundMusicSlot : (cur().picture ? -1 : selectedScreen_);
    li.selectedPlays = !musicOnly && cur().picture && cur().show.playing();
    li.now = std::chrono::duration<double>(now.time_since_epoch()).count();
    for (int i = 0; i < look::kSources; ++i) li.src[i] = lookSource(i);
    const look::Output out = look_.update(li);

#ifdef PIXELVR_HAVE_MEDIA
    // Web pages: every one that is open, whatever it says about its main video (sound without a video, another
    // tab). The page notes what was playing, and exactly that goes on.
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        const bool web = screens_[i].open && screens_[i].web;
        if (web && look_.holding() && (out.entered || out.pause[i])) {
            webHosts_[i].holdMedia(settings_.pauseLivestreams(), !lookWebHeld_[i]);
            lookWebHeld_[i] = true;
        } else if (out.ended && std::exchange(lookWebHeld_[i], false) && web && !li.away) {
            webHosts_[i].resumeMedia();
        }
    }
    for (int i = 0; i < look::kSources; ++i) {
        ScreenState& sc = screens_[i];
        if ((!out.pause[i] && !out.resume[i]) || sc.web) continue;
        std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
        if (out.resume[i]) {  // (also when the headset was off meanwhile: this is the user's own Play)
            sc.musicPausedForHeadset = false;
            sc.musicPausedForVideo = false;
        }
        sc.engine.setPaused(out.pause[i]);
    }
#endif
    if (out.refused || (out.ended && !li.offered)) {  // (or it was offered, and then refused)
        renderer_.setDockHint("The headset doesn't offer passthrough", 4.0f);  // (the press shows the dock)
    }
    if (out.entered || out.ended) {
        const int hand = renderer_.pointerHand() == 0 ? 0 : 1;
        if (li.press) xr_.triggerHaptic(hand, 0.015f, 0.0f, 0.4f);
        PIXELVR_LOG_INFO("Passthrough button: %s", out.entered ? "room shown" : "back");
    }
    if (out.entered) {
#ifdef PIXELVR_HAVE_MEDIA
        frameStepRepeat_.cancel();
#endif
        renderer_.showLookHint({});  // (the last one's place is not this one's)
        quietForLook(in);
    }
    if (out.ended && !li.anything) renderer_.showLookHint({});  // (nothing to go back to)
    if (out.ended && li.play && !out.eatPlay) in.togglePlay = true;
    // How to get back: at the start, and for any button that does nothing here. (Not while the combo gate is
    // shut: nothing may answer to a combo.)
    const bool pressed = !gated && (raw.anyButton() || raw.select);
    if (look_.active() && (out.entered || pressed)) {
        const char* what = musicOnly || isMusicScreen(selectedScreen_) ? "music"
                           : cur().picture                             ? "pictures"
                           : cur().web                                 ? "page"
                                                                       : "video";
        renderer_.showLookHint(buttonName(InputAction::Options) + ": Back to the " + what);
    }
    if ((look_.active() || out.ended) && pressed) VaultManager::instance().recordActivity(now);
}

void App::watchdogLoop() {
    using namespace std::chrono_literals;
    auto lastPresentTime = std::chrono::steady_clock::now();
    bool prevAbsent = false;
    bool lockDeferred = false;  // headset off during a vault move: lock as soon as the move is over

    while (watchdogRunning_.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(250ms);
        if (!watchdogRunning_.load(std::memory_order_relaxed)) break;

        const auto now = std::chrono::steady_clock::now();
        const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch()).count();

        const int64_t lastHeartbeat = lastFrameHeartbeatMs_.load(std::memory_order_relaxed);
        const bool heartbeatStalled = (lastHeartbeat > 0) && ((nowMs - lastHeartbeat) > 2000);

        const bool vrPresent = VrKeyboard::instance().isUserPresent();
        const bool xrPresent = xr_.userPresent();
        const bool userPresent = vrPresent && xrPresent;

        // Nobody wears the headset: no frames are expected (the runtime may withhold them until it is
        // worn again, which is exactly when this frame loop stops beating). That is not a stall, so the
        // stall watchdog is idle until someone is present again. (This thread keeps running then, which
        // the frame loop itself could not promise.)
        stallWatchdog_.setIdle(!userPresent);

        const bool isAbsent = !userPresent || heartbeatStalled;

        // The lock that a running vault move held back: due once the move is over and nobody is back.
        if (lockDeferred && isAbsent && !FileOps::instance().relocationPending()) {
            lockDeferred = false;
            if (VaultManager::instance().isUnlocked() && VaultManager::instance().autoLockHeadsetOff()) {
                pendingAutoLock_.store(true, std::memory_order_release);
            }
        }
        if (!isAbsent) {
            lastPresentTime = now;
            lockDeferred = false;
            if (prevAbsent) {
                PIXELVR_LOG_INFO("Watchdog: user returned / frame loop resumed (vrPresent=%d xrPresent=%d hbDelta=%lldms)",
                                 (int)vrPresent, (int)xrPresent, static_cast<long long>(nowMs - lastHeartbeat));
                prevAbsent = false;
                absenceReturnSerial_.fetch_add(1, std::memory_order_acq_rel);
                // Pause-on-removal paused a picture slideshow clip's engine: start it again with the
                // slideshow itself (a video stays paused; the user resumes it).
                if (playbackPausedForAbsence_.exchange(false, std::memory_order_acq_rel)) {
#ifdef PIXELVR_HAVE_MEDIA
                    std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
                    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
                        if (screenKind_[slot].load(std::memory_order_acquire) == 3) {
                            screens_[slot].clip.setPausedAnyThread(false);  // (the clip's own engine)
                        }
                    }
#endif
                }
            }
        } else {
            const auto absentElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - lastPresentTime).count();
            if (!prevAbsent && absentElapsedMs >= 3000) {
                prevAbsent = true;
                PIXELVR_LOG_INFO("Watchdog: user absent for %lld ms (vrPresent=%d xrPresent=%d stalled=%d) -> pause",
                                 static_cast<long long>(absentElapsedMs), (int)vrPresent, (int)xrPresent, (int)heartbeatStalled);

                // From here, not the frame loop: that may be stalled while the
                // headset is off, and a page's audio would keep playing.
                pauseMediaForAbsence();
                // Only with Settings > Vault > "When You Take the Headset Off" on, and never while a vault relocation is running
                // (an SD card vault transfer can take 30+ minutes while the headset sits on a desk).
                if (VaultManager::instance().isUnlocked() && VaultManager::instance().autoLockHeadsetOff()) {
                    if (FileOps::instance().relocationPending()) lockDeferred = true;
                    else pendingAutoLock_.store(true, std::memory_order_release);
                }
            }
        }
    }
}

namespace {
// Byte offset in UTF-8 `s` of the JavaScript (UTF-16) string index `units`.
std::size_t utf16ToByteOffset(const std::string& s, int units) {
    std::size_t i = 0;
    while (i < s.size() && units > 0) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const std::size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : 4;
        units -= len == 4 ? 2 : 1;  // characters beyond the BMP are two units
        i += len;
    }
    return std::min(i, s.size());
}
}  // namespace

bool App::init(const std::string& mediaPath) {
    // The fonts take about a second each: build them while the runtime starts.
    renderer_.prebuildFonts();
    // The remembered order and view per folder (a small file, read once), and the global view
    // setting folders without their own choice get.
    FolderPrefs::instance().load();
    browser_.setViewFallback(settings_.browserViewMode());
    // Before we connect: SteamVR's "Up next" launch, like Steam's own VR games.
    steamVrPrelaunch();
    if (!xr_.createInstanceAndSystem("Pixel VR Player")) {
        return false;
    }
    if (!renderer_.createDevice(xr_)) {
        return false;
    }
    if (!xr_.createSession(renderer_.graphicsBinding())) {
        return false;
    }
    if (!xr_.createReferenceSpace()) {
        return false;
    }
    if (!xr_.createActions()) {
        PIXELVR_LOG_WARN("Controller input unavailable; continuing without it");
    }
    // Buttons are assigned in SteamVR now. Old in-app choices are dropped from
    // the config files (no longer written); custom ones get a one-time notice.
    {
        VaultManager& vault = VaultManager::instance();
        if (settings_.legacyBindingsCustom() || vault.legacyMoveButtonCustom()) {
            controlsNoticePending_ = true;
            PIXELVR_LOG_INFO("Custom in-app button choices found: reset (buttons are assigned in SteamVR)");
        }
        if (settings_.legacyBindingsSeen()) settings_.saveConfig();
        if (vault.legacyMoveButtonSeen()) vault.saveConfig();
    }
    renderModels_.init(xr_.instance(), xr_.session(), xr_.renderModelEnabled());

    const std::vector<int64_t> formats = xr_.enumerateSwapchainFormats();
    if (formats.empty()) {
        PIXELVR_LOG_ERROR("Runtime reported no swapchain formats");
        return false;
    }
    colorFormat_ = renderer_.chooseColorFormat(formats);
    // Native panel resolution: the UI and flat screens are composition layers
    // (sharp regardless of this), so supersampling the eye buffers only ever
    // helped 180/360 video, and not enough to justify the GPU cost.
    if (!xr_.createSwapchains(colorFormat_, 1.0f)) {
        return false;
    }
    if (!renderer_.createRenderResources(xr_.swapchains())) {
        return false;
    }
    // UI composition layer: the panel UI is drawn once into this image and the
    // compositor places it in the world, sharp at any eye-buffer resolution.
    // Best effort: without it the UI is drawn into the eye buffers as before.
    renderer_.createLayerResources(xr_, colorFormat_);

#ifdef PIXELVR_HAVE_MEDIA
    if (!mediaPath.empty()) {
        std::error_code ec;
        if (std::filesystem::is_directory(mediaPath, ec)) {
#ifdef PIXELVR_HAVE_FREETYPE
            browser_.openPath(mediaPath);
#endif
        } else if (!openMusicRouted(mediaPath)) {  // (music: the side panel)
            loadMedia(mediaPath);
        }
    }
#else
    (void)mediaPath;
#endif
    browser_.setDownloadDir(settings_.downloadDir());
    updateMusicIndex();  // the music library: last session's list, then a scan (its own thread)
    plugins_.init();
    settings_.setPluginHost(&plugins_);
    // What fits a settings card is measured with the UI's own font (0 until the fonts are loaded).
    settings_.setTextMeasure([this](int role, float textScale, const std::string& t) {
        return renderer_.settingsTextWidth(role == SettingsMenu::kMeasureCaption ? 1 : 0, textScale, t);
    });
    settings_.setPluginRepo(&pluginRepo_);
    // No clip requested: open the file browser instead of a test video.
    if (mediaPath.empty()) {
#ifdef PIXELVR_HAVE_FREETYPE
        browser_.open();
#endif
    }

    PIXELVR_LOG_INFO("Initialization complete");
    return true;
}

#ifdef PIXELVR_HAVE_MEDIA
void App::cancelPendingOpen(int slot, bool wait) {
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) return;
    ScreenState& sc = screens_[slot];
    if (sc.playlistOpen) sc.playlistOpen->cancelled.store(true, std::memory_order_release);
    sc.playlistOpen.reset();
    sc.hasDeferredLoad = false;
    sc.hasDeferredPlex = false;
    sc.deferredAfterClipOpen = false;
    sc.deferredPath.clear();
    sc.deferredPlaylistStep = false;
    if (sc.openThread.joinable()) {
        sc.engine.abortOpen();
        if (wait || sc.openThreadDone.load(std::memory_order_acquire)) {
            sc.openThread.join();
            if (sc.openAbandoned || sc.opening) sc.engine.close();  // an open that finished after all
            sc.openAbandoned = false;
        } else {
            sc.openAbandoned = true;  // reaped by pollMediaOpens once the network call returns
        }
    }
    sc.opening = false;
    sc.openState.store(MediaOpenResult::Pending, std::memory_order_relaxed);
    sc.openPlex = false;
    sc.openSeekPos = -1.0;
    sc.openStartPaused = false;
    sc.openMusicFolder = false;
    sc.openMusicList.clear();
}

void App::loadMedia(const std::string& path, int slot, bool fromQueue, bool playlistStep, bool reload) {
    lastLoadFailed_ = false;
    // Every play comes through here: a file a download still writes, or a plain copy in the vault's
    // download folder, is never opened (a partial file, or vault content outside its encryption).
    if (refuseUnfinishedDownload(path)) {
        lastLoadFailed_ = true;
        return;
    }
    if (backgroundRestoreSlot_ >= 0 && isAudioFile(path)) stopBackgroundMusic();
    if (slot < 0 || !multiScreenEnabled()) slot = multiScreenEnabled() ? selectedScreen_ : 0;
    {
        // A picture screen gives way to this file (a .webm slide's open still inside its engine does
        // first: a network call cannot be interrupted, so this load waits for it like a deferred open).
        ScreenState& pic = screens_[slot];
        if (pic.clip.busy()) {
            if (!reapPictureClipOpen(slot, nullptr)) {
                pic.clip.stop();  // (an abandoned open is reaped when it returns)
                if (pic.picture) closePicture(slot);
                pic.hasDeferredLoad = true;
                pic.deferredAfterClipOpen = true;
                pic.deferredPath = path;
                pic.deferredFromQueue = fromQueue;
                pic.deferredPlaylistStep = playlistStep;
                pic.openStartedAt = std::chrono::steady_clock::now();
                pic.open = false;
                pic.opening = true;
                pic.openSameFile = false;
                pic.openImmersive = false;  // (asked when the load really starts)
                pic.path = path;
                renderer_.setScreenTitle(slot, "Loading " + std::filesystem::path(formatName(path)).filename().string() + "...",
                                         60.0f);
                return;
            }
        }
        if (screens_[slot].picture) closePicture(slot);  // (a picture screen is not a video screen)
    }
    if (isPictureFile(formatName(path))) {  // a picture is a screen like any other (app_picture.cpp)
        openPicture(path, slot);
        return;
    }
    bool openImmersive = false;
    {
        // 360/180 is immersive: it always plays on the main screen.
        VulkanRenderer::ProjectionMode p = VulkanRenderer::ProjectionMode::Flat;
        VulkanRenderer::StereoMode st = VulkanRenderer::StereoMode::Mono;
        bool fromName = false;
        LensShape lens;
        detect_format(formatName(path), p, st, fromName, lens);
        // (Its name, a format picked by hand, or the thumbnail's dimensions: so a VR video the name does
        // not tell opens on the main screen at once, instead of being opened, closed and opened again
        // there. A bench run reads no playback memory.)
        const bool immersive = benchScriptPath_.empty() ? looksImmersive(path) : p != VulkanRenderer::ProjectionMode::Flat;
        openImmersive = immersive;
        if (slot > 0 && immersive) slot = 0;
        // Immersive plays alone, and its decoder must open with the hardware
        // to itself: every other screen (a 1080p clip, a browser page with a
        // playing video) still holds a decoder session, and an 8K session on
        // top of one is refused ("current session not supported") so the clip
        // would silently fall back to software decoding. Close them first.
        if (immersive) {
            for (int i = 1; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                if (!yieldMusicScreen(i) && slotActive(i)) closeMedia(i);
            }
        }
    }
    // Music on this screen plays on in the side panel (other music replaces it, and a queue's own next
    // file is its business).
    if (!fromQueue && !opensAsMusic(path) && path != screens_[slot].path) yieldMusicScreen(slot);
    screens_[slot].stepPath.clear();  // (a playlist step that waited is replaced by this file)
    if (screens_[slot].web) clearSlotKeepLayout(slot);  // a file replaces a browser screen
    ScreenState& sc = screens_[slot];
    sc.openImmersive = openImmersive;
    // A reload of the same file keeps its place and format; while it is still opening for the
    // first time it is not "the same file" yet (the resume position must still apply).
    const bool sameFile = (path == sc.path) && (sc.open || (sc.opening && sc.openSameFile));
    // A screen's "Play Folder" playlist ends only when something else opens on THAT screen; a step
    // within the folder, a reload of the file playing and the Play Folder start itself keep it
    // (folder_media.hpp). The same file opened again from the browser is not a reload: it ends it.
    // Other screens keep theirs.
    if (folderPlaylistEnds(sameFile && reload, playlistStep, path == pendingPlayFolderPath_)) sc.videoPlaylist = false;
    // Started from the hub's Music tab: the hub stays open.
    const bool keepHub = !pendingMusicSourcePath_.empty() && path == pendingMusicSourcePath_ && musicTabShown();
    cancelPendingOpen(slot);
    if (sc.openAbandoned) {
        // The cancelled open still holds the engine: start this one as soon as it lets go. Until
        // then the screen counts as loading (Stop / Back cancel it, it is not a free slot).
        sc.hasDeferredLoad = true;
        sc.deferredPath = path;
        sc.deferredFromQueue = fromQueue;
        sc.deferredPlaylistStep = playlistStep;
        sc.openStartedAt = std::chrono::steady_clock::now();
        sc.open = false;
        sc.opening = true;
        sc.openSameFile = false;
        sc.path = path;
        if (slot > 0) {  // an extra screen needs its place for the "Loading..." text to show
            VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(slot);
            if (!pl.active) {
                placeNewScreen(slot);
                pl = renderer_.screenPlacement(slot);
                pl.active = true;
                renderer_.setScreenPlacement(slot, pl);
                joinArrangement(slot);
            }
        }
        if (!fromQueue && !playlistStep) {  // what a normal load does to the UI, now and not when the
            // engine frees up (a folder playlist step leaves the UI alone, like a queue track change)
            hudDismissed_ = false;
            lastControllerActivity_ = std::chrono::steady_clock::now();
            if (textEntry_.active) cancelKeyboard();
            actionMenu_.visible = false;
            smbModal_.active = false;
            smbModal_.editingField = SmbModalState::Field::None;
#ifdef PIXELVR_HAVE_FREETYPE
            if (!keepHub) browser_.setOpen(false);
#endif
            downloadsWindow_ = false;
            selectScreen(slot);
        }
        return;
    }
    if (!sameFile) {
        rememberPlaybackPosition(slot);  // the clip being replaced
        playbackMemory_.save();
        if (!fromQueue) sc.openQueueTries = 0;  // the queue's own retries keep counting
    }
    if (!sameFile) renderer_.clearScrubPreview();  // stale frame from the previous clip
    if (sc.webSuspended && !plexLoading_ && !sameFile) {  // another file replaces the Plex hand-off
        webHosts_[slot].stop();
        sc.webSuspended = false;
    }
    const bool wasOpen = sc.open;
    sc.open = false;
    sc.path = path;
    const bool isAudio = isAudioFile(formatName(path));
    const bool playlistCandidate = isPlaylistFile(formatName(path)) && !isHttpUrl(path);
    const bool keepMusic = fromQueue && sc.musicScreen && !sc.queue.empty();
    if (keepMusic) {
        if (sc.musicNetworkPaused) sc.musicHeldPaused = false;
        else if (wasOpen && !sc.opening && !sc.openAbandoned) sc.musicHeldPaused = sc.engine.paused();
        sc.musicNetworkPaused = false;
    } else {
        {
            std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
            sc.musicPausedForHeadset = false;
            sc.musicPausedForVideo = false;
        }
        sc.musicScreen = false;
        sc.musicNetworkPaused = false;
        sc.musicPauseMessage.clear();
        sc.musicHeldPaused = false;
        sc.musicScroll = {};
        sc.musicPlayedFolded = true;
        sc.musicTags = {};
    }
    if (!fromQueue) {
        if (isAudio) sc.folderVideos.clear();
        else noteFolderVideos(slot, path);  // the bumper taps step through them
        sc.skippedTracks = 0;          // (a queue's skipped tracks belong to that queue)
        sc.skippedNote.clear();
    }
    if (path == pendingPlayFolderPath_) {  // the file the browser's "Play Folder" was chosen on
        sc.videoPlaylist = !isAudio;
        sc.openMusicFolder = isAudio;
        sc.openMusicList = isAudio ? pendingPlayFolderList_ : std::vector<std::string>{};
        clearPendingPlayFolder();
        filmstripSlot_ = -1;  // a new playlist: the strip's window starts again
    } else if (!fromQueue) {
        sc.openMusicFolder = false;
        sc.openMusicList.clear();
    }
    pluginNamePath_[slot].clear();  // re-read the reported name (a vault file may have been renamed)
    const bool privatePath = VaultManager::isPrivatePath(path) || sc.webSuspended;
    if (!sameFile) sc.fingerprint = privatePath ? std::string() : PlaybackMemory::fingerprintOf(path);
    // A bench run (pixelvr --bench) neither reads nor moves playback memory (find() can re-key an
    // entry by fingerprint, which would hand the user's resume point to a test copy).
    const PlaybackMemory::Entry* remembered =
        (privatePath || !benchScriptPath_.empty()) ? nullptr : playbackMemory_.find(path, sc.fingerprint);
    VulkanRenderer::ProjectionMode proj = VulkanRenderer::ProjectionMode::Flat;
    VulkanRenderer::StereoMode stereo = VulkanRenderer::StereoMode::Mono;
    bool stereoFromName = false;
    LensShape lens;
    if (!isAudio) {
        detect_format(formatName(path), proj, stereo, stereoFromName, lens);
        if (remembered != nullptr && remembered->projection >= 0 && remembered->stereo >= 0) {
            proj = static_cast<VulkanRenderer::ProjectionMode>(remembered->projection);
            stereo = rendererStereo(remembered->stereo);
            lens = remembered->lens;
        }
    }

    renderer_.releaseVideoFrame(slot, keepMusic);  // free the previous clip's dma-buf before reopening
    if (!sameFile && !keepMusic) renderer_.clearVideo(slot);
#ifdef PIXELVR_ENABLE_DEPTH3D
    if (!sameFile) {  // (a paused open must not make depth from the old file's last frame)
        sc.frame = {};
        sc.depth3dHeldFrame.reset();
    }
    // Both new media and track reopens start a fresh decoder frame sequence.
    // A same-file reopen keeps the owner and its last displayed depth map.
    if (depth3dOwnership_.activeScreen == slot) resetDepth3DInput(slot);
    sc.depth3dWasSeekPending = false;
#endif
    if (slot == 0 && !sameFile) {
        renderer_.setSphereZoom(1.0f);  // reset the 360/180 viewpoint per clip
        manualFocusDeg_ = 0.0f;         // and the Focus (grip + stick)
        renderer_.setSpherePitch(0.0f);
        renderer_.setSphereYawOffset(0.0f);
    }
    sc.engine.setPreferredAudioLanguage(settings_.audioLanguage());
    if (!sameFile) {  // a new file starts from automatic track selection
        sc.engine.setPreferredVideoStream(-1);
        sc.engine.setPreferredAudioStream(-1);
    }
    if (plexLoading_ && plexAudioStream_ >= 0) {  // Plex / Jellyfin: the audio track chosen on the page
        sc.engine.setPreferredAudioLanguage("");
        sc.engine.setPreferredAudioStream(plexAudioStream_);
    }
    // Frame-sequential 3D: a format picked by hand for this file decides; otherwise detect it.
    if (!sameFile) {
        sc.engine.setFrameSequentialMode(remembered == nullptr || remembered->stereo < 0 ? -1 : (remembered->stereo == 3 ? 1 : 0));
    }

    // Place the screen in the layout right away and close the hub so the user
    // sees the "Loading..." indicator on the screen while the background worker
    // opens the stream (especially over slow SMB / SFTP / HTTP connections).
    // (A reload of the playing file, e.g. an audio-track switch, keeps the format it plays in:
    // finishLoadMedia reads sc.projection / sc.stereo back.)
    if (!sameFile) {
        sc.projection = static_cast<int>(proj);
        sc.stereo = static_cast<int>(stereo);
        sc.lens = lens;
        sc.fileSpan = LensShape{};  // (known once it is open)
        sc.swapEyes = remembered != nullptr && remembered->swapEyes;
#ifdef PIXELVR_ENABLE_DEPTH3D
        renderer_.clearVideoDepth(slot);
        refreshDepth3dModelStatus(std::chrono::steady_clock::now(), true);
#endif
        if (slot == 0) {
            renderer_.setProjectionMode(proj);
            renderer_.setLensShape(lens);
            renderer_.setStereoMode(stereo);
        } else {
            VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(slot);
            if (!pl.active) {
                placeNewScreen(slot);
                pl = renderer_.screenPlacement(slot);
            }
            pl.active = true;
            pl.stereo = stereo;
            renderer_.setScreenPlacement(slot, pl);
        }
        if (proj == VulkanRenderer::ProjectionMode::Flat) joinArrangement(slot);
    }

    if (!fromQueue && !playlistStep && !startingDeferredLoad_) {  // a track change of the queue and a
        // step of the screen's folder playlist leave the UI alone: nobody asked for this open, so it
        // must not close the hub, the keyboard or a dialog, and not take the selection either
        hudDismissed_ = false;
        lastControllerActivity_ = std::chrono::steady_clock::now();
        if (textEntry_.active) cancelKeyboard();
        // (A "Play the VR video?" for another file, asked during playback, goes unanswered: nothing waits.)
        if (actionMenu_.visible && actionMenu_.page == menupage::VrQuestion && path != pendingPlayFolderPath_) {
            clearPendingPlayFolder();
        }
        actionMenu_.visible = false;
        smbModal_.active = false;
        smbModal_.editingField = SmbModalState::Field::None;
#ifdef PIXELVR_HAVE_FREETYPE
        if (!keepHub) browser_.setOpen(false);
#endif
        downloadsWindow_ = false;
        selectScreen(slot);
    }

    std::string dispName = sc.webSuspended && !plexTitles_[slot].empty()
                               ? plexTitles_[slot]
                               : std::filesystem::path(formatName(path)).filename().string();
    if (dispName.empty()) dispName = std::filesystem::path(path).filename().string();
    renderer_.setScreenTitle(slot, "Loading " + dispName + "...", 60.0f);

    sc.openFromQueue = fromQueue;
    sc.openSameFile = sameFile;
    sc.openPlaylistStep = playlistStep;
    sc.gapless = {};  // (engine.open() drops a next track it was preparing)
    sc.openStartedAt = std::chrono::steady_clock::now();
    sc.opening = true;
    sc.openState.store(MediaOpenResult::Pending, std::memory_order_release);
    sc.engine.resetAbort();
    sc.openThreadDone.store(false, std::memory_order_release);
    // A picture screen's clip engine that was just retired is closed on the reaper: the video's decoder
    // waits for that close on this open's own thread (never the frame thread), so the single hardware
    // decoder session is free again before it opens. (The clip session gives video loads the same
    // promise its next clip's worker would wait on.)
    const std::shared_future<void> previousClipClose = sc.clip.previousClose();
    if (!fromQueue) sc.linkedPlaylist.reset();
    if (!pendingMusicSourcePath_.empty() && path == pendingMusicSourcePath_) {
        sc.musicSource = std::exchange(pendingMusicSource_, {});
        pendingMusicSourcePath_.clear();
        sc.musicLibraryStart = true;
    } else if (!fromQueue) {
        if (!sameFile) sc.musicSource = {};
        sc.musicLibraryStart = false;
    }
    if (playlistCandidate) {
        sc.playlistOpen = std::make_shared<PlaylistOpen>();
        sc.playlistOpen->sourcePath = path;
        if (sc.musicSource.kind == MusicSource::Kind::Playlist && sc.musicSource.playlist == path) {
            sc.playlistOpen->start = std::exchange(pendingPlaylistStart_, {});  // (chosen on the Music tab)
        }
    }
    sc.openThread = std::thread([&sc, path, previousClipClose, playlist = sc.playlistOpen] {
        if (previousClipClose.valid()) previousClipClose.wait_for(std::chrono::milliseconds(8000));
        if (playlist && readMusicPlaylist(path, *playlist)) {  // (false: an HLS stream, opened as media)
            sc.openState.store(playlist->entries.empty() ? MediaOpenResult::Failed : MediaOpenResult::PlaylistReady,
                               std::memory_order_release);
            sc.openThreadDone.store(true, std::memory_order_release);
            return;
        }
        const bool ok = sc.engine.open(path);
        sc.openState.store(ok ? MediaOpenResult::Opened : MediaOpenResult::Failed, std::memory_order_release);
        sc.openThreadDone.store(true, std::memory_order_release);
    });
}

// Recently played: music started from a playlist file.
[[maybe_unused]] static MusicSource playlistMusicSource(const std::string& path) {
    return {MusicSource::Kind::Playlist, 0, path, std::filesystem::path(path).stem().string()};
}

int App::PlaylistOpen::startRow() const {
    const auto at = [&](std::size_t i) { return start.path.empty() || entries[i].path == start.path; };
    if (start.row >= 0 && start.row < static_cast<int>(entries.size()) && at(static_cast<std::size_t>(start.row))) return start.row;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (at(i)) return static_cast<int>(i);
    }
    return 0;
}

// The list with its first song (shuffled: that one first, the rest after it).
[[maybe_unused]] static void setPlaylistQueue(MusicQueue& queue, const std::vector<PlaylistEntry>& entries, int start) {
    queue.setPlaylist(entries);
    queue.setCurrent(start);
    if (queue.shuffle()) queue.setShuffle(true);
}

void App::pollMediaOpens(std::chrono::steady_clock::time_point now) {
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        ScreenState& sc = screens_[slot];
        if (sc.openAbandoned) {
            // A cancelled open: once its thread is back, the engine is free again.
            if (sc.openThreadDone.load(std::memory_order_acquire)) {
                if (sc.openThread.joinable()) sc.openThread.join();
                sc.engine.close();
                sc.openState.store(MediaOpenResult::Pending, std::memory_order_relaxed);
                sc.openAbandoned = false;
                if (sc.hasDeferredPlex) {
                    const BrowserHost::PlexPlay play = sc.deferredPlex;
                    sc.hasDeferredPlex = false;
                    startPlexPlay(slot, play);
                } else if (sc.hasDeferredLoad) {
                    const std::string next = sc.deferredPath;
                    const bool fromQueue = sc.deferredFromQueue;
                    const bool playlistStep = sc.deferredPlaylistStep;
                    sc.hasDeferredLoad = false;
                    sc.deferredAfterClipOpen = false;
                    sc.deferredPath.clear();
                    sc.deferredPlaylistStep = false;
                    sc.opening = false;
                    sc.path.clear();  // a fresh load, not "the same file"
                    startingDeferredLoad_ = true;
                    loadMedia(next, slot, fromQueue, playlistStep);
                    startingDeferredLoad_ = false;
                } else if (startPendingPictureClip(slot)) {
                    // A clip slide was put off because this video open still owned the engine (a picture
                    // replaced a video that was still opening): with it reaped, the slide starts now.
                    // (Without this a .webm slide of such a screen would wait for a next press.)
                }
            } else if (sc.hasDeferredLoad) {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - sc.openStartedAt).count();
                std::string name = std::filesystem::path(formatName(sc.deferredPath)).filename().string();
                renderer_.setScreenTitle(slot, "Loading " + name + std::string(static_cast<std::size_t>((ms / 400) % 4), '.'), 2.0f);
            }
            continue;
        }
        if (sc.clip.abandoned()) {
            // A .webm slide's open that was cancelled is still inside its engine: a waiting load starts
            // once it is back.
            if (!reapPictureClipOpen(slot, nullptr)) {
                if (sc.opening && sc.hasDeferredLoad) {
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - sc.openStartedAt).count();
                    std::string name = std::filesystem::path(formatName(sc.deferredPath)).filename().string();
                    renderer_.setScreenTitle(slot, "Loading " + name + std::string(static_cast<std::size_t>((ms / 400) % 4), '.'), 2.0f);
                }
                continue;
            }
            if (sc.deferredAfterClipOpen && sc.hasDeferredLoad) {
                sc.deferredAfterClipOpen = false;
                const std::string next = sc.deferredPath;
                const bool fromQueue = sc.deferredFromQueue;
                const bool playlistStep = sc.deferredPlaylistStep;
                sc.hasDeferredLoad = false;
                sc.deferredPath.clear();
                sc.deferredPlaylistStep = false;
                sc.opening = false;
                sc.path.clear();  // a fresh load, not "the same file"
                startingDeferredLoad_ = true;
                loadMedia(next, slot, fromQueue, playlistStep);
                startingDeferredLoad_ = false;
                continue;
            }
            sc.deferredAfterClipOpen = false;
            if (startPendingPictureClip(slot)) continue;  // a slide that waited for this open starts now
        }
        if (!sc.opening) continue;
        const auto result = sc.openState.load(std::memory_order_acquire);
        if (result == MediaOpenResult::Pending) {
            // Keep the loading indicator alive with animated dots while the background open runs.
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - sc.openStartedAt).count();
            const int dots = static_cast<int>((elapsedMs / 400) % 4);
            std::string dispName = sc.webSuspended && !plexTitles_[slot].empty()
                                       ? plexTitles_[slot]
                                       : std::filesystem::path(formatName(sc.path)).filename().string();
            if (dispName.empty()) dispName = std::filesystem::path(sc.path).filename().string();
            renderer_.setScreenTitle(slot, "Loading " + dispName + std::string(static_cast<std::size_t>(dots), '.'), 2.0f);
            continue;
        }
        if (sc.openThread.joinable()) sc.openThread.join();
        sc.opening = false;
        sc.openState.store(MediaOpenResult::Pending, std::memory_order_relaxed);
        sc.open = result == MediaOpenResult::Opened;
        if (sc.open && sc.engine.hdrTags().active()) {
            // A thumbnail cached before the HDR conversion would stay pale: it is made again once.
            thumbnailCache_.noteHdrVideoOpened(sc.path);
        }
        const auto playlist = std::move(sc.playlistOpen);
        if (result == MediaOpenResult::PlaylistReady) {
            // Start the queue before attempting its first track. All track opens then share
            // the same skip, network pause and retry behavior.
            sc.videoPlaylist = false;
            sc.folderVideos.clear();
            sc.queue.setRepeat(musicRepeatFromInt(settings_.musicRepeat()));
            sc.queue.setShuffle(settings_.musicShuffle());
            const int start = playlist->startRow();
            setPlaylistQueue(sc.queue, playlist->entries, start);
            if (playlist->canWriteBack) {
                sc.linkedPlaylist = std::make_shared<LinkedPlaylist>(LinkedPlaylist{
                    playlist->sourcePath, std::filesystem::path(playlist->sourcePath).stem().string(),
                    std::move(playlist->sourceKey), std::move(playlist->entries), sc.queue.editRevision(),
                    false, std::move(playlist->metadata)
                });
            }
            sc.musicScreen = true;
            sc.musicTab = kMusicOpenTab;
            sc.musicSource = playlistMusicSource(playlist->sourcePath);
            playQueueTrack(slot, start);
            continue;
        }
        renderer_.setScreenTitle(slot, std::string(), 0.0f);
        finishLoadMedia(slot, playlist ? playlist->error : std::string());
        if (sc.open && sc.engine.dolbyVisionNoBaseLayer()) {
            // Dolby Vision without a compatible base layer: not converted (docs/HDR_TO_SDR.md).
            // No file name: the message says what the viewer sees.
            renderer_.setScreenTitle(slot, "This Dolby Vision video can't be shown with the right colors.", 8.0f);
        }
    }
}

// A playlist file's music for a queue (on a worker: the file may be on a share). False: it is an HLS
// stream after all (opened as media). Vault tracks are left out; a playlist that lost none of its
// entries can be saved back.
bool App::readMusicPlaylist(const std::string& path, PlaylistOpen& playlist) {
    const auto cancelled = [&] { return playlist.cancelled.load(std::memory_order_acquire); };
    if (path.find("://") == std::string::npos && std::filesystem::path(path).is_relative()) {
        std::error_code ec;
        const auto absolute = std::filesystem::absolute(path, ec);
        if (!ec) playlist.sourcePath = absolute.lexically_normal().string();
    }
    ParsedPlaylist parsed = cancelled() ? ParsedPlaylist{}
        : readPlaylistFile(playlist.sourcePath, cancelled, &playlist.error);
    if (parsed.hls) return false;
    if (cancelled()) {
        playlist.error = "cancelled";
    } else if (parsed.ok) {
        for (PlaylistEntry& entry : parsed.entries) {
            if (!playlistContainsVaultPath({entry.path}) && isAudioFile(formatName(entry.path))) {
                playlist.entries.push_back(std::move(entry));
            }
        }
        if (playlist.entries.empty()) {
            playlist.error = "playlist contains no playable music";
        } else if (playlist.entries.size() == parsed.entries.size() &&
                   !playlistContainsVaultPath({playlist.sourcePath})) {
            // Queue saves replace the entire file, so a filtered queue cannot write back.
            playlist.canWriteBack = true;
            playlist.sourceKey = playlistSourceKey(playlist.sourcePath);
            playlist.metadata = std::move(parsed.metadata);
        }
    } else if (playlist.error.empty()) {
        playlist.error = "playlist is empty or invalid";
    }
    return true;
}

// A file has opened on `slot`: look for its subtitle files on the worker. `play`: the Plex / Jellyfin
// hand-off it came from (the server's external subtitles), else null.
void App::startSubtitleLookup(int slot, const BrowserHost::PlexPlay* play) {
    ScreenState& sc = screens_[slot];
    sc.extraSubs.clear();
    ++sc.subLookupSerial;  // an answer still on its way for the previous file no longer counts
    sc.subWantedServerId = -1;
    sc.subWantedIndex = -1;
    SubtitleFinder::Job job;
    job.slot = slot;
    job.serial = sc.subLookupSerial;
    if (play != nullptr) {
        for (const auto& x : play->externalSubs) {
            ServerSubtitle s;
            s.id = x.id;
            s.url = x.url;
            s.codec = x.codec;
            s.language = x.language;
            s.title = x.title;
            s.forced = x.forced;
            s.hearingImpaired = x.hearingImpaired;
            job.server.push_back(std::move(s));
        }
        // Chosen on the page, unless a track inside the file was (that one is on already).
        if (play->subtitleStream < 0) sc.subWantedServerId = play->externalSubSelected;
        job.wantedServerId = sc.subWantedServerId;
    } else if (subsources::needsLookup(sc.path)) {
        job.videoPath = sc.path;
    }
    if (!job.videoPath.empty() || !job.server.empty()) subtitleFinder_.request(std::move(job));
}

// Puts the screen's found subtitle files into its engine's track list (after every open of the file).
void App::addFoundSubtitles(int slot) {
    ScreenState& sc = screens_[slot];
    for (const SubtitleSource& s : sc.extraSubs) {
        MediaEngine::StreamInfo info;
        info.label = s.label;
        info.language = s.language;
        info.flags = s.flags;
        info.title = (s.flags & MediaEngine::StreamInfo::kFromServer) ? s.label : s.fileName;
        const int index = sc.engine.addSubtitleData(info, s.fileName, s.data);
        // The server's subtitle that was on in the page, when nothing else has been chosen meanwhile.
        if (index >= 0 && s.serverId >= 0 && s.serverId == sc.subWantedServerId && sc.subtitleChoice < 0) {
            sc.engine.setSubtitleStream(index);
            sc.subtitleChoice = sc.engine.subtitleStream();
            sc.subtitleLogged = false;
            sc.subWantedServerId = -1;
            PIXELVR_LOG_INFO("Subtitles: screen %d shows the server's subtitle chosen on the page", slot + 1);
        }
        // The file picked by hand for this video last time.
        if (index >= 0 && index == sc.subWantedIndex && sc.subtitleChoice < 0) {
            sc.engine.setSubtitleStream(index);
            sc.subtitleChoice = sc.engine.subtitleStream();
            sc.subtitleLogged = false;
            sc.subWantedIndex = -1;
        }
    }
}

void App::pollSubtitleLookups() {
    SubtitleFinder::Result r;
    while (subtitleFinder_.take(r)) {
        if (r.slot < 0 || r.slot >= VulkanRenderer::kMaxVideoSlots) continue;
        ScreenState& sc = screens_[r.slot];
        if (r.serial != sc.subLookupSerial) continue;  // for a file that is no longer on this screen
        sc.extraSubs = std::move(r.found);
        // While the file is being reopened (a track switch) the engine belongs to the open thread:
        // finishLoadMedia adds them then.
        if (sc.open && !sc.opening && !sc.openAbandoned) {
            addFoundSubtitles(r.slot);
            // The preferred-subtitles setting found nothing inside the file: the found files are candidates too.
            if (sc.subtitleAuto && sc.subtitleChoice < 0) {
                const int pick = preferredSubtitleTrack(r.slot);
                if (pick >= 0) {
                    sc.engine.setSubtitleStream(pick);
                    sc.subtitleChoice = sc.engine.subtitleStream();
                    sc.subtitleLogged = false;
                    if (sc.subtitleChoice == pick) noteAutoSubtitle(r.slot, pick);
                }
            }
        }
    }
}

// MU1 stage 6: one app-wide counter for the lyric view serial (ScreenState::musicLyricViewSerial),
// so a serial never repeats in a screen slot when states move between slots. Starts at 1: the
// renderer's empty wrap cache holds 0.
[[maybe_unused]] static uint64_t nextMusicLyricViewSerial() {
    static std::atomic<uint64_t> counter{0};
    return counter.fetch_add(1, std::memory_order_relaxed) + 1;
}

static const char* musicQueuePauseMessage(MusicOpenFailure failure, const std::string& why) {
    if (failure == MusicOpenFailure::PauseLogin) {
        return why.find("not accepted") != std::string::npos
                   ? "Share login refused (queue paused)"
                   : "Share login required (queue paused)";
    }
    return "Network error loading track (queue paused)";
}

void App::finishLoadMedia(int slot, const std::string& playlistError) {
    ScreenState& sc = screens_[slot];
    const std::string path = sc.path;
    const bool fromQueue = sc.openFromQueue;
    const bool sameFile = sc.openSameFile;
    const bool isPlex = sc.openPlex;
    const BrowserHost::PlexPlay plexPlay = sc.openPlexPlay;
    const double explicitSeek = sc.openSeekPos;
    const bool startPaused = sc.openStartPaused;
    const bool openMusicFolder = sc.openMusicFolder;
    std::vector<std::string> openMusicList = std::move(sc.openMusicList);
    sc.openPlex = false;
    sc.openSeekPos = -1.0;
    sc.openStartPaused = false;
    sc.openMusicFolder = false;
    sc.openMusicList.clear();
    sc.openedAt = std::chrono::steady_clock::now();  // (a playlist step waits a moment after this)
    // Started from the Music tab, which is still there: what goes wrong is said on it, not only on the screen
    // behind it. (Until a track plays, or the queue pauses.)
    const bool libraryStart = std::exchange(sc.musicLibraryStart, false);

    if (!sc.open) {
        // Clear stale video from the previous clip so the renderer shows black
        // instead of the last decoded frame of the old file.
        const std::string why = !playlistError.empty() ? playlistError : sc.engine.lastError();
        lastLoadFailed_ = true;
        if (fromQueue) {  // the queue pauses on network/login failures or skips broken files
            const MusicOpenFailure fail = classifyMusicOpenFailure(path, why);
            if (fail == MusicOpenFailure::Cancelled) return;
            PIXELVR_LOG_WARN("Failed to open (%s): %s", log::shown(why).c_str(), log::shown(VaultManager::forLog(path)).c_str());
            if (fail == MusicOpenFailure::PauseNetwork || fail == MusicOpenFailure::PauseLogin) {
                sc.musicNetworkPaused = true;
                sc.musicScreen = true;
                sc.openQueueTries = 0;
                sc.musicPauseMessage = musicQueuePauseMessage(fail, why);
                renderer_.setScreenTitle(slot, sc.musicPauseMessage, 8.0f, true);
                updateMusicView(slot);
#ifdef PIXELVR_HAVE_FREETYPE
                if (libraryStart && musicTabShown()) {
                    // (As for the side panel: a missing login is asked for, the queue goes on once it works.)
                    const std::size_t cut = path.find_last_of('/');
                    if (fail == MusicOpenFailure::PauseLogin && isRemotePath(path) && cut != std::string::npos &&
                        !shareLogin_.active && !actionMenu_.visible && !textEntry_.active) {
                        openShareLogin(path.substr(0, cut), why.find("not accepted") != std::string::npos);
                        if (shareLogin_.active) shareLogin_.resumeMusicScreen = slot;
                    } else {
                        showNotice(sc.musicPauseMessage, true, VaultManager::isPrivatePath(path));
                    }
                }
#endif
                return;
            }
            // Broken/missing file: skip to the next track and say so once that plays.
            ++sc.skippedTracks;
            sc.skippedNote = sc.skippedTracks == 1
                                 ? "Skipped " + std::filesystem::path(formatName(path)).filename().string() + ": " + why
                                 : "Skipped " + std::to_string(sc.skippedTracks) + " tracks that can't be played";
            const int next = sc.queue.next(false);
            if (next >= 0 && sc.openQueueTries + 1 < sc.queue.size()) {
                ++sc.openQueueTries;
                sc.musicLibraryStart = libraryStart;  // (still that start: the next track is tried)
                playQueueTrack(slot, next);
            } else {
                closeMedia(slot);
                sc.skippedTracks = 0;
                sc.skippedNote.clear();
#ifdef PIXELVR_HAVE_FREETYPE
                if (why != "cancelled") {  // none of them plays: say so in the file browser
                    // (The reason may name the server: hidden once the vault locks for a private track.)
                    showNotice("None of the tracks here can be played: " + why, true, VaultManager::isPrivatePath(path));
                    if (openScreenCount() == 0) browser_.open();
                }
#endif
            }
            return;
        }
        // (The title the page sent, before the hand-off is undone.)
        const std::string webTitle = !plexTitles_[slot].empty() ? plexTitles_[slot] : plexPlay.title;
        if (returnFromPlex(slot)) {
            PIXELVR_LOG_WARN("Failed to open (%s): %s", log::shown(why).c_str(), log::shown(VaultManager::forLog(path)).c_str());
            // Back on the page: say why nothing plays.
            if (why != "cancelled") {
                renderer_.setScreenTitle(slot, "Can't play " + (webTitle.empty() ? std::string("this") : webTitle) +
                                                   (why.empty() ? std::string() : ": " + why),
                                         8.0f, true);
            }
            return;
        }
        // Another video of the playlist was tapped on the filmstrip while this one was opening: that one plays then.
        std::string step = sc.videoPlaylist && why != "cancelled" && !actionMenu_.visible ? sc.stepPath : std::string();
        if (!step.empty() && looksImmersive(step) && otherScreensOpen(slot)) step.clear();  // (it would have to ask)
        std::vector<std::string> stepList = step.empty() ? std::vector<std::string>{} : sc.folderVideos;
        closeMedia(slot);
        PIXELVR_LOG_WARN("Failed to open (%s): %s", log::shown(why).c_str(), log::shown(VaultManager::forLog(path)).c_str());
        if (!step.empty()) {
            pendingPlayFolderPath_ = step;
            pendingPlayFolderList_ = std::move(stepList);
            loadMedia(step, slot);
            if (lastLoadFailed_) clearPendingPlayFolder();
            return;
        }
#ifdef PIXELVR_HAVE_FREETYPE
        if (why != "cancelled") {
            // Say so in the file browser instead of silently doing nothing.
            const std::string text = "Can't play " + std::filesystem::path(path).filename().string() + ": " + why;
            if (libraryStart && musicTabShown()) showNotice(text, true, VaultManager::isPrivatePath(path));
            else browser_.setStatus(text);
            if (sc.openPlaylistStep) {
                // A step of the screen's folder playlist nobody asked for: the reason shows on the
                // screen itself; it opens no browser, login dialog or selection.
                renderer_.setScreenTitle(slot, text, 8.0f, true);
            } else {
                if (!fromQueue) browser_.setOpen(true);
                // The share's login is missing or was refused (a password changed on the server, say):
                // ask for it right here, and play the video once it works.
                const bool loginWhy = why.find("(open the share in Files to sign in)") != std::string::npos;
                const std::size_t cut = path.find_last_of('/');
                if (loginWhy && isRemotePath(path) && cut != std::string::npos && !shareLogin_.active &&
                    !actionMenu_.visible && !textEntry_.active) {
                    openShareLogin(path.substr(0, cut), why.find("not accepted") != std::string::npos);
                    if (shareLogin_.active) shareLogin_.playAfter = path;
                }
            }
        }
#endif
        return;
    }
    sc.openQueueTries = 0;
    sc.engine.setPaused(startPaused);
    if (!sc.skippedNote.empty()) {  // tracks of the queue skipped on the way here
        renderer_.setScreenTitle(slot, sc.skippedNote, 5.0f, true);
        if (libraryStart && musicTabShown()) showNotice(sc.skippedNote, true, VaultManager::isPrivatePath(path));
        sc.skippedNote.clear();
    }
    sc.skippedTracks = 0;

    const bool privatePath = VaultManager::isPrivatePath(path) || sc.webSuspended;
    // A bench run (pixelvr --bench) neither reads nor moves playback memory (find() can re-key an
    // entry by fingerprint, which would hand the user's resume point to a test copy).
    const PlaybackMemory::Entry* remembered =
        (privatePath || !benchScriptPath_.empty()) ? nullptr : playbackMemory_.find(path, sc.fingerprint);
    VulkanRenderer::ProjectionMode proj = VulkanRenderer::ProjectionMode::Flat;
    VulkanRenderer::StereoMode stereo = VulkanRenderer::StereoMode::Mono;
    bool stereoFromName = false;
    LensShape lens;
    detect_format(formatName(path), proj, stereo, stereoFromName, lens);
    // The order of trust (docs/VR_FISHEYE.md section 8): a format picked by hand and remembered,
    // then the name (a lens word: fisheye with its angle), then the size guess (VR180 equirect
    // only, never fisheye), then the file's metadata, and finally the metadata's equirect bounds
    // as the angle of a file the steps above made immersive whose name says no angle.
    const bool nameSaidFlat = proj == VulkanRenderer::ProjectionMode::Flat;

    // Refine the stereo layout from the frame aspect ratio when the filename did
    // not state it: once the projection is a VR type the aspect is unambiguous
    // (360 mono 2:1, SBS 4:1, OU 1:1; 180 mono 1:1, SBS 2:1, OU 1:2).
    const int w = sc.engine.width();
    const int h = sc.engine.height();

    // If filename did not indicate VR, check if probed dimensions reveal VR180
    if (proj == VulkanRenderer::ProjectionMode::Flat && h > 0) {
        if (is_vr180_media(formatName(path), w, h)) {
            proj = VulkanRenderer::ProjectionMode::Equirect180;
            if (!stereoFromName) {
                stereo = VulkanRenderer::StereoMode::SideBySide;
            }
        }
    }

    if (!stereoFromName && h > 0) {
        const float ar = static_cast<float>(w) / static_cast<float>(h);
        if (proj == VulkanRenderer::ProjectionMode::Equirect360) {
            stereo = ar >= 3.0f   ? VulkanRenderer::StereoMode::SideBySide
                     : ar <= 1.3f ? VulkanRenderer::StereoMode::TopBottom
                                  : VulkanRenderer::StereoMode::Mono;
        } else if (proj == VulkanRenderer::ProjectionMode::Equirect180) {
            stereo = ar >= 1.6f   ? VulkanRenderer::StereoMode::SideBySide
                     : ar <= 0.7f ? VulkanRenderer::StereoMode::TopBottom
                                  : VulkanRenderer::StereoMode::Mono;
        } else {  // Flat: full-frame SBS roughly doubles the width.
            stereo = ar >= 2.9f ? VulkanRenderer::StereoMode::SideBySide
                                : VulkanRenderer::StereoMode::Mono;
        }
    }

    // No layout in the name: the file's own 3D / VR metadata, else what the
    // picture check found (now, or once the thumbnail worker has looked).
    const bool remoteStream = isRemotePath(path);
    sc.formatPending = false;
    const FormatHint meta = sc.engine.audioOnly() ? FormatHint{} : sc.engine.formatHint();
    if (!stereoFromName && !sc.engine.audioOnly()) {
        int hintStereo = meta.stereo;
        if (meta.projection > 0 && proj == VulkanRenderer::ProjectionMode::Flat) {
            proj = static_cast<VulkanRenderer::ProjectionMode>(meta.projection);
            if (meta.stereo < 0) {
                // No layout in the file either. A plain 180 keeps the old rule (VR180 is usually
                // SBS); any other span the bounds gave decides by the frame's shape, as the name
                // and the size guess do above (a mono wide-angle picture must not be split
                // between the eyes).
                const bool spanSaid = meta.hAngle > 0 && (meta.hAngle != 180 || meta.vAngle != 180);
                if (spanSaid && h > 0) {
                    const float ar = static_cast<float>(w) / static_cast<float>(h);
                    hintStereo = ar >= 1.6f ? 1 : ar <= 0.7f ? 2 : 0;
                } else {
                    hintStereo = (meta.projection == 2) ? 1 : 0;
                }
            }
        }
        if (hintStereo < 0 && proj == VulkanRenderer::ProjectionMode::Flat &&
            stereo == VulkanRenderer::StereoMode::Mono) {
            ThumbnailCache::MediaMeta tm;
            if (thumbnailCache_.getMeta(path, tm) && tm.stereoHint >= 0) {
                hintStereo = tm.stereoHint;
            } else if (!sc.webSuspended) {
                // (A share's thumbnail is asked for in the main loop: it needs the size and date from a listing.)
                sc.formatPending = true;
                sc.formatAskedAt = {};
                if (!remoteStream) thumbnailCache_.request(path, true);
            }
        }
        if (hintStereo >= 0) {
            stereo = static_cast<VulkanRenderer::StereoMode>(hintStereo);
            if (hintStereo > 0) PIXELVR_LOG_INFO("Format from the file: stereo %d", hintStereo);
        }
    }
    // Side by side with nearly square eyes in a very high frame: VR180, not a flat 3D film.
    if (proj == VulkanRenderer::ProjectionMode::Flat && h > 0 &&
        is_vr180_media(formatName(path), w, h, static_cast<int>(stereo))) {
        proj = VulkanRenderer::ProjectionMode::Equirect180;
    }
    // The equirect bounds give the span of a file the steps above made immersive whose name says
    // no angle (docs/VR_FISHEYE.md section 8, step 5) — whatever layout word the name carries.
    // Kept, so that picking a VR180 row or Fisheye: Off comes back to it.
    sc.fileSpan = LensShape{};
    if (nameSaidFlat && meta.projection == 2 && meta.hAngle > 0) {
        sc.fileSpan.hAngle = meta.hAngle;
        sc.fileSpan.vAngle = meta.vAngle;
    }
    if (proj == VulkanRenderer::ProjectionMode::Equirect180 && !lens.fisheye && sc.fileSpan != LensShape{}) {
        lens = sc.fileSpan;
    }
    // A format the viewer picked by hand for this file wins over detection.
    const bool byHandBefore = sc.formatByHand;
    sc.formatByHand = false;
    if (remembered != nullptr && remembered->projection >= 0 && remembered->stereo >= 0) {
        proj = static_cast<VulkanRenderer::ProjectionMode>(remembered->projection);
        stereo = rendererStereo(remembered->stereo);
        lens = remembered->lens;
        // (An equirect choice is remembered without a span: the file's own applies.)
        if (proj == VulkanRenderer::ProjectionMode::Equirect180 && lens == LensShape{}) lens = sc.fileSpan;
        sc.formatByHand = true;
        sc.formatPending = false;
    } else if (sameFile) {
        proj = static_cast<VulkanRenderer::ProjectionMode>(sc.projection);
        stereo = rendererStereo(sc.stereo);
        lens = sc.lens;
        // (One picked for a vault file is only kept while it plays.)
        sc.formatByHand = byHandBefore;
        if (byHandBefore) sc.formatPending = false;
    }
    // Dimension-based detection can turn a file immersive only after opening:
    // move it to the main screen in that case.
    if (slot > 0 && proj != VulkanRenderer::ProjectionMode::Flat) {
        // A Play Folder playlist goes along (the main screen takes it up as a Play Folder start), and the video
        // tapped on the filmstrip meanwhile.
        const std::string step = sc.videoPlaylist ? sc.stepPath : std::string();
        if (sc.videoPlaylist && !sc.folderVideos.empty()) {
            pendingPlayFolderPath_ = path;
            pendingPlayFolderList_ = std::move(sc.folderVideos);
        }
        sc.folderVideos.clear();
        sc.videoPlaylist = false;
        sc.stepPath.clear();
        sc.engine.close();
        sc.open = false;
        sc.path.clear();
        sc.muted = false;
        // Free the extra screen completely (frame, placement, layout position).
        renderer_.clearVideo(slot);
        VulkanRenderer::ScreenPlacement freed = renderer_.screenPlacement(slot);
        freed.active = false;
        renderer_.setScreenPlacement(slot, freed);
        leaveArrangement(slot);
        loadMedia(path, 0);
        if (!step.empty() && screens_[0].opening && screens_[0].videoPlaylist) screens_[0].stepPath = step;
        return;
    }
    if (sameFile && sc.stereo == 3 && !sc.engine.frameSequential()) {
        renderer_.setScreenTitle(slot, "Not frame-sequential: needs a doubled frame rate (48 / 50 / 60 fps)", 6.0f);
        stereo = VulkanRenderer::StereoMode::Mono;
    }
    sc.projection = static_cast<int>(proj);
    sc.stereo = sc.engine.frameSequential() ? 3 : static_cast<int>(stereo);  // FS3D shows as its own format
    // "Right eye first" in the file (Matroska), in the layout it is shown in: swapped, unless switched off by hand.
    sc.fileSwapped = meta.rightFirst && meta.stereo == sc.stereo;
    if (!sameFile && sc.fileSwapped && (remembered == nullptr || !remembered->keepEyes)) sc.swapEyes = true;
    sc.lens = lens;
#ifdef PIXELVR_ENABLE_DEPTH3D
    releaseIneligibleDepth3DOwner();
    if (depth3dOwnership_.onOpen(slot, depth3dEffectiveEnabled(), depth3dEligibleForScreen(slot), sameFile)) {
        resetDepth3DInput(slot);
    }
#endif
    renderer_.setPixelAspect(slot, sc.engine.pixelAspect());  // non-square pixels: the display shape
    // Subtitles: the same file again (a track switch) keeps the choice; a Plex / Jellyfin play takes the
    // track chosen on the page; a file whose track (or "off") was picked by hand before gets that again;
    // anything else gets what the preferred-subtitles setting picks (nothing while it is Off).
    if (!sameFile) {
        const bool byHand = remembered != nullptr && remembered->subtitle != PlaybackMemory::kNoSubtitleChoice;
        sc.subtitleAuto = !(isPlex && sc.webSuspended) && !byHand;
        sc.subtitleChoice = (isPlex && sc.webSuspended) ? plexPlay.subtitleStream : (byHand ? remembered->subtitle : -1);
    }
    // Subtitle files outside the file: looked for in the background; after a reopen, added again
    // (before the pick below, so they are candidates).
    if (!sameFile) startSubtitleLookup(slot, (isPlex && sc.webSuspended) ? &plexPlay : nullptr);
    else addFoundSubtitles(slot);
    int autoSubtitle = -1;  // the track the setting switched on just now (for the note)
    if (sc.subtitleAuto) {  // (again after an audio track switch: "same as audio" follows the new language)
        const int before = sameFile ? sc.subtitleChoice : -1;
        sc.subtitleChoice = preferredSubtitleTrack(slot);
        if (sc.subtitleChoice != before) autoSubtitle = sc.subtitleChoice;
    }
    const int wantedSubtitle = sc.subtitleChoice;
    sc.engine.setSubtitleStream(sc.subtitleChoice);
    sc.subtitleChoice = sc.engine.subtitleStream();  // (-1 when that track is not a usable one)
    // A remembered file that the background lookup brings is not in the list yet: addFoundSubtitles
    // switches it on when it arrives.
    if (!sameFile && !sc.subtitleAuto && !(isPlex && sc.webSuspended) && sc.subtitleChoice < 0 &&
        wantedSubtitle >= MediaEngine::kExternalSubtitleBase) {
        sc.subWantedIndex = wantedSubtitle;
    }
    if (autoSubtitle >= 0 && sc.subtitleChoice == autoSubtitle) noteAutoSubtitle(slot, autoSubtitle);
    // Letterbox bars: measured in the background (films on network shares too: a few short reads over
    // a second connection; most films people keep on a NAS are letterboxed).
    sc.letterbox = 0.0f;
    renderer_.setLetterbox(slot, 0.0f);
    if (slot == 0) applyScreenSize(false);  // (for this video's shape, without the last one's bars)
    // Vault files are measured too, but their result stays in memory (nothing about them on disk).
    const bool vaultFile = VaultManager::isPrivatePath(path);
    sc.letterboxPending = !sc.engine.audioOnly() && (!privatePath || sc.webSuspended || vaultFile);
    if (sc.letterboxPending) letterboxDetector_.request(path, vaultFile);
    if (slot == 0) {
        renderer_.setProjectionMode(proj);
        renderer_.setLensShape(lens);
        renderer_.setStereoMode(stereo);
        if (proj != VulkanRenderer::ProjectionMode::Flat) {
            // Immersive plays alone: the other screens close (usually asked
            // first, see playFromBrowser; this catches a format found only
            // now, from the picture size).
            for (int i = 1; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                if (!yieldMusicScreen(i) && slotActive(i)) closeMedia(i);
            }
        }
    } else {
        VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(slot);
        if (!pl.active) {
            placeNewScreen(slot);
            pl = renderer_.screenPlacement(slot);
        }
        pl.active = true;
        pl.stereo = stereo;
        renderer_.setScreenPlacement(slot, pl);
    }
    if (proj == VulkanRenderer::ProjectionMode::Flat) joinArrangement(slot);
    // Explicit seek (track switch / FS3D toggle) or resume where this file was left.
    const double resumeAt = remembered != nullptr ? remembered->resumeAt(sc.engine.ownClockStart()) : 0.0;
    if (explicitSeek > 0.5 && (sc.engine.duration() <= 0.0 || explicitSeek < sc.engine.duration())) {
        sc.engine.seek(explicitSeek);
    } else if (!sameFile && (!fromQueue || (libraryStart && sc.musicSource.kind != MusicSource::Kind::Playlist)) &&
               resumeAt > 0.0 && (sc.engine.duration() <= 0.0 || resumeAt < sc.engine.duration())) {
        sc.engine.seek(resumeAt);
        PIXELVR_LOG_INFO("Resuming %s at %.1fs", log::shown(VaultManager::forLog(path)).c_str(), resumeAt);
    }
    // Opening a single music file plays only that file; Play Folder queues the folder.
    if (sc.engine.audioOnly()) {
        AudioTags tags = sc.engine.audioTags();
        if (tags.duration <= 0.0 && sc.engine.duration() > 0.0) tags.duration = sc.engine.duration();
        sc.musicScreen = true;
        sc.musicNetworkPaused = false;
        sc.musicHeldPaused = startPaused;
        sc.musicTags = tags;
        sc.musicFormatLine = sc.engine.audioFormatLine();  // MU1 stage 6
        sc.musicLyricsScroll = 0;
        // (Not for the same music opened again where it was: another audio track.)
        if (!fromQueue && !(sameFile && explicitSeek >= 0.0)) sc.musicTab = kMusicOpenTab;
        // playQueueTrack selects a row before starting its open. Queue edits keep that
        // row current even when its index changes or other rows have the same path.
        const int existing = fromQueue ? sc.queue.current() : -1;
        const MusicOpenQueuePlan qPlan =
            planMusicOpenQueue(path, fromQueue, existing, openMusicFolder, openMusicList);
        if (qPlan.action == MusicOpenQueuePlan::Action::UpdateExisting) {
            sc.queue.updateTrackTags(qPlan.current, path, tags);
            sc.queue.startProbe();
        } else if (qPlan.action == MusicOpenQueuePlan::Action::SetList) {
            sc.queue.setRepeat(musicRepeatFromInt(settings_.musicRepeat()));
            sc.queue.setShuffle(settings_.musicShuffle());
            sc.queue.set(qPlan.tracks, qPlan.current, &tags);
            sc.musicPlayedFolded = true;  // (decision 4: a new queue starts with its played rows folded)
        } else {
            sc.queue.setRepeat(musicRepeatFromInt(settings_.musicRepeat()));
            sc.queue.setShuffle(settings_.musicShuffle());
            buildMusicQueue(slot, path, &tags);
            sc.musicPlayedFolded = true;
        }
        sc.musicScroll.revealPending = true;
        if (!(sameFile && explicitSeek >= 0.0)) noteMusicPlayed(slot);
        updateMusicView(slot);
    } else {
        sc.musicScreen = false;
        sc.linkedPlaylist.reset();
        sc.musicNetworkPaused = false;
        sc.musicHeldPaused = false;
        sc.musicScroll = {};
        sc.musicPlayedFolded = true;
        sc.musicTags = {};
        sc.musicFormatLine.clear();  // MU1 stage 6
        sc.musicLyrics = {};
        sc.musicLyricsSerial = 0;
        sc.musicLyricLines.clear();
        sc.musicLyricsScroll = 0;
        // Online lyrics: forgotten with the music (the next update cancels a running lookup).
        sc.musicOnlinePath.clear();
        sc.musicOnlineState = 0;
        sc.musicOnlineLyrics = {};
        sc.musicLyricsFromOnline = false;
        if (!sc.queue.empty()) sc.queue.clear();
    }
    // The loaded screen becomes the selected one (publishes its track lists and
    // format to the settings / HUD). The queue moving on keeps the selection, and so does a folder
    // playlist step on another screen: it must not take over the UI at a video's end.
    if ((!fromQueue && !sc.openPlaylistStep) || slot == selectedScreen_) selectScreen(slot);
    sc.seenDecoderChanges = sc.engine.decoderChanges();  // (open() itself is reported below)
    sc.earlyEndShown = false;
    static const char* const kProj[] = {"flat", "360", "180"};
    static const char* const kStereo[] = {"mono", "SBS", "TB"};
    PIXELVR_LOG_INFO("Loaded %s on screen %d (%dx%d, %s/%s)", log::shown(VaultManager::forLog(path)).c_str(), slot + 1, w, h,
                     kProj[static_cast<int>(proj)],
                     kStereo[static_cast<int>(stereo)]);
    // Software decoding forced by someone else's decoder session: say so,
    // since at 4K+ that means stutter the viewer would otherwise blame on us.
    const std::string blockedBy = sc.engine.hardwareBlockedBy();
    if (sc.engine.decoderFailed()) {
        // Gave up already, before this point (the decode thread starts inside open()): say so here,
        // updateStalls only reports changes after the count taken above.
        bool steamHolds = false;
        for (const MediaEngine::DecoderHolder& hd : MediaEngine::decoderHolderList()) steamHolds |= hd.steamHelper;
        PIXELVR_LOG_WARN("Playback: screen %d stopped: %s", slot + 1, log::shown(sc.engine.lastError()).c_str());
        // (Asked even with a dialog open - askConfirm stacks over it - so the question cannot fail to
        // appear; a dialog already up is not a reason to stay silent.)
        if (steamHolds && !decoderFree_) {
            askFreeDecoder(slot, true);
        } else {
            renderer_.setScreenTitle(slot, "Cannot play: " + sc.engine.lastError(), 15.0f, true);
        }
    } else if (!blockedBy.empty() && static_cast<long long>(w) * h >= 3840LL * 2000LL) {
        bool steamHolds = false;
        for (const MediaEngine::DecoderHolder& hd : MediaEngine::decoderHolderList()) steamHolds |= hd.steamHelper;
        const bool askedJustNow = decoderFreeAskedPath_ == path &&
                                  std::chrono::steady_clock::now() - decoderFreeAskedAt_ < std::chrono::seconds(60);
        if (steamHolds && !askedJustNow && !decoderFree_) {
            // Steam's web helper keeps a session for a video in its menus (even a paused or
            // hidden one): offer to end that helper process, Steam starts it again.
            askFreeDecoder(slot, false);
        } else {
            // (Short enough for the two lines of the title pill.)
            const std::string msg = "Software decoding: hardware decoder busy (" + blockedBy +
                                    (steamHolds ? "). Restart SteamVR to free it" : "). Close that video or restart Steam");
            renderer_.setScreenTitle(slot, msg, 12.0f, true);
        }
        PIXELVR_LOG_WARN("Software decoding: hardware decoder busy (%s)", blockedBy.c_str());
    }
    if (isPlex && sc.webSuspended) {
        if (plexPlay.offset > 0.5 && (sc.engine.duration() <= 0.0 || plexPlay.offset < sc.engine.duration() - 5.0)) {
            sc.engine.seek(plexPlay.offset);
        }
        const auto now = std::chrono::steady_clock::now();
        hudDismissed_ = false;  // the dock shows, with the hint above it
        lastControllerActivity_ = now;
        renderer_.setDockHint(plexPlay.service == "jellyfin" ? "Press Stop to return to Jellyfin"
                                                             : "Press Stop to return to Plex",
                              8.0f);
        renderer_.setScreenTitle(slot, plexPlay.episodeInfo, plexPlay.episodeInfo.empty() ? 0.0f : 5.0f);
        sc.plexReportAt = now + std::chrono::seconds(10);
        webHosts_[slot].plexTimeline("playing", static_cast<int64_t>(plexPlay.offset * 1000.0));
        PIXELVR_LOG_INFO("Plex: playing \"%s\" on screen %d", log::shown(plexPlay.title).c_str(), slot + 1);
    }
}

int App::preferredSubtitleTrack(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    ScreenState& sc = screens_[slot];
    const SubtitleMode mode = static_cast<SubtitleMode>(settings_.subtitleMode());
    if (mode == SubtitleMode::Off || sc.engine.audioOnly()) return -1;
    // "Same as audio" is the language of the audio track that plays.
    return pickSubtitleTrack(subtitleCandidates(sc.engine), mode, settings_.subtitleLanguage(),
                             playingAudioLanguage(sc.engine));
#else
    (void)slot;
    return -1;
#endif
}

void App::noteAutoSubtitle(int slot, int track) {
#ifdef PIXELVR_HAVE_MEDIA
    using SI = MediaEngine::StreamInfo;
    for (const SI& st : screens_[slot].engine.subtitleStreams()) {
        if (st.index != track) continue;
        const std::string lang = subtitleTrackLanguage(st);
        const bool forced = (st.flags & SI::kForced) != 0;
        // Says why subtitles appear, and where to change it.
        renderer_.setScreenTitle(slot,
                                 "Subtitles: " + languageName(lang) + (forced ? " (foreign parts only)" : "") +
                                     ". Preferred in Settings, change in Tracks",
                                 6.0f);
        PIXELVR_LOG_INFO("Subtitles: screen %d track %d picked by the preferred-subtitles setting", slot + 1, track);
        return;
    }
#else
    (void)slot;
    (void)track;
#endif
}

void App::switchTracks(bool byLanguage) {
    if (cur().path.empty() || !cur().open || cur().picture) return;  // not while it is still opening (the open thread reads these)
    const double pos = cur().engine.position();
    const bool paused = cur().engine.paused();
    if (byLanguage) {
        cur().engine.setPreferredAudioLanguage(settings_.audioLanguage());
        cur().engine.setPreferredAudioStream(-1);
    } else {
        cur().engine.setPreferredAudioLanguage("");
        cur().engine.setPreferredAudioStream(settings_.selectedAudioStream());
    }
    cur().engine.setPreferredVideoStream(settings_.selectedVideoStream());
    loadMedia(cur().path, -1, false, false, true);  // a reload of the playing file: keeps the preferences set above
    cur().openSeekPos = pos;
    cur().openStartPaused = paused;
}

void App::updateStats() {
    using clock = std::chrono::steady_clock;
    const auto now = clock::now();
    ++statsFrameAccum_;
    // A picture screen's clip decodes on its own engine; the video engine there is idle. While an open
    // thread owns an engine (a clip's or an abandoned video open's), its counters are not read at all.
    const MediaEngine* statsEngine =
        clipEngineOpening(cur())
            ? nullptr
            : ((cur().picture && cur().clip.engine() != nullptr) ? cur().clip.engine() : &cur().engine);
    if (lastStatsUpdate_.time_since_epoch().count() == 0) {
        lastStatsUpdate_ = now;
        statsLastDecoded_ = statsEngine != nullptr ? statsEngine->decodedFrames() : 0;
        return;
    }
    const double elapsed =
        std::chrono::duration<double>(now - lastStatsUpdate_).count();
    if (elapsed < 0.5) {
        return;  // refresh the readout ~twice a second
    }

    const double fps = statsFrameAccum_ / elapsed;
    const uint64_t dec = statsEngine != nullptr ? statsEngine->decodedFrames() : 0;
    if (dec >= statsLastDecoded_) {
        const double decFps =
            static_cast<double>(dec - statsLastDecoded_) / elapsed;
        decFpsEma_ = (decFpsEma_ > 0.0) ? decFpsEma_ * 0.6 + decFps * 0.4 : decFps;
    } else {
        decFpsEma_ = 0.0;  // decodedFrames reset on a new clip: restart the average
    }
    statsFrameAccum_ = 0;
    statsLastDecoded_ = dec;
    lastStatsUpdate_ = now;

    // Aggregate CPU load from /proc/stat deltas.
    float cpuPct = -1.0f;
    {
        std::ifstream f("/proc/stat");
        std::string cpu;
        unsigned long long u = 0, n = 0, s = 0, idle = 0, io = 0, irq = 0,
                           sirq = 0, steal = 0;
        if (f >> cpu >> u >> n >> s >> idle >> io >> irq >> sirq >> steal) {
            const unsigned long long idleAll = idle + io;
            const unsigned long long total =
                u + n + s + idle + io + irq + sirq + steal;
            if (cpuPrevTotal_ != 0 && total > cpuPrevTotal_) {
                const unsigned long long dtot = total - cpuPrevTotal_;
                const unsigned long long didle = idleAll - cpuPrevIdle_;
                cpuPct = 100.0f * static_cast<float>(dtot - didle) /
                         static_cast<float>(dtot);
            }
            cpuPrevTotal_ = total;
            cpuPrevIdle_ = idleAll;
        }
    }

    // RAM usage from /proc/meminfo.
    long memTotalKb = 0, memAvailKb = 0;
    {
        std::ifstream f("/proc/meminfo");
        std::string key, unit;
        long val = 0;
        while (f >> key >> val >> unit) {
            if (key == "MemTotal:") memTotalKb = val;
            else if (key == "MemAvailable:") { memAvailKb = val; break; }
        }
    }

    // Adreno GPU: the Frame runs the Turnip/msm driver (no kgsl sysfs), so report
    // the GPU clock from devfreq (the governor scales it with load; pegged at max
    // means GPU-bound).
    long gpuCurMhz = 0, gpuMaxMhz = 0;
    {
        std::ifstream cf("/sys/class/devfreq/3d00000.gpu/cur_freq");
        std::ifstream mf("/sys/class/devfreq/3d00000.gpu/max_freq");
        long cur = 0, mx = 0;
        if (cf >> cur) gpuCurMhz = cur / 1000000;
        if (mf >> mx) gpuMaxMhz = mx / 1000000;
    }

    char buf[160];
    statsLines_.clear();
    std::snprintf(buf, sizeof(buf), "FPS %.1f   (%.1f ms)", fps,
                  fps > 0.0 ? 1000.0 / fps : 0.0);
    statsLines_.emplace_back(buf);
    if (!xr_.swapchains().empty()) {
        // Adaptive resolution: the size rendered this frame, of the swapchain's.
        const ViewSwapchain& esc = xr_.swapchains()[0];
        // What is really rendered per eye, and why: the panel is 2160x2160.
        const int rw = esc.renderWidth > 0 ? esc.renderWidth : esc.width;
        const int rh = esc.renderHeight > 0 ? esc.renderHeight : esc.height;
        if (esc.width <= 2160) {
            std::snprintf(buf, sizeof(buf), "Eye %dx%d (native)", rw, rh);
        } else if (xr_.renderScale().fixed()) {
            std::snprintf(buf, sizeof(buf), "Eye %dx%d (fixed, above native)", rw, rh);
        } else {
            std::snprintf(buf, sizeof(buf), "Eye %dx%d (adaptive, up to %dx%d)", rw, rh, esc.width, esc.height);
        }
        statsLines_.emplace_back(buf);
    }
    if (cur().web) {
        // Browser screen: Chromium decodes on the CPU.
        const BrowserHost::VideoInfo& vi = webHosts_[selectedScreen_].videoInfo();
        if (vi.width > 0) {
            std::string codec = vi.codecs.substr(0, vi.codecs.find(" ("));  // "av01.0.08M.08"
            std::snprintf(buf, sizeof(buf), "Web video %dx%d  %s (CPU)", vi.width, vi.height,
                          codec.empty() ? "?" : codec.c_str());
            statsLines_.emplace_back(buf);
            std::snprintf(buf, sizeof(buf), "Dropped %d / %d frames", vi.dropped, vi.frames);
            statsLines_.emplace_back(buf);
        }
    } else if (cur().open && !clipEngineOpening(cur())) {
        // (A picture screen's clip is on its own engine; the video engine there is idle.)
        const MediaEngine* eng = cur().picture ? cur().clip.engine() : &cur().engine;
        if (eng != nullptr) {
            std::snprintf(buf, sizeof(buf), "Video %dx%d  %s", eng->width(), eng->height(), eng->codecName().c_str());
            statsLines_.emplace_back(buf);
            std::snprintf(buf, sizeof(buf), "Decode %.1f / %.2f fps", decFpsEma_, eng->frameRate());
            statsLines_.emplace_back(buf);
        }
    }
    if (cpuPct >= 0.0f) {
        std::snprintf(buf, sizeof(buf), "CPU %.0f%%", cpuPct);
        statsLines_.emplace_back(buf);
    }
    if (gpuMaxMhz > 0) {
        std::snprintf(buf, sizeof(buf), "GPU %ld/%ld MHz", gpuCurMhz, gpuMaxMhz);
    } else {
        std::snprintf(buf, sizeof(buf), "GPU n/a");
    }
    statsLines_.emplace_back(buf);
    // Watts (the power monitor runs while this overlay or the power log is on).
    if (power_.running()) {
        const PowerMonitor::Sample ps = power_.latest();
        if (ps.valid && ps.rails) {
            std::snprintf(buf, sizeof(buf), "Power %.2f W  (CPU %.2f  GPU %.2f  other %.2f)", ps.vph, ps.cpu,
                          ps.gpu, ps.other + ps.misc + ps.bob + ps.nsp);
            statsLines_.emplace_back(buf);
        }
        if (ps.valid && ps.battery) {
            if (ps.discharging) {
                std::snprintf(buf, sizeof(buf), "Battery %.2f W  %d %%  %.0f C%s", ps.batteryW, ps.batteryPct,
                              ps.batteryC, power_.logging() ? "  (logging)" : "");
            } else {
                std::snprintf(buf, sizeof(buf), "Battery charging  %d %%%s", ps.batteryPct,
                              power_.logging() ? "  (logging)" : "");
            }
            statsLines_.emplace_back(buf);
        }
    }
    // GPU time per frame (timestamp queries, ~0.5 s average) and the eye
    // pass's MSAA / visibility-mask state.
    {
        const VulkanRenderer::GpuTimes& gt = renderer_.gpuTimesRecent();
        if (gt.frames > 0) {
            std::snprintf(buf, sizeof(buf), "GPU eye %.2f  mdl %.2f  ui %.2f  vid %.2f = %.2f ms", gt.eye,
                          gt.models, gt.ui, gt.video, gt.total);
            statsLines_.emplace_back(buf);
            char msaa[16];
            if (renderer_.eyeMsaaSamples() <= 1 || gt.msaaPasses == 0) {
                std::snprintf(msaa, sizeof(msaa), "off");
            } else if (gt.msaaPasses == gt.eyePasses) {
                std::snprintf(msaa, sizeof(msaa), "%dx", renderer_.eyeMsaaSamples());
            } else {
                std::snprintf(msaa, sizeof(msaa), "mixed");
            }
            std::snprintf(buf, sizeof(buf), "Eye MSAA %s  mask %s", msaa,
                          gt.maskPasses == 0 ? "off" : (gt.maskPasses == gt.eyePasses ? "on" : "partial"));
            statsLines_.emplace_back(buf);
        } else if (!renderer_.gpuTimingSupported()) {
            statsLines_.emplace_back("GPU times n/a");
        }
    }
    if (memTotalKb > 0) {
        std::snprintf(buf, sizeof(buf), "RAM %ld / %ld MB",
                      (memTotalKb - memAvailKb) / 1024, memTotalKb / 1024);
        statsLines_.emplace_back(buf);
    }
    const auto fbStats = xr_.viewFallbackStats();
    if (fbStats.zeroLayerFrames > 0 || fbStats.posePartialFrames > 0 || fbStats.poseFullFallbackFrames > 0) {
        std::snprintf(buf, sizeof(buf), "Fallback: 0-layer %llu, partial %llu, full %llu",
                      static_cast<unsigned long long>(fbStats.zeroLayerFrames),
                      static_cast<unsigned long long>(fbStats.posePartialFrames),
                      static_cast<unsigned long long>(fbStats.poseFullFallbackFrames));
        statsLines_.emplace_back(buf);
    }
    const uint64_t ycbcrRebuilds = renderer_.ycbcrRebuildCount();
    if (ycbcrRebuilds > 0) {
        std::snprintf(buf, sizeof(buf), "YCbCr Rebuilds: %llu",
                      static_cast<unsigned long long>(ycbcrRebuilds));
        statsLines_.emplace_back(buf);
    }
}
#endif

namespace {
// Columns of the power log's state part (App::powerStateRow builds them in this order).
constexpr const char* kPowerStateHeader =
    "bench,render_fps,refresh_Hz,frame_Hz,eye,msaa,gpu_ms,gpu_eye_ms,gpu_ui_ms,gpu_video_ms,session,menus,dock,glow,"
    "screens,screen1,screen2,screen3";

std::string powerLogDir() {
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    std::string dir = n > 0 ? std::string(exe, static_cast<size_t>(n)) : std::string();
    dir = dir.empty() ? std::string(std::getenv("HOME") ? std::getenv("HOME") : ".") + "/PixelVRPlayer"
                      : dir.substr(0, dir.find_last_of('/'));
    return dir + "/logs";
}

// A CSV field: no commas or line breaks (codec names never have them; this is a guard).
std::string csvSafe(std::string s) {
    for (char& c : s) {
        if (c == ',' || c == '\n' || c == '\r' || c == '"') c = ' ';
    }
    return s;
}
}  // namespace

// Once a second: start / stop the monitor to match the settings and hand it what the app is
// doing. The state names no file, title or URL (codecs, sizes and flags only).
void App::updatePowerLog(std::chrono::steady_clock::time_point now) {
    if (xr_.sessionRunning()) ++powerFrames_;  // frames rendered (the idle branch passes too)
    const bool wantLog = settings_.powerLog();
    const bool want = wantLog || settings_.showStats();
    if (!wantLog) powerLogFailed_ = false;  // switching it off and on again retries
    if (!want) {
        if (power_.running()) {
            power_.stop();
            PIXELVR_LOG_INFO("Power log: off");
        }
        powerStateLast_ = {};
        return;
    }
    const bool firstState = powerStateLast_.time_since_epoch().count() == 0;
    const double since = firstState ? 0.0 : std::chrono::duration<double>(now - powerStateLast_).count();
    if (!firstState && since < 1.0) return;
    const std::string row = powerStateRow(since > 0.0 ? powerFrames_ / since : 0.0);
    power_.setState(row);  // before start(), so the first CSV line already has it
    powerFrames_ = 0;
    powerStateLast_ = now;

    if (wantLog && !power_.logging() && !powerLogFailed_) {
        const std::string dir = powerLogDir();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        PowerMonitor::pruneOld(dir, "power-", ".csv", 19);  // with the new one: the last 20 sessions
        char name[64] = "power.csv";
        const std::time_t wall = std::time(nullptr);
        std::tm lt{};
        if (localtime_r(&wall, &lt)) {
            std::strftime(name, sizeof(name), benchActive_ ? "power-%Y%m%d-%H%M%S-bench.csv" : "power-%Y%m%d-%H%M%S.csv",
                          &lt);
        }
        power_.start(dir + "/" + name, kPowerStateHeader);
        if (power_.logging()) {
            PIXELVR_LOG_INFO("Power log: writing logs/%s", name);
        } else {
            powerLogFailed_ = true;  // PowerMonitor said why; the overlay keeps sampling below
            if (!power_.running()) power_.start(std::string(), kPowerStateHeader);
        }
    } else if (!wantLog && power_.logging()) {
        power_.start(std::string(), kPowerStateHeader);  // keeps sampling for the overlay
        PIXELVR_LOG_INFO("Power log: stopped (the stats overlay keeps the readings)");
    } else if (!power_.running()) {
        power_.start(std::string(), kPowerStateHeader);
    }
}

std::string App::powerStateRow(double renderFps) {
    char buf[256];
    std::string r = csvSafe(benchStep_) + ",";  // the benchmark step (empty outside --bench)
    const bool running = xr_.sessionRunning();
    int ew = 0, eh = 0;
    if (!xr_.swapchains().empty()) {
        const ViewSwapchain& esc = xr_.swapchains()[0];
        ew = esc.renderWidth > 0 ? esc.renderWidth : esc.width;
        eh = esc.renderHeight > 0 ? esc.renderHeight : esc.height;
    }
    const VulkanRenderer::GpuTimes& gt = renderer_.gpuTimesRecent();
    // The renderer's GPU averages keep their last value while nothing renders: only report them for
    // a second in which frames were rendered.
    const bool gpuOk = running && renderFps >= 1.0 && gt.frames > 0;
    std::snprintf(buf, sizeof(buf), "%.1f,%.1f,%.1f,%dx%d,%d,", running ? renderFps : 0.0, xr_.nativeRefreshHz(),
                  xr_.frameRefreshHz(), ew, eh, renderer_.lastEyeSamples());
    r += buf;
    if (gpuOk) {
        std::snprintf(buf, sizeof(buf), "%.2f,%.2f,%.2f,%.2f,", gt.total, gt.eye, gt.ui, gt.video);
        r += buf;
    } else {
        r += ",,,,";
    }
    r += !running ? "stopped" : xr_.sessionFocused() ? "focused" : xr_.userPresent() ? "visible" : "idle";
    r += ",";
    std::string menus;
    auto addMenu = [&](bool on, const char* name) {
        if (!on) return;
        if (!menus.empty()) menus += '+';
        menus += name;
    };
    addMenu(settings_.isOpen(), "settings");
#ifdef PIXELVR_HAVE_FREETYPE
    addMenu(browser_.isOpen(), "library");
#endif
    addMenu(downloadsWindow_, "downloads");
    addMenu(actionMenu_.visible, "menu");
    addMenu(smbModal_.active || shareLogin_.active, "dialog");
    addMenu(textEntry_.active, "keyboard");
    r += menus.empty() ? "none" : menus;
    std::snprintf(buf, sizeof(buf), ",%d,%d,", renderer_.controlBarVisible() ? 1 : 0, settings_.ambilightIdx());
    r += buf;
    int count = 0;
    std::string scr;
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        std::string s = "-";
#ifdef PIXELVR_HAVE_MEDIA
        const ScreenState& sc = screens_[slot];
        if (sc.web) {
            // A browser screen (Chromium decodes its video on the CPU). While a native Plex /
            // Jellyfin video plays on it (webSuspended), that video is described after "+".
            ++count;
            const BrowserHost& bh = webHosts_[slot];
            if (sc.webSuspended) {
                s = "web suspended +";
            } else {
                std::snprintf(buf, sizeof(buf), "web %dx%d", bh.frameWidth(), bh.frameHeight());
                s = buf;
                const BrowserHost::VideoInfo& vi = bh.videoInfo();
                if (vi.width > 0) {
                    const std::string codec = vi.codecs.substr(0, vi.codecs.find(" ("));
                    std::snprintf(buf, sizeof(buf), " video %dx%d %s %s", vi.width, vi.height,
                                  codec.empty() ? "?" : codec.c_str(), bh.media().paused ? "pause" : "play");
                    s += buf;
                }
            }
        }
        if ((sc.opening || clipEngineOpening(sc)) && !sc.web) {
            ++count;
            s = "opening";
        } else if (sc.open && (!sc.web || sc.webSuspended)) {
            if (!sc.web) ++count;
            const char* proj = sc.projection == 1 ? "360" : sc.projection == 2 ? "180" : "flat";
            const char* st = sc.stereo == 1 ? "sbs" : sc.stereo == 2 ? "tb" : "mono";
            // (A picture screen's clip is on its own engine; the video engine there is idle.)
            const MediaEngine* eng = (sc.picture && sc.clip.engine() != nullptr) ? sc.clip.engine() : &sc.engine;
            const char* state = sc.stalled          ? "stalled"
                                : eng->eof()        ? "end"
                                : eng->paused()     ? "pause"
                                                    : "play";
            std::string codec = eng->codecName();
            if (eng->audioOnly()) {
                std::snprintf(buf, sizeof(buf), "audio %s %s", codec.c_str(), state);
            } else {
                std::snprintf(buf, sizeof(buf), "%s %dx%d@%.2f %s %s%s %s", codec.c_str(), eng->width(),
                              eng->height(), eng->frameRate(), proj, st,
                              eng->drmActive() ? " zerocopy" : "", state);
            }
            s = (sc.web ? s + " " : std::string()) + buf;
        }
#endif
#ifdef PIXELVR_HAVE_MEDIA
        // How far the screen is from the middle of the view (a measured screen must be visible).
        if (s != "-") {
            const XrInputState in = xr_.input();
            const float deg = in.headValid ? renderer_.screenOffAxisDeg(slot, in.headPos, in.headForward) : -1.0f;
            if (deg >= 0.0f) {
                std::snprintf(buf, sizeof(buf), " @%.0fdeg", deg);
                s += buf;
            }
        }
#endif
        scr += "," + csvSafe(s);
    }
    r += std::to_string(count) + scr;
    return r;
}

// --- Benchmark mode (pixelvr --bench <script>) ---------------------------------------------------
// One command per line; '#' starts a comment. Commands run one after another, an "open" waits until
// the file is open (at most 30 s), and "step" holds the current state for its seconds while the
// power log's "bench" column carries its name:
//   step <name> <seconds>            measure the state set up so far
//   open <slot> <proj> <stereo> <path>   proj: auto|flat|360|180, stereo: auto|mono|sbs|tb
//   web <slot> <url>                 a browser screen
//   close all | close <slot>
//   pause <slot> | play <slot>
//   hub files | hub settings | hub off
//   glow <0-3>                       Off / Subtle / Medium / Strong
//   passthrough 0|1                  the room through the cameras (flat screens only)
//   dim <0-90>                       Passthrough Dimming, percent
//   stats on | stats off             Debug Statistics
//   recenter                         screens in front of the headset (every step does it too)
//   quit                             (also at the end of the script)
// A bench run saves no settings and no resume points; pause-on-removal is off; files loop.
bool App::startBench() {
    std::ifstream f(benchScriptPath_);
    if (!f) {
        PIXELVR_LOG_ERROR("Bench: cannot read %s", benchScriptPath_.c_str());
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        const size_t h = line.find('#');
        if (h != std::string::npos) line.erase(h);
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
        const size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos) continue;
        benchLines_.push_back(line.substr(b));
    }
    benchActive_ = true;
    settings_.benchNoSave();
    settings_.benchSetPowerLog(true);
    settings_.benchSetPauseOnRemoval(false);
    settings_.benchSetMultiScreen(true);
    settings_.benchSetPassthrough(false);  // (the script says when)
    closeHub();
    PIXELVR_LOG_INFO("Bench: %zu commands from %s", benchLines_.size(), benchScriptPath_.c_str());
    return true;
}

void App::updateBench(std::chrono::steady_clock::time_point now) {
    if (!benchActive_) return;
#ifdef PIXELVR_HAVE_MEDIA
    // Files loop, so a step can outlast its clip.
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        ScreenState& sc = screens_[slot];
        if (sc.open && !sc.web && !sc.picture && !sc.opening && sc.engine.eof()) sc.engine.seek(0.0);
    }
    if (benchWaitSlot_ >= 0) {
        ScreenState& sc = screens_[benchWaitSlot_];
        // loadMedia sets `opening` at once; a failed open clears it and closes the screen.
        if (sc.opening && now < benchWaitDeadline_) return;
        if (sc.open && !sc.web && !sc.picture) {
            if (benchWantProj_ >= 0 || benchWantStereo_ >= 0) {
                selectScreen(benchWaitSlot_);
                applyFormat(benchWantProj_ >= 0 ? benchWantProj_ : sc.projection,
                            benchWantStereo_ >= 0 ? benchWantStereo_ : sc.stereo, sc.lens);
            }
            PIXELVR_LOG_INFO("Bench: screen %d open: %s %dx%d", benchWaitSlot_ + 1, sc.engine.codecName().c_str(),
                             sc.engine.width(), sc.engine.height());
        } else if (!sc.open) {
            PIXELVR_LOG_WARN("Bench: screen %d did not open", benchWaitSlot_ + 1);
        }
        benchWaitSlot_ = -1;
        benchWantProj_ = benchWantStereo_ = -1;
    }
#endif
    if (now < benchUntil_) return;
    while (benchPc_ < benchLines_.size()) {
        const std::string line = benchLines_[benchPc_++];
        std::istringstream is(line);
        std::string cmd;
        is >> cmd;
        auto slotArg = [&](int& slot) {
            if (!(is >> slot) || slot < 1 || slot > VulkanRenderer::kMaxVideoSlots) {
                PIXELVR_LOG_WARN("Bench: bad screen number in \"%s\"", line.c_str());
                return false;
            }
            --slot;
            return true;
        };
        if (cmd == "recenter") {
            const XrInputState in = xr_.input();
            if (in.headValid) recenterView(in);
            continue;
        }
        if (cmd == "step") {
            std::string name;
            double sec = 0.0;
            is >> name >> sec;
            // Every measured state has its screens straight ahead (where the headset looks now).
            {
                // (recentring re-applies the size preset: keep a size the script set)
                const float mainScale = renderer_.mainScreenScale();
                float scales[VulkanRenderer::kMaxVideoSlots];
                for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) scales[i] = renderer_.screenPlacement(i).scale;
                const XrInputState in = xr_.input();
                if (in.headValid) recenterView(in);
                if (benchSizeSet_) renderer_.setMainScreenScale(mainScale);
                for (int i = 0; benchSizeSet_ && i < VulkanRenderer::kMaxVideoSlots; ++i) {
                    VulkanRenderer::ScreenPlacement p = renderer_.screenPlacement(i);
                    if (p.active && p.scale != scales[i]) {
                        p.scale = scales[i];
                        renderer_.setScreenPlacement(i, p);
                    }
                }
            }
            benchStep_ = name;
            benchUntil_ = now + std::chrono::milliseconds(static_cast<long long>(std::max(0.0, sec) * 1000.0));
            PIXELVR_LOG_INFO("Bench: step %s (%.0f s)", name.c_str(), sec);
            return;
        }
        benchStep_.clear();  // set-up time between steps is not part of any step
        if (cmd == "quit") break;
#ifdef PIXELVR_HAVE_MEDIA
        if (cmd == "open") {
            int slot = 0;
            std::string proj, stereo, path;
            if (!slotArg(slot) || !(is >> proj >> stereo)) continue;
            std::getline(is >> std::ws, path);
            benchWantProj_ = proj == "flat" ? 0 : proj == "360" ? 1 : proj == "180" ? 2 : -1;
            benchWantStereo_ = stereo == "mono" ? 0 : stereo == "sbs" ? 1 : stereo == "tb" ? 2 : -1;
            lastLoadFailed_ = false;
            loadMedia(path, slot);
            if (lastLoadFailed_) {
                PIXELVR_LOG_WARN("Bench: \"%s\" refused", path.c_str());
                benchWantProj_ = benchWantStereo_ = -1;
                continue;
            }
            // A 360 / 180 file always goes to the main screen (loadMedia moves it): wait there.
            if (!screens_[slot].opening && !screens_[slot].open && screens_[0].opening) slot = 0;
            benchWaitSlot_ = slot;
            benchWaitDeadline_ = now + std::chrono::seconds(30);
            return;  // wait for it (next frames)
        }
        if (cmd == "web") {
            int slot = 0;
            std::string url;
            if (!slotArg(slot)) continue;
            std::getline(is >> std::ws, url);
            loadWeb(slot, url, false, true);  // incognito: never the user's browser profile
            continue;
        }
        if (cmd == "close") {
            std::string what;
            is >> what;
            if (what == "all") {
                for (int i = VulkanRenderer::kMaxVideoSlots - 1; i >= 0; --i) {
                    if (slotActive(i)) closeMedia(i);
                }
            } else {
                const int slot = std::atoi(what.c_str()) - 1;
                if (slot >= 0 && slot < VulkanRenderer::kMaxVideoSlots) closeMedia(slot);
            }
            continue;
        }
        if (cmd == "pause" || cmd == "play") {
            int slot = 0;
            if (slotArg(slot) && screens_[slot].open && !screens_[slot].web && !screens_[slot].picture) {
                screens_[slot].engine.setPaused(cmd == "pause");
            }
            continue;
        }
#endif
        if (cmd == "hub") {
            std::string what;
            is >> what;
            closeHub();
#ifdef PIXELVR_HAVE_FREETYPE
            if (what == "files") browser_.open();
#endif
            if (what == "settings") settings_.open();
            continue;
        }
        if (cmd == "glow") {
            int idx = 2;
            is >> idx;
            settings_.benchSetAmbilight(idx);
            continue;
        }
        if (cmd == "passthrough") {
            int on = 0;
            is >> on;
            settings_.benchSetPassthrough(on != 0);
            PIXELVR_LOG_INFO("Bench: passthrough %s%s", on != 0 ? "on" : "off",
                             on == 0 || xr_.alphaBlendOffered() ? "" : " (not offered by the headset: stays black)");
            continue;
        }
        if (cmd == "dim") {
            int percent = passthrough::kDimDefault;
            is >> percent;
            settings_.benchSetPassthroughDimming(percent);
            continue;
        }
        if (cmd == "render") {  // render quality|power: MSAA + full-size video, or the default Power Saving
            std::string m;
            is >> m;
            if (m != "quality" && m != "power") {
                PIXELVR_LOG_WARN("Bench: render wants quality or power, not '%s'", m.c_str());
                continue;
            }
            renderer_.setPowerSavingRender(m == "power");
            PIXELVR_LOG_INFO("Bench: render %s%s", m.c_str(),
                             renderer_.powerSavingRender() == (m == "power") ? "" : " (ignored: a PIXELVR_ env var sets it)");
            continue;
        }
        if (cmd == "size") {  // size <slot> <factor>: scales that screen (bench only, not saved)
            int slot = 0;
            float f = 0.0f;
            if (!slotArg(slot) || !(is >> f) || f <= 0.0f) continue;
            benchSizeSet_ = true;
            VulkanRenderer::ScreenPlacement p = renderer_.screenPlacement(slot);
            if (p.active) {
                p.scale = std::clamp(p.scale * f, 0.2f, 6.0f);
                renderer_.setScreenPlacement(slot, p);
            } else if (slot == 0) {
                renderer_.setMainScreenScale(renderer_.mainScreenScale() * f);
            }
            continue;
        }
        if (cmd == "stats") {
            std::string on;
            is >> on;
            settings_.benchSetShowStats(on == "on");
            continue;
        }
        PIXELVR_LOG_WARN("Bench: unknown command \"%s\"", line.c_str());
    }
    PIXELVR_LOG_INFO("Bench: done");
    benchActive_ = false;
    benchStep_.clear();
    requestExit();
}

// Focus (grip + stick up / down): the user's own shift of the two eye pictures, only for a
// stereo 180 / 360 video on the main screen (slot 0 is the only sphere); reset per video.
void App::updateStereoShift() {
    bool stereo3dSphere = false;
#ifdef PIXELVR_HAVE_MEDIA
    {
        const ScreenState& sc = screens_[0];
        const bool open = sc.open && !sc.web && !sc.picture && !sc.opening && !sc.openAbandoned && !sc.engine.audioOnly();
        stereo3dSphere = open && (sc.projection == 1 || sc.projection == 2) &&
                         rendererStereo(sc.stereo) != VulkanRenderer::StereoMode::Mono;
    }
#endif
    const float manualDeg = stereo3dSphere ? manualFocusDeg_ : 0.0f;
    renderer_.setStereoFocusOffset(manualDeg * 3.14159265358979f / 180.0f);
}

int App::navStep(float axisY, std::chrono::steady_clock::time_point now) {
    using namespace std::chrono_literals;
    if (navStickOwned_) return 0;  // the rail / header took this frame's stick (and its repeat state stays)
    if (axisY > 0.38f || axisY < -0.38f) {
        const int dir = (axisY > 0.0f) ? -1 : 1;  // push up = toward the top row
        if (navArmed_) {  // first press: step now, then pause before repeating
            navArmed_ = false;
            navNextRepeat_ = now + 350ms;
            navHoldStart_ = now;
            navLastStepFirst_ = true;
            laserFocus_.hold();  // the buttons move the highlight now, not a resting beam
            navLastFresh_ = true;
            navStepFired_ = true;  // (the focus tick / end tick, navFeedbackEnd)
            return dir;
        }
        if (now >= navNextRepeat_) {  // held down: auto-repeat
            navNextRepeat_ = now + 120ms;
            navLastStepFirst_ = false;
            laserFocus_.hold();
            navLastFresh_ = false;
            navStepFired_ = true;
            return dir;
        }
        return 0;
    }
    if (axisY > -0.20f && axisY < 0.20f) navArmed_ = true;  // released: re-arm
    return 0;
}

int App::navStepX(float axisX, std::chrono::steady_clock::time_point now) {
    using namespace std::chrono_literals;
    if (navStickOwned_) return 0;
    if (axisX > 0.38f || axisX < -0.38f) {
        const int dir = (axisX > 0.0f) ? 1 : -1;  // push right = next col, push left = prev col
        if (navArmedX_) {
            navArmedX_ = false;
            navNextRepeatX_ = now + 350ms;
            laserFocus_.hold();
            navLastFresh_ = true;
            navStepFired_ = true;
            return dir;
        }
        if (now >= navNextRepeatX_) {
            navNextRepeatX_ = now + 140ms;
            laserFocus_.hold();
            navLastFresh_ = false;
            navStepFired_ = true;
            return dir;
        }
        return 0;
    }
    if (axisX > -0.20f && axisX < 0.20f) navArmedX_ = true;
    return 0;
}

void App::updateLaserFocus(const XrInputState& in) {
    float px = 0.0f, py = 0.0f;
    const bool onPanel = renderer_.pointerOnPanel(px, py);
    // A page, dialog or folder that has just come up keeps its own preselection (a delete question
    // starts on Cancel, a folder on the entry it was left on) until the laser really moves.
    uint64_t key = (actionMenu_.visible ? 1u : 0u) | (static_cast<uint64_t>(actionMenu_.page & 0xFF) << 1) |
                   (settings_.isOpen() ? 1u << 9 : 0u) | (downloadsWindow_ ? 1u << 10 : 0u) |
                   (textEntry_.active ? 1u << 11 : 0u);
    // A Settings page opened by a click (a dialog page such as Move Vault starts on Back) keeps its
    // preselection too: the section is part of the key.
    if (settings_.isOpen()) key |= static_cast<uint64_t>(settings_.section() & 0xFFFF) << 16;
    // The Music tab and each of its pages, likewise.
    if (musicTabShown()) {
        const musiclib::Page& p = musicLibraryView_.page();
        key |= 1u << 13;
        key |= static_cast<uint64_t>(static_cast<uint32_t>(p.id ^ (p.id >> 32)) + static_cast<uint32_t>(p.kind)) << 32;
    }
    bool newPlace = false;
#ifdef PIXELVR_HAVE_FREETYPE
    key |= browser_.isOpen() ? 1u << 12 : 0u;
    if (browser_.currentLocation() != laserFocusLocation_) {
        laserFocusLocation_ = browser_.currentLocation();
        newPlace = true;
    }
#endif
    if (key != laserFocusPageKey_) {
        laserFocusPageKey_ = key;
        newPlace = true;
    }
    if (newPlace) laserFocus_.hold();
    laserFocus_.update(onPanel, px, py, in.select);  // a trigger pull is always the laser's
}

namespace {
std::string formatClock(double sec) {
    if (sec <= 0.0) return {};
    const int s = static_cast<int>(sec + 0.5);
    char buf[24];
    if (s >= 3600) std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
    else std::snprintf(buf, sizeof(buf), "%d:%02d", s / 60, s % 60);
    return buf;
}
}  // namespace

void App::buildMusicQueue(int slot, const std::string& path, const AudioTags* currentTags) {
#ifdef PIXELVR_HAVE_MEDIA
    // The audio files next to it: as listed in the file browser when it is showing that folder (its
    // sort order, SMB too), else from the disk (collectFolderMedia, shared with the picture screens).
    std::vector<std::string> paths = collectFolderMedia(path, FolderMediaKind::Audio, browser_);
    if (std::find(paths.begin(), paths.end(), path) == paths.end()) paths = {path};
    const int at = static_cast<int>(std::find(paths.begin(), paths.end(), path) - paths.begin());
    screens_[slot].queue.set(paths, at, currentTags);
    if (slot == kBackgroundMusicSlot) PIXELVR_LOG_INFO("Music: %d tracks queued in the side panel", static_cast<int>(paths.size()));
    else PIXELVR_LOG_INFO("Music: %d tracks queued on screen %d", static_cast<int>(paths.size()), slot + 1);
#else
    (void)slot;
    (void)path;
    (void)currentTags;
#endif
}

bool App::canStartPlaylistSave() {
    if (playlistSave_.valid()) {
        showNotice("A playlist save is still in progress", true);
        return false;
    }
    if (playlistLibraryChange_.valid()) {
        showNotice("The playlist library is still being updated", true);
        return false;
    }
    return true;
}

bool App::playlistQueueStillOpen(PlaylistQueueTarget target) const {
#ifdef PIXELVR_HAVE_MEDIA
    // (The background music's queue counts: the side panel saves it.)
    const bool open = isMusicScreen(target.slot) ||
                      (target.slot == kBackgroundMusicSlot && backgroundRestoreSlot_ >= 0 &&
                       !screens_[kBackgroundMusicSlot].queue.empty());
    return open && screens_[target.slot].queue.generation() == target.generation;
#else
    (void)target;
    return false;
#endif
}

void App::openSavePlaylistAsNew(PlaylistQueueTarget target, const XrInputState& in) {
#ifdef PIXELVR_HAVE_MEDIA
    if (!playlistQueueStillOpen(target)) {
        showNotice("That queue is no longer open", true);
        return;
    }
    openKeyboard("Save as new playlist", "", false, in, [this, target](const std::string& name) {
        if (!playlistQueueStillOpen(target)) {
            showNotice("That queue is no longer open", true);
            return;
        }
        savePlaylistAsNew(name, screens_[target.slot].queue.playlistEntries(), target);
    });
    textEntry_.enterLabel = "Save";
#else
    (void)target;
    (void)in;
#endif
}

void App::savePlaylistAsNew(std::string name, std::vector<PlaylistEntry> entries, PlaylistQueueTarget target) {
    if (!canStartPlaylistSave()) return;
    playlistSave_ = std::async(std::launch::async,
        [store = playlistStore_, name = std::move(name), entries = std::move(entries), target]() mutable {
            // New player playlists use M3U8, which has no PLS fields.
            for (auto& entry : entries) entry.metadata.plsFields.clear();
            const auto result = store.saveNew(name, entries);
            const auto path = store.pathFor(name);
            return PlaylistSave{result, path, std::move(entries), target, true, playlistSourceKey(path)};
        });
    showNotice("Saving playlist...");
}

void App::saveLinkedPlaylist(int slot, const std::shared_ptr<LinkedPlaylist>& link,
                             const std::vector<std::string>& append) {
#ifdef PIXELVR_HAVE_MEDIA
    // Replacing a live std::async future can block while its worker finishes.
    if (!canStartPlaylistSave()) return;
    const bool queueOpen = isMusicScreen(slot) || (slot == kBackgroundMusicSlot && backgroundRestoreSlot_ >= 0 &&
                                                   !screens_[kBackgroundMusicSlot].queue.empty());
    if (!link || !queueOpen || screens_[slot].linkedPlaylist != link) {
        showNotice("That playlist is no longer open", true);
        return;
    }
    auto& queue = screens_[slot].queue;
    if (!append.empty()) {
        std::unordered_set<std::string> seen;
        for (const auto& path : queue.paths()) seen.insert(path);
        std::vector<std::string> additions;
        for (const auto& track : append) {
            if (seen.insert(track).second) additions.push_back(track);
        }
        if (additions.empty()) {
            showNotice("Those tracks are already in the playlist");
            return;
        }
        queue.addTracks(additions);
    }
    const PlaylistQueueTarget target{slot, queue.generation()};
    playlistSave_ = std::async(std::launch::async,
        [store = playlistStore_, path = link->path, entries = queue.playlistEntries(),
         metadata = link->metadata, target]() mutable {
            const auto result = store.saveFile(path, entries, metadata);
            const auto key = playlistSourceKey(path);
            return PlaylistSave{result, std::move(path), std::move(entries), target, false, key};
        });
    showNotice("Saving playlist...");
    updateMusicView(slot);
#else
    (void)slot;
    (void)link;
    (void)append;
#endif
}

void App::appendToLibraryPlaylist(PlaylistStore::LibraryEntry item, const std::vector<std::string>& tracks) {
#ifdef PIXELVR_HAVE_MEDIA
    auto matches = [&](int slot) {
        return isMusicScreen(slot) && screens_[slot].linkedPlaylist &&
               screens_[slot].linkedPlaylist->sourceKey == item.sourceKey;
    };
    int slot = matches(selectedScreen_) ? selectedScreen_ : -1;
    for (int i = 0; slot < 0 && i < VulkanRenderer::kMaxVideoSlots; ++i) {
        if (matches(i)) slot = i;
    }
    if (slot >= 0) {
        saveLinkedPlaylist(slot, screens_[slot].linkedPlaylist, tracks);
        return;
    }
#endif
    if (!canStartPlaylistSave()) return;
    playlistSave_ = std::async(std::launch::async, [store = playlistStore_, path = std::move(item.path), tracks] {
        std::vector<PlaylistEntry> entries;
        const auto result = store.appendFile(path, tracks, &entries);
        if (entries.empty()) {
            for (const auto& track : tracks) entries.push_back({track, {}});
        }
        return PlaylistSave{result, path, std::move(entries), {}, false, playlistSourceKey(path)};
    });
    showNotice("Saving playlist...");
}

void App::changePlaylistLibrary(PlaylistLibraryAction action, std::string path, std::string newName) {
    if (playlistSave_.valid() || playlistLibraryChange_.valid()) {
        showNotice("A playlist operation is still in progress", true);
        return;
    }
    playlistLibraryChange_ = std::async(std::launch::async,
        [store = playlistStore_, action, path = std::move(path), newName = std::move(newName)] {
            using Result = PlaylistStore::LinkResult;
            PlaylistLibraryChange change{action, Result::WriteFailed, path, {}};
            switch (action) {
                case PlaylistLibraryAction::AddLink:
                case PlaylistLibraryAction::RemoveLink:
                    change.result = store.editLink(path, action == PlaylistLibraryAction::RemoveLink);
                    break;
                case PlaylistLibraryAction::RenameFile:
                    change.newPath = store.renamePlayerFile(path, newName);
                    if (!change.newPath.empty()) {
                        change.result = Result::Updated;
                        change.newKey = playlistSourceKey(change.newPath);
                    }
                    break;
                case PlaylistLibraryAction::DeleteFile:
                    if (store.deletePlayerFile(path)) change.result = Result::Updated;
                    break;
                case PlaylistLibraryAction::PruneLinks:
                    break;  // queued by the vault changes and run after any user edit
            }
            return change;
        });
}

void App::openPlaylistPicker(const std::vector<std::string>& tracks) {
    if (tracks.empty()) {
        showNotice("No music tracks to add", true);
        return;
    }
    pendingPlaylistTracks_ = tracks;
    pendingPlaylistItems_.clear();
    pendingThisPlaylist_.reset();
    pendingThisPlaylistSlot_ = -1;
    if (isMusicScreen(selectedScreen_) && screens_[selectedScreen_].linkedPlaylist) {
        pendingThisPlaylist_ = screens_[selectedScreen_].linkedPlaylist;
        pendingThisPlaylistSlot_ = selectedScreen_;
    }
    actionMenu_.visible = true;
    actionMenu_.page = menupage::PlaylistPicker;
    actionMenu_.title = "Add to Playlist";
    actionMenu_.subtitle = "Loading playlists...";
    actionMenu_.options = {"Cancel"};
    actionMenu_.selectedOption = 0;
    actionMenu_.dividerBefore = -1;
    actionMenu_.footer = buttonName(InputAction::Back) + ": Close";
    menuStack_.clear();
    if (!playlistNames_.valid()) {
        playlistNames_ = std::async(std::launch::async, [store = playlistStore_] { return store.library(false); });
    }
}

void App::choosePlaylistPicker(int chosen, const XrInputState& in) {
    const int firstLibraryItem = pendingThisPlaylist_ ? 1 : 0;
    const int newIndex = firstLibraryItem + static_cast<int>(pendingPlaylistItems_.size());
    if (playlistNames_.valid() || chosen == newIndex + 1) {
        menuBack();
        return;
    }
    const auto link = std::exchange(pendingThisPlaylist_, {});
    const int slot = std::exchange(pendingThisPlaylistSlot_, -1);
    auto tracks = std::exchange(pendingPlaylistTracks_, {});
    auto items = std::exchange(pendingPlaylistItems_, {});
    actionMenu_.visible = false;
    if (chosen == newIndex) {
        openKeyboard("New Playlist Name", "", false, in, [this, tracks = std::move(tracks)](const std::string& name) {
            std::vector<PlaylistEntry> entries;
            for (const auto& track : tracks) entries.push_back({track, {}});
            savePlaylistAsNew(name, std::move(entries), {});
        });
        textEntry_.enterLabel = "Save";
    } else if (link && chosen == 0) {
        saveLinkedPlaylist(slot, link, tracks);
    } else if (chosen >= firstLibraryItem && chosen < newIndex) {
        appendToLibraryPlaylist(std::move(items[static_cast<size_t>(chosen - firstLibraryItem)]), tracks);
    }
}

void App::choosePlaylistSaveFallback(bool saveAsNew, const XrInputState& in) {
    actionMenu_.visible = false;
    auto fallback = std::exchange(playlistSaveFallback_, std::nullopt);
    if (!saveAsNew || !fallback) return;
    if (fallback->target.slot >= 0) {
        openSavePlaylistAsNew(fallback->target, in);
    } else {
        openKeyboard("Save as new playlist", "", false, in,
            [this, entries = std::move(fallback->entries)](const std::string& name) {
                savePlaylistAsNew(name, entries, {});
            });
        textEntry_.enterLabel = "Save";
    }
}

void App::pollPlaylistOperations() {
    using namespace std::chrono_literals;
    if (playlistNames_.valid() && playlistNames_.wait_for(0s) == std::future_status::ready) {
        auto items = playlistNames_.get();
        if (actionMenu_.visible && actionMenu_.page == menupage::PlaylistPicker) {
            std::erase_if(items, [](const auto& item) { return VaultManager::isPrivatePath(item.path); });
            pendingPlaylistItems_ = std::move(items);
            const auto count = pendingPlaylistTracks_.size();
            actionMenu_.subtitle = std::to_string(count) + (count == 1 ? " track" : " tracks");
            actionMenu_.options.clear();
            if (pendingThisPlaylist_) {
                actionMenu_.options.push_back("This playlist: " + pendingThisPlaylist_->name);
            }
            for (const auto& item : pendingPlaylistItems_)
                actionMenu_.options.push_back(item.name + (item.linked ? " (linked)" : ""));
            actionMenu_.options.push_back("New Playlist...");
            actionMenu_.options.push_back("Cancel");
            actionMenu_.selectedOption = 0;
        }
    }
    bool rescanLibrary = false;
    if (playlistSave_.valid() && playlistSave_.wait_for(0s) == std::future_status::ready) {
        using SaveResult = PlaylistStore::SaveResult;
        PlaylistSave save = playlistSave_.get();
        const bool succeeded = save.result == SaveResult::Saved || save.result == SaveResult::Appended;
        if (succeeded && !save.sourcePath.empty()) {
            if (save.newFile && playlistQueueStillOpen(save.target)) {
                auto& screen = screens_[save.target.slot];
                screen.queue.clearPlsFields();
                screen.linkedPlaylist = std::make_shared<LinkedPlaylist>(LinkedPlaylist{
                    save.sourcePath, std::filesystem::path(save.sourcePath).stem().string(), save.sourceKey, {}, {}
                });
            }
            for (int i = 0; i <= kBackgroundMusicSlot; ++i) {  // (the side panel's music too)
                ScreenState& sc = screens_[i];
                if (sc.linkedPlaylist && sc.linkedPlaylist->sourceKey == save.sourceKey) {
                    // Edits can continue during a write. Compare to the rows that reached disk.
                    sc.linkedPlaylist->savedEntries = save.entries;
                    sc.linkedPlaylist->checkedRevision.reset();
                }
            }
        }
        std::string notice;
        switch (save.result) {
            case SaveResult::Saved: notice = "Playlist saved"; break;
            case SaveResult::Appended: notice = "Added tracks to playlist"; break;
            case SaveResult::NameOrTracksRequired: notice = "Playlist name and music tracks are required"; break;
            case SaveResult::AlreadyExists: notice = "A playlist with that name already exists"; break;
            case SaveResult::ReadFailed: notice = "The original playlist could not be opened"; break;
            case SaveResult::InvalidTracks: notice = "Playlist contains private paths, credentials, or invalid entries"; break;
            case SaveResult::ReadOnly: notice = "The original playlist or its location is read-only"; break;
            case SaveResult::ShareUnavailable: notice = "The playlist share is unavailable or needs a sign-in"; break;
            case SaveResult::RecoveryNeeded: notice = "The share write failed and the original could not be restored"; break;
            case SaveResult::WriteFailed:
                notice = isRemotePath(save.sourcePath) ? "The share rejected the playlist write" : "Playlist could not be saved";
                break;
        }
        showNotice(notice, !succeeded);
        const bool openSource = playlistQueueStillOpen(save.target) && screens_[save.target.slot].linkedPlaylist &&
            playlistPathKey(screens_[save.target.slot].linkedPlaylist->path) == playlistPathKey(save.sourcePath);
        if (!succeeded && !save.newFile && (openSource || (save.target.slot < 0 && !save.entries.empty()))) {
            playlistSaveFallback_ = PlaylistSaveFallback{save.target, std::move(notice), std::move(save.entries)};
        }
        rescanLibrary = succeeded;
    }
    if (playlistLibraryChange_.valid() && playlistLibraryChange_.wait_for(0s) == std::future_status::ready) {
        using Result = PlaylistStore::LinkResult;
        const PlaylistLibraryChange change = playlistLibraryChange_.get();
        if (change.result == Result::Updated) {
            switch (change.action) {
                case PlaylistLibraryAction::AddLink: showNotice("Added to Playlists"); break;
                case PlaylistLibraryAction::RemoveLink: showNotice("Removed from Playlists"); break;
                case PlaylistLibraryAction::RenameFile:
                    for (int i = 0; i <= kBackgroundMusicSlot; ++i) {  // (the side panel's music too)
                        ScreenState& sc = screens_[i];
                        if (sc.linkedPlaylist && playlistPathKey(sc.linkedPlaylist->path) == playlistPathKey(change.path)) {
                            sc.linkedPlaylist->path = change.newPath;
                            sc.linkedPlaylist->name = std::filesystem::path(change.newPath).stem().string();
                            sc.linkedPlaylist->sourceKey = change.newKey;
                        }
                        // (What plays from it is still that playlist: the next track is noted under its new name.)
                        if (sc.musicSource.kind == MusicSource::Kind::Playlist &&
                            playlistPathKey(sc.musicSource.playlist) == playlistPathKey(change.path)) {
                            sc.musicSource = playlistMusicSource(change.newPath);
                        }
                    }
                    if (musicLibraryAvailable()) musicIndex_.renamePlaylist(change.path, change.newPath);
                    musicLibraryView_.playlistRenamed(playlistId(change.path), playlistId(change.newPath));
                    musicPanelView_.playlistRenamed(playlistId(change.path), playlistId(change.newPath));
                    showNotice("Playlist renamed");
                    break;
                case PlaylistLibraryAction::DeleteFile:
                    showNotice("Playlist deleted");
                    musicLibraryView_.playlistDeleted(playlistId(change.path));
                    musicPanelView_.playlistDeleted(playlistId(change.path));
                    musicForget({change.path}, false);
                    break;
                case PlaylistLibraryAction::PruneLinks: break;
            }
            rescanLibrary = true;
        } else if (change.result == Result::AlreadyAdded) {
            showNotice("That playlist is already in Playlists");
        } else if (change.result == Result::InvalidPath) {
            showNotice("That playlist path cannot be saved as a link", true);
        } else {
            showNotice("Could not update the playlist library", true);
        }
    }
    if (prunePlaylistLinks_ && !playlistLibraryChange_.valid()) {
        playlistLibraryChange_ = std::async(std::launch::async,
            [store = playlistStore_, paths = std::exchange(pathsToPruneFromPlaylistLinks_, {})] {
                return PlaylistLibraryChange{PlaylistLibraryAction::PruneLinks, store.pruneLinks(paths), {}, {}};
            });
        prunePlaylistLinks_ = false;
    }
    if (rescanLibrary) refreshMusicPlaylists();
#ifdef PIXELVR_HAVE_FREETYPE
    if (rescanLibrary && browser_.isOpen() &&
        (browser_.onPlaylists() || browser_.currentLocation() == playlistStore_.root())) browser_.rescan();
#else
    (void)rescanLibrary;
#endif
    if (playlistSaveFallback_ && playlistSaveFallback_->target.slot >= 0 &&
        !playlistQueueStillOpen(playlistSaveFallback_->target)) playlistSaveFallback_.reset();
    if (playlistSaveFallback_ && !actionMenu_.visible && !textEntry_.active) {
        actionMenu_ = {};
        actionMenu_.visible = true;
        actionMenu_.page = menupage::PlaylistSaveFailed;
        actionMenu_.title = "Could not save playlist";
        actionMenu_.subtitle = playlistSaveFallback_->message;
        actionMenu_.options = {"Save as new...", "Cancel"};
        actionMenu_.selectedOption = 0;
        actionMenu_.footer = buttonName(InputAction::Back) + ": Close";
        menuStack_.clear();
    }
}

void App::playQueueTrack(int slot, int index) {
#ifdef PIXELVR_HAVE_MEDIA
    if (screens_[slot].musicNetworkPaused) {
        screens_[slot].musicNetworkPaused = false;
        screens_[slot].musicHeldPaused = false;
        screens_[slot].musicPauseMessage.clear();
    }
    MusicQueue& q = screens_[slot].queue;
    if (index >= 0 && index < q.size()) {
        const std::string next = q.track(index).path;
        if (!next.empty()) {
            q.setCurrent(index);
            screens_[slot].musicScroll.revealPending = true;
            loadMedia(next, slot, true);
            return;
        }
    }
    closeMedia(slot);  // nothing in the queue plays
#else
    (void)slot;
    (void)index;
#endif
}

#ifdef PIXELVR_HAVE_MEDIA
void App::updateGapless(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.open || sc.opening || sc.openAbandoned || sc.musicNetworkPaused) return;
    // The engine went on to the next track by itself, and it is heard now: follow it. (Not while an
    // open owns the engine: open() / close() write what takeTrackChange swaps.)
    MediaEngine::TrackChange tc;
    if (sc.engine.takeTrackChange(tc)) {
        onGaplessAdvance(slot, tc);
        return;
    }
    if (sc.engine.eof()) {
        // No gapless change (nothing ready in time, a failed or declined next track, the queue's
        // end): the normal open, which also says why a track can't be played.
        sc.engine.cancelNext();
        sc.gapless = {};
        const int next = sc.queue.next(true);
        if (slot == kBackgroundMusicSlot) {
            if (next >= 0 && playBackgroundTrack(next)) return;
            sc.engine.setPaused(true);  // end of queue or a refused background open
            return;
        }
        if (next >= 0) {
            playQueueTrack(slot, next);
        } else if (!sc.engine.paused()) {
            sc.engine.setPaused(true);  // end of the queue: stop on the last track
        }
        return;
    }
    if (sc.opening) return;
    const double duration = sc.engine.duration();
    const double position = sc.engine.position();
    const bool armed = !sc.gapless.path.empty();
    // (Cheap way out on most frames: far from the end with nothing armed, nothing to do.)
    if (!armed && !(duration > 0.0 && duration - position <= kGaplessLeadSec)) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - sc.gapless.lastPlan < std::chrono::milliseconds(100)) return;
    sc.gapless.lastPlan = now;

    const int next = sc.queue.next(true);
    const std::string nextPath = next >= 0 ? sc.queue.track(next).path : std::string();
    GaplessConditions c;
    c.screenReady = sc.open && !sc.opening && !sc.openAbandoned && sc.musicScreen && !sc.web && !sc.webSuspended;
    c.networkPaused = sc.musicNetworkPaused;
    c.deferredLoad = sc.hasDeferredLoad;
    c.bench = !benchScriptPath_.empty();
    c.duration = duration;
    auto privatePath = [](const std::string& p) {
        return VaultManager::isPrivatePath(p) || vaultcrypto::hasExtension(p) ||
               (isRemotePath(p) && SmbCredentialsManager::isVaultShareUri(p));
    };
    c.currentPrivate = privatePath(sc.path);
    if (!nextPath.empty()) {
        c.nextPrivate = privatePath(nextPath);
        c.nextLoginBlocked = isRemotePath(nextPath) && SmbCredentialsManager::instance().loginBlocked(nextPath);
        c.nextUnfinished = browser_.isUnfinishedDownload(nextPath);
    }
    std::string enginePath;
    const MediaEngine::NextState st = sc.engine.nextState(&enginePath);
    GaplessArmInput in;
    in.eligible = gaplessEligible(c, nextPath);
    in.committed = st == MediaEngine::NextState::Committed;
    in.position = position;
    in.duration = duration;
    in.nextIndex = next;
    in.nextPath = nextPath;
    in.armedIndex = sc.gapless.index;
    // (Once committed, what the engine switched to counts: this screen's arm may be cleared already.)
    in.armedPath = in.committed ? enginePath : sc.gapless.path;
    in.engineHasArmed = armed && (sc.gapless.refused || (st != MediaEngine::NextState::None && enginePath == sc.gapless.path));
    in.sinceLastPrepareSec = std::chrono::duration<double>(now - sc.gapless.lastPrepare).count();
    const GaplessArmPlan plan = planGaplessArm(in);
    switch (plan.action) {
    case GaplessArmPlan::Action::None:
        break;
    case GaplessArmPlan::Action::Keep:
        sc.gapless.index = plan.index;  // (the same track, its row renumbered by an edit)
        if (in.committed) sc.gapless.path = enginePath;
        break;
    case GaplessArmPlan::Action::Cancel:
        sc.engine.cancelNext();
        sc.gapless = {};
        break;
    case GaplessArmPlan::Action::Prepare: {
        NextTrackOptions opts;
        opts.maxDurationSec = kGaplessMaxTrackSec;
        opts.fingerprint = &PlaybackMemory::fingerprintOf;  // (on the engine's worker)
        const bool started = sc.engine.prepareNext(nextPath, opts);
        sc.gapless.index = plan.index;
        sc.gapless.path = nextPath;
        sc.gapless.refused = !started;  // (not asked again for this path: the normal open handles it)
        sc.gapless.lastPrepare = now;
        break;
    }
    }
}

void App::applyMusicTrackInfo(int slot, const std::string& path, int queueIndex) {
    ScreenState& sc = screens_[slot];
    AudioTags tags = sc.engine.audioTags();
    if (tags.duration <= 0.0 && sc.engine.duration() > 0.0) tags.duration = sc.engine.duration();
    sc.musicTags = tags;
    sc.musicFormatLine = sc.engine.audioFormatLine();  // MU1 stage 6
    sc.musicLyricsScroll = 0;
    sc.queue.updateTrackTags(queueIndex, path, tags);
    sc.queue.startProbe();
    noteMusicPlayed(slot);
    sc.musicScroll.revealPending = true;
    if (slot != kBackgroundMusicSlot) updateMusicView(slot);
}

void App::onGaplessAdvance(int slot, const MediaEngine::TrackChange& tc) {
    // A seek bar held over the change was dragged in the track that just ended: no jump in the new one.
    if (slot == kBackgroundMusicSlot) stripSeeking_ = musicPanelSeeking_ = false;
    ScreenState& sc = screens_[slot];
    MusicQueue& q = sc.queue;
    // The row by path, never by index alone (Play Next, moves and removals renumber rows).
    int index = -1;
    if (sc.gapless.index >= 0 && sc.gapless.index < q.size() && q.track(sc.gapless.index).path == tc.path) {
        index = sc.gapless.index;
    } else if (const int n = q.next(true); n >= 0 && q.track(n).path == tc.path) {
        index = n;
    } else {
        // An edit after the change was made (Play Next, a move): the track that is heard now is
        // still in the queue, so follow it rather than cut it off.
        index = q.findAfterCurrent(tc.path);
    }
    sc.gapless = {};
    if (index < 0) {
        // Its row went away in the last seconds: play what the queue says comes next instead.
        if (slot == kBackgroundMusicSlot) {
            sc.engine.setPaused(true);
            return;
        }
        const int n = q.next(true);
        if (n >= 0) {
            playQueueTrack(slot, n);
        } else if (!sc.engine.paused()) {
            sc.engine.setPaused(true);
        }
        return;
    }
    q.setCurrent(index);
    sc.path = tc.path;
    look_.renamed(slot, lookKey(tc.path));
    sc.fingerprint = tc.fingerprint;
    if (slot != kBackgroundMusicSlot) pluginNamePath_[slot].clear();  // (re-read the reported name)
    applyMusicTrackInfo(slot, tc.path, index);
    const auto now = std::chrono::steady_clock::now();
    sc.openedAt = now;
    sc.seenDecoderChanges = sc.engine.decoderChanges();
    sc.earlyEndShown = false;
    sc.stallPos = -1.0;
    sc.stallSince = now;
    sc.stalled = false;
    sc.skippedNote.clear();
    sc.skippedTracks = 0;
    sc.openQueueTries = 0;
    if (slot == kBackgroundMusicSlot) {
        // Same private-by-default log policy; the background session has no screen number.
        PIXELVR_LOG_INFO("Background music track changed (gapless)");
    } else {
        PIXELVR_LOG_INFO("Loaded %s on screen %d (gapless)", log::shown(VaultManager::forLog(tc.path)).c_str(), slot + 1);
    }
}
#endif

bool App::isMusicScreen(int slot) const {
#ifdef PIXELVR_HAVE_MEDIA
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) return false;
    const ScreenState& sc = screens_[slot];
    if (sc.web || sc.picture) return false;
    if (sc.open && !sc.opening && !sc.openAbandoned && sc.engine.audioOnly()) return true;
    return sc.musicScreen && !sc.queue.empty() &&
           (sc.open || sc.opening || sc.openAbandoned || sc.musicNetworkPaused);
#else
    (void)slot;
    return false;
#endif
}

bool App::canMinimizeMusic(int slot) const {
#ifdef PIXELVR_HAVE_MEDIA
    if (backgroundRestoreSlot_ >= 0 || !isMusicScreen(slot) || !settings_.musicOn()) return false;
    const ScreenState& music = screens_[slot];
    return !music.opening && !music.openAbandoned && musicCanMinimize(music.queue.paths());
#else
    (void)slot;
    return false;
#endif
}

bool App::musicOnlyDock() const {
#ifdef PIXELVR_HAVE_MEDIA
    int active = 0;
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        if (slotActive(i)) ++active;
    }
    return musicStripMode(backgroundRestoreSlot_ >= 0 && !screens_[kBackgroundMusicSlot].queue.empty(), active)
        .musicOnlyDock;
#else
    return false;
#endif
}

App::ScreenState& App::dockState() { return musicOnlyDock() ? screens_[kBackgroundMusicSlot] : cur(); }

bool App::musicOnlyDockClick(VulkanRenderer::CtrlButton cb) {
#ifdef PIXELVR_HAVE_MEDIA
    if (!musicOnlyDock()) return false;
    using Btn = VulkanRenderer::CtrlButton;
    ScreenState& bg = screens_[kBackgroundMusicSlot];
    switch (cb) {
        case Btn::Stop:
            stopBackgroundMusic();
#ifdef PIXELVR_HAVE_FREETYPE
            if (openScreenCount() == 0) browser_.open();  // (as Stop on a screen does)
#endif
            return true;
        case Btn::SeekBack: musicPrevious(kBackgroundMusicSlot); return true;
        case Btn::SeekFwd: musicNext(kBackgroundMusicSlot); return true;
        case Btn::PlayPause: toggleBackgroundMusicPause(); return true;
        case Btn::Recenter: {
            bg.queue.cycleRepeat();
            settings_.setMusicRepeat(static_cast<int>(bg.queue.repeat()));
            const MusicDockInfo md = describeMusicDock(true, bg.queue.shuffle(), bg.queue.repeat());
            renderer_.setDockHint(md.repeatLabel, 2.0f);
            updateMusicDock();
            return true;
        }
        case Btn::FormatToggle: {
            const bool on = !bg.queue.shuffle();
            bg.queue.setShuffle(on);
            settings_.setMusicShuffle(on);
            renderer_.setDockHint(on ? "Shuffle: On" : "Shuffle: Off", 2.0f);
            updateMusicDock();
            return true;
        }
        case Btn::AudioToggle: maximizeBackgroundMusic(); return true;
        case Btn::Volume: {
            // On the bar: jump there and follow while the trigger is held; on the speaker: mute / unmute.
            const float lv = renderer_.volumeLevelAtPointer(false);
            if (lv >= 0.0f) {
                bg.volume = lv;
                if (lv > 0.0f) bg.muted = false;
                volumeDragging_ = true;
            } else {
                bg.muted = !bg.muted;
            }
            return true;
        }
        default: return false;  // Main Menu, Hide UI and Curve work as on any dock
    }
#else
    (void)cb;
    return false;
#endif
}

// The music-only dock's sticks and buttons: the music screen's controls (docs/MUSIC_PLAYER.md, owner decision
// 1), aimed at the background music. cur() is an empty screen then.
bool App::musicOnlyDockSeek(double seconds) {
#ifdef PIXELVR_HAVE_MEDIA
    if (!musicOnlyDock()) return false;
    ScreenState& bg = screens_[kBackgroundMusicSlot];
    if (!bg.open || bg.opening || bg.musicNetworkPaused) return false;
    bg.engine.seekRelative(seconds);
    return true;
#else
    (void)seconds;
    return false;
#endif
}

bool App::musicOnlyDockPad(int dir) {
#ifdef PIXELVR_HAVE_MEDIA
    if (!musicOnlyDock()) return false;
    if (dir == 1 || dir == 2) {
        ScreenState& bg = screens_[kBackgroundMusicSlot];
        bg.volume = std::clamp(bg.volume + (dir == 1 ? 0.05f : -0.05f), 0.0f, 1.0f);
        if (bg.volume > 0.0f) bg.muted = false;
        return true;
    }
    return (dir == 3 || dir == 4) && musicOnlyDockSeek(dir == 3 ? -10.0 : 10.0);
#else
    (void)dir;
    return false;
#endif
}

bool App::musicOnlyDockStep(float lx, float ly, bool bumperShift) {
    if (std::fabs(lx) < 0.3f) {
        if (!bumperShift) seekStepArmed_ = true;
        return false;
    }
    if (bumperShift || !seekStepArmed_ || std::fabs(lx) <= 0.6f || std::fabs(lx) < std::fabs(ly)) return false;
    seekStepArmed_ = false;
    return musicOnlyDockSeek(lx > 0.0f ? 30.0 : -30.0);
}

bool App::musicOnlyDockTrack(int dir) {
#ifdef PIXELVR_HAVE_MEDIA
    if (!musicOnlyDock()) return false;
    if (dir < 0) musicPrevious(kBackgroundMusicSlot);
    else musicNext(kBackgroundMusicSlot);
    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
    return true;
#else
    (void)dir;
    return false;
#endif
}

void App::updateMusicDock() {
    VulkanRenderer::MusicDock dock;
#ifdef PIXELVR_HAVE_MEDIA
    const bool background = musicOnlyDock();
    if (background || isMusicScreen(selectedScreen_)) {
        const MusicQueue& queue = dockState().queue;
        const MusicDockInfo info = describeMusicDock(true, queue.shuffle(), queue.repeat());
        dock.active = info.active;
        dock.repeatLit = info.repeatLit;
        dock.shuffleLit = info.shuffleLit;
        dock.background = background;
        dock.middleRightVisible = background || canMinimizeMusic(selectedScreen_);
        dock.repeatLabel = info.repeatLabel;
        dock.repeatTip = info.repeatTip;
        dock.seekBackTip = info.seekBackTip;
        dock.seekFwdTip = info.seekFwdTip;
    }
#endif
    renderer_.setMusicDock(dock);
}

bool App::minimizeMusic(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    const int oldSlot = slot >= 0 ? slot : selectedScreen_;
    if (!canMinimizeMusic(oldSlot)) return false;
    // (Muted only because another screen is selected: the side panel is not one of the screens.)
    if (settings_.audioFollow() && oldSlot != selectedScreen_) screens_[oldSlot].muted = false;
    // C -> B: the side panel pops out (D1) on the tab the screen showed (R5: one tab for both), with the
    // saved pin.
    musicPanelTab_ = std::clamp(screens_[oldSlot].musicTab, 0, 2);
    musicPanelPinned_ = settings_.musicPanelPin();
    applyMusicUiEvent(MusicUiEvent::Minimize);
    {
        std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
        screens_.swap(oldSlot, kBackgroundMusicSlot);
        backgroundRestoreSlot_ = oldSlot;
        screenKind_[oldSlot].store(0, std::memory_order_release);
    }
    look_.moved(oldSlot, kBackgroundMusicSlot);
    onlineLyricsSlotsSwapped(oldSlot, kBackgroundMusicSlot);
    renderer_.setMusicView(oldSlot, {});
    renderer_.setScreenTitle(oldSlot, std::string(), 0.0f);
    renderer_.releaseVideoFrame(oldSlot);
    renderer_.clearVideo(oldSlot);
    // The dock follows the selected screen: select one that still plays, so the dock shows its controls
    // with the Now Playing strip at its bottom. With no screen left the dock plays the background music
    // itself (musicOnlyDock: Repeat, |< || >|, Shuffle, the volume, "Maximize"); the hub stays closed.
    if (slot < 0) {  // (else what takes the screen is selected by its load)
        int next = -1;
        for (int i = 0; i < VulkanRenderer::kMaxVideoSlots && next < 0; ++i) {
            if (slotActive(i)) next = i;
        }
        selectScreen(next >= 0 ? next : 0);
    }
    // (The side panel popped out above: owner 2026-12-20, popped out by default.)
    backgroundQueueCheckedGen_ = screens_[kBackgroundMusicSlot].queue.editRevision();
    musicPanelSeeking_ = false;
    musicPanelVolumeDrag_ = false;
    updateBackgroundMusicPolicy();
    updateMusicDock();
    return true;
#else
    (void)slot;
    return false;
#endif
}

bool App::opensAsMusic(const std::string& path) const {
    if (path == kWebPath) return false;
    const std::string name = formatName(path);
    return isAudioFile(name) || (isPlaylistFile(name) && !isHttpUrl(path) && path != hlsStream_);
}

bool App::yieldMusicScreen(int slot) {
    if (!isMusicScreen(slot)) return false;
    const float volume = screens_[slot].volume;
    if (!minimizeMusic(slot)) return false;
    screens_[slot].volume = volume;  // (the screen's own volume stays for what opens on it)
    PIXELVR_LOG_INFO("Music on screen %d moved to the side panel: something else opens there", slot + 1);
    // (Over the dock: the hub, where notices show, closes with the open.)
    renderer_.setDockHint("Music moved to the side panel", 5.0f);
    return true;
}

bool App::restoreBackgroundMusic() {
#ifdef PIXELVR_HAVE_MEDIA
    if (backgroundRestoreSlot_ < 0 || screens_[kBackgroundMusicSlot].queue.empty()) return false;
    if (screens_[kBackgroundMusicSlot].opening) return false;
    std::vector<bool> occupied(VulkanRenderer::kMaxVideoSlots, false);
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        const ScreenState& sc = screens_[i];
        occupied[i] = slotActive(i) || sc.openAbandoned || sc.clip.abandoned();
    }
    if (!multiScreenEnabled() && occupied[0]) return false;
    const int slot = multiScreenEnabled() ? musicRestoreSlot(backgroundRestoreSlot_, occupied) : 0;
    if (slot < 0) return false;
    auto empty = std::make_unique<ScreenState>();
    std::unique_ptr<ScreenState> replaced;
    {
        std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
        screens_.swap(slot, kBackgroundMusicSlot);
        replaced = screens_.replace(kBackgroundMusicSlot, std::move(empty));
        screenKind_[slot].store(screens_[slot].open ? 1 : 0, std::memory_order_release);
        backgroundRestoreSlot_ = -1;
    }
    look_.moved(kBackgroundMusicSlot, slot);
    onlineLyricsSlotsSwapped(slot, kBackgroundMusicSlot);
    ScreenState& music = screens_[slot];
    music.musicTab = musicScreenTabFor(musicPanelTab_);  // R5: the screen opens on the panel's tab
    renderer_.clearMusicCover(kBackgroundMusicSlot);
    if (music.open) music.engine.requestAudioCard();
    if (music.musicNetworkPaused) renderer_.setScreenTitle(slot, music.musicPauseMessage, 8.0f, true);
    if (slot > 0 && !renderer_.screenPlacement(slot).active) {
        placeNewScreen(slot);
        auto placement = renderer_.screenPlacement(slot);
        placement.active = true;
        renderer_.setScreenPlacement(slot, placement);
        joinArrangement(slot);
    }
    if (slot == 0) applyScreenSize(false);  // (not the last video's)
    joinArrangement(slot);
    renderer_.setMusicDock({});
    renderer_.setMiniPlayer({});
    updateMusicView(slot);
    selectScreen(slot);
    return true;
#else
    return false;
#endif
}

std::string App::musicMaximizeRefusal() const {
#ifdef PIXELVR_HAVE_MEDIA
    if (backgroundRestoreSlot_ < 0 || screens_[kBackgroundMusicSlot].queue.empty()) return std::string();
    const bool opening = screens_[kBackgroundMusicSlot].opening;
    if (opening) return musicMaximizeRefusedText(true, multiScreenEnabled(), VulkanRenderer::kMaxVideoSlots);
    std::vector<bool> occupied(VulkanRenderer::kMaxVideoSlots, false);
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        const ScreenState& sc = screens_[i];
        occupied[i] = slotActive(i) || sc.openAbandoned || sc.clip.abandoned();
    }
    const bool refused = multiScreenEnabled() ? musicRestoreSlot(backgroundRestoreSlot_, occupied) < 0 : occupied[0];
    return refused ? musicMaximizeRefusedText(false, multiScreenEnabled(), VulkanRenderer::kMaxVideoSlots)
                   : std::string();
#else
    return std::string();
#endif
}

bool App::maximizeBackgroundMusic() {
#ifdef PIXELVR_HAVE_MEDIA
    if (backgroundRestoreSlot_ < 0 || screens_[kBackgroundMusicSlot].queue.empty()) return false;
    const std::string why = musicMaximizeRefusal();
    if (why.empty() && restoreBackgroundMusic()) {
        musicPanelNotice_.clear();
        return true;
    }
    const std::string text = why.empty() ? std::string("The music could not be shown on a screen") : why;
    musicPanelNotice_ = text;
    musicPanelNoticeWarn_ = true;
    musicPanelNoticeUntil_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    if (!renderer_.musicPanelShown()) renderer_.setDockHint(text, 5.0f);  // (the panel shows it itself)
    lastControllerActivity_ = std::chrono::steady_clock::now();  // (the dock and the panel stay up to show it)
    showNotice(text, true);  // (also the hub's toast, for when the hub opens meanwhile; buzzes once)
    updateMusicPanel();
    return false;
#else
    return false;
#endif
}

void App::stopBackgroundMusic() {
#ifdef PIXELVR_HAVE_MEDIA
    if (backgroundRestoreSlot_ < 0) return;
    auto empty = std::make_unique<ScreenState>();
    std::unique_ptr<ScreenState> music;
    {
        std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
        music = screens_.replace(kBackgroundMusicSlot, std::move(empty));
        backgroundRestoreSlot_ = -1;
    }
    auto retired = std::shared_ptr<ScreenState>(std::move(music));
    onlineLyrics_.cancel(kBackgroundMusicSlot);  // (nothing else would end a lookup for a music that is gone)
    retired->engine.setPaused(true);
    retired->gapless = {};
    retired->queue.clear();
    retired->musicScreen = false;
    retired->open = false;
    retired->path.clear();
    retired->musicTags = {};
    retired->linkedPlaylist.reset();
    retired->engine.abortOpen();
    clipEngineReaper().retire([retired] {
        if (retired->openThread.joinable()) retired->openThread.join();
        retired->engine.close();
    });
    renderer_.setMiniPlayer({});
    stripSeeking_ = false;
    renderer_.clearMiniPlayerCover();
    miniCoverPath_.clear();
    miniCoverRevision_ = 0;
    backgroundFirstOpen_ = false;
#endif
}

bool App::playBackgroundTrack(int queueIndex) {
#ifdef PIXELVR_HAVE_MEDIA
    if (backgroundRestoreSlot_ < 0) return false;
    ScreenState& bg = screens_[kBackgroundMusicSlot];
    if (queueIndex < 0 || queueIndex >= bg.queue.size() || bg.opening) return false;
    if (bg.openThread.joinable()) bg.openThread.join();  // finished worker only
    const std::string path = bg.queue.track(queueIndex).path;
    if (path.empty() || VaultManager::isPrivatePath(path)) return false;
    // A skip while the user has paused (not a video / headset pause) opens the next track paused too.
    bg.musicKeepUserPause = bg.open && bg.engine.paused() && !bg.musicPausedForVideo && !bg.musicPausedForHeadset;
    bg.queue.setCurrent(queueIndex);
    bg.musicNetworkPaused = false;
    bg.musicPauseMessage.clear();
    bg.engine.cancelNext();
    bg.gapless = {};
    bg.path = path;
    bg.openQueueTries = 0;
    bg.open = false;
    bg.openState.store(MediaOpenResult::Pending, std::memory_order_release);
    bg.openThreadDone.store(false, std::memory_order_release);
    bg.opening = true;
    bg.engine.resetAbort();
    ScreenState* state = &bg;
    bg.openThread = std::thread([state, path] {
        // The frame thread applies the current video and headset policy before playback starts.
        const bool ok = state->engine.open(path, /*startPaused=*/true);
        if (ok) state->fingerprint = PlaybackMemory::fingerprintOf(path);
        state->openState.store(ok ? MediaOpenResult::Opened : MediaOpenResult::Failed,
                               std::memory_order_release);
        state->openThreadDone.store(true, std::memory_order_release);
    });
    return true;
#else
    (void)queueIndex;
    return false;
#endif
}

void App::toggleBackgroundMusicPause() {
#ifdef PIXELVR_HAVE_MEDIA
    if (backgroundRestoreSlot_ < 0) return;
    ScreenState& bg = screens_[kBackgroundMusicSlot];
    if (bg.opening) return;
    {
        std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
        bg.musicPausedForHeadset = false;
        bg.musicPausedForVideo = false;
        if (!bg.musicNetworkPaused) bg.engine.togglePause();
    }
    if (bg.musicNetworkPaused) playBackgroundTrack(bg.queue.current());
    updateBackgroundMusicPolicy();
#endif
}

void App::updateBackgroundMusicPolicy() {
#ifdef PIXELVR_HAVE_MEDIA
    ScreenState* bg = backgroundRestoreSlot_ >= 0 ? &screens_[kBackgroundMusicSlot] : nullptr;
    bool justOpened = false;
    if (bg && bg->opening && bg->openThreadDone.load(std::memory_order_acquire)) {
        if (bg->openThread.joinable()) bg->openThread.join();
        justOpened = bg->openState.load(std::memory_order_acquire) == MediaOpenResult::Opened;
        bg->opening = false;
        // The first open of a queue the user just opened (openMusicInPanel): a failure there is
        // answered as a screen's would be (the reason, a share login asked for).
        const bool firstOpen = backgroundFirstOpen_;
        backgroundFirstOpen_ = false;
        if (justOpened) {
            bg->open = true;
            // Keep the user's mute across tracks (freshBackgroundMusic clears it for a new queue).
            bg->engine.setMuted(bg->muted);
            bg->engine.setVolume(bg->volume);
            bg->openQueueTries = 0;
            applyMusicTrackInfo(kBackgroundMusicSlot, bg->path, bg->queue.current());
            if (bg->skippedTracks > 0) {
                showNotice(bg->skippedNote, true);
                bg->skippedNote.clear();
                bg->skippedTracks = 0;
            }
        } else {
            const std::string why = bg->engine.lastError();
            const MusicOpenFailure failure = classifyMusicOpenFailure(bg->path, why);
            if (failure == MusicOpenFailure::Cancelled) {
                stopBackgroundMusic();
                return;
            }
            PIXELVR_LOG_WARN("Failed to open background track (%s): %s", log::shown(why).c_str(),
                             log::shown(VaultManager::forLog(bg->path)).c_str());
            if (failure == MusicOpenFailure::Skip) {
                ++bg->skippedTracks;
                bg->skippedNote = bg->skippedTracks == 1
                                      ? "Skipped " + std::filesystem::path(formatName(bg->path)).filename().string() + ": " + why
                                      : "Skipped " + std::to_string(bg->skippedTracks) + " tracks that can't be played";
                const int next = bg->queue.next(false);
                const int tries = bg->openQueueTries + 1;
                if (next < 0 || tries >= bg->queue.size() || !playBackgroundTrack(next)) {
                    const bool single = bg->queue.size() == 1;
                    const std::string name = std::filesystem::path(formatName(bg->path)).filename().string();
                    stopBackgroundMusic();
                    showNotice(firstOpen && single ? "Can't play " + name + ": " + why
                                                   : "None of the remaining tracks can be played: " + why,
                               true);
#ifdef PIXELVR_HAVE_FREETYPE
                    if (firstOpen && !hubIsOpen() && openScreenCount() == 0) browser_.open();  // (back where it was chosen)
#endif
                    return;
                }
                bg->openQueueTries = tries;
                backgroundFirstOpen_ = firstOpen;  // (still the user's open: the next track is tried)
            } else {
                bg->musicNetworkPaused = true;
                bg->musicPauseMessage = musicQueuePauseMessage(failure, why);
                bg->openQueueTries = 0;
#ifdef PIXELVR_HAVE_FREETYPE
                // The share's login is missing or refused on the user's own open: ask for it right here
                // (as for a screen), and retry the track once it works. (A track change later on only
                // pauses the queue with the reason in the strip / panel.)
                const std::size_t cut = bg->path.find_last_of('/');
                if (firstOpen && failure == MusicOpenFailure::PauseLogin && isRemotePath(bg->path) &&
                    cut != std::string::npos && !shareLogin_.active && !actionMenu_.visible && !textEntry_.active) {
                    const bool hubWasOpen = hubIsOpen();
                    browser_.setOpen(true);
                    openShareLogin(bg->path.substr(0, cut), why.find("not accepted") != std::string::npos);
                    if (shareLogin_.active) {
                        shareLogin_.resumeBackgroundMusic = true;
                        shareLogin_.keepHub = hubWasOpen;
                    }
                }
#endif
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
        bool reconcileRestored = false;
        for (const ScreenState& sc : screens_) {
            reconcileRestored |= sc.musicScreen && (sc.musicPausedForVideo || sc.musicPausedForHeadset);
        }
        if (!bg && !reconcileRestored) return;
        // (Owner decision D4, 2026-12-20: a video with sound no longer pauses the music; it plays on until
        // the user pauses or stops it. Headset removal still pauses it.)
        auto applyPolicy = [&](ScreenState& music, bool starting) {
            const bool keepUserPause = starting && music.musicKeepUserPause;
            music.musicKeepUserPause = false;
            BackgroundMusicPolicyState state{keepUserPause || (!starting && music.engine.paused()),
                                             !starting && music.musicPausedForVideo, music.musicPausedForHeadset};
            state = pixelvr::updateBackgroundMusicPolicy(state, BackgroundPlaybackEvent::Tick);
            music.musicPausedForVideo = state.pausedForVideo;
            music.engine.setPaused(state.paused);
        };
        if (bg && bg->open) applyPolicy(*bg, justOpened);
        for (ScreenState& sc : screens_) {
            if (sc.open && sc.musicScreen && (sc.musicPausedForVideo || sc.musicPausedForHeadset)) {
                applyPolicy(sc, false);
            }
        }
    }
    if (bg && bg->queue.editRevision() != backgroundQueueCheckedGen_) {
        // The vault never shows in the strip or the panel: a queue that took a private track anyway (a
        // bug) is stopped rather than shown. (Checked once per queue edit.)
        backgroundQueueCheckedGen_ = bg->queue.editRevision();
        if (!bg->queue.empty() && !musicCanMinimize(bg->queue.paths())) {
            PIXELVR_LOG_WARN("Background music: its queue holds a private track; stopped");
            assert(false && "a private track in the background music queue");
            stopBackgroundMusic();
            bg = nullptr;
        }
    }
    if (bg) {
        VulkanRenderer::MiniPlayer mini;
        mini.active = !bg->queue.empty();
        mini.paused = bg->opening || bg->musicNetworkPaused || bg->engine.paused();
        const MusicQueue::Track track = bg->queue.track(bg->queue.current());
        // During an open, use the requested row's cached metadata. Engine tags are
        // copied to musicTags on the frame thread only after the open has finished.
        mini.title = bg->open && !bg->musicTags.title.empty() ? bg->musicTags.title
                                                               : musicTrackDisplayTitle(track.title, track.path);
        mini.artist = bg->musicNetworkPaused ? bg->musicPauseMessage
                    : bg->open && !bg->musicTags.artist.empty() ? bg->musicTags.artist : track.artist;
        mini.cover = track.path;
        // The dock's Now Playing strip: its progress line / time, and |< || >| only while a screen is open
        // (with none, the whole dock plays the background music: musicOnlyDock).
        if (bg->open && !bg->opening && !bg->musicNetworkPaused) {
            mini.duration = std::max(bg->engine.duration(), 0.0);
            mini.elapsed = mini.duration > 0.0 ? std::clamp(bg->engine.position(), 0.0, mini.duration) : 0.0;
            // The strip's seek bar is dragged: it (and the time) shows the dragged place.
            if (stripSeeking_ && mini.duration > 0.0) {
                mini.elapsed = std::clamp<double>(stripSeekFrac_, 0.0, 1.0) * mini.duration;
                mini.seeking = true;
            }
        } else {
            stripSeeking_ = false;  // (the track went: nothing to seek in)
        }
        mini.showTransport = !musicOnlyDock();
        mini.panelOpen = musicPanelOpen_;
        if (bg->musicNetworkPaused) mini.status = bg->musicPauseMessage;
        if (miniCoverPath_ != track.path) {
            renderer_.clearMiniPlayerCover();
            miniCoverPath_ = track.path;
            miniCoverRevision_ = 0;
            nextMiniCoverPoll_ = {};
        }
        const auto now = std::chrono::steady_clock::now();
        if (!track.path.empty() && now >= nextMiniCoverPoll_) {
            nextMiniCoverPoll_ = now + std::chrono::milliseconds(250);
            std::vector<uint8_t> rgba;
            uint64_t revision = 0;
            if (thumbnailCache_.get(track.path, rgba, &revision)) {
                if (revision != miniCoverRevision_) {
                    renderer_.updateMiniPlayerCover(track.path, rgba.data(), ThumbnailCache::kWidth,
                                                    ThumbnailCache::kHeight, revision);
                    miniCoverRevision_ = revision;
                }
            } else if (track.path[0] == '/') {
                thumbnailCache_.request(track.path, true);
            }
        }
        renderer_.setMiniPlayer(settings_.musicOn() ? mini : VulkanRenderer::MiniPlayer{});
    } else {
        renderer_.setMiniPlayer({});
    }
#endif
}

void App::updateMusicPanel() {
#ifdef PIXELVR_HAVE_MEDIA
    VulkanRenderer::MusicPanel p;
    const bool bgOn = backgroundRestoreSlot_ >= 0 && !screens_[kBackgroundMusicSlot].queue.empty() && settings_.musicOn();
    if (!bgOn) {
        musicPanelSeeking_ = false;
        musicPanelVolumeDrag_ = false;
        stripSeeking_ = false;
        renderer_.setMusicView(VulkanRenderer::kMusicPanelViewSlot, {});
        renderer_.clearMusicCover(VulkanRenderer::kMusicPanelViewSlot);
        renderer_.setMusicPanel(p);
        return;
    }
    ScreenState& bg = screens_[kBackgroundMusicSlot];
    // The Queue / Lyrics tabs are the music view's own (its lyrics are polled on that tab).
    musicPanelTab_ = std::clamp(musicPanelTab_, 0, musicPanelTabCount() - 1);
    const bool lyricsTab = musicPanelTab_ == static_cast<int>(MusicPanelTab::Lyrics);
    if (bg.musicLyricsTab != lyricsTab) {
        bg.musicLyricsTab = lyricsTab;
        bg.musicLyricsScroll = 0;
    }
    updateMusicView(kBackgroundMusicSlot);
    p.open = musicPanelOpen_;
    // Beside the hub it always shows (the renderer's business). Else:
    // Shown with the dock (the renderer fades it with the dock, or keeps it when pinned); never while
    // the UI is hidden by hand, a screen is moved / arranged, or a dialog / the keyboard is up.
    p.visible = !hudDismissed_ && !look_.active() && movingScreen_ < 0 && !screensUnlocked_ && !textEntry_.active &&
                !actionMenu_.visible;
    p.pinned = musicPanelPinned_;
    p.tab = musicPanelTab_;
    p.paused = bg.opening || bg.musicNetworkPaused || bg.engine.paused();
    if (bg.open && !bg.opening && !bg.musicNetworkPaused) {
        p.duration = std::max(bg.engine.duration(), 0.0);
        p.elapsed = p.duration > 0.0 ? std::clamp(bg.engine.position(), 0.0, p.duration) : 0.0;
        if (musicPanelSeeking_ && p.duration > 0.0) p.elapsed = musicPanelSeekFrac_ * p.duration;
    }
    p.volume = bg.volume;
    p.muted = bg.muted;
    p.repeat = static_cast<int>(bg.queue.repeat());
    p.shuffle = bg.queue.shuffle();
    p.cover = bg.queue.track(bg.queue.current()).path;  // (the strip's cover thumbnail's key)
    if (bg.musicNetworkPaused) p.status = bg.musicPauseMessage;
    if (!musicPanelNotice_.empty() && std::chrono::steady_clock::now() >= musicPanelNoticeUntil_) {
        musicPanelNotice_.clear();
    }
    p.notice = musicPanelNotice_;
    p.noticeWarn = !musicPanelNotice_.empty() && musicPanelNoticeWarn_;
    renderer_.setMusicPanel(p);
#endif
}

// A click on one of the side panel's own controls (header, Now Playing). False: not one of them (the
// queue / lyrics body goes through the music view's click handling).
bool App::handleMusicPanelClick(int hitId, const XrInputState& in) {
#ifdef PIXELVR_HAVE_MEDIA
    (void)in;
    if (backgroundRestoreSlot_ < 0) return false;
    ScreenState& bg = screens_[kBackgroundMusicSlot];
    const MusicPanelLayout& pl = renderer_.musicPanelLayout();
    const int hand = renderer_.pointerHand() == 0 ? 0 : 1;
    auto tick = [&] { xr_.triggerHaptic(hand, 0.015f, 0.0f, 0.4f); };
    if (int hit = -1; decodeMusicLibraryHit(hitId, hit)) {
        libraryInPanel_ = true;
        activateMusicHit(hit);
        libraryInPanel_ = false;
        tick();
        updateMusicPanel();
        return true;
    }
    switch (hitId) {
        case kMusicHitPanelTabNow:
        case kMusicHitPanelTabQueue:
        case kMusicHitPanelTabLyrics:
        case kMusicHitPanelTabLibrary:
            for (int i = 0; i < musicPanelTabCount(); ++i) {
                if (kMusicPanelTabIds[i] == hitId) musicPanelTab_ = i;
            }
            if (hitId == kMusicHitPanelTabLibrary) openPanelLibrary();
            bg.musicLyricsScroll = 0;
            break;
        case kMusicHitPanelPin:
            musicPanelPinned_ = !musicPanelPinned_;
            settings_.setMusicPanelPin(musicPanelPinned_);  // (saved: music_panel_pin)
            break;
        case kMusicHitPanelMaximize:
            // Back on a screen (as the dock's Maximize); the panel folds away with it.
            // With every screen in use the music stays in the panel, playing; no screen is touched.
            // (Owner 2026-12-21: the refusal went to the hub's toast, which is not drawn while the hub is
            // closed, so with 3 screens open nothing showed. maximizeBackgroundMusic shows it on the panel.)
            if (maximizeBackgroundMusic()) {
                musicPanelOpen_ = false;
                if (hubIsOpen()) {  // (from beside the hub: the screen is behind it)
                    closeHub();
                    hudDismissed_ = false;
                    lastControllerActivity_ = std::chrono::steady_clock::now();
                }
            }
            break;
        case kMusicHitPanelClose:
            stopBackgroundMusic();
#ifdef PIXELVR_HAVE_FREETYPE
            if (!hubIsOpen() && openScreenCount() == 0) browser_.open();  // (as the dock's Stop does)
#endif
            break;
        case kMusicHitPanelRepeat:
            bg.queue.cycleRepeat();
            settings_.setMusicRepeat(static_cast<int>(bg.queue.repeat()));
            updateMusicDock();
            break;
        case kMusicHitPanelShuffle: {
            const bool on = !bg.queue.shuffle();
            bg.queue.setShuffle(on);
            settings_.setMusicShuffle(on);
            updateMusicDock();
            break;
        }
        case kMusicHitPanelPrevious: musicPrevious(kBackgroundMusicSlot); break;
        case kMusicHitPanelNext: musicNext(kBackgroundMusicSlot); break;
        case kMusicHitPanelPlay: toggleBackgroundMusicPause(); break;
        case kMusicHitPanelProgress:
        case kMusicHitLyricsSeek:
            // Seeks on release (the bar follows the laser while the trigger is held). R4: the Lyrics tab's
            // footer has its own bar.
            if (bg.open && !bg.opening && !bg.musicNetworkPaused && bg.engine.duration() > 0.0) {
                musicPanelSeeking_ = true;
                musicPanelSeekLyrics_ = hitId == kMusicHitLyricsSeek;
                musicPanelSeekFrac_ = musicPanelProgressAt(pl, renderer_.musicPanelPointerX(), musicPanelSeekLyrics_);
            }
            break;
        case kMusicHitLyricsFollow:
            bg.musicLyricsScroll = 0;  // R4 "Current line": back to the sounding line (one short slide)
            bg.musicLyricFollowReq = true;
            break;
        case kMusicHitLyricsOnline: searchLyricsOnline(kBackgroundMusicSlot); break;
        case kMusicHitLyricsTools:
        case kMusicHitLyricsNudgeMinus:
        case kMusicHitLyricsNudgePlus:
        case kMusicHitLyricsNudgeReset:
        case kMusicHitLyricsAnother:
        case kMusicHitLyricsRemove: lyricsToolAction(kBackgroundMusicSlot, hitId); break;
        case kMusicHitPanelVolume:
            bg.volume = musicPanelVolumeAt(pl, renderer_.musicPanelPointerX());
            if (bg.volume > 0.0f) bg.muted = false;
            musicPanelVolumeDrag_ = true;
            break;
        case kMusicHitPanelMute: bg.muted = !bg.muted; break;
        default: return false;
    }
    tick();
    updateMusicPanel();
    return true;
#else
    (void)hitId;
    (void)in;
    return false;
#endif
}

bool App::handleMusicScreenClick(int slot, int hitId) {
#ifdef PIXELVR_HAVE_MEDIA
    if (!isMusicScreen(slot)) return false;
    ScreenState& sc = screens_[slot];
    auto setTab = [&](MusicPanelTab tab) {
        sc.musicTab = static_cast<int>(tab);
        sc.musicLyricsTab = tab == MusicPanelTab::Lyrics;
        sc.musicLyricsScroll = 0;
        if (tab == MusicPanelTab::Queue) sc.musicScroll.revealPending = true;
    };
    switch (hitId) {
        case kMusicHitPanelTabNow: setTab(MusicPanelTab::Now); break;
        case kMusicHitTabQueue:
        case kMusicHitUpNext: setTab(MusicPanelTab::Queue); break;
        case kMusicHitTabLyrics: setTab(MusicPanelTab::Lyrics); break;
        case kMusicHitTabUnavailable: return true;  // (its tooltip says why; the click does nothing)
        case kMusicHitLyricsFollow:
            sc.musicLyricsScroll = 0;
            sc.musicLyricFollowReq = true;
            break;
        case kMusicHitLyricsOnline: searchLyricsOnline(slot); break;
        case kMusicHitLyricsTools:
        case kMusicHitLyricsNudgeMinus:
        case kMusicHitLyricsNudgePlus:
        case kMusicHitLyricsNudgeReset:
        case kMusicHitLyricsAnother:
        case kMusicHitLyricsRemove: lyricsToolAction(slot, hitId); break;
        case kMusicHitPanelRepeat:
        case kMusicHitPanelShuffle:
        case kMusicHitPanelPrevious:
        case kMusicHitPanelNext:
        case kMusicHitPanelPlay:
        case kMusicHitPanelProgress:
        case kMusicHitPanelVolume:
        case kMusicHitPanelMute:
            // Owner decision 3 (2026-12-21): the maximized player has its own transport (and, on Now Playing,
            // volume); it acts on this screen (selected first, as the dock would).
            if (slot != selectedScreen_) selectScreen(slot);
            if (hitId == kMusicHitPanelRepeat) {
                sc.queue.cycleRepeat();
                settings_.setMusicRepeat(static_cast<int>(sc.queue.repeat()));
                const MusicDockInfo md = describeMusicDock(true, sc.queue.shuffle(), sc.queue.repeat());
                renderer_.setScreenTitle(slot, md.repeatLabel, 2.0f);
            } else if (hitId == kMusicHitPanelShuffle) {
                const bool on = !sc.queue.shuffle();
                sc.queue.setShuffle(on);
                settings_.setMusicShuffle(on);
                const MusicDockInfo md = describeMusicDock(true, on, sc.queue.repeat());
                renderer_.setScreenTitle(slot, md.shuffleLabel, 2.0f);
            } else if (hitId == kMusicHitPanelPrevious) {
                musicPrevious(slot);
            } else if (hitId == kMusicHitPanelNext) {
                musicNext(slot);
            } else if (hitId == kMusicHitPanelPlay) {
                curTogglePause();
            } else if (hitId == kMusicHitPanelMute) {
                sc.muted = !sc.muted;
            } else if (hitId == kMusicHitPanelVolume) {
                // The bar jumps to the laser and follows it while the trigger is held (as the dock's).
                sc.volume = musicScreenVolumeAt(renderer_.musicLayout(slot), renderer_.musicScreenPointerX());
                if (sc.volume > 0.0f) sc.muted = false;
                musicScreenVolumeSlot_ = slot;
            } else if (sc.open && !sc.opening && !sc.musicNetworkPaused && sc.engine.duration() > 0.0) {
                musicScreenSeekSlot_ = slot;  // seeks on release
                musicScreenSeekFrac_ = musicScreenProgressAt(renderer_.musicLayout(slot),
                                                             static_cast<MusicPanelTab>(sc.musicTab),
                                                             renderer_.musicScreenPointerX());
            }
            break;
        default: return false;
    }
    if (isMusicScreen(slot)) updateMusicView(slot);
    return true;
#else
    (void)slot;
    (void)hitId;
    return false;
#endif
}

MusicUiState App::musicUiState() const {
#ifdef PIXELVR_HAVE_MEDIA
    if (backgroundRestoreSlot_ >= 0 && !screens_[kBackgroundMusicSlot].queue.empty()) {
        return musicPanelOpen_ ? MusicUiState::Panel : MusicUiState::Strip;
    }
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        if (isMusicScreen(i)) return MusicUiState::Screen;
    }
#endif
    return MusicUiState::None;
}

void App::applyMusicUiEvent(MusicUiEvent event) {
    const MusicUiTransition t = planMusicUiTransition(musicUiState(), event, musicPanelPinned_);
    // (The renderer slides the drawer whenever the open flag changes while the panel shows; the hub /
    // the dock fade are its own gates. Screen / None leave the flag: there is no panel then.)
    if (t.state == MusicUiState::Panel) musicPanelOpen_ = true;
    else if (t.state == MusicUiState::Strip) musicPanelOpen_ = false;
}

int App::musicQueueTargetSlot() const {
#ifdef PIXELVR_HAVE_MEDIA
    if (isMusicScreen(selectedScreen_)) return selectedScreen_;
    if (backgroundRestoreSlot_ >= 0 && !screens_[kBackgroundMusicSlot].queue.empty()) return kBackgroundMusicSlot;
#endif
    return -1;
}

bool App::addTracksToMusicQueue(int slot, const std::vector<std::string>& tracks, bool playNext, bool folder) {
#ifdef PIXELVR_HAVE_MEDIA
    if (tracks.empty()) return false;
    if (slot == kBackgroundMusicSlot) {
        if (backgroundRestoreSlot_ < 0 || screens_[kBackgroundMusicSlot].queue.empty()) {
            showNotice("The music queue closed before the tracks were added", true);
            return false;
        }
        // The vault never reaches the strip or the panel: its music plays on a screen only. (The notice
        // goes when the vault locks.)
        if (!musicBackgroundQueueAccepts(tracks)) {
            showNotice("Vault music plays on a screen: open it from the vault", true, true);
            return false;
        }
        screens_[kBackgroundMusicSlot].queue.addTracks(tracks, playNext);
        updateMusicPanel();
    } else {
        if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots || !isMusicScreen(slot)) {
            showNotice("The music queue closed before the tracks were added", true);
            return false;
        }
        screens_[slot].queue.addTracks(tracks, playNext);
        updateMusicView(slot);
    }
    if (folder) showNotice(playNext ? "Added folder tracks to play next" : "Added folder tracks to queue");
    else showNotice(playNext ? "Added track to play next" : "Added track to queue");
    return true;
#else
    (void)slot;
    (void)tracks;
    (void)playNext;
    (void)folder;
    return false;
#endif
}

App::ScreenState& App::freshBackgroundMusic() {
#ifdef PIXELVR_HAVE_MEDIA
    if (backgroundRestoreSlot_ >= 0) stopBackgroundMusic();  // one music at a time
    if (panelPlaylistOpen_) {  // (a playlist still being read for the panel is superseded)
        panelPlaylistOpen_->playlist->cancelled.store(true, std::memory_order_release);
        panelPlaylistOpen_.reset();
    }
    // (Stop and Maximize leave a fresh state in the background slot: nothing of a screen is in it.)
    ScreenState& bg = screens_[kBackgroundMusicSlot];
    bg.musicScreen = true;
    bg.musicNetworkPaused = false;
    bg.musicPauseMessage.clear();
    bg.musicKeepUserPause = false;
    bg.skippedTracks = 0;
    bg.skippedNote.clear();
    bg.openQueueTries = 0;
    bg.muted = false;
    bg.musicLyricsTab = false;
    bg.musicLyricsScroll = 0;
    bg.linkedPlaylist.reset();
    bg.musicSource = {};
    bg.queue.setRepeat(musicRepeatFromInt(settings_.musicRepeat()));
    bg.queue.setShuffle(settings_.musicShuffle());
    return bg;
#else
    return screens_[kBackgroundMusicSlot];
#endif
}

bool App::startBackgroundQueue(int index, bool keepHub) {
#ifdef PIXELVR_HAVE_MEDIA
    ScreenState& bg = screens_[kBackgroundMusicSlot];
    // Never the vault (it would show in the strip / panel): checked once more here.
    if (bg.queue.empty() || !musicBackgroundQueueAccepts(bg.queue.paths())) {
        bg.queue.clear();
        bg.musicScreen = false;
        bg.linkedPlaylist.reset();
        return false;
    }
    // Where Maximize puts it back: the first free screen (restoreBackgroundMusic picks again then).
    int restore = 0;
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        if (!slotActive(i)) {
            restore = i;
            break;
        }
    }
    {
        std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
        backgroundRestoreSlot_ = restore;
    }
    backgroundQueueCheckedGen_ = bg.queue.editRevision();
    if (!playBackgroundTrack(index)) {
        stopBackgroundMusic();
        return false;
    }
    backgroundFirstOpen_ = true;
    // The panel pops out (D1) on its Queue, with the saved pin. (Started from its own Library: it stays there.)
    musicPanelTab_ = libraryInPanel_ ? static_cast<int>(MusicPanelTab::Library) : kMusicOpenTab;
    musicPanelPinned_ = settings_.musicPanelPin();
    musicPanelSeeking_ = false;
    musicPanelVolumeDrag_ = false;
    applyMusicUiEvent(MusicUiEvent::OpenMusic);
    // What a normal open does to the UI: the hub steps aside for the dock and the panel.
    hudDismissed_ = false;
    lastControllerActivity_ = std::chrono::steady_clock::now();
    if (textEntry_.active) cancelKeyboard();
    // (A hub that stays keeps its menu too: a playlist from a slow share may start only now.)
    if (!keepHub) actionMenu_.visible = false;
    smbModal_.active = false;
    smbModal_.editingField = SmbModalState::Field::None;
#ifdef PIXELVR_HAVE_FREETYPE
    if (!keepHub) browser_.setOpen(false);
#endif
    if (!keepHub) downloadsWindow_ = false;
    updateBackgroundMusicPolicy();
    updateMusicDock();
    updateMusicPanel();
    // (A count only: no names.)
    PIXELVR_LOG_INFO("Music: %d tracks queued in the side panel", bg.queue.size());
    return true;
#else
    (void)index;
    return false;
#endif
}

bool App::openMusicInPanel(const std::string& path, const std::vector<std::string>& list, bool playFolder, bool keepHub,
                           const MusicSource& source) {
#ifdef PIXELVR_HAVE_MEDIA
    if (path.empty() || VaultManager::isPrivatePath(path)) return false;
    const MusicOpenQueuePlan plan = planMusicOpenQueue(path, false, -1, playFolder, list);
    std::vector<std::string> tracks;
    int at = 0;
    if (plan.action == MusicOpenQueuePlan::Action::BuildFromFolder) {
        // The audio files next to it, as the file browser lists them (as buildMusicQueue).
        tracks = collectFolderMedia(path, FolderMediaKind::Audio, browser_);
        const auto it = std::find(tracks.begin(), tracks.end(), path);
        if (it == tracks.end()) tracks = {path};
        else at = static_cast<int>(it - tracks.begin());
    } else {
        tracks = plan.tracks;
        at = plan.current;
    }
    // (A list never holds the vault's tracks for a public file; left out all the same.)
    if (!musicBackgroundQueueAccepts(tracks)) {
        std::vector<std::string> kept;
        int keptAt = 0;
        for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
            if (!musicBackgroundQueueAccepts({tracks[static_cast<std::size_t>(i)]})) continue;
            if (i == at) keptAt = static_cast<int>(kept.size());
            kept.push_back(tracks[static_cast<std::size_t>(i)]);
        }
        tracks = std::move(kept);
        at = keptAt;
    }
    if (tracks.empty()) return false;
    ScreenState& bg = freshBackgroundMusic();
    bg.musicSource = source;
    bg.queue.set(tracks, std::clamp(at, 0, static_cast<int>(tracks.size()) - 1), nullptr, MusicQueue::Probe::Defer);
    return startBackgroundQueue(bg.queue.current(), keepHub);
#else
    (void)path;
    (void)list;
    (void)playFolder;
    (void)keepHub;
    (void)source;
    return false;
#endif
}

bool App::openPlaylistInPanel(const std::shared_ptr<PlaylistOpen>& playlist, bool keepHub) {
#ifdef PIXELVR_HAVE_MEDIA
    if (!playlist || playlist->entries.empty()) return false;
    ScreenState& bg = freshBackgroundMusic();
    const int start = playlist->startRow();
    setPlaylistQueue(bg.queue, playlist->entries, start);
    bg.musicSource = playlistMusicSource(playlist->sourcePath);
    if (playlist->canWriteBack) {
        bg.linkedPlaylist = std::make_shared<LinkedPlaylist>(LinkedPlaylist{
            playlist->sourcePath, std::filesystem::path(playlist->sourcePath).stem().string(),
            playlist->sourceKey, playlist->entries, bg.queue.editRevision(), false, playlist->metadata
        });
    }
    return startBackgroundQueue(start, keepHub);
#else
    (void)playlist;
    (void)keepHub;
    return false;
#endif
}

bool App::openMusicRouted(const std::string& path) {
#ifdef PIXELVR_HAVE_MEDIA
    const std::string name = formatName(path);
    int musicSlot = isMusicScreen(selectedScreen_) ? selectedScreen_ : -1;
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots && musicSlot < 0; ++i) {
        if (isMusicScreen(i)) musicSlot = i;
    }
    const MusicOpenRoute route = musicOpenRoute(isAudioFile(name), isPlaylistFile(name),
                                                VaultManager::isPrivatePath(path), isHttpUrl(path), musicSlot);
    // Opened from the main menu, it stays (owner 2026-12-25): the panel comes out beside it. Only a menu or dialog
    // over it goes.
    const bool keepHub = hubIsOpen();
    if (keepHub && settings_.musicOn() &&
        (route.kind == MusicOpenRoute::Kind::Panel || route.kind == MusicOpenRoute::Kind::PanelPlaylist)) {
        actionMenu_.visible = false;
    }
    switch (route.kind) {
        case MusicOpenRoute::Kind::Normal: return false;
        case MusicOpenRoute::Kind::Panel:
        case MusicOpenRoute::Kind::PanelPlaylist:
            if (!settings_.musicOn()) return false;  // (no side panel then: a screen plays it, as any file)
            break;
        case MusicOpenRoute::Kind::Screen: break;
    }
    switch (route.kind) {
        case MusicOpenRoute::Kind::Normal: return false;
        case MusicOpenRoute::Kind::Screen:
            // Music while a music screen plays: that screen's queue is replaced, it stays on the screen. (A .m3u8
            // may be an HLS video, for which the music makes room instead: read first.)
            if (hasExtension(name, {".m3u8"})) {
                lastLoadFailed_ = false;
                showNotice("Opening the playlist...", false, false, 4.0);
                readPlaylistForPanel(path, {}, false, route.slot);
                return true;
            }
            loadMedia(path, route.slot);
#ifdef PIXELVR_HAVE_FREETYPE
            if (!lastLoadFailed_) browser_.setOpen(false);
#endif
            return true;
        case MusicOpenRoute::Kind::Panel: {
            const bool playFolder = path == pendingPlayFolderPath_;
            const std::vector<std::string> list = playFolder ? pendingPlayFolderList_ : std::vector<std::string>{};
            if (playFolder) clearPendingPlayFolder();
            lastLoadFailed_ = !openMusicInPanel(path, list, playFolder, keepHub);
            if (lastLoadFailed_) showNotice("Can't play " + std::filesystem::path(name).filename().string(), true);
            return true;
        }
        case MusicOpenRoute::Kind::PanelPlaylist: {
            lastLoadFailed_ = false;
            showNotice("Opening the playlist...", false, false, 4.0);
            readPlaylistForPanel(path, {}, keepHub);
            return true;
        }
    }
    return false;
#else
    (void)path;
    return false;
#endif
}

// Reads a playlist file on a worker (it may be on a share); pollPanelPlaylistOpen starts it, in the side panel or
// on the music screen `slot`. The hub stays until then (an HLS stream after all opens on a screen the usual way).
void App::readPlaylistForPanel(const std::string& path, const PlaylistStart& start, bool keepHub, int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    if (panelPlaylistOpen_) panelPlaylistOpen_->playlist->cancelled.store(true, std::memory_order_release);
    auto job = std::make_shared<PanelPlaylistOpen>();
    job->playlist = std::make_shared<PlaylistOpen>();
    job->playlist->sourcePath = path;
    job->playlist->start = start;
    job->path = path;
    job->keepHub = keepHub;
    job->slot = slot;
    job->panelLibrary = libraryInPanel_;
    panelPlaylistOpen_ = job;
    std::thread([job] {
        job->hls = !readMusicPlaylist(job->path, *job->playlist);
        job->done.store(true, std::memory_order_release);
    }).detach();
#else
    (void)path;
    (void)start;
    (void)keepHub;
    (void)slot;
#endif
}

void App::pollPanelPlaylistOpen() {
#ifdef PIXELVR_HAVE_MEDIA
    if (!panelPlaylistOpen_ || !panelPlaylistOpen_->done.load(std::memory_order_acquire)) return;
    const std::shared_ptr<PanelPlaylistOpen> job = std::move(panelPlaylistOpen_);
    panelPlaylistOpen_.reset();
    if (job->playlist->cancelled.load(std::memory_order_acquire)) return;
    // The user went on to type something meanwhile (keyboard / a share form): starting the panel now
    // would close it under their hands. The playlist is dropped with a word instead.
    if (textEntry_.active || smbModal_.active) {
        showNotice("The playlist was not opened (a form is open)", true);
        return;
    }
    if (job->hls) hlsStream_ = job->path;
    else if (hlsStream_ == job->path) hlsStream_.clear();
    if (!job->hls && isMusicScreen(job->slot)) {  // the music screen it was opened for
        lastLoadFailed_ = false;
        loadMedia(job->path, job->slot);
#ifdef PIXELVR_HAVE_FREETYPE
        if (!lastLoadFailed_) browser_.setOpen(false);
#endif
        return;
    }
    if (job->hls || !settings_.musicOn()) {  // a stream, or Music was turned off meanwhile: a screen plays it
        const bool asks = multiScreenEnabled() && openScreenCount() > 0 && !(screens_[0].open && screens_[0].projection != 0);
        if (asks && (settings_.isOpen() || downloadsWindow_ || !browser_.isOpen())) {
            // ("Play on which screen?" is asked over Files or Music only: here it would vanish unanswered.)
            showNotice("The playlist was not opened: something else is playing", true);
            return;
        }
        if (!job->hls) {  // (from the song that was chosen)
            pendingMusicSourcePath_ = job->path;
            pendingMusicSource_ = playlistMusicSource(job->path);
            pendingPlaylistStart_ = job->playlist->start;
        }
        lastLoadFailed_ = false;
        playOnScreenFromBrowser(job->path);
        if (lastLoadFailed_) clearPendingMusicSource();
        return;
    }
    const std::string fileName = std::filesystem::path(formatName(job->path)).filename().string();
    if (job->playlist->entries.empty()) {
        PIXELVR_LOG_WARN("Failed to open playlist (%s): %s", log::shown(job->playlist->error).c_str(),
                         log::shown(VaultManager::forLog(job->path)).c_str());
        libraryInPanel_ = job->panelLibrary;  // (whose notice it is)
        showNotice("Can't play " + fileName + ": " + job->playlist->error, true);
        libraryInPanel_ = false;
        return;
    }
    libraryInPanel_ = job->panelLibrary && musicPanelTab_ == static_cast<int>(MusicPanelTab::Library);
    const bool opened = openPlaylistInPanel(job->playlist, job->panelLibrary || job->keepHub);
    if (!opened) showNotice("Can't play " + fileName, true);
    libraryInPanel_ = false;
#endif
}

void App::musicPrevious(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    ScreenState& sc = screens_[slot];
    const bool opening = sc.opening || sc.openAbandoned;
    const double pos = (opening || sc.musicNetworkPaused) ? 0.0 : sc.engine.position();
    const MusicPreviousPlan plan =
        planMusicPrevious(pos, sc.queue.current(), sc.queue.previous(), sc.musicNetworkPaused);
    if (plan.action == MusicPreviousPlan::Action::PlayTrack) {
        if (slot == kBackgroundMusicSlot) playBackgroundTrack(plan.trackIndex);
        else playQueueTrack(slot, plan.trackIndex);
    } else if (plan.action == MusicPreviousPlan::Action::RestartTrack && !opening) {
        sc.engine.seek(0.0);
    }
#else
    (void)slot;
#endif
}

void App::musicNext(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    const int next = screens_[slot].queue.next(false);
    if (next >= 0) {
        if (slot == kBackgroundMusicSlot) playBackgroundTrack(next);
        else playQueueTrack(slot, next);
    }
#else
    (void)slot;
#endif
}

void App::noteFolderVideos(int slot, const std::string& path) {
    ScreenState& sc = screens_[slot];
    // The file a "Play Folder" was chosen on starts its own list. (An old list that happens to hold the
    // file must not stay: Play Folder on a movie after Play Folder on its movie folder's card would
    // otherwise keep playing just that one movie.)
    const bool playFolderStart = !pendingPlayFolderPath_.empty() && path == pendingPlayFolderPath_;
    // A step to the next video of the list keeps the list.
    if (keepFolderVideoList(sc.folderVideos, path, pendingPlayFolderPath_)) return;
    sc.folderVideos.clear();
    if (path.empty() || isHttpUrl(path) || path == kWebPath || plexLoading_ || sc.webSuspended) return;
    // Play Folder listed the folder on a worker (a folder card, or a folder with movie folders; its
    // videos can be a share's, which the browser is not showing): that very list is the playlist.
    if (playFolderStart && !pendingPlayFolderList_.empty()) {
        sc.folderVideos = pendingPlayFolderList_;
        pendingPlayFolderList_.clear();
        return;
    }
    // As the file browser lists the folder (its sort order; network shares and the vault too), else a
    // local folder from the disk in that same order (never the vault: its file names say nothing).
    sc.folderVideos = collectFolderMedia(path, FolderMediaKind::Videos, browser_);
}

const char* App::skipPillLabel(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    // Skip Intro / Skip Credits: while the part the server marked plays (its last second left out).
    const ScreenState& es = screens_[slot];
    const char* skip = "";
    if (es.open && es.webSuspended && !es.plexAwaitingNext && !es.openAbandoned) {
        const double pos = es.engine.position();
        for (const auto& m : es.plexMarkers) {
            if (pos >= m.start && pos < m.end - 1.0) skip = m.credits ? "Skip Credits" : "Skip Intro";
        }
    }
    return skip;
#else
    (void)slot;
    return "";
#endif
}

bool App::otherScreensOpen(int slot) const {
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        if (i != slot && slotActive(i)) return true;
    }
    return false;
}

// What becomes of the other screens when a 180 / 360 video plays. `from`: the screen that asks for it itself (-1: none).
std::string App::vrQuestionText(int from) const {
    bool moves = false;  // music on a screen plays on in the side panel
    int others = 0;
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        if (i == from || !slotActive(i)) continue;
        moves = moves || canMinimizeMusic(i);
        ++others;
    }
    if (!moves) {
        return others > 1 || from >= 0 ? "180° and 360° videos play on their own, so the other screens close."
                                       : "180° and 360° videos play on their own, so this replaces what is playing.";
    }
    return others > 1 ? "180° and 360° videos play on their own: the music moves to the side panel, the other screens close."
                      : "180° and 360° videos play on their own, so the music moves to the side panel.";
}

void App::playPlaylistItem(int slot, const std::string& target) {
#ifdef PIXELVR_HAVE_MEDIA
    ScreenState& sc = screens_[slot];
    if (target == sc.path) {  // (taps that came back to the video playing: nothing to load)
        sc.stepPath.clear();
        return;
    }
    // The Iris decoder does not survive hardware sessions opened and closed in quick succession (an 8K
    // one least of all: see the slideshow clips), so a step waits until the video playing now has been
    // open a moment. updateStalls() plays it then; further taps step on from it.
    // (One decoded in software needs no such wait.)
    if (sc.opening && !sc.hasDeferredLoad) {
        // A tap on the filmstrip while a video opens: that one is dropped as long as it has only been read, and the
        // new one opens instead. Once it has reached the hardware decoder it finishes first, then this one plays.
        // (Also when the new one has to ask or moves to the main screen, and while the video that was playing is only
        // opened again, for another audio track say: its place is kept once it is back. One that waits for a dropped
        // open to let go is simply replaced.)
        if (refuseUnfinishedDownload(target)) return;  // (says so; nothing is dropped for it)
        const bool moves = looksImmersive(target) && (slot != 0 || otherScreensOpen(slot));
        if (moves || sc.openSameFile || !sc.engine.withdrawOpen()) {
            sc.stepPath = target;
            return;
        }
        PIXELVR_LOG_INFO("Filmstrip: the video still opening on screen %d is dropped for the next one", slot + 1);
    } else if (sc.open && std::chrono::steady_clock::now() - sc.openedAt < kPlaylistStepGap &&
               sc.engine.codecName().find("(hw)") != std::string::npos) {
        sc.stepPath = target;
        renderer_.setScreenTitle(slot, "Loading...", 2.0f);
        return;
    }
    sc.stepPath.clear();
    if (!looksImmersive(target)) {
        loadMedia(target, slot, false, true);  // a step within the folder keeps its playlist
        return;
    }
    // 180 / 360 plays alone on the main screen. With other screens open, ask (as the browser does): a
    // Play Folder playlist goes along when it plays, and stays where it is when not. (A file opened on
    // its own steps through its folder too, but that never becomes a playlist.)
    const bool playlist = sc.videoPlaylist && !sc.folderVideos.empty();
    if (otherScreensOpen(slot)) {
        clearPendingPlayFolder();
        pendingPlayPath_ = target;
        if (playlist) {
            pendingPlayFolderPath_ = target;
            pendingPlayFolderList_ = sc.folderVideos;
        }
        actionMenu_.visible = true;
        actionMenu_.page = menupage::VrQuestion;
        actionMenu_.title = "Play the VR video?";
        actionMenu_.subtitle = vrQuestionText(slot);
        actionMenu_.options = {"Play", "Cancel"};
        actionMenu_.selectedOption = 0;
        menuStack_.clear();
        return;
    }
    if (slot != 0 && playlist) {  // (the main screen takes the list up as a Play Folder start; this screen closes)
        pendingPlayFolderPath_ = target;
        pendingPlayFolderList_ = sc.folderVideos;
    }
    // (Immersive moves the open to the main screen: the step keeps the playlist only when the step's
    // own screen is that screen; a Play Folder start was set up above for the other case.)
    loadMedia(target, slot, false, slot == 0);
    if (lastLoadFailed_) clearPendingPlayFolder();
#else
    (void)slot;
    (void)target;
#endif
}

bool App::stepVideo(int slot, int dir) {
#ifdef PIXELVR_HAVE_MEDIA
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) return false;
    ScreenState& sc = screens_[slot];
    if (sc.picture) {  // a picture screen: the bumper taps step through its folder
        if (!sc.open || sc.show.count() <= 1) return false;
        pictureStep(slot, dir);
        return true;
    }
    if (isMusicScreen(slot)) {
        if (dir < 0) musicPrevious(slot);
        else musicNext(slot);
        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
        return true;
    }
    if (!sc.open || sc.opening || sc.web || sc.openAbandoned || sc.engine.audioOnly()) return false;
    // 360 / 180: only a Play Folder playlist steps (a single VR file's folder is not one to browse blind).
    if ((slot == selectedScreen_ ? settings_.projectionMode() != 0 : sc.projection != 0) && !sc.videoPlaylist) return false;
    const auto now = std::chrono::steady_clock::now();
    if (sc.webSuspended) {  // a Plex / Jellyfin hand-off: the show's previous / next episode
        if (!sc.plexEpisode || sc.plexAwaitingNext) return false;
        const int64_t ms = static_cast<int64_t>(sc.engine.position() * 1000.0);
        if (dir < 0) webHosts_[slot].plexPrev(ms);
        else webHosts_[slot].plexNext(ms);
        sc.plexAwaitingNext = true;
        sc.plexNavManual = true;
        sc.plexNextSince = now;
        renderer_.setScreenTitle(slot, dir < 0 ? "Previous episode..." : "Next episode...", 20.0f);
        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
        PIXELVR_LOG_INFO("Web play: %s episode asked for on screen %d (bumper)", dir < 0 ? "previous" : "next",
                         slot + 1);
        return true;
    }
    // (From a step that still waits, so taps add up.)
    const std::string& from = sc.stepPath.empty() ? sc.path : sc.stepPath;
    const auto it = std::find(sc.folderVideos.begin(), sc.folderVideos.end(), from);
    if (it == sc.folderVideos.end()) return false;
    const long at = static_cast<long>(it - sc.folderVideos.begin()) + dir;
    if (at < 0 || at >= static_cast<long>(sc.folderVideos.size())) {
        // The end of the folder: no wrap-around, just say so.
        renderer_.setScreenTitle(slot, dir < 0 ? "First video in this folder" : "Last video in this folder", 3.0f);
        return true;
    }
    const std::string target = sc.folderVideos[static_cast<std::size_t>(at)];
    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
    PIXELVR_LOG_INFO("Bumper: %s video of the folder on screen %d", dir < 0 ? "previous" : "next", slot + 1);
    playPlaylistItem(slot, target);
    return true;
#else
    (void)slot;
    (void)dir;
    return false;
#endif
}

std::string App::bumperTapText(int dir) {
#ifdef PIXELVR_HAVE_MEDIA
    if (dir > 0) {  // the right bumper's tap skips first (the selected screen, else any with the pill)
        const char* skip = skipPillLabel(selectedScreen_);
        for (int s = 0; s < VulkanRenderer::kMaxVideoSlots && skip[0] == '\0'; ++s) skip = skipPillLabel(s);
        if (skip[0] != '\0') return skip;
    }
    const ScreenState& sc = cur();
    if (sc.picture) return sc.open && sc.show.count() > 1 ? (dir < 0 ? "Previous Picture" : "Next Picture") : std::string();
    if (isMusicScreen(selectedScreen_)) return dir < 0 ? "Previous Track" : "Next Track";
    if (!sc.open || sc.opening || sc.web || sc.openAbandoned || sc.engine.audioOnly()) return std::string();
    if (settings_.projectionMode() != 0 && !sc.videoPlaylist) return std::string();  // 360 / 180: a playlist only
    if (sc.webSuspended) {
        if (!sc.plexEpisode || sc.plexAwaitingNext) return std::string();
        return dir < 0 ? "Previous Episode" : "Next Episode";
    }
    // Only when there is a video that way (at the folder's end the tap just says so: no label).
    const auto it = std::find(sc.folderVideos.begin(), sc.folderVideos.end(), sc.stepPath.empty() ? sc.path : sc.stepPath);
    if (it == sc.folderVideos.end()) return std::string();
    const long at = static_cast<long>(it - sc.folderVideos.begin()) + dir;
    if (at < 0 || at >= static_cast<long>(sc.folderVideos.size())) return std::string();
    return dir < 0 ? "Previous Video" : "Next Video";
#else
    (void)dir;
    return std::string();
#endif
}

void App::updateStalls(std::chrono::steady_clock::time_point now) {
#ifdef PIXELVR_HAVE_MEDIA
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        ScreenState& sc = screens_[slot];
        // Loop: at its end the video starts again (a playlist moves on only once Loop is off again).
        if (sc.loop && sc.open && !sc.web && !sc.picture && !sc.opening && !sc.openAbandoned &&
            !sc.webSuspended && !sc.engine.audioOnly() && !sc.engine.paused() && !sc.engine.scrubbing() && sc.engine.eof()) {
            sc.engine.seek(0.0);
            continue;
        }
        // A playlist step that waited for the current video to have been open a moment.
        if (!sc.stepPath.empty()) {
            if (!sc.open && !sc.opening) {
                sc.stepPath.clear();  // (its video failed or closed)
            } else if (sc.open && !sc.opening && now - sc.openedAt >= kPlaylistStepGap && !actionMenu_.visible &&
                       !settings_.isOpen() && !downloadsWindow_ && !textEntry_.active
#ifdef PIXELVR_HAVE_FREETYPE
                       && !browser_.isOpen()
#endif
            ) {  // (and not into a menu or the browser opened meanwhile: it waits for them to close)
                const std::string target = sc.stepPath;
                sc.stepPath.clear();
                playPlaylistItem(slot, target);
                continue;
            }
        }
        // A "Play Folder" video playlist: at a video's end the next one of the folder starts (the
        // same list / order the bumpers step through; flat and 180 / 360 mixed).
        if (sc.videoPlaylist && sc.open && !sc.web && !sc.picture && !sc.opening && !sc.openAbandoned &&
            !sc.webSuspended && !sc.engine.audioOnly() && !sc.engine.paused() && !sc.engine.scrubbing() && sc.engine.eof() && sc.stepPath.empty()) {
            // A 180 / 360 video plays alone: with other screens open it would close them, so then the
            // playlist steps over it (nobody is asked at a video's end) and a flat video after it plays.
            const bool others = otherScreensOpen(slot);
            const int next = nextPlaylistVideoIndex(
                sc.folderVideos, sc.path,
                [&](std::size_t i) { return others && looksImmersive(sc.folderVideos[i]); });
            if (next >= 0) {
                PIXELVR_LOG_INFO("Play Folder: next video on screen %d", slot + 1);
                playPlaylistItem(slot, sc.folderVideos[static_cast<std::size_t>(next)]);
            } else {
                sc.videoPlaylist = false;
                renderer_.setScreenTitle(slot, "End of folder", 4.0f);
            }
            continue;
        }
        // The decoder changed while playing (MediaEngine's breaker): it gave up, or moved to software.
        if (sc.open && !sc.web && !sc.picture && !sc.opening) {
            const uint32_t changes = sc.engine.decoderChanges();
            if (changes != sc.seenDecoderChanges) {
                sc.seenDecoderChanges = changes;
                bool steamHolds = false;
                for (const MediaEngine::DecoderHolder& hd : MediaEngine::decoderHolderList()) steamHolds |= hd.steamHelper;
                const bool askedJustNow = decoderFreeAskedPath_ == sc.path &&
                                          now - decoderFreeAskedAt_ < std::chrono::seconds(60);
                if (sc.engine.decoderFailed()) {
                    PIXELVR_LOG_WARN("Playback: screen %d stopped: %s", slot + 1, log::shown(sc.engine.lastError()).c_str());
                    if (steamHolds && !askedJustNow && !decoderFree_) {
                        askFreeDecoder(slot, true);
                    } else {
                        renderer_.setScreenTitle(slot, "Cannot play: " + sc.engine.lastError(), 15.0f, true);
                    }
                } else if (const std::string by = sc.engine.hardwareBlockedBy(); !by.empty()) {
                    renderer_.setScreenTitle(slot, "Software decoding: hardware decoder busy (" + by + ")", 12.0f, true);
                }
            }
            if (sc.engine.eof() && !sc.earlyEndShown) {
                // Ended well before its length (a short or still-downloading file): say why instead of silence.
                const double duration = sc.engine.duration();
                const std::string why = duration > 0.0 && sc.engine.position() < duration - 5.0 ? sc.engine.lastError()
                                                                                              : std::string();
                if (!why.empty()) {
                    sc.earlyEndShown = true;
                    renderer_.setScreenTitle(slot, "Playback ended: " + why, 10.0f, true);
                }
            }
            if (sc.engine.decoderFailed()) {
                // Nothing will come: no "Buffering..." over the reason.
                sc.stalled = false;
                sc.stallSince = now;
                continue;
            }
        }
        // A live scrub holds the decoder (paused() still reports the state from before it): not playing,
        // so no "Buffering..." over the previews; the stall clock starts again after the release.
        const bool playing = sc.open && !sc.web && !sc.picture && !sc.opening && !sc.openAbandoned && !sc.engine.paused() &&
                             !sc.engine.scrubbing() && !sc.engine.eof() && !sc.plexAwaitingNext;
        const uint64_t frames = playing ? sc.engine.decodedFrames() : 0;
        const double pos = playing ? sc.engine.position() : -1.0;
        // Moving on: a new frame (video) or a clock that runs (music has no frames).
        const bool moving = !playing || frames != sc.stallFrames ||
                            (sc.engine.audioOnly() && std::fabs(pos - sc.stallPos) > 0.05);
        if (moving) {
            sc.stallFrames = frames;
            sc.stallPos = pos;
            sc.stallSince = now;
            sc.stalled = false;
            continue;
        }
        // Waiting for data for over a second and a half: say so, until frames come again.
        if (now - sc.stallSince > std::chrono::milliseconds(1500)) {
            if (!sc.stalled) PIXELVR_LOG_INFO("Playback: screen %d is waiting for data", slot + 1);
            sc.stalled = true;
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - sc.stallSince).count();
            renderer_.setScreenTitle(slot, "Buffering" + std::string(static_cast<std::size_t>((ms / 400) % 4), '.'),
                                     1.0f);
        }
    }
    renderer_.setTransportStalled(cur().stalled);
#else
    (void)now;
#endif
}

#ifdef PIXELVR_HAVE_MEDIA
// Plain lyrics pre-split into lines once (updateMusicView runs every frame); synced ones need none.
static void splitMusicLyricLines(const LyricsData& d, std::vector<std::string>& lines) {
    lines.clear();
    if (!d.available || d.synced) return;
    const std::string& plain = d.plain;
    std::size_t pos = 0;
    while (pos <= plain.size()) {
        const std::size_t nl = plain.find('\n', pos);
        lines.push_back(plain.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
}

// Online lyrics (LRCLIB, owner request 2026-12-21; src/media/lyrics_online.hpp). Per music view, for the
// track its engine holds: nothing for vault / private tracks or a track without a title; lyrics of the
// track's own always win (they replace online ones the moment they arrive). First a cache-only check (no
// network: answers from an earlier lookup show at once), then, only with Settings > "Look Up Lyrics
// Online" on, one lookup a few seconds into the track; else the empty tab's "Search online" button.
// Nothing here names the track in the log.
void App::updateOnlineLyrics(int slot, const std::string& path, const std::string& artist, const std::string& title,
                             const std::string& album, double duration, bool engineHolds) {
    if (slot < 0 || slot > kBackgroundMusicSlot || !engineHolds) return;
    ScreenState& sc = screens_[slot];
    const auto now = std::chrono::steady_clock::now();
    if (path != sc.musicOnlinePath) {
        onlineLyrics_.cancel(slot);
        sc.musicOnlinePath = path;
        sc.musicOnlineState = 0;
        sc.musicOnlineManual = false;
        sc.musicOnlineCacheChecked = false;
        sc.musicOnlineAutoTried = false;
        sc.musicOnlineToken = 0;
        sc.musicOnlineLyrics = {};
        sc.musicOnlineSince = now;
        sc.musicOnlineNudgeMs = 0;
        sc.musicOnlineRecheck = false;
        sc.musicOnlineAnother = false;
        sc.musicOnlinePrevLyrics = {};
        sc.musicOnlinePrevNudgeMs = 0;
        if (sc.musicLyricsFromOnline) {
            // The last track's online lyrics leave with it.
            sc.musicLyrics = {};
            sc.musicLyricLines.clear();
            sc.musicLyricsFromOnline = false;
            sc.musicLyricsScroll = 0;
            sc.musicLyricsNudgeMs = 0;
            sc.musicLyricsToolsOpen = false;
            ++sc.musicLyricsOnlineGen;
        }
    }
    auto blankText = [](const std::string& v) {
        for (char c : v) {
            if (static_cast<unsigned char>(c) > ' ') return false;
        }
        return true;
    };
    const bool hasTitle = !blankText(title);
    const bool allowed = settings_.musicOn() && hasTitle && onlineLyricsAllowed(path, VaultManager::instance().isVaultPath(path));
    // Lyrics plan 2.1: a title alone matches too many songs, so a track without an artist tag is not
    // looked up (state 8: the empty tab says why).
    const bool hasArtist = !blankText(artist);
    if (!allowed || !hasArtist) {
        if (sc.musicOnlineState != 0 && sc.musicOnlineState != 8) onlineLyrics_.cancel(slot);
        sc.musicOnlineState = allowed ? 8 : 0;
        if (!settings_.musicOn()) sc.musicOnlineCacheChecked = sc.musicOnlineAutoTried = false;  // (on again: asked anew)
        if (sc.musicLyricsFromOnline) {
            sc.musicLyrics = {};
            sc.musicLyricLines.clear();
            sc.musicLyricsFromOnline = false;
            sc.musicLyricsNudgeMs = 0;
            ++sc.musicLyricsOnlineGen;
        }
        return;
    }
    if (sc.musicOnlineState == 0 || sc.musicOnlineState == 8) sc.musicOnlineState = 1;
    // A finished lookup.
    uint64_t token = 0;
    OnlineLyricsResult r;
    if (onlineLyrics_.take(slot, token, r) && token == sc.musicOnlineToken &&
        (sc.musicOnlineState == 2 || sc.musicOnlineState == 7 || sc.musicOnlineState == 10)) {
        if (sc.musicOnlineState == 10) {
            // An older matcher's entry checked again (its lyrics show meanwhile): replaced when the new
            // matcher picks another record, removed when it rejects it, kept on a failure.
            sc.musicOnlineState = 6;
            sc.musicOnlineRecheck = false;
            if (r.status == OnlineLyricsStatus::Found) {
                const bool changed = sc.musicOnlineLyrics.lines.size() != r.lyrics.lines.size() ||
                                     sc.musicOnlineLyrics.plain != r.lyrics.plain ||
                                     sc.musicOnlineLyrics.synced != r.lyrics.synced ||
                                     !std::equal(sc.musicOnlineLyrics.lines.begin(), sc.musicOnlineLyrics.lines.end(),
                                                 r.lyrics.lines.begin(), [](const LyricLine& a, const LyricLine& b) {
                                                     return a.text == b.text && std::fabs(a.time - b.time) < 0.006;
                                                 });
                if (changed && sc.musicLyricsFromOnline) {
                    sc.musicOnlineLyrics = std::move(r.lyrics);
                    sc.musicOnlineNudgeMs = r.nudgeMs;
                    sc.musicLyrics = sc.musicOnlineLyrics;
                    sc.musicLyricsNudgeMs = r.nudgeMs;
                    splitMusicLyricLines(sc.musicLyrics, sc.musicLyricLines);
                    ++sc.musicLyricsOnlineGen;
                }
            } else if (r.status == OnlineLyricsStatus::NotFound || r.status == OnlineLyricsStatus::Instrumental) {
                sc.musicOnlineState = r.status == OnlineLyricsStatus::NotFound ? 3 : 4;
                sc.musicOnlineLyrics = {};
                if (sc.musicLyricsFromOnline) {
                    sc.musicLyrics = {};
                    sc.musicLyricLines.clear();
                    sc.musicLyricsFromOnline = false;
                    sc.musicLyricsNudgeMs = 0;
                    sc.musicLyricsToolsOpen = false;
                    ++sc.musicLyricsOnlineGen;
                }
            }
            return;
        }
        const bool restore = sc.musicOnlineAnother && sc.musicOnlinePrevLyrics.available &&
                             (r.status == OnlineLyricsStatus::NotFound || r.status == OnlineLyricsStatus::Failed ||
                              r.status == OnlineLyricsStatus::None);
        if (restore) {
            // Try another match found nothing better: the lyrics shown before come back (their cache entry
            // was left as it was), with a word why.
            sc.musicOnlineLyrics = std::move(sc.musicOnlinePrevLyrics);
            sc.musicOnlineNudgeMs = sc.musicOnlinePrevNudgeMs;
            sc.musicOnlineState = 6;
            showNotice(r.status == OnlineLyricsStatus::NotFound ? "LRCLIB has no other match: the lyrics stay"
                                                                : "lrclib.net could not be reached: the lyrics stay",
                       r.status != OnlineLyricsStatus::NotFound);
        } else {
            switch (r.status) {
                case OnlineLyricsStatus::Found:
                    sc.musicOnlineLyrics = std::move(r.lyrics);
                    sc.musicOnlineNudgeMs = r.nudgeMs;
                    sc.musicOnlineRecheck = r.recheck;
                    sc.musicOnlineState = 6;
                    break;
                case OnlineLyricsStatus::Instrumental: sc.musicOnlineState = 4; break;
                case OnlineLyricsStatus::NotFound: sc.musicOnlineState = sc.musicOnlineAnother ? 9 : 3; break;
                case OnlineLyricsStatus::Failed: sc.musicOnlineState = 5; break;
                case OnlineLyricsStatus::None: sc.musicOnlineState = 1; break;
            }
        }
        sc.musicOnlinePrevLyrics = {};
        sc.musicOnlinePrevNudgeMs = 0;
        sc.musicOnlineManual = false;
        sc.musicOnlineAnother = false;
    }
    const bool ownLyrics = sc.musicLyrics.available && !sc.musicLyricsFromOnline;
    if (ownLyrics) {
        // The track's own lyrics win: a running lookup is not needed any more.
        if (sc.musicOnlineState == 2 || sc.musicOnlineState == 7 || sc.musicOnlineState == 10) {
            onlineLyrics_.cancel(slot);
            sc.musicOnlineState = 1;
        }
        return;
    }
    const bool autoOn = settings_.lyricsOnline();
    if (sc.musicOnlineState == 6 && !sc.musicLyrics.available && sc.musicOnlineLyrics.available) {
        sc.musicLyrics = sc.musicOnlineLyrics;
        splitMusicLyricLines(sc.musicLyrics, sc.musicLyricLines);
        sc.musicLyricsFromOnline = true;
        sc.musicLyricsScroll = 0;
        sc.musicLyricsNudgeMs = sc.musicOnlineNudgeMs;
        sc.musicLyricsToolsOpen = false;
        ++sc.musicLyricsOnlineGen;
        if (sc.musicOnlineRecheck && autoOn) {
            // (Lyrics plan 2.3: an entry of an older matcher is checked once while network lookups are on.)
            sc.musicOnlineToken = ++onlineLyricsTokens_;
            sc.musicOnlineState = 10;
            onlineLyrics_.request(slot, sc.musicOnlineToken, sc.musicOnlineQuery, /*cacheOnly=*/false, /*force=*/false);
        }
        return;
    }
    if (sc.musicOnlineState == 2 && !sc.musicOnlineManual && !autoOn) {
        // The setting went off while an automatic lookup ran: drop it.
        onlineLyrics_.cancel(slot);
        sc.musicOnlineState = 1;
        return;
    }
    if (sc.musicOnlineState != 1) return;
    OnlineLyricsQuery q;
    q.artist = artist;
    q.title = title;
    q.album = album;
    q.duration = duration;
    sc.musicOnlineQuery = q;
    if (!sc.musicOnlineCacheChecked) {
        sc.musicOnlineCacheChecked = true;
        sc.musicOnlineToken = ++onlineLyricsTokens_;
        sc.musicOnlineState = 7;
        onlineLyrics_.request(slot, sc.musicOnlineToken, q, /*cacheOnly=*/true, /*force=*/false);
        return;
    }
    if (autoOn && !sc.musicOnlineAutoTried && now - sc.musicOnlineSince >= std::chrono::seconds(4)) {
        sc.musicOnlineAutoTried = true;
        sc.musicOnlineToken = ++onlineLyricsTokens_;
        sc.musicOnlineState = 2;
        sc.musicOnlineManual = false;
        onlineLyrics_.request(slot, sc.musicOnlineToken, q, /*cacheOnly=*/false, /*force=*/false);
    }
}

void App::onlineLyricsSlotsSwapped(int a, int b) {
    for (int slot : {a, b}) {
        if (slot < 0 || slot > kBackgroundMusicSlot) continue;
        onlineLyrics_.cancel(slot);  // (the channel is the slot: its lookup belongs to the state that left)
        ScreenState& sc = screens_[slot];
        if (sc.musicOnlineState == 7) {
            sc.musicOnlineState = 1;
            sc.musicOnlineCacheChecked = false;  // the cache check is asked again on this slot's channel
        } else if (sc.musicOnlineState == 2) {
            sc.musicOnlineState = 1;
            // An automatic lookup is asked again; a manual one leaves the Search online button (a Try
            // another match puts the lyrics it was replacing back: their entry is unchanged).
            if (!sc.musicOnlineManual) sc.musicOnlineAutoTried = false;
            if (sc.musicOnlineAnother && sc.musicOnlinePrevLyrics.available) {
                sc.musicOnlineLyrics = std::move(sc.musicOnlinePrevLyrics);
                sc.musicOnlineNudgeMs = sc.musicOnlinePrevNudgeMs;
                sc.musicOnlineState = 6;
            }
            sc.musicOnlinePrevLyrics = {};
            sc.musicOnlinePrevNudgeMs = 0;
            sc.musicOnlineManual = false;
            sc.musicOnlineAnother = false;
        } else if (sc.musicOnlineState == 10) {
            sc.musicOnlineState = 6;  // (the recheck is dropped: the lyrics shown stay; asked next time)
        }
        sc.musicOwnNudgeToken = 0;  // (an own nudge being loaded is asked again on this slot's channel)
    }
}

void App::searchLyricsOnline(int slot) {
    if (slot < 0 || slot > kBackgroundMusicSlot || !settings_.musicOn()) return;
    ScreenState& sc = screens_[slot];
    // Only for the track the view's state was made for, while a lookup is allowed and none runs.
    if (sc.musicOnlineState == 0 || sc.musicOnlineState == 2 || sc.musicOnlineState == 8 ||
        sc.musicOnlineState == 10 || sc.musicOnlinePath.empty()) {
        return;
    }
    if (sc.musicLyrics.available) return;
    const bool engineReady = sc.open && !sc.opening && !sc.openAbandoned && !sc.web && !sc.picture;
    if (!engineReady || !sc.engine.audioOnly()) return;
    const MusicQueue::Track playing = sc.queue.track(sc.queue.current());
    if (playing.path != sc.musicOnlinePath) return;
    const AudioTags tags = sc.engine.audioTags();
    OnlineLyricsQuery q;
    q.title = musicOnlineLyricsTitle(tags.title, playing.playlistTitle);  // (never the file name)
    if (q.title.empty()) return;
    q.artist = !tags.artist.empty() ? tags.artist : playing.artist;
    q.album = tags.album;
    q.duration = sc.engine.duration();
    if (!onlineLyricsQueryUsable(q)) return;
    sc.musicOnlineQuery = q;
    sc.musicOnlineToken = ++onlineLyricsTokens_;
    sc.musicOnlineState = 2;
    sc.musicOnlineManual = true;
    sc.musicOnlineAnother = false;
    sc.musicOnlineCacheChecked = true;
    onlineLyrics_.request(slot, sc.musicOnlineToken, q, /*cacheOnly=*/false, /*force=*/true);
}

void App::lyricsToolAction(int slot, int hitId) {
    if (slot < 0 || slot > kBackgroundMusicSlot) return;
    ScreenState& sc = screens_[slot];
    if (!sc.musicLyrics.available) return;
    switch (hitId) {
        case kMusicHitLyricsTools: sc.musicLyricsToolsOpen = !sc.musicLyricsToolsOpen; return;
        case kMusicHitLyricsNudgeMinus:
        case kMusicHitLyricsNudgePlus:
        case kMusicHitLyricsNudgeReset: {
            if (!sc.musicLyrics.synced) return;
            const int ms = hitId == kMusicHitLyricsNudgeReset ? 0
                                                               : lyricNudgeAfter(sc.musicLyricsNudgeMs,
                                                                                 hitId == kMusicHitLyricsNudgePlus ? 1 : -1);
            if (ms == sc.musicLyricsNudgeMs) return;
            sc.musicLyricsNudgeMs = ms;
            // Remembered per track: online lyrics in their cache entry, the track's own in a nudge file
            // (named by a hash of the path; never for private / vault tracks: musicOwnNudgePath stays empty).
            if (sc.musicLyricsFromOnline) {
                sc.musicOnlineNudgeMs = ms;
                onlineLyrics_.saveOnlineNudge(sc.musicOnlineQuery, ms);
            } else if (!sc.musicOwnNudgePath.empty()) {
                sc.musicOwnNudgeWanted = false;  // (the press wins over a load still running)
                onlineLyrics_.saveOwnNudge(sc.musicOwnNudgePath, ms);
            }
            return;
        }
        case kMusicHitLyricsAnother:
        case kMusicHitLyricsRemove: {
            // "Wrong lyrics" (lyrics from LRCLIB only): the record is rejected for this track, then the next
            // best match is looked up (one or two requests, as Search online), or the lyrics go.
            if (!sc.musicLyricsFromOnline || !onlineLyricsQueryUsable(sc.musicOnlineQuery)) return;
            const bool another = hitId == kMusicHitLyricsAnother;
            if (another && !settings_.musicOn()) return;
            // (Try another: kept until the answer; put back when there is no other match.)
            sc.musicOnlinePrevLyrics = another ? sc.musicOnlineLyrics : LyricsData{};
            sc.musicOnlinePrevNudgeMs = another ? sc.musicOnlineNudgeMs : 0;
            sc.musicLyrics = {};
            sc.musicLyricLines.clear();
            sc.musicLyricsFromOnline = false;
            sc.musicLyricsNudgeMs = 0;
            sc.musicLyricsToolsOpen = false;
            sc.musicOnlineLyrics = {};
            sc.musicOnlineNudgeMs = 0;
            sc.musicOnlineRecheck = false;
            ++sc.musicLyricsOnlineGen;
            if (another) {
                sc.musicOnlineToken = ++onlineLyricsTokens_;
                sc.musicOnlineState = 2;
                sc.musicOnlineManual = true;
                sc.musicOnlineAnother = true;
                onlineLyrics_.request(slot, sc.musicOnlineToken, sc.musicOnlineQuery, /*cacheOnly=*/false,
                                      /*force=*/true, /*another=*/true);
            } else {
                onlineLyrics_.cancel(slot);
                onlineLyrics_.removeOnline(sc.musicOnlineQuery);
                // The Search online button, and nothing else: no automatic lookup or cache check follows
                // (it would read the entry being removed, or bring the removed lyrics straight back).
                sc.musicOnlineState = 1;
                sc.musicOnlineAutoTried = true;
                sc.musicOnlineCacheChecked = true;
                sc.musicOnlineAnother = false;
            }
            return;
        }
        default: return;
    }
}
#endif  // PIXELVR_HAVE_MEDIA

void App::updateMusicView(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    // The background music's state (kBackgroundMusicSlot) fills the side panel's view (its index too).
    static_assert(kBackgroundMusicSlot == VulkanRenderer::kMusicPanelViewSlot,
                  "the background music's view is the side panel's");
    if (slot < 0 || slot > kBackgroundMusicSlot) return;
    if (slot == kBackgroundMusicSlot && backgroundRestoreSlot_ < 0) {
        renderer_.setMusicView(slot, {});
        renderer_.clearMusicCover(slot);
        return;
    }
    ScreenState& sc = screens_[slot];
    VulkanRenderer::MusicView v;
    const bool engineReady = sc.open && !sc.opening && !sc.openAbandoned && !sc.web && !sc.picture;
    const bool audioHere = engineReady && sc.engine.audioOnly();
    const bool keepView = sc.musicScreen && !sc.web && !sc.picture && !sc.queue.empty() &&
                          (sc.opening || sc.openAbandoned || sc.musicNetworkPaused);
    if (!audioHere && !keepView) {
        sc.musicScroll.lastVisibleRows = -1;
        renderer_.setMusicView(slot, v);
        renderer_.clearMusicCover(slot);  // (nothing of a closed music view stays on the GPU)
        sc.musicCoverRgba.clear();
        sc.musicCoverW = sc.musicCoverH = 0;
        sc.musicCoverSerial = 0;  // (taken again when the view comes back)
        return;
    }
    const MusicQueue& q = sc.queue;
    const int count = q.size();
    const int current = q.current();
    const AudioTags tags = audioHere ? sc.engine.audioTags() : sc.musicTags;
    const MusicQueue::Track playing = q.track(current);
    v.active = true;
    v.title = !tags.title.empty() ? tags.title : musicTrackDisplayTitle(playing.title, playing.path);
    v.artist = !tags.artist.empty() ? tags.artist : playing.artist;
    v.album = tags.album;
    // MU1 stage 6: the format line (cached while the next track opens, like the tags).
    v.formatLine = audioHere ? sc.engine.audioFormatLine() : sc.musicFormatLine;
    // MU1 stage 6: lyrics. Polled only when the engine holds the open track; while the next
    // track opens, the cached ones stay visible (like the tags above).
    if (audioHere && sc.engine.takeLyrics(sc.musicLyricsSerial, sc.musicLyrics)) {
        sc.musicLyricsScroll = 0;
        sc.musicLyricsFromOnline = false;  // the track's own (or none: online ones go back in below)
        splitMusicLyricLines(sc.musicLyrics, sc.musicLyricLines);
        // The timing nudge of the track's own synced lyrics: loaded from its nudge file (lyrics plan 2.3;
        // never for private / vault tracks, which keep a nudge for the session only).
        sc.musicLyricsNudgeMs = 0;
        sc.musicLyricsToolsOpen = false;
        sc.musicOwnNudgePath.clear();
        sc.musicOwnNudgeWanted = false;
        sc.musicOwnNudgeToken = 0;
        if (sc.musicLyrics.available && sc.musicLyrics.synced &&
            onlineLyricsAllowed(playing.path, VaultManager::instance().isVaultPath(playing.path))) {
            sc.musicOwnNudgePath = playing.path;
            sc.musicOwnNudgeWanted = true;
        }
    }
    if (audioHere && sc.musicOwnNudgeWanted) {
        if (sc.musicOwnNudgeToken == 0) {
            sc.musicOwnNudgeToken = ++onlineLyricsTokens_;
            onlineLyrics_.loadOwnNudge(slot, sc.musicOwnNudgeToken, sc.musicOwnNudgePath);
        }
        uint64_t tok = 0;
        int ms = 0;
        if (onlineLyrics_.takeOwnNudge(slot, tok, ms) && tok == sc.musicOwnNudgeToken) {
            sc.musicOwnNudgeWanted = false;
            if (!sc.musicLyricsFromOnline) sc.musicLyricsNudgeMs = ms;
        }
    }
    // Online lyrics (LRCLIB, opt-in) for a track without its own: looked up, put in when found.
    if (audioHere) {
        // (The query: tags or a playlist's own title only, never the file name v.title falls back to.)
        updateOnlineLyrics(slot, playing.path, v.artist, musicOnlineLyricsTitle(tags.title, playing.playlistTitle),
                           v.album, sc.engine.duration(), true);
    }
    // While the next track opens the cached lyrics stay at the last position heard (not 0,
    // which would jump the view back to the start of the old song). Lyrics plan 2.2: the time heard now
    // (continuous between audio chunks, less the measured output latency); for the frame a gapless change is
    // heard but not taken yet, the last one (the old lyrics are never shown at the new track's time).
    if (audioHere && sc.musicLyrics.synced) {
        if (!sc.engine.trackChangeAudible()) sc.musicLyricLastHeard = sc.engine.heardPosition();
        sc.musicLyricsPos = sc.musicLyricLastHeard;
    }
    // R5: the tab (a screen's own; the panel's is musicPanelTab_), Lyrics follows it.
    if (slot != kBackgroundMusicSlot) {
        sc.musicTab = std::clamp(sc.musicTab, 0, 2);
        sc.musicLyricsTab = sc.musicTab == static_cast<int>(MusicPanelTab::Lyrics);
        v.tab = sc.musicTab;
    } else {
        v.tab = musicScreenTabFor(musicPanelTab_);
    }
    v.lyricsTab = sc.musicLyricsTab;
    if (v.lyricsTab) {
        v.lyricsAvailable = sc.musicLyrics.available;
        v.lyricsSynced = sc.musicLyrics.synced;
        v.lyricsFromOnline = sc.musicLyrics.available && sc.musicLyricsFromOnline;
        v.lyricsLookupOn = settings_.lyricsOnline();
        v.lyricsOnline = sc.musicOnlineState == 7 ? 1
                         : (sc.musicOnlineState == 6 || sc.musicOnlineState == 10) ? 0
                                                                                    : sc.musicOnlineState;
        int keyFocus = -1, keyActive = -2;  // plain lyrics have no focus / sounding line
        // (The content: the engine's lyrics serial and the online lyrics put in since.)
        const uint64_t contentKey = sc.musicLyricsSerial * 0x9E3779B97F4A7C15ull + sc.musicLyricsOnlineGen;
        const std::size_t lineCount = sc.musicLyrics.synced ? sc.musicLyrics.lines.size() : sc.musicLyricLines.size();
        if (sc.musicLyricTimesKey != contentKey || sc.musicLyricTimes.size() != lineCount) {
            // Once per lyrics: the lines' start times and empty lines (instrumental breaks), and a new content
            // serial (the renderer's per-line wrap cache and the smooth view key on it).
            sc.musicLyricTimesKey = contentKey;
            sc.musicLyricTimes.clear();
            sc.musicLyricEmpty.clear();
            if (sc.musicLyrics.synced) {
                for (const LyricLine& l : sc.musicLyrics.lines) {
                    sc.musicLyricTimes.push_back(l.time);
                    bool blank = true;
                    for (char c : l.text) blank = blank && static_cast<unsigned char>(c) <= ' ';
                    sc.musicLyricEmpty.push_back(blank ? 1 : 0);
                }
            } else {
                sc.musicLyricTimes.assign(lineCount, 0.0);
            }
            sc.musicLyricContentSerial = nextMusicLyricViewSerial();
        }
        v.lyricContent = sc.musicLyricContentSerial;
        v.lyricsNudgeMs = sc.musicLyricsNudgeMs;
        if (sc.musicLyrics.available && (sc.musicLyrics.synced || sc.musicLyricsFromOnline)) {
            v.lyricsTools = kLyricsToolsButton | (sc.musicLyricsToolsOpen ? kLyricsToolsOpen : 0) |
                            (sc.musicLyrics.synced ? kLyricsToolsNudge : 0) |
                            (sc.musicLyricsFromOnline ? kLyricsToolsWrong : 0);
        }
        if (sc.musicLyrics.synced) {
            const int total = static_cast<int>(sc.musicLyrics.lines.size());
            // Lyrics plan 3: the lyric time (heard now, less the timing nudge: + = the lines come later), the
            // smooth view (a pure function of it, a spring after jumps, the stick's free view), each sent
            // line's emphasis (tied to its singing, not to the scroll).
            const double tLyr = sc.musicLyricsPos - 0.001 * static_cast<double>(sc.musicLyricsNudgeMs);
            const auto nowT = std::chrono::steady_clock::now();
            const double dt = sc.musicLyricLastFrame.time_since_epoch().count() == 0
                                  ? 0.0
                                  : std::chrono::duration<double>(nowT - sc.musicLyricLastFrame).count();
            sc.musicLyricLastFrame = nowT;
            const LyricScrollFrame fr = stepLyricScroll(sc.musicLyricScrollState, sc.musicLyricTimes, tLyr, dt,
                                                        sc.musicLyricContentSerial, sc.musicLyricStick,
                                                        sc.musicLyricFollowReq);
            sc.musicLyricStick = 0.0f;
            sc.musicLyricFollowReq = false;
            const int active = activeLyricLine(sc.musicLyrics, tLyr);
            v.lyricCount = total;
            v.lyricActive = active;
            // The window is built around the line held at the eye position, so a scroll can never push the
            // sent rows out of the panel and reaches the start / end of a long song.
            int first = 0, last = 0, focus = 0;
            syncedLyricWindow(total, static_cast<int>(std::lround(fr.displayed)), 0, first, last, focus);
            for (int i = first; i < last; ++i) {
                v.lyricRows.push_back(sc.musicLyrics.lines[static_cast<std::size_t>(i)].text);
                v.lyricEmph.push_back(lyricEmphasis(sc.musicLyricTimes, i, tLyr, &sc.musicLyricEmpty));
            }
            v.lyricFirst = first;
            v.lyricFocus = focus;
            v.lyricScrolled = fr.pill;  // R4: the "Current line" pill
            v.lyricDisplayed = fr.displayed;
            v.lyricAlpha = fr.alpha;
            // An instrumental break (an empty timed line) of 4 s or more shows its dots filling.
            if (active >= 0 && active + 1 < total && sc.musicLyricEmpty[static_cast<std::size_t>(active)]) {
                const double t0 = sc.musicLyricTimes[static_cast<std::size_t>(active)];
                const double len = sc.musicLyricTimes[static_cast<std::size_t>(active) + 1] - t0;
                if (len >= kLyricGapDotsSec) {
                    v.lyricGapLine = active;
                    v.lyricGapFill = static_cast<float>(std::clamp((tLyr - t0) / len, 0.0, 1.0));
                }
            }
            keyFocus = focus;
            keyActive = active;
        } else {
            const int total = static_cast<int>(sc.musicLyricLines.size());
            v.lyricCount = total;
            const int first = std::clamp(sc.musicLyricsScroll, 0, std::max(0, total - 1));
            const int last = std::min(total, first + 40);
            for (int i = first; i < last; ++i) v.lyricRows.push_back(sc.musicLyricLines[static_cast<std::size_t>(i)]);
            v.lyricFirst = first;
        }
        // Bump the view serial only when the sent window actually changes (the panel's content key).
        if (sc.musicLyricKeyContent != contentKey || sc.musicLyricKeyFirst != v.lyricFirst ||
            sc.musicLyricKeyFocus != keyFocus || sc.musicLyricKeyActive != keyActive) {
            sc.musicLyricKeyContent = contentKey;
            sc.musicLyricKeyFirst = v.lyricFirst;
            sc.musicLyricKeyFocus = keyFocus;
            sc.musicLyricKeyActive = keyActive;
            sc.musicLyricViewSerial = nextMusicLyricViewSerial();
        }
        v.lyricSerial = sc.musicLyricViewSerial;
    }
    if (!v.lyricsTab || !sc.musicLyrics.synced) {
        // (Shown again: the view starts with its fade-in at the sounding line, no slide across the song.)
        sc.musicLyricScrollState.init = false;
        sc.musicLyricLastFrame = {};
        sc.musicLyricStick = 0.0f;
    }
    v.count = count;
    if (sc.linkedPlaylist) {
        LinkedPlaylist& link = *sc.linkedPlaylist;
        const uint64_t revision = q.editRevision();
        if (link.checkedRevision != revision) {
            link.edited = !q.matchesPlaylist(link.savedEntries);
            link.checkedRevision = revision;
        }
        v.playlistName = link.name;
        v.playlistEdited = link.edited;
    }
    v.paused = audioHere ? sc.engine.paused() : (sc.musicNetworkPaused ? true : sc.musicHeldPaused);
    v.canMinimize = slot != kBackgroundMusicSlot && canMinimizeMusic(slot);  // the screen's "Minimize" button
    const double total = q.totalDuration();
    v.queueInfo = count > 1 && current >= 0 && current < count
                      ? "Track " + std::to_string(current + 1) + " of " + std::to_string(count)
                      : std::to_string(count) + (count == 1 ? " track" : " tracks");
    if (total > 0.0) v.queueInfo += "  \xB7  " + formatClock(total);
    // R2: the queue list scrolls by items (the Played bar / rows, Now Playing, "Next up", rows); the rows
    // sent are a window around the items in view (the renderer places them with the same layout).
    v.current = current;
    v.shuffle = q.shuffle();
    v.nextIndex = q.shuffle() ? q.next(false) : -1;
    v.playedFolded = sc.musicPlayedFolded;
    v.saving = false;
    if (audioHere) {
        const double pos = sc.engine.position();
        const double dur = sc.engine.duration();
        v.nowTimes = (pos < 0.5 ? std::string("0:00") : formatClock(pos)) +
                     (dur > 0.0 ? " / " + formatClock(dur) : std::string());
    }
    MusicQueueState qs{count, current, sc.musicPlayedFolded, 0};
    v.firstItem = syncMusicQueueItemScroll(sc.musicScroll, renderer_.musicQueueLayout(slot), qs);
    qs.firstItem = v.firstItem;
    sc.musicScroll.lastVisibleRows = -1;
    // The first queue row at or after the top item (the folded Played bar stands for rows 0..current-1).
    int firstRow = count;
    for (int item = v.firstItem; item < musicQueueItemCount(qs); ++item) {
        const MusicQueueItem it = musicQueueItemAt(qs, item);
        if (musicQueueItemIsRow(it.kind)) {
            firstRow = it.index;
            break;
        }
    }
    constexpr int kRowWindow = 24;  // more than any list shows (the panel's at 90 % Text Size: ~9)
    v.first = std::max(0, std::min(firstRow, count) - 1);
    const bool privateView = VaultManager::isPrivatePath(q.track(current).path);
    // Row covers: never for vault / private files (musicRowCoverKey gives none), local read and share fetch
    // on MusicRowCovers' worker, at most two uploads a frame. When the renderer had no slot free (every one
    // drawn now), nothing is copied or uploaded for a moment (no per-frame retry storm).
    const auto coverNow = std::chrono::steady_clock::now();
    int coverUploads = 0;
    auto coverRow = [&](const std::string& key, const std::string& path, int priority, bool onView) {
        if (key.empty()) return;
        if (renderer_.musicRowCoverReady(key)) {
            renderer_.keepMusicRowCover(key);
            return;
        }
        auto& refusedUntil = onView ? musicRowCoverRefusedUntil_ : musicRowCoverAheadRefusedUntil_;
        const bool mayUpload = coverNow >= refusedUntil && coverUploads < 2 &&
                               musicRowCovers_.state(key) == 1;
        std::vector<uint8_t> rgba;
        if (mayUpload && musicRowCovers_.get(key, rgba)) {
            ++coverUploads;
            if (!renderer_.updateMusicRowCover(key, rgba.data(), MusicRowCovers::kSize, MusicRowCovers::kSize, onView)) {
                refusedUntil = coverNow + std::chrono::milliseconds(250);
            }
            return;
        }
        musicRowCovers_.request(key, path, priority);
    };
    std::vector<int> rowsOnView;
    if (v.tab == static_cast<int>(MusicPanelTab::Queue)) {
        if (const MusicQueueLayout* ql = renderer_.musicQueueLayout(slot)) {
            for (const MusicQueuePlaced& p : placeMusicQueue(*ql, qs)) {
                if (musicQueueItemIsRow(p.kind)) rowsOnView.push_back(p.index);
            }
        }
    }
    for (int i = v.first; i < std::min(count, v.first + kRowWindow); ++i) {
        const MusicQueue::Track t = q.track(i);
        VulkanRenderer::MusicView::Row row{musicTrackDisplayTitle(t.title, t.path), t.artist, formatClock(t.duration),
                                           i == current};
        row.coverKey = privateView ? std::string() : musicRowCovers_.keyFor(t.path);
        // The rows on view first, from the top (the row above the top item and the rest of the window after).
        coverRow(row.coverKey, t.path, i >= firstRow ? 1 + (i - firstRow) : 1 + kRowWindow,
                 std::find(rowsOnView.begin(), rowsOnView.end(), i) != rowsOnView.end());
        v.rows.push_back(std::move(row));
    }
    // R1 / R5: the timelines, Repeat, a network pause's message, the "Up next" card, the big cover.
    if (audioHere && !sc.musicNetworkPaused) {
        v.duration = std::max(sc.engine.duration(), 0.0);
        v.elapsed = v.duration > 0.0 ? std::clamp(sc.engine.position(), 0.0, v.duration) : 0.0;
        if (musicScreenSeekSlot_ == slot && v.duration > 0.0) {
            v.elapsed = std::clamp<double>(musicScreenSeekFrac_, 0.0, 1.0) * v.duration;
            v.seeking = true;
        }
    }
    v.repeat = static_cast<int>(q.repeat());
    if (sc.musicNetworkPaused) v.status = sc.musicPauseMessage;
    v.volume = sc.volume;
    v.muted = sc.muted;
    {
        const int nx = q.next(false);
        if (nx >= 0 && nx < count && nx != current) {
            const MusicQueue::Track t = q.track(nx);
            v.hasUpNext = true;
            v.upNext = {musicTrackDisplayTitle(t.title, t.path), t.artist, formatClock(t.duration), false};
            v.upNext.coverKey = privateView ? std::string() : musicRowCovers_.keyFor(t.path);
            coverRow(v.upNext.coverKey, t.path, 0,  // (shown on a screen's Now Playing: as urgent as the top row)
                     slot != kBackgroundMusicSlot && v.tab == static_cast<int>(MusicPanelTab::Now));
        }
    }
    {
        // The engine's cover picture of the open track (embedded art or the folder's cover file); kept here
        // to upload again when the renderer dropped it or the view moved to another slot. Keyed by its
        // serial (no names in the key).
        if (audioHere) {
            std::vector<uint8_t> rgba;
            int w = 0, h = 0;
            if (sc.engine.takeCoverPicture(sc.musicCoverSerial, rgba, w, h)) {
                sc.musicCoverRgba = std::move(rgba);
                sc.musicCoverW = w;
                sc.musicCoverH = h;
                renderer_.clearMusicCover(slot);
            }
        }
        if (!sc.musicCoverRgba.empty() && sc.musicCoverW > 0 && sc.musicCoverH > 0) {
            v.coverKey = "cover:" + std::to_string(sc.musicCoverSerial);
            if (!renderer_.musicCoverReady(slot, v.coverKey)) {
                renderer_.updateMusicCover(slot, v.coverKey, sc.musicCoverRgba.data(), sc.musicCoverW, sc.musicCoverH,
                                           sc.musicCoverSerial);
            }
        }
    }
    // R3: the dragged row (drawn under the laser while the list scrolls under it).
    if (musicDragSlot_ == slot && musicDragRow_ >= 0 && musicDragRow_ < count) {
        const MusicQueue::Track t = q.track(musicDragRow_);
        if (t.path != musicDragPath_) {
            endMusicDrag();  // the queue changed under the drag
        } else {
            v.dragRow = musicDragRow_;
            v.dragData = {musicTrackDisplayTitle(t.title, t.path), t.artist, formatClock(t.duration), musicDragRow_ == current};
            v.dragData.coverKey = privateView ? std::string() : musicRowCoverKey(t.path);
        }
    }
    renderer_.setMusicView(slot, v);
#else
    (void)slot;
#endif
}

#ifdef PIXELVR_HAVE_MEDIA
void App::endMusicDrag() {
    musicDragSlot_ = -1;
    musicDragRow_ = -1;
    musicDragPath_.clear();
    renderer_.setMusicDrag(-1, -1);
}
#endif

void App::rememberPlaybackPosition(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    if (slot < 0) slot = selectedScreen_;
    ScreenState& sc = screens_[slot];
    if (!sc.open || sc.web || sc.picture || sc.webSuspended || sc.path.empty() || VaultManager::isPrivatePath(sc.path)) {
        return;
    }
    if (!benchScriptPath_.empty()) return;  // a benchmark run leaves no resume points behind
    // Songs start from the top; long audio (audiobooks, mixes) resumes.
    if (sc.engine.audioOnly() && sc.engine.duration() < 20.0 * 60.0) return;
    playbackMemory_.setPosition(sc.path, sc.engine.position(), sc.engine.duration(), sc.fingerprint);
#else
    (void)slot;
#endif
}

void App::clearSlotKeepLayout(int slot) {
    const bool inLayout = inArrangement(slot);
    const bool wasArranged = arrangementActive_;
    const bool wasBroken = arrangementBroken_;
    const Arrangement kept = arrangement_;
    closeMedia(slot);  // takes it out of the layout
    if (inLayout && wasArranged) {
        arrangementActive_ = true;
        arrangementBroken_ = wasBroken;
        applyArrangement(kept);
    }
}

void App::closeMedia(int slot) {
    if (slot < 0) slot = selectedScreen_;
    ScreenState& sc = screens_[slot];
    sc.loop = false;  // (Loop belongs to what was open)
    sc.gapless = {};
#ifdef PIXELVR_HAVE_MEDIA
    cancelPendingOpen(slot);
#endif
    renderer_.setScreenTitle(slot, std::string(), 0.0f);
    sc.letterbox = 0.0f;
    sc.letterboxPending = false;
    sc.formatPending = false;
    renderer_.setLetterbox(slot, 0.0f);
    renderer_.setPixelAspect(slot, 1.0f);
    if (sc.webSuspended) {
#ifdef PIXELVR_HAVE_MEDIA
        webHosts_[slot].plexTimeline("stopped", sc.openAbandoned ? 0 : static_cast<int64_t>(sc.engine.position() * 1000.0));
#endif
        webHosts_[slot].stop();
        renderer_.setDockHint(std::string(), 0.0f);
    }
    if (sc.picture) {
        closePicture(slot);
    } else if (sc.web) {
        if (kbWebSlot_ == slot) cancelKeyboard();
        webHosts_[slot].stop();
        renderer_.setWebSlot(slot, false);
        sc.web = false;
        if (webMouseSlot_ == slot) {
            webMouseSlot_ = -1;
            webMouseDown_ = false;
        }
    } else {
#ifdef PIXELVR_HAVE_MEDIA
        rememberPlaybackPosition(slot);
        playbackMemory_.save();
        if (slot == selectedScreen_) scrubPreview_.setSource(std::string(), 0);
        if (!sc.openAbandoned) sc.engine.close();  // else: closed when that open returns (pollMediaOpens)
        // Hand the last frame back to the hardware decoder, so it can free
        // the closed clip's buffers (else the next big video finds no room).
        renderer_.releaseVideoFrame(slot);
#endif
    }
    sc.webSuspended = false;
#ifdef PIXELVR_HAVE_MEDIA
    sc.queue.clear();
    sc.musicTags = {};
    sc.musicFormatLine.clear();  // MU1 stage 6
    sc.musicLyrics = {};
    sc.musicLyricsSerial = 0;
    sc.musicLyricLines.clear();
    sc.musicLyricsScroll = 0;
    sc.musicOnlinePath.clear();  // online lyrics: the next update cancels a running lookup
    sc.musicOnlineState = 0;
    sc.musicOnlineLyrics = {};
    sc.musicLyricsFromOnline = false;
#endif
    sc.linkedPlaylist.reset();
    sc.musicScroll = {};
    sc.musicPlayedFolded = true;  // (decision 4: a new queue starts folded)
    sc.musicScreen = false;
    sc.musicNetworkPaused = false;
    sc.musicPauseMessage.clear();
    {
        std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
        sc.musicPausedForHeadset = false;
        sc.musicPausedForVideo = false;
    }
    sc.musicHeldPaused = false;
    sc.openMusicFolder = false;
    sc.openMusicList.clear();
    renderer_.setMusicView(slot, {});
    if (slot == selectedScreen_) renderer_.setMusicDock({});
    sc.open = false;
    sc.path.clear();
    sc.folderVideos.clear();  // (no vault file names stay in memory)
    sc.videoPlaylist = false;
    sc.stepPath.clear();
    sc.stalled = false;
#ifdef PIXELVR_HAVE_MEDIA
    sc.extraSubs.clear();  // (a vault file's subtitles do not stay in memory)
#endif
    ++sc.subLookupSerial;
    sc.muted = false;  // the next clip on this screen starts audible
    sc.projection = 0;
    sc.stereo = 0;
    sc.swapEyes = false;
    renderer_.clearVideo(slot);
    if (slot == 0) {
        renderer_.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
        renderer_.setStereoMode(VulkanRenderer::StereoMode::Mono);
        if (singleMoved_) {  // single-screen mode: the next video starts in front again
            VulkanRenderer::ScreenPlacement pl0 = renderer_.screenPlacement(0);
            if (pl0.active) renderer_.setMainScreenScale(pl0.scale);
            pl0.active = false;
            renderer_.setScreenPlacement(0, pl0);
            singleMoved_ = false;
        }
    } else {
        VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(slot);
        pl.active = false;
        renderer_.setScreenPlacement(slot, pl);
    }
    if (slot == selectedScreen_) {
        renderer_.clearScrubPreview();
        // Hand control to another open screen (main first), else stay on main.
        int next = 0;
        for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
            if (slotActive(i)) {
                next = i;
                break;
            }
        }
        selectScreen(next);
    }
    leaveArrangement(slot);
}

void App::beginWebPlay(int slot, const BrowserHost::PlexPlay& play) {
    // Wake the server on a worker (first bytes of the stream), then startPlexPlay() opens it on
    // the main thread quickly. Without this the open blocked the frame loop while the server's
    // disk spun up (user report 2026-11-08: Jellyfin froze the headset ~15 s).
    for (size_t p = 0; p < pendingWebPlays_.size(); ++p) {
        if (pendingWebPlays_[p].slot == slot) pendingWebPlays_.erase(pendingWebPlays_.begin() + static_cast<long>(p--));
    }
    PendingWebPlay pw;
    pw.slot = slot;
    pw.play = play;
    pw.since = std::chrono::steady_clock::now();
    pw.state = std::make_shared<std::atomic<int>>(0);
    std::thread([url = play.url, state = pw.state] {
        std::string err;
        bool ok = false;
        if (std::unique_ptr<RemoteFile> f = remoteOpen(url, err)) {
            std::vector<uint8_t> buf(64 * 1024);
            ok = f->read(buf.data(), static_cast<int>(buf.size())) > 0;
        }
        state->store(ok ? 1 : 2);
    }).detach();
    pendingWebPlays_.push_back(std::move(pw));
    renderer_.setScreenTitle(slot, play.service == "jellyfin" ? "Waiting for Jellyfin to start the video..."
                                                             : "Waiting for Plex to start the video...",
                             90.0f);
    PIXELVR_LOG_INFO("Web play: waiting for the server (\"%s\")", log::shown(play.title).c_str());
}

void App::startPlexPlay(int slot, const BrowserHost::PlexPlay& play) {
#ifdef PIXELVR_HAVE_MEDIA
    ScreenState& sc = screens_[slot];
    cancelPendingOpen(slot);  // e.g. a track-switch reload still running
    if (sc.openAbandoned) {
        // A cancelled open still holds this screen's engine: the hand-off starts when it lets go
        // (with its whole context: the page stays, Stop returns to it).
        sc.hasDeferredPlex = true;
        sc.deferredPlex = play;
        return;
    }
    if (kbWebSlot_ == slot) cancelKeyboard();
    if (webMouseSlot_ == slot) {
        webMouseSlot_ = -1;
        webMouseDown_ = false;
    }
    renderer_.setWebSlot(slot, false);
    sc.web = false;
    sc.webSuspended = true;
    sc.path.clear();
    sc.plexEpisode = play.episode;
    sc.plexMarkers = play.markers;
    if (!play.markers.empty()) {
        PIXELVR_LOG_INFO("Web play: %d intro / credits marker(s) from the server", static_cast<int>(play.markers.size()));
    }
    sc.plexService = play.service == "jellyfin" ? "jellyfin" : "plex";
    sc.plexAwaitingNext = false;
    sc.plexNavManual = false;
    webHosts_[slot].takePlexNextNone();  // a stale answer must not end this one
    plexTitles_[slot] = play.title;
    plexFiles_[slot] = play.file;
    plexLoading_ = true;
    plexAudioStream_ = play.audioStream;
    loadMedia(play.url, slot);
    plexLoading_ = false;
    plexAudioStream_ = -1;
    sc.openPlex = true;
    sc.openPlexPlay = play;
    if (play.audioStream >= 0) PIXELVR_LOG_INFO("Web play: audio track %d as chosen on the page", play.audioStream);
#else
    (void)slot;
    (void)play;
#endif
}

bool App::returnFromPlex(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    if (slot < 0) slot = selectedScreen_;
    ScreenState& sc = screens_[slot];
    if (!sc.webSuspended) return false;
    cancelPendingOpen(slot);
    renderer_.setScreenTitle(slot, std::string(), 0.0f);
    sc.plexAwaitingNext = false;  // a next episode still on its way is dropped
    for (size_t p = 0; p < pendingWebPlays_.size(); ++p) {
        if (pendingWebPlays_[p].slot == slot) pendingWebPlays_.erase(pendingWebPlays_.begin() + static_cast<long>(p--));
    }
    webHosts_[slot].plexReturn(sc.openAbandoned ? 0 : static_cast<int64_t>(sc.engine.position() * 1000.0));
    renderer_.setDockHint(std::string(), 0.0f);
    if (!sc.openAbandoned) sc.engine.close();
    renderer_.releaseVideoFrame(slot);
    renderer_.clearVideo(slot);
    sc.webSuspended = false;
    sc.open = true;
    sc.web = true;
    sc.path = kWebPath;
    sc.projection = 0;
    sc.stereo = 0;
    sc.swapEyes = false;
    if (slot == 0) {
        applyScreenSize(false);  // (not the last video's)
        renderer_.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
        renderer_.setStereoMode(VulkanRenderer::StereoMode::Mono);
    } else {
        VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(slot);
        pl.stereo = VulkanRenderer::StereoMode::Mono;
        renderer_.setScreenPlacement(slot, pl);
    }
    renderer_.setWebSlot(slot, true);
    if (arrangementActive_ && inArrangement(slot)) applyArrangement(arrangement_);
    refitLoneScreen();  // (the page's size, not its video's)
    selectScreen(slot);
    webMouseDown_ = false;
    webHoverValid_ = false;
    return true;
#else
    (void)slot;
    return false;
#endif
}

bool App::updatePlexPlayback(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    ScreenState& sc = screens_[slot];
    const double duration = sc.engine.duration();
    const auto now = std::chrono::steady_clock::now();
    if (sc.plexAwaitingNext && sc.plexNavManual) {
        // The screen's arrow asked for another episode: none (or no answer) keeps this one playing.
        const bool none = webHosts_[slot].takePlexNextNone();
        if (none || now - sc.plexNextSince > std::chrono::seconds(20)) {
            sc.plexAwaitingNext = sc.plexNavManual = false;
            renderer_.setScreenTitle(slot, none ? "There is no such episode" : "The server did not answer", 3.0f);
        }
    }
    if (sc.engine.eof() && (duration <= 0.0 || sc.engine.position() >= duration - 5.0)) {
        if (sc.plexEpisode && !sc.plexAwaitingNext) {
            // An episode ended: the helper reports it and hands off the next one on this screen.
            sc.plexAwaitingNext = true;
            sc.plexNextSince = now;
            webHosts_[slot].plexNext(static_cast<int64_t>((duration > 0.0 ? duration : sc.engine.position()) * 1000.0));
            renderer_.setScreenTitle(slot, "Starting the next episode...", 20.0f);
            PIXELVR_LOG_INFO("Web play: episode ended on screen %d, asking for the next one", slot + 1);
            return false;
        }
        if (sc.plexAwaitingNext) {
            if (!webHosts_[slot].takePlexNextNone() && now - sc.plexNextSince < std::chrono::seconds(20)) return false;
            PIXELVR_LOG_INFO("Web play: no next episode, back to the page");
            sc.plexAwaitingNext = false;
            renderer_.setScreenTitle(slot, std::string(), 0.0f);
        }
        returnFromPlex(slot);
        return true;
    }
    if (now >= sc.plexReportAt) {
        sc.plexReportAt = now + std::chrono::seconds(10);
        webHosts_[slot].plexTimeline(sc.engine.paused() ? "paused" : "playing",
                                     static_cast<int64_t>(sc.engine.position() * 1000.0));
    }
#else
    (void)slot;
#endif
    return false;
}

void App::performVaultLock() {
    VaultManager::instance().lock();
    renderer_.showLookHint({});  // ("Back to the video": it may be closed below)
    pictureForgetPrivate();  // no turned vault picture is remembered
    renderer_.setVaultUnlocked(false);
    clearPendingPlayFolder();  // (a "Play Folder" waiting for a screen is over too)
    if (folderPlayJob_) {  // (a folder being listed for Play Folder: its listing may hold vault names)
        folderPlayJob_->cancelled.store(true);
        folderPlayJob_.reset();
    }
    folderPlayThumbKeys_.clear();  // (a vault share's addresses, with their sizes and dates)
    folderPlayDir_.clear();
    folderPlayPictures_.clear();
    folderPlayVideos_.clear();
    folderPlayVideoVr_.clear();
    folderPlayAudio_.clear();
    actionMenu_.visible = false;
    renderer_.setActionMenu({});

#ifdef PIXELVR_HAVE_MEDIA
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        if (slotActive(slot) && VaultManager::isPrivatePath(screens_[slot].path)) {  // any encrypted file too
            closeMedia(slot);
        } else if (screens_[slot].open && screens_[slot].web && !webHosts_[slot].kiosk() &&
                   webHosts_[slot].incognito() && !settings_.privateBrowsing()) {
            // Close browser screens that were opened in incognito while the vault was unlocked.
            closeMedia(slot);
        }
    }
#endif

#ifdef PIXELVR_HAVE_FREETYPE
    if (picking() && (VaultManager::isPrivatePath(pick_.srcPath) || browser_.inVault())) cancelPick(false);
    if (hubNoticePrivate_) hubNotice_.clear();  // e.g. "Moved 8 Mile.mkv to the vault"
    // Vault shares: no dialog, form or question about one stays (the menu is hidden above; nothing of
    // it may come back through a parent menu or the keyboard either).
    menuStack_.clear();
    const bool shareForm = smbModal_.active && (smbModal_.vault || smbModal_.origVault ||
                                                SmbCredentialsManager::isVaultShareUri(smbModal_.protocol + "://" + smbModal_.host +
                                                                                       (smbModal_.protocol == "smb" ? "/" + smbModal_.share : std::string())));
    const bool loginForm = shareLogin_.active && VaultManager::isPrivatePath(shareLogin_.uri);
    if ((shareForm || loginForm) && textEntry_.active) cancelKeyboard();
    if (shareForm) {
        std::fill(smbModal_.pass.begin(), smbModal_.pass.end(), '\0');
        std::fill(smbModalOpened_.pass.begin(), smbModalOpened_.pass.end(), '\0');
        smbModal_ = SmbModalState{};
        smbModalOpened_ = SmbModalState{};
    } else if (smbModal_.active) {
        smbModal_.vault = false;  // (a normal share's form: only the switch goes)
        smbModalOpened_.vault = false;
    }
    if (loginForm) closeShareLogin(false);
    if (confirmFolderDl_ && VaultManager::isPrivatePath(folderDlPath_)) confirmFolderDl_ = false;
    if (VaultManager::isPrivatePath(folderDlPath_)) {
        folderDlPath_.clear();
        pendingDlName_.clear();
    }
    {
        // Leave the vault without popping the browser open over a video.
        const bool wasOpen = browser_.isOpen();
        if (browser_.inVault()) {
            browser_.openHome();
        } else if (browser_.inPrivateShare()) {
            browser_.openNetwork();  // out of the vault share (to the list without it)
        } else if (browser_.currentLocation() == "bookmarks://") {
            browser_.openBookmarks();  // drop the vault bookmarks from the list
        }
        browser_.forgetPrivate();  // its rows, history, bookmarks and downloads
        FolderPrefs::instance().forgetPrivate();  // the vault folders' order and view choices (memory only)
        if (!wasOpen) browser_.setOpen(false);
    }
    browser_.clearFinished();
    downloadToast_ = {};
    downloadToastText_.clear();
    renderer_.clearCardThumbnails();
    thumbnailCache_.clearPrivateThumbs();
    badgeNameCache_.clear();
#endif
    vaultCardSeen_ = false;

    if (settings_.section() == 4 || settings_.section() == 20) {  // the Vault section is hidden once locked
        settings_.setSection(0);
    }
    settings_.refresh();

    if (log::detailed()) PIXELVR_LOG_INFO("Vault locked and sanitized");
}

// The colour picker page (Settings > Menus): a click picks a suggested colour, Reset or
// Back; the square and the hue strip follow the laser for as long as the trigger stays held (read
// every frame, also when the laser slides off them), the whole UI showing the colour at once.
void App::updateColorPicker(XrInputState& in) {
    if (settings_.colorPickerTarget() < 0) {
        settings_.pickerCommit();  // the page was left another way (a rail tab) mid-drag
        colorDragZone_ = -1;
        return;
    }
    const int hand = renderer_.pointerHand() == 0 ? 0 : 1;
    if (colorDragZone_ >= 0 && !in.selectHeld) {  // let go: the colour is saved
        settings_.pickerCommit();
        colorDragZone_ = -1;
    }
    const int zone = renderer_.colorPickerZone();
    if (in.select && zone >= 0) {
        if (zone == VulkanRenderer::kColorPickerSquare || zone == VulkanRenderer::kColorPickerHue) {
            colorDragZone_ = zone;
        } else if (zone == VulkanRenderer::kColorPickerReset) {
            settings_.pickerReset();
        } else if (zone == VulkanRenderer::kColorPickerBack) {
            settings_.navigateBack();
        } else {
            settings_.pickerPickSwatch(zone);
        }
        xr_.triggerHaptic(hand, 0.02f, 0.0f, 0.4f);
        in.select = in.togglePlay = false;
    }
    if (colorDragZone_ >= 0) {
        float a = 0.0f, b = 0.0f;
        if (renderer_.colorPickerPointer(colorDragZone_, a, b)) {
            if (colorDragZone_ == VulkanRenderer::kColorPickerHue) settings_.pickerSetHue(a);
            else settings_.pickerSetSatVal(a, b);
        }
        in.select = in.togglePlay = false;  // the drag owns the trigger
    }
}

// Settings with the controller's buttons alone. Up / Down: the rows in reading order and, up from
// the first one, the section list on the rail; Left / Right: the selected value one step down / up
// (or a page, or onto the section list); A on the section list opens the marked section. The colour
// picker has its own focus: A on a suggested colour picks it, A on the square / strip lets the stick
// move its marker until A or B lets go.
bool App::settingsButtons(XrInputState& in, std::chrono::steady_clock::time_point nowT, SettingsMenu::Action& act) {
    // (The focus / end ticks of these steps come from navFeedbackEnd: one per real move.)
    act = SettingsMenu::Action::None;
    const int pH = renderer_.pointerHand();
    const int hand = (pH >= 0 && pH <= 1) ? pH : 1;
    const bool laserOwns = laserFocus_.laserOwns();
    if (settings_.colorPickerTarget() >= 0 && !settings_.railFocus()) {
        if (settings_.pickerGrab() >= 0) {
            settings_.pickerNudge(in.thumbstickX, in.thumbstickY);
            if (in.togglePlay) {
                settings_.pickerRelease();
                xr_.triggerHaptic(hand, 0.02f, 0.0f, 0.4f);
                in.togglePlay = false;
            }
            return false;
        }
        const int dy = navStep(in.thumbstickY, nowT);
        const int dx = navStepX(in.thumbstickX, nowT);
        if (dx != 0 || dy != 0) settings_.pickerNav(dx, dy);
        takeSettingsRailExit();
        // A: the control with the button focus; the one under the laser only while the laser owns
        // the focus (a resting beam does not take A over). The header path takes its own.
        if (in.togglePlay && colorDragZone_ < 0 && !(laserOwns && renderer_.settingsCrumbHovered() >= 0)) {
            const int z = (laserOwns && renderer_.colorPickerZone() >= 0) ? renderer_.colorPickerZone() : settings_.pickerFocus();
            if (z >= 0) {
                settings_.pickerPress(z);
                xr_.triggerHaptic(hand, 0.02f, 0.0f, 0.4f);
            }
            in.togglePlay = false;
        }
        return false;
    }
    if (const int d = navStep(in.thumbstickY, nowT)) settings_.navUpDown(d);
    bool changed = false;
    if (const int dx = navStepX(in.thumbstickX, nowT)) act = settings_.navLeftRight(dx, changed);
    takeSettingsRailExit();  // Left / Up / Down off the section list: the hub's rail takes the focus
    // A on the section list (unless the laser owns the focus and points at a row: then that row).
    if (in.togglePlay && settings_.railFocus() &&
        !(laserOwns && (renderer_.settingsHovered() >= 0 || renderer_.settingsCrumbHovered() >= 0 ||
                        renderer_.settingsPagerHovered() >= 0))) {
        settings_.pressRail();
        xr_.triggerHaptic(hand, 0.02f, 0.0f, 0.4f);
        in.togglePlay = false;
    }
    return changed;
}

void App::dismissHud(const XrInputState& in, std::chrono::steady_clock::time_point nowT) {
    hudDismissed_ = true;
    hudDismissTime_ = nowT;
    lastControllerActivity_ = nowT - std::chrono::seconds(10);
    renderer_.setControlBar(false);
    for (int h = 0; h < 2; ++h) {
        if (in.controllers[h].active) {
            for (int k = 0; k < 3; ++k) activityAnchorPos_[h][k] = in.controllers[h].position[k];
            for (int k = 0; k < 4; ++k) activityAnchorOrient_[h][k] = in.controllers[h].orientation[k];
        }
    }
    PIXELVR_LOG_INFO("Player HUD dismissed");
}

bool App::hubIsOpen() const {
#ifdef PIXELVR_HAVE_FREETYPE
    if (browser_.isOpen()) return true;
#endif
    return settings_.isOpen() || downloadsWindow_;
}

void App::closeHub() {
#ifdef PIXELVR_HAVE_FREETYPE
    if (picking()) cancelPick(false);
    browser_.setOpen(false);
#endif
    settings_.close();
    downloadsWindow_ = false;
    musicLibraryOpen_ = false;
    clearPendingPlayFolder();  // (its "play where?" picker goes with the hub)
    if (folderPlayJob_) {  // (a folder card's listing still running: it no longer plays anything)
        folderPlayJob_->cancelled.store(true);
        folderPlayJob_.reset();
    }
    actionMenu_.visible = false;
    smbModal_.active = false;
    smbModal_.editingField = SmbModalState::Field::None;
    if (textEntry_.active) cancelKeyboard();
}

void App::cycleHubTab(int dir) {
#ifdef PIXELVR_HAVE_FREETYPE
    // Files, (Music,) Downloads, Settings. Not the web shortcuts: landing on one would
    // open a page on every press. (Never Lock Vault or anything the vault hides.)
    const hub_rail::Rail rail{settings_.musicLibraryOn(), 0};
    const int n = rail.fixedTabs();
    const int curTab = rail.posOf(settings_.isOpen()  ? hub_rail::kSettingsId
                                  : downloadsWindow_  ? hub_rail::kDownloadsId
                                  : musicTabShown()   ? hub_rail::kMusicId
                                                      : hub_rail::kFilesId);
    const int next = rail.idAt(((curTab + dir) % n + n) % n);
    if (next == hub_rail::kMusicId) {
        openMusicTab();
    } else if (next == hub_rail::kFilesId) {  // the same as clicking the tab
        downloadsWindow_ = false;
        musicLibraryOpen_ = false;
        settings_.close();
        if (!browser_.isOpen()) browser_.open();
    } else if (next == hub_rail::kDownloadsId) {
        settings_.close();
        browser_.setOpen(true);
        downloadsWindow_ = true;
    } else {
        downloadsWindow_ = false;
        settings_.open();
    }
    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
#else
    (void)dir;
#endif
}

void App::selectNextScreen(int dir) {
    if (!multiScreenEnabled() || openScreenCount() < 2) return;
    constexpr int n = VulkanRenderer::kMaxVideoSlots;
    for (int k = 1; k < n; ++k) {
        const int s = ((selectedScreen_ + dir * k) % n + n) % n;
        if (slotActive(s)) {
            selectScreen(s);
            return;
        }
    }
}

void App::cycleAudioTrack() {
#ifdef PIXELVR_HAVE_MEDIA
    if (cur().open && !clipEngineOpening(cur()) && cur().engine.audioStreams().size() > 1) {
        const auto& streams = cur().engine.audioStreams();
        int curStream = cur().engine.currentAudioStream();
        int nextIdx = 0;
        for (size_t i = 0; i < streams.size(); ++i) {
            if (streams[i].index == curStream) {
                nextIdx = static_cast<int>((i + 1) % streams.size());
                break;
            }
        }
        int nextStreamIndex = streams[nextIdx].index;
        settings_.setSelectedAudioStream(nextStreamIndex);
        cur().engine.setPreferredAudioStream(nextStreamIndex);
        cur().engine.setPreferredAudioLanguage("");
        switchTracks(false);
        xr_.triggerHaptic(0, 0.02f, 0.0f, 0.5f);
        xr_.triggerHaptic(1, 0.02f, 0.0f, 0.5f);
    }
#endif
}

void App::openTracksMenu() {
#ifdef PIXELVR_HAVE_MEDIA
    if (!cur().open || cur().web || clipEngineOpening(cur())) return;
    const auto audio = cur().engine.audioStreams();
    const auto video = cur().engine.videoStreams();
    // Subtitles: the ones that can be shown first, then picture subtitles (listed, not selectable).
    std::vector<MediaEngine::StreamInfo> subs;
    for (const bool usable : {true, false}) {
        for (const auto& s : cur().engine.subtitleStreams()) {
            if (s.usable == usable) subs.push_back(s);
        }
    }
#ifdef PIXELVR_ENABLE_DEPTH3D
    const bool showFormatRow = !cur().engine.audioOnly();
#else
    const bool showFormatRow = false;
#endif
    if (!showFormatRow && audio.size() < 2 && video.size() < 2 && subs.empty()) return;
    actionMenu_.visible = true;
    actionMenu_.page = menupage::Tracks;
    actionMenu_.title = (showFormatRow || video.size() > 1 || !subs.empty()) ? "Tracks" : "Audio Track";
    actionMenu_.subtitle.clear();  // (the selected row's explanation, set while the menu is open)
    actionMenu_.options.clear();
    actionMenu_.optionKinds.clear();
    trackRows_.clear();
    actionMenu_.selectedOption = 0;
    const int curAudio = cur().engine.currentAudioStream();
    const int curVideo = cur().engine.currentVideoStream();
    auto upper = [](std::string s) {
        for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return s;
    };
    // At most 10 rows fit the menu (reserve 1 when Video Format... is present).
    // Subtitles get what audio leaves (at least Off + 4), video the rest.
    const std::size_t maxTrackRows = showFormatRow ? 9 : 10;
    const std::size_t audioRows = audio.size() > 1
        ? std::min<std::size_t>(audio.size(), subs.empty() ? maxTrackRows : std::min<std::size_t>(5, maxTrackRows))
        : 0;
    const int curSub = cur().engine.subtitleStream();
    for (std::size_t i = 0; i < audioRows && trackRows_.size() < maxTrackRows; ++i) {
        const bool on = audio[i].index == curAudio;
        const std::string shortName = audio[i].language.empty() ? "#" + std::to_string(i + 1) : upper(audio[i].language);
        actionMenu_.options.push_back(shortName + "|" + audio[i].label);
        actionMenu_.optionKinds.push_back(1 + (on ? 16 : 0));
        const std::string help = on ? "Audio track: this one is playing." : "Audio track. The video reloads at the same position.";
        if (on) actionMenu_.selectedOption = static_cast<int>(trackRows_.size());
        trackRows_.push_back({true, audio[i].index, false, false, help});
    }
    if (!subs.empty() && trackRows_.size() < maxTrackRows) {
        actionMenu_.options.push_back("Off|No subtitles");
        actionMenu_.optionKinds.push_back(2 + (curSub < 0 ? 16 : 0));
        if (audioRows == 0 && curSub < 0) actionMenu_.selectedOption = static_cast<int>(trackRows_.size());
        trackRows_.push_back({false, -1, true, false, "Subtitles are switched off."});
        using SI = MediaEngine::StreamInfo;
        for (std::size_t i = 0; i < subs.size() && trackRows_.size() < maxTrackRows; ++i) {
            const SI& st = subs[i];
            const bool on = st.index == curSub;
            // What it is, in plain words (people don't know what "forced" or "SDH" means), and a sentence
            // about it for the line under the title.
            std::string what, help;
            if (!st.usable) {
                what = "Unknown format (can't be shown)";
                help = "The player has no decoder for this subtitle format.";
            } else if (st.flags & SI::kForced) {
                what = "Foreign-language parts only";
                help = "Lines appear only when someone speaks another language than the film's (\"forced\" subtitles).";
                if (st.entries >= 0) help += " " + std::to_string(st.entries) + (st.entries == 1 ? " line" : " lines") + " in this film.";
            } else if (st.flags & SI::kHearingImpaired) {
                what = "Full, with sound descriptions";
                help = "Everything that is said, plus sounds and who is speaking (for the hard of hearing, \"SDH\").";
            } else if (st.flags & SI::kCommentary) {
                what = "Commentary";
                help = "Subtitles for the commentary track, not for the film's dialogue.";
            } else {
                what = "Full subtitles";
                help = "Everything that is said in the film.";
            }
            if (st.flags & SI::kFromServer) {
                what += "  (server)";
                help += " A subtitle file the media server has for this film.";
            } else if (st.flags & SI::kFromFile) {
                what += "  (file)";
                help += " From the file \"" + st.title + "\" next to the video.";
            } else if (!st.title.empty() && st.usable && st.title.size() <= 28) {
                what += "  (" + st.title + ")";  // the file's own name for the track, when it is short
            }
            const std::string shortName = st.language.empty() ? "#" + std::to_string(i + 1) : upper(st.language);
            actionMenu_.options.push_back(shortName + "|" + what);
            actionMenu_.optionKinds.push_back((st.usable ? 2 : 4) + (on ? 16 : 0));
            if (audioRows == 0 && on) actionMenu_.selectedOption = static_cast<int>(trackRows_.size());
            trackRows_.push_back({false, st.index, true, !st.usable, help});
        }
    }
    for (std::size_t i = 0; video.size() > 1 && i < video.size() && trackRows_.size() < maxTrackRows; ++i) {
        const bool on = video[i].index == curVideo;
        actionMenu_.options.push_back("#" + std::to_string(i + 1) + "|" + video[i].label);
        actionMenu_.optionKinds.push_back(3 + (on ? 16 : 0));
        trackRows_.push_back({false, video[i].index, false, false,
                              on ? std::string("Video track: this one is playing.")
                                 : std::string("Video track. The video reloads at the same position.")});
    }
    if (showFormatRow) {
        actionMenu_.options.push_back("Video Format...");
        actionMenu_.optionKinds.push_back(0);
        trackRows_.push_back({false, -1, false, false,
                              "Change 2D / 3D / VR180 / VR360 projection and stereo format.", true});
    }
    actionMenu_.options.push_back("Close");
    actionMenu_.optionKinds.push_back(0);
    xr_.triggerHaptic(0, 0.020f, 0.0f, 0.4f);
    xr_.triggerHaptic(1, 0.020f, 0.0f, 0.4f);
#endif
}

// The 3D / VR Format menu's row for files with their two views stored the wrong way round, and its state.
constexpr const char* kSwapEyesRow = "Swap Left and Right Eye: ";
// The Fisheye row (docs/VR_FISHEYE.md section 12): Off, then the angles, cycling back to Off.
constexpr const char* kFisheyeRow = "Fisheye: ";
constexpr int kFisheyeAngles[] = {180, 190, 200, 220};

std::string fisheyeRowLabel(int angle) {
    return angle > 0 ? std::to_string(angle) + "\xC2\xB0" : "Off";
}

// The next state of the Fisheye row: Off -> 180 -> 190 -> 200 -> 220 -> Off (an angle outside the
// list steps to the next one above it, and past the last back to Off).
int nextFisheyeAngle(int angle) {
    if (angle <= 0) return kFisheyeAngles[0];
    for (int a : kFisheyeAngles) {
        if (a > angle) return a;
    }
    return 0;
}

// The layout of a 180 picture by the shape of its frame: two views side by side, one above the other, or one.
int layoutByShape(int w, int h) {
    const float ar = static_cast<float>(w) / static_cast<float>(h);
    return ar >= 1.6f ? 1 : ar <= 0.7f ? 2 : 0;
}

void App::chooseFormat(int projection, int stereo, const LensShape& lens) {
    formatStoredOnly_ = false;
#ifdef PIXELVR_HAVE_MEDIA
    if (formatMenuPlaying() &&
        applyFormat(projection, stereo, projection == 2 && lens == LensShape{} ? cur().fileSpan : lens)) {
        return;
    }
    if (formatMenuPath_.empty()) return;  // from the dock: nothing to store for
    // A file picked in the browser that is not on the selected screen: remembered for its next play.
    formatStoredOnly_ = true;
    if (VaultManager::isPrivatePath(formatMenuPath_)) return;  // nothing about vault files is stored
    playbackMemory_.setFormat(formatMenuPath_, projection, stereo, lens, PlaybackMemory::fingerprintOf(formatMenuPath_));
    playbackMemory_.save();
    showNotice("Format saved: used the next time this file plays");
#else
    (void)projection;
    (void)stereo;
#endif
}

bool App::formatMenuPlaying() const {
    const ScreenState& sc = screens_[selectedScreen_];
    return formatMenuPath_.empty() || ((sc.open || sc.opening) && sc.path == formatMenuPath_);
}

bool App::formatMenuFisheyeLive() const {
    // Extra screens stay flat (applyFormat refuses an immersive format there), so the Fisheye row
    // cannot act at once on a file playing on the selected extra screen: it reads and stores the
    // remembered entry there, as for a file that is not playing.
    return formatMenuPlaying() && selectedScreen_ == 0;
}

int App::fisheyeLayoutFor(const std::string& path) {
    if (!VaultManager::isPrivatePath(path)) {
        // A format remembered for the file keeps its layout (a VR format or a 3D SBS / TB choice;
        // frame-sequential has no half to keep).
        const PlaybackMemory::Entry* rem = playbackMemory_.find(path);
        if (rem != nullptr && rem->projection >= 0 && rem->stereo >= 0 && rem->stereo != 3 &&
            (rem->projection != 0 || rem->stereo != 0)) {
            return rem->stereo;
        }
    }
#ifdef PIXELVR_HAVE_MEDIA
    for (const ScreenState& sc : screens_) {  // it plays (on an extra screen): the layout it plays in
        if (sc.open && !sc.web && !sc.picture && sc.path == path && (sc.stereo == 1 || sc.stereo == 2)) return sc.stereo;
    }
#endif
    VulkanRenderer::ProjectionMode p = VulkanRenderer::ProjectionMode::Flat;
    VulkanRenderer::StereoMode st = VulkanRenderer::StereoMode::Mono;
    bool fromName = false;
    LensShape nameLens;
    detect_format(formatName(path), p, st, fromName, nameLens);
    if (fromName) return static_cast<int>(st);
#ifdef PIXELVR_HAVE_MEDIA
    // What its thumbnail found: a layout, else the frame's shape.
    ThumbnailCache::MediaMeta tm;
    if (thumbnailCache_.getMeta(path, tm)) {
        if (tm.stereoHint == 1 || tm.stereoHint == 2) return tm.stereoHint;
        if (tm.width > 0 && tm.height > 0) return layoutByShape(tm.width, tm.height);
    }
#endif
    return 1;  // nothing known: side by side, as most are
}

int App::formatMenuSwap() {
    if (formatMenuPlaying()) {
        const ScreenState& sc = cur();
        const bool video = (sc.open || sc.opening) && !sc.openAbandoned && !sc.web && !sc.picture;
        return video && sc.stereo != 0 ? static_cast<int>(sc.swapEyes) : -1;
    }
    if (VaultManager::isPrivatePath(formatMenuPath_)) return -1;
    const PlaybackMemory::Entry* rem = playbackMemory_.find(formatMenuPath_);
    return rem != nullptr && rem->stereo > 0 ? static_cast<int>(rem->swapEyes) : -1;
}

int App::formatMenuFisheye() {
    if (formatMenuFisheyeLive()) {
        const ScreenState& sc = cur();
        const bool video = (sc.open || sc.opening) && !sc.openAbandoned && !sc.web && !sc.picture;
        if (!video) return -1;
        return sc.lens.fisheye ? sc.lens.hAngleOr180() : 0;  // what the file plays as
    }
    if (VaultManager::isPrivatePath(formatMenuPath_)) return -1;  // (as the Swap row: nothing shown)
    // Not playing: what is remembered, else what its name says.
    const PlaybackMemory::Entry* rem = playbackMemory_.find(formatMenuPath_);
    if (rem != nullptr && rem->projection >= 0 && rem->stereo >= 0) {
        return rem->lens.fisheye ? rem->lens.hAngleOr180() : 0;
    }
    const int nameLens = lensFromName(to_lower(formatName(formatMenuPath_)));
    return nameLens;  // 0 = the name says no lens: Off
}

void App::refreshFormatMenu() {
    std::vector<std::string>& rows = actionMenu_.options;
    const bool onClose = !rows.empty() && actionMenu_.selectedOption == static_cast<int>(rows.size()) - 1;
    // "short|full": the menu shows the short name and, beside it, what it stands for.
    rows = {"2D|Flat, standard video", "3D SBS|Side-by-side 3D", "3D TB|Top-bottom 3D (over-under)",
            "3D FS|Frame-sequential 3D (FS3D)"};
    if (!formatMenuPath_.empty() || selectedScreen_ == 0) {  // immersive only on the main screen
        for (const char* row : {"VR180|180° 2D (mono)", "VR180 3D|180° side-by-side 3D", "VR360|360° 2D (mono)",
                                "VR360 3D|360° top-bottom 3D", "VR360 SBS|360° side-by-side 3D"}) {
            rows.push_back(row);
        }
        const int fisheye = formatMenuFisheye();
        if (fisheye >= 0) rows.push_back(kFisheyeRow + fisheyeRowLabel(fisheye));
    }
    const int swap = formatMenuSwap();
    if (swap >= 0) rows.push_back(kSwapEyesRow + std::string(swap == 1 ? "On" : "Off"));
    rows.push_back("Close");
    const int last = static_cast<int>(rows.size()) - 1;
    if (onClose || actionMenu_.selectedOption > last) actionMenu_.selectedOption = last;
}

void App::chooseFormatRow(const std::string& opt) {
    if (opt.rfind(kFisheyeRow, 0) == 0) {  // at once, and the menu stays, like Swap
        const int was = formatMenuFisheye();
        if (was < 0) return;
        const int next = nextFisheyeAngle(was);
        const bool playing = formatMenuFisheyeLive();
        const std::string path = playing ? cur().path : formatMenuPath_;
        // The format the new state means: Off is VR180 equirect, an angle a fisheye of it. Turning
        // it on keeps the layout of a VR format or of 3D SBS / TB; from 2D the frame's shape
        // decides. A file it cannot act on at once: see fisheyeLayoutFor.
        LensShape lens;
        if (next > 0) {
            lens.fisheye = true;
            lens.hAngle = next;
        } else if (playing) {
            lens = cur().fileSpan;
        }
        int stereo = -1;
        if (playing) {
            const ScreenState& sc = cur();
            if (sc.projection != 0 || sc.stereo != 0) {
                stereo = sc.stereo;
            }
#ifdef PIXELVR_HAVE_MEDIA
            else if (sc.engine.width() > 0 && sc.engine.height() > 0) {
                stereo = layoutByShape(sc.engine.width(), sc.engine.height());
            }
#endif
        }
        if (stereo < 0) stereo = fisheyeLayoutFor(path);
        formatStoredOnly_ = false;
        bool applied = false;
#ifdef PIXELVR_HAVE_MEDIA
        if (playing) applied = applyFormat(2, stereo, lens);
#endif
        if (applied) {
            cur().formatByHand = true;
            cur().formatPending = false;
            // Kept for this file; never for vault files or a Plex / Jellyfin play.
            if (!VaultManager::isPrivatePath(path) && !cur().webSuspended) {
                playbackMemory_.setFormat(path, cur().projection, cur().stereo, cur().lens, cur().fingerprint);
                playbackMemory_.save();
            }
        } else if (!formatMenuPath_.empty()) {
            // A file picked in the browser that is not on the selected screen (or playing on an
            // extra screen, which stays flat): remembered for its next play.
            formatStoredOnly_ = true;
            if (!VaultManager::isPrivatePath(formatMenuPath_)) {
                playbackMemory_.setFormat(formatMenuPath_, 2, stereo, lens,
                                          PlaybackMemory::fingerprintOf(formatMenuPath_));
                playbackMemory_.save();
                showNotice("Saved: used the next time this file plays");
            }
        }
        refreshFormatMenu();
        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.5f);
        return;
    }
    if (opt.rfind(kSwapEyesRow, 0) == 0) {  // at once, and the menu stays: the result can be judged
        const int was = formatMenuSwap();
        if (was < 0) return;
        const bool playing = formatMenuPlaying(), on = was == 0;
        if (playing) cur().swapEyes = on;
        const std::string path = playing ? cur().path : formatMenuPath_;
        // Kept for this file; never for vault files or a Plex / Jellyfin play.
        if (!VaultManager::isPrivatePath(path) && !(playing && cur().webSuspended)) {
            playbackMemory_.setSwapEyes(path, on, playing ? cur().fingerprint : PlaybackMemory::fingerprintOf(path),
                                        playing && cur().fileSwapped);
            playbackMemory_.save();
        }
        if (!playing) showNotice("Saved: used the next time this file plays");
        refreshFormatMenu();
        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.5f);
        return;
    }
    if (opt == "2D|Flat, standard video") {
        chooseFormat(0, 0);
    } else if (opt == "3D SBS|Side-by-side 3D") {
        chooseFormat(0, 1);
    } else if (opt == "3D TB|Top-bottom 3D (over-under)") {
        chooseFormat(0, 2);
    } else if (opt == "3D FS|Frame-sequential 3D (FS3D)") {
        chooseFormat(0, 3);
    } else if (opt == "VR180|180° 2D (mono)") {
        chooseFormat(2, 0);
    } else if (opt == "VR180 3D|180° side-by-side 3D") {
        chooseFormat(2, 1);
    } else if (opt == "VR360|360° 2D (mono)") {
        chooseFormat(1, 0);
    } else if (opt == "VR360 3D|360° top-bottom 3D") {
        chooseFormat(1, 2);
    } else if (opt == "VR360 SBS|360° side-by-side 3D") {
        chooseFormat(1, 1);
    }
#ifdef PIXELVR_HAVE_MEDIA
    if (opt != "Close" && opt != "Cancel" && !formatStoredOnly_ && (cur().open || cur().opening)) {
        if (!VaultManager::isPrivatePath(cur().path)) {
            playbackMemory_.setFormat(cur().path, cur().projection, cur().stereo, cur().lens,
                                      cur().fingerprint);
            playbackMemory_.save();
        }
        cur().formatByHand = true;
        cur().formatPending = false;
    }
#endif
    if (opt == "Close") {
        menuBack();  // nothing chosen: one step back, as B
    } else {
        xr_.triggerHaptic(0, 0.040f, 0.0f, 0.6f);
        xr_.triggerHaptic(1, 0.040f, 0.0f, 0.6f);
        actionMenu_.visible = false;
    }
}

void App::openFormatMenu() {
    formatMenuPath_.clear();  // from the dock: the playing screen
    actionMenu_.visible = true;
    actionMenu_.page = menupage::Format;
    // One name for this menu wherever it opens from; the subtitle names the file.
    actionMenu_.title = "3D / VR Format";
    actionMenu_.subtitle = (cur().web || cur().path.empty() || cur().path.find("://") != std::string::npos ||
                            VaultManager::isPrivatePath(cur().path))
                               ? std::string()
                               : std::filesystem::path(cur().path).filename().string();
    actionMenu_.options.clear();
    refreshFormatMenu();
    actionMenu_.selectedOption = 0;
    xr_.triggerHaptic(0, 0.020f, 0.0f, 0.4f);
    xr_.triggerHaptic(1, 0.020f, 0.0f, 0.4f);
}

void App::openFormatMenuFor(const std::string& path, const std::string& label) {
    formatMenuPath_ = path;  // this file, not the playing one
    // A file renamed or moved since its last play: what is known about it goes to its new path now. (By path alone
    // the menu would not find it, and a format chosen here would start a new entry that hides the old one.)
    if (!VaultManager::isPrivatePath(path)) playbackMemory_.find(path, PlaybackMemory::fingerprintOf(path));
    actionMenu_.page = menupage::Format;
    actionMenu_.title = "3D / VR Format";
    actionMenu_.subtitle = label;
    actionMenu_.options.clear();
    refreshFormatMenu();
    actionMenu_.selectedOption = 0;
}

void App::downloadFocusedEntry() {
#ifdef PIXELVR_HAVE_FREETYPE
    // Folders ask for confirmation (with the measured size) first; plain
    // files download immediately.
    if (!browser_.isOpen() || !browser_.onNetwork()) return;
    const Browser::Entry* fe = browser_.focused();
    if (fe != nullptr && fe->isDir && !fe->isBack) {
        // The same two-button dialog as Delete (its text gets the measured size each frame).
        folderDlPath_ = fe->path;
        pendingDlName_ = fe->label;
        browser_.measureFolder(fe->path);
        confirmFolderDl_ = true;
        confirmShareDelete_ = false;
        confirmEditorDelete_ = false;
        actionMenu_.visible = true;
        actionMenu_.page = menupage::Confirm;
        actionMenu_.title = "Download This Folder?";
        actionMenu_.subtitle = pendingDlName_;
        actionMenu_.options.clear();
        actionMenu_.options.push_back("Download");
        actionMenu_.options.push_back("Cancel");
        actionMenu_.selectedOption = 0;
    } else {
        browser_.downloadFocused();
    }
#endif
}

void App::refreshControlsInfo() {
    if (xr_.bindingsGeneration() != bindingsGenSeen_ || !buttonsPageShown_) {
        PIXELVR_LOG_INFO("Controls page: re-reading bindings (gen %u)", xr_.bindingsGeneration());
    }
    std::vector<std::pair<std::string, std::string>> info;
    // The actions nothing works without: when SteamVR's active binding lacks one,
    // the page says how to get the default back.
    constexpr InputAction kEssential[] = {InputAction::Select, InputAction::PlayOk, InputAction::Back,
                                          InputAction::MainMenu};
    std::string missing;
    int missingCount = 0;
    for (int i = 0; i < static_cast<int>(InputAction::Count); ++i) {
        const InputAction a = static_cast<InputAction>(i);
        std::string bound = xr_.describeBinding(a);
        if (bound == "Not bound" && std::find(std::begin(kEssential), std::end(kEssential), a) != std::end(kEssential)) {
            missing += (missing.empty() ? "" : ", ") + std::string(XrContext::actionLabel(a));
            ++missingCount;
        }
        info.emplace_back(XrContext::actionLabel(a), std::move(bound));
    }
    std::string notice;
    if (!missing.empty()) {
        if (missingCount > 2) missing = "Main buttons";
        notice = missing + " not bound: choose the default binding in SteamVR > Controllers > "
                           "Manage Controller Bindings";
    } else if (const bool l = xr_.handActive(0), r = xr_.handActive(1); !l || !r) {
        notice = (!l && !r) ? std::string("Both controllers are off: turn them on to see their buttons")
                            : std::string(!l ? "Left" : "Right") +
                                  " controller is off: turn it on to see its buttons";
    }
    controlsWarn_ = !missing.empty();
    settings_.setControlsInfo(std::move(info), std::move(notice));
    bindingsGenSeen_ = xr_.bindingsGeneration();
}

void App::updateButtonLabels(std::chrono::steady_clock::time_point nowT, bool laserOnWeb) {
    const bool shown = settings_.buttonLabels();
    // Bound sources can only be listed after a focused sync; re-read when the
    // bindings generation moves, and every 2 s while the labels show (SteamVR
    // can switch bindings without telling the app). Cheap: one call per action.
    const bool stale = !labelSourcesRead_ || xr_.bindingsGeneration() != labelSourcesGen_ ||
                       (shown && nowT - labelSourcesReadT_ > std::chrono::seconds(2));
    if (stale && xr_.sessionFocused()) {
        labelSources_.assign(static_cast<std::size_t>(InputAction::Count), {});
        for (int i = 0; i < static_cast<int>(InputAction::Count); ++i) {
            labelSources_[static_cast<std::size_t>(i)] = xr_.boundSourcePaths(static_cast<InputAction>(i));
        }
        labelSourcesRead_ = true;
        labelSourcesGen_ = xr_.bindingsGeneration();
        labelSourcesReadT_ = nowT;
        // Which button each action's label goes to; logged when it changes.
        std::string mapping;
        for (int i = 0; i < static_cast<int>(InputAction::Count); ++i) {
            for (const std::string& p : labelSources_[static_cast<std::size_t>(i)]) {
                int hand = 1;
                std::string component, detail;
                mapping += mapping.empty() ? "" : "; ";
                mapping += std::string(XrContext::actionLabel(static_cast<InputAction>(i))) + " <- " + p;
                if (parseLabelSource(p, hand, component, detail)) {
                    mapping += " = " + std::string(hand == 0 ? "left " : "right ") + component +
                               (detail.empty() ? "" : " (" + detail + ")");
                } else {
                    mapping += " (no label)";
                }
            }
        }
        if (mapping != labelMappingLogged_) {
            PIXELVR_LOG_INFO("Button labels: %s", mapping.empty() ? "nothing bound yet" : mapping.c_str());
            labelMappingLogged_ = mapping;
        }
    }

    ButtonLabelState st;
    bool menus = settings_.isOpen() || downloadsWindow_ || actionMenu_.visible ||
                 smbModal_.active;
#ifdef PIXELVR_HAVE_FREETYPE
    menus = menus || browser_.isOpen();
#endif
    st.context = textEntry_.active ? ButtonLabelState::Context::Keyboard
                                   : (menus ? ButtonLabelState::Context::Menus : ButtonLabelState::Context::Watching);
    st.dialog = actionMenu_.visible || smbModal_.active;
    // Left / Right in the dialogs whose choices sit side by side; the plain lists step up / down only.
    st.dialogLeftRight = actionMenu_.visible &&
                         (actionMenu_.page == menupage::Confirm || actionMenu_.page == menupage::ScreenPicker ||
                          actionMenu_.page == menupage::Arrange || actionMenu_.page == menupage::ShareEditor ||
                          actionMenu_.page == menupage::ShareLogin);
#ifdef PIXELVR_HAVE_FREETYPE
    // Options opens File Actions on the Files tab, a download's menu on the Downloads tab, and closes
    // an open action menu (not the share editor); on 2D-to-3D tuning sliders it resets the selected row.
    st.optionsWork = !settings_.isOpen() &&
                     (actionMenu_.visible ? (actionMenu_.page != menupage::ShareEditor && actionMenu_.page != menupage::ShareLogin)
                                         : (browser_.isOpen() || downloadsWindow_));
    st.recenterWorks = browser_.isOpen() || downloadsWindow_ || settings_.isOpen();
    // Every hub tab takes the stick and the D-pad now (Downloads moves its focused card).
    st.noStick = false;
#else
    st.recenterWorks = settings_.isOpen();
#endif
#ifdef PIXELVR_ENABLE_DEPTH3D
    st.resetDefault = settings_.isOpen() && settings_.onResettableDepth3DRow();
    if (st.resetDefault) st.optionsWork = true;
#endif
    st.laserOnWeb = laserOnWeb;
    st.lookAround = settings_.passthroughButton() && xr_.alphaBlendOffered() && !screensUnlocked_ &&
                    (slotActive(selectedScreen_) || openScreenCount() > 0 || musicOnlyDock());
    const bool musicNow = isMusicScreen(selectedScreen_);
    st.musicOnly = musicOnlyDock();
    st.mediaOpen = cur().open || musicNow || st.musicOnly;
    st.web = cur().open && cur().web;
    st.music = musicNow || st.musicOnly;
    st.sphere = settings_.projectionMode() != 0 && !st.musicOnly;
    st.panShift = panShiftLatched_;  // 360 / 180: pan and tilt; flat video: size
    st.controlsVisible = cur().open && !hudDismissed_ && renderer_.controlBarVisible();
    st.previousHeld = xr_.input().previousHeld;  // (as read, before anything consumed them)
    st.nextHeld = xr_.input().nextHeld;
    if (shown && st.context == ButtonLabelState::Context::Watching) {
        st.previousTap = bumperTapText(-1);
        st.nextTap = bumperTapText(1);
    }
    renderer_.setButtonLabels(shown, buildButtonLabelCards(labelSources_, st));
    // The skip pill names the button whose tap skips (Next, as bound in SteamVR): "RB" until the
    // bindings are known, nothing when Next has no single plain button.
    std::string skipTag = "RB";
    if (labelSourcesRead_ && labelSources_.size() > static_cast<std::size_t>(InputAction::Next)) {
        skipTag.clear();
        const std::vector<std::string>& src = labelSources_[static_cast<std::size_t>(InputAction::Next)];
        int hand = 1;
        std::string component, detail;
        if (src.size() == 1 && parseLabelSource(src[0], hand, component, detail) && detail.empty()) {
            if (component == "bumper") skipTag = hand == 0 ? "LB" : "RB";
            else if (component == "trigger") skipTag = hand == 0 ? "LT" : "RT";
            else if (component.compare(0, 7, "button_") == 0 && component.size() == 8) {
                skipTag = std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(component[7]))));
            }
        }
    }
    renderer_.setSkipTag(skipTag);
}

void App::openSmbModal(bool isNew, const std::string& smbPath) {
    actionMenu_.subtitle.clear();
    actionMenu_.error.clear();  // no stale error from a previous edit
    actionMenu_.errorField = -1;
    smbDeleteArmedUntil_ = {};
    confirmEditorDelete_ = false;
#ifdef PIXELVR_HAVE_FREETYPE
    smbModal_.active = true;
    smbModal_.isNew = isNew;
    smbModal_.editingField = SmbModalState::Field::None;

    if (isNew) {
        smbModal_.origHost.clear();
        smbModal_.origShare.clear();
        smbModal_.origProtocol = "smb";
        smbModal_.origPort = 0;
        smbModal_.protocol = "smb";
        smbModal_.port.clear();
        smbModal_.host.clear();
        smbModal_.share.clear();
        smbModal_.anon = false;
        smbModal_.user.clear();
        smbModal_.pass.clear();
        smbModal_.workgroup = "WORKGROUP";
        smbModal_.label.clear();
        smbModal_.savePass = true;
        smbModal_.vault = false;
        smbModal_.origVault = false;
    } else {
        std::string protocol = "smb";
        int port = 0;
        std::string host, share;
        RemoteUri ru;
        if (parseRemoteUri(smbPath, ru)) {
            protocol = ru.protocol;
            port = ru.port;
            host = ru.host;
            share = ru.path;
            while (!share.empty() && share.front() == '/') share.erase(share.begin());
            while (!share.empty() && share.back() == '/') share.pop_back();
        } else {
            std::string rest = smbPath;
            if (rest.rfind("smb://", 0) == 0) rest = rest.substr(6);
            while (!rest.empty() && rest.back() == '/') rest.pop_back();
            auto slash = rest.find('/');
            host = (slash == std::string::npos) ? rest : rest.substr(0, slash);
            share = (slash == std::string::npos) ? "" : rest.substr(slash + 1);
        }

        smbModal_.origHost = host;
        smbModal_.origShare = share;
        smbModal_.origProtocol = protocol;
        smbModal_.origPort = port;
        smbModal_.protocol = protocol;
        smbModal_.port = port > 0 ? std::to_string(port) : std::string();
        smbModal_.host = host;
        smbModal_.share = share;
        smbModal_.anon = false;
        smbModal_.user.clear();
        smbModal_.pass.clear();
        smbModal_.workgroup = "WORKGROUP";
        smbModal_.label.clear();
        smbModal_.savePass = true;
        smbModal_.vault = false;

        SmbShare existing;
        if (SmbCredentialsManager::instance().findShare(host, share, existing, protocol, port)) {
            smbModal_.anon = existing.anonymous;
            smbModal_.user = existing.username;
            smbModal_.pass = existing.password;
            smbModal_.workgroup = existing.workgroup.empty() ? "WORKGROUP" : existing.workgroup;
            smbModal_.label = existing.name;
            // (Saving off: no password here; one typed this session is forgotten when the form saves.)
            smbModal_.savePass = existing.savePassword;
            smbModal_.vault = existing.vault;  // (a vault share is only found while the vault is unlocked)
        }
        smbModal_.origVault = smbModal_.vault;
    }

    actionMenu_.visible = true;
    actionMenu_.page = menupage::ShareEditor;
    // A new share starts at its type (top of the form), an existing one at the server.
    actionMenu_.selectedOption = isNew ? 10 : 0;
    smbNavX_ = 0.0f;
    smbChain_ = false;
    smbModalOpened_ = smbModal_;  // to tell later whether anything was changed
    updateSmbModalMenu();
#endif
}

void App::updateSmbModalMenu() {
    smbDeleteArmedUntil_ = {};  // any other change in the editor disarms "press Delete again"
#ifdef PIXELVR_HAVE_FREETYPE
    actionMenu_.title = smbModal_.isNew ? "Add Network Share" : "Edit Network Share";
    actionMenu_.subtitle = "A: Edit field  \xB7  B: Close  \xB7  Stick or laser: choose a field";
    actionMenu_.options.clear();
    actionMenu_.editingRow = -1;
    actionMenu_.cursorPos = 0;

    const bool kbActive = textEntry_.active;
    const std::string& liveText = textEntry_.text;
    const int liveCur = static_cast<int>(textEntry_.cursor);

    // Plain values (the renderer shows placeholders for empty fields). Option
    // ids are fixed: 0 host, 1 share / folder, 2 auth ("guest"/"account"), 3 user,
    // 4 password, 5 workgroup (SMB) or port, 6 nickname, 7 save, 8 cancel,
    // 9 delete (empty for a new share), 10 type (SMB / SFTP / WebDAV / WebDAV (https)), 11 the
    // "Save password" switch ("on" / "off"; empty for guest access), 12 the "Vault share" switch.
    auto fieldVal = [&](SmbModalState::Field f, int rowIdx, const std::string& saved, bool mask) {
        if (kbActive && smbModal_.editingField == f) {
            actionMenu_.editingRow = rowIdx;
            actionMenu_.cursorPos = liveCur;
            return mask ? std::string(liveText.length(), '*') : liveText;
        }
        return mask ? std::string(saved.length(), '*') : saved;
    };

    actionMenu_.options.push_back(fieldVal(SmbModalState::Field::Host, 0, smbModal_.host, false));
    actionMenu_.options.push_back(fieldVal(SmbModalState::Field::Share, 1, smbModal_.share, false));
    actionMenu_.options.push_back(smbModal_.anon ? "guest" : "account");
    actionMenu_.options.push_back(fieldVal(SmbModalState::Field::User, 3, smbModal_.user, false));
    actionMenu_.options.push_back(fieldVal(SmbModalState::Field::Pass, 4, smbModal_.pass, true));
    if (smbModal_.protocol == "smb") {
        actionMenu_.options.push_back(fieldVal(SmbModalState::Field::Workgroup, 5, smbModal_.workgroup, false));
    } else {
        actionMenu_.options.push_back(fieldVal(SmbModalState::Field::Port, 5, smbModal_.port, false));
    }
    actionMenu_.options.push_back(fieldVal(SmbModalState::Field::Label, 6, smbModal_.label, false));
    actionMenu_.options.push_back("Save");
    actionMenu_.options.push_back("Cancel");
    actionMenu_.options.push_back(smbModal_.isNew ? "" : "Delete");
    actionMenu_.options.push_back(smbModal_.protocol == "sftp"   ? "SFTP"
                                  : smbModal_.protocol == "dav"  ? "WebDAV"
                                  : smbModal_.protocol == "davs" ? "WebDAV (https)"
                                                                 : "SMB");
    actionMenu_.options.push_back(smbModal_.anon ? "" : (smbModal_.savePass ? "on" : "off"));
    // 12: the "Vault share" switch, only while the vault is unlocked (empty: the form has no such row).
    actionMenu_.options.push_back(VaultManager::instance().isUnlocked() ? (smbModal_.vault ? "on" : "off") : "");
#endif
}

void App::saveSmbModal(bool confirmed) {
#ifdef PIXELVR_HAVE_FREETYPE
    while (!smbModal_.host.empty() &&
           (std::isspace(static_cast<unsigned char>(smbModal_.host.front())) ||
            smbModal_.host.front() == '/' || smbModal_.host.front() == '\\')) {
        smbModal_.host.erase(smbModal_.host.begin());
    }
    while (!smbModal_.host.empty() &&
           (std::isspace(static_cast<unsigned char>(smbModal_.host.back())) ||
            smbModal_.host.back() == '/' || smbModal_.host.back() == '\\')) {
        smbModal_.host.pop_back();
    }
    if (smbModal_.host.empty()) {
        actionMenu_.error = "Enter a server address first";
        actionMenu_.errorField = 0;
        actionMenu_.selectedOption = 0;  // A types it right away
        return;
    }
    const int port = smbModal_.protocol == "smb" ? 0 : std::atoi(smbModal_.port.c_str());
    if (port < 0 || port > 65535) {
        actionMenu_.error = "The port must be between 1 and 65535";
        actionMenu_.errorField = 5;
        actionMenu_.selectedOption = 5;
        return;
    }
    const bool unlocked = VaultManager::instance().isUnlocked();
    const bool toVault = smbModal_.vault && unlocked;
    if (toVault && !SmbCredentialsManager::instance().vaultSharesOpen()) {
        actionMenu_.error = "The vault's share list can't be read: not saved";
        actionMenu_.errorField = 12;
        actionMenu_.selectedOption = 12;
        return;
    }
    if (smbModal_.origVault && !toVault && !confirmed && !smbModal_.anon && smbModal_.savePass &&
        !smbModal_.pass.empty()) {
        // Out of the vault with a saved password: it would then be in the normal share list.
        askConfirm("Make This a Normal Share?",
                   "It is listed while the vault is locked too, and its saved password moves to the normal share list.",
                   "Make Normal", [this] { saveSmbModal(true); }, "Keep in Vault");
        return;
    }
    // A changed address: the old entry goes first. Kept here so it comes back when the new one
    // can't be saved (the edit is then not lost along with the share).
    SmbShare previous;
    bool hadPrevious = false;
    if (!smbModal_.isNew && (smbModal_.host != smbModal_.origHost || smbModal_.share != smbModal_.origShare ||
                             smbModal_.protocol != smbModal_.origProtocol || port != smbModal_.origPort)) {
        hadPrevious = SmbCredentialsManager::instance().findShare(smbModal_.origHost, smbModal_.origShare, previous,
                                                                  smbModal_.origProtocol, smbModal_.origPort);
        SmbCredentialsManager::instance().deleteShare(smbModal_.origHost, smbModal_.origShare, smbModal_.origProtocol,
                                                      smbModal_.origPort);
    }
    SmbShare s;
    s.protocol = smbModal_.protocol;
    s.port = port;
    s.host = smbModal_.host;
    s.share = smbModal_.share;
    s.username = smbModal_.user;
    s.password = smbModal_.pass;
    s.workgroup = smbModal_.workgroup.empty() ? "WORKGROUP" : smbModal_.workgroup;
    s.name = smbModal_.label.empty() ? (s.host + (s.share.empty() ? "" : ("/" + s.share))) : smbModal_.label;
    s.id = s.host + (s.share.empty() ? "" : ("/" + s.share));
    s.anonymous = smbModal_.anon;
    s.savePassword = smbModal_.savePass;  // off: never written to the file (kept until the player quits)
    // Into the vault's encrypted share list (only while unlocked); off: back into the normal one.
    s.vault = toVault;

    if (!SmbCredentialsManager::instance().addOrUpdateShare(s)) {
        // (Only a vault share can fail here: the vault locked, or its list could not be read or
        // written. Nothing changed in the list, apart from an old address deleted above.)
        if (hadPrevious) SmbCredentialsManager::instance().addOrUpdateShare(previous);
        std::fill(previous.password.begin(), previous.password.end(), '\0');
        actionMenu_.error = "Not saved: the vault's share list can't be written";
        actionMenu_.errorField = 12;
        actionMenu_.selectedOption = 12;
        actionMenu_.visible = true;
        actionMenu_.page = menupage::ShareEditor;
        updateSmbModalMenu();
        return;
    }
    std::fill(previous.password.begin(), previous.password.end(), '\0');
    // (When it is a vault share now: also one covered by another vault share, and the saved shares
    // inside its scope that moved into the vault with it.)
    scrubShareTraces(s);
    // Its downloads (and those of shares that moved with it): one writing where its share no longer
    // belongs stops (what it wrote goes), queued ones go to the new place. Said once, naming no file
    // (cleared when the vault locks).
    if (browser_.reconcileVaultDownloads() > 0) {
        showNotice("Download stopped: the share's vault setting changed", true, true);
    }

    smbModal_.active = false;
    smbModal_.editingField = SmbModalState::Field::None;
    if (textEntry_.active) cancelKeyboard();
    actionMenu_.visible = false;
    browser_.openNetwork();
#endif
}

void App::unlinkPlaylists(const std::function<bool(const std::string&)>& isPrivate) {
    for (int i = 0; i <= kBackgroundMusicSlot; ++i) {  // (the side panel's music too)
        ScreenState& sc = screens_[i];
        if (sc.linkedPlaylist && isPrivate(sc.linkedPlaylist->path)) sc.linkedPlaylist.reset();
        // (Else the next track would note the playlist in the history again.)
        if (sc.musicSource.kind == MusicSource::Kind::Playlist && isPrivate(sc.musicSource.playlist)) sc.musicSource = {};
    }
}

void App::scrubShareTraces(const SmbShare& s) {
    // The share's own address (an SFTP / WebDAV server with its port).
    std::string uri = s.protocol + "://" + s.host;
    if (s.protocol != "smb" && s.port > 0) uri += ":" + std::to_string(s.port);
    if (s.protocol == "smb" && !s.share.empty()) uri += "/" + s.share;
    if (!SmbCredentialsManager::isVaultShareUri(uri)) return;  // a normal share: nothing to hide
    // Remembered before it became a vault share: resume points and letterbox results (on disk),
    // bookmarks (kept now, but in memory only), the SFTP host key in known_hosts, the order and
    // view its folders had (folder_prefs.tsv, written while it was a normal share).
    auto priv = [](const std::string& p) { return isRemotePath(p) && SmbCredentialsManager::isVaultShareUri(p); };
    FolderPrefs::instance().forgetVaultShare(s.protocol, s.host, s.share, s.port);
    playbackMemory_.forgetIf(priv);
    orientation_.forgetIf(priv);
    playbackMemory_.save();
    letterboxDetector_.forgetIf(priv);
    musicPurgePrivate();
    prunePlaylistLinks_ = true;
    unlinkPlaylists(priv);
#ifdef PIXELVR_HAVE_FREETYPE
    browser_.saveBookmarks();  // (rewritten without them)
#endif
    if (s.protocol == "sftp") remoteForgetHostKey(s.host, s.port);
}

void App::deleteShareEntry(const std::string& path) {
    RemoteUri ru;
    if (parseRemoteUri(path, ru)) {
        std::string folder = ru.path;
        while (!folder.empty() && folder.front() == '/') folder.erase(folder.begin());
        while (!folder.empty() && folder.back() == '/') folder.pop_back();
        SmbCredentialsManager::instance().deleteShare(ru.host, folder, ru.protocol, ru.port);
        return;
    }
    std::string rest = path;
    if (rest.rfind("smb://", 0) == 0) rest = rest.substr(6);
    while (!rest.empty() && rest.back() == '/') rest.pop_back();
    const auto slash = rest.find('/');
    SmbCredentialsManager::instance().deleteShare(slash == std::string::npos ? rest : rest.substr(0, slash),
                                                  slash == std::string::npos ? std::string() : rest.substr(slash + 1));
}

void App::deleteSmbModal() {
#ifdef PIXELVR_HAVE_FREETYPE
    if (!smbModal_.isNew) {
        SmbCredentialsManager::instance().deleteShare(smbModal_.origHost, smbModal_.origShare, smbModal_.origProtocol,
                                                      smbModal_.origPort);
    }
    smbModal_.active = false;
    smbModal_.editingField = SmbModalState::Field::None;
    if (textEntry_.active) cancelKeyboard();
    actionMenu_.visible = false;
    browser_.openNetwork();
#endif
}

void App::openShareLogin(const std::string& uri, bool refused) {
#ifdef PIXELVR_HAVE_FREETYPE
    SmbCredentialsManager::LoginTarget t;
    if (!SmbCredentialsManager::instance().loginTargetFor(uri, t)) return;
    std::fill(shareLogin_.pass.begin(), shareLogin_.pass.end(), '\0');
    shareLogin_ = ShareLoginState{};
    shareLogin_.active = true;
    shareLogin_.uri = uri;
    shareLogin_.target = t;
    shareLogin_.fromMusic = musicTabShown();
    shareLogin_.filesWere = browser_.currentLocation();
    shareLogin_.user = t.username;        // the saved (or this session's) user name
    shareLogin_.savePass = t.savePassword;  // the share's own setting; on for a share that is not saved
    shareLogin_.message = refused ? "The user name or password for " + t.label + " was not accepted"
                                  : t.label + " needs a user name and password";
    menuStack_.clear();
    actionMenu_ = VulkanRenderer::ActionMenuData{};
    actionMenu_.visible = true;
    actionMenu_.page = menupage::ShareLogin;
    actionMenu_.selectedOption = shareLogin_.user.empty() ? 0 : 1;  // A types what is missing
    updateShareLoginMenu();
    PIXELVR_LOG_INFO("Share sign-in asked (%s)", refused ? "the login was refused" : "no login");
#else
    (void)uri;
    (void)refused;
#endif
}

void App::updateShareLoginMenu() {
#ifdef PIXELVR_HAVE_FREETYPE
    actionMenu_.title = "Sign In";
    actionMenu_.subtitle = shareLogin_.message;
    actionMenu_.options.clear();
    actionMenu_.editingRow = -1;
    actionMenu_.cursorPos = 0;
    using F = ShareLoginState::Field;
    // The field being typed shows the keyboard's text (the password as '*' only).
    auto fieldVal = [&](F f, int row, const std::string& saved, bool mask) {
        if (textEntry_.active && shareLogin_.editingField == f) {
            actionMenu_.editingRow = row;
            actionMenu_.cursorPos = static_cast<int>(textEntry_.cursor);
            return mask ? std::string(textEntry_.text.length(), '*') : textEntry_.text;
        }
        return mask ? std::string(saved.length(), '*') : saved;
    };
    // Option ids are fixed (the renderer's hub::loginField): 0 user name, 1 password, 2 "Save
    // password" ("on" / "off"), 3 Sign In ("Signing in..." while the folder is read again), 4 Cancel.
    actionMenu_.options.push_back(fieldVal(F::User, 0, shareLogin_.user, false));
    actionMenu_.options.push_back(fieldVal(F::Pass, 1, shareLogin_.pass, true));
    actionMenu_.options.push_back(shareLogin_.savePass ? "on" : "off");
    actionMenu_.options.push_back(shareLogin_.busy ? "Signing in..." : "Sign In");
    actionMenu_.options.push_back("Cancel");
#endif
}

void App::openShareLoginField(int id, bool chain) {
#ifdef PIXELVR_HAVE_FREETYPE
    if (shareLogin_.busy || (id != 0 && id != 1)) return;
    using F = ShareLoginState::Field;
    shareLogin_.editingField = id == 0 ? F::User : F::Pass;
    actionMenu_.selectedOption = id;
    openKeyboard(
        id == 0 ? "User name" : "Password", id == 0 ? shareLogin_.user : shareLogin_.pass, id == 1, XrInputState{},
        [this, id](const std::string& text) {
            if (!shareLogin_.active) return;
            if (id == 0) {
                shareLogin_.user = text;
            } else {
                std::fill(shareLogin_.pass.begin(), shareLogin_.pass.end(), '\0');
                shareLogin_.pass = text;
            }
            shareLogin_.editingField = ShareLoginState::Field::None;
            if (actionMenu_.errorField == id || actionMenu_.errorField == 1) {  // retyped: the complaint goes
                actionMenu_.error.clear();
                actionMenu_.errorField = -1;
            }
            const bool next = smbChain_;
            smbChain_ = false;
            // After the user name the password (Enter = Next), after the password Sign In.
            actionMenu_.selectedOption = id == 0 ? 1 : 3;
            updateShareLoginMenu();
            if (id == 0 && next) openShareLoginField(1, false);
        },
        [this]() {
            smbChain_ = false;
            if (shareLogin_.active) {
                shareLogin_.editingField = ShareLoginState::Field::None;
                updateShareLoginMenu();
            }
        });
    smbChain_ = chain && id == 0;
    textEntry_.enterLabel = smbChain_ ? "Next" : "Done";
    updateShareLoginMenu();
#else
    (void)id;
    (void)chain;
#endif
}

void App::navigateShareLogin(int dx, int dy, bool fresh) {
    // The dialog as drawn: User name, Password, Save password, then Sign In | Cancel.
    const int rowOf[5] = {0, 1, 2, 3, 3};
    const int sel = actionMenu_.selectedOption;
    if (sel < 0 || sel > 4) {
        actionMenu_.selectedOption = shareLogin_.user.empty() ? 0 : 1;
        return;
    }
    const int r = rowOf[sel];
    if (dx != 0) {
        if (sel == 2) {  // the switch: Right = on, Left = off
            if (!shareLogin_.busy && (dx > 0) != shareLogin_.savePass) {
                shareLogin_.savePass = dx > 0;
                updateShareLoginMenu();
            }
        } else if (r == 3) {
            actionMenu_.selectedOption = dx > 0 ? 4 : 3;
        }
        return;
    }
    if (dy != 0) {
        int nr = r + dy;
        if (nr < 0) nr = fresh ? 3 : 0;  // round to the other end on a fresh press only
        if (nr > 3) nr = fresh ? 0 : 3;
        if (nr == r) return;
        actionMenu_.selectedOption = nr == 3 ? 3 : nr;
    }
}

void App::submitShareLogin() {
#ifdef PIXELVR_HAVE_FREETYPE
    if (shareLogin_.busy) return;
    if (shareLogin_.user.empty()) {
        actionMenu_.error = "Enter a user name first";
        actionMenu_.errorField = 0;
        actionMenu_.selectedOption = 0;  // A types it right away
        updateShareLoginMenu();
        return;
    }
    // In memory only until the folder opened with it; then kept as the switch says.
    SmbCredentialsManager::instance().setSessionLogin(shareLogin_.target, shareLogin_.user, shareLogin_.pass);
    shareLogin_.busy = true;
    shareLogin_.waitSerial = browser_.scanSerial();
    actionMenu_.error.clear();
    actionMenu_.errorField = -1;
    browser_.retryScan(shareLogin_.uri);
    updateShareLoginMenu();
#endif
}

void App::closeShareLogin(bool cancelled) {
#ifdef PIXELVR_HAVE_FREETYPE
    if (!shareLogin_.active) return;
    if (textEntry_.active) cancelKeyboard();
    // A login still being tried is not known to work: it is not kept.
    if (shareLogin_.busy) SmbCredentialsManager::instance().dropSessionLogin(shareLogin_.target);
    const std::string label = shareLogin_.target.label;
    const bool priv = VaultManager::isPrivatePath(shareLogin_.uri);  // (a vault share: the notice goes when it locks)
    // Files opened the folder only to try the login, or not at all: it goes back to where it was.
    const bool fromMusic = shareLogin_.fromMusic;
    const bool filesMoved = browser_.currentLocation() != shareLogin_.filesWere;
    std::fill(shareLogin_.pass.begin(), shareLogin_.pass.end(), '\0');
    shareLogin_ = ShareLoginState{};
    if (actionMenu_.visible && actionMenu_.page == menupage::ShareLogin) actionMenu_.visible = false;
    if (fromMusic && filesMoved) browser_.leaveLoginFolder();
    if (cancelled) {
        if (!fromMusic) browser_.leaveLoginFolder();  // one step back: where the browser was before
        showNotice("Not signed in: " + label + " was not opened", false, priv);
    }
#else
    (void)cancelled;
#endif
}

void App::pollShareLogin() {
#ifdef PIXELVR_HAVE_FREETYPE
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    if (shareLogin_.active && !(actionMenu_.visible && actionMenu_.page == menupage::ShareLogin)) {
        // Closed some other way (the hub closed, a video started): nothing that did not work is kept.
        if (shareLogin_.busy) creds.dropSessionLogin(shareLogin_.target);
        std::fill(shareLogin_.pass.begin(), shareLogin_.pass.end(), '\0');
        shareLogin_ = ShareLoginState{};
    }
    if (shareLogin_.active && shareLogin_.busy) {
        if (browser_.scanSerial() == shareLogin_.waitSerial) return;  // still reading the folder
        shareLogin_.busy = false;
        Browser::LoginNeed need;
        const bool asked = browser_.takeLoginNeed(need);
        if (!asked && browser_.currentLocation() == shareLogin_.uri && browser_.lastScanOk()) {
            // The folder opened with it: kept as the switch says (saved, or in memory until quit).
            // (False: it belongs in the vault's share list, which could not be written; the login
            // works until the player quits.)
            const bool kept = creds.keepSessionLogin(shareLogin_.target, shareLogin_.savePass);
            PIXELVR_LOG_INFO("Share sign-in accepted (password %s)",
                             shareLogin_.savePass && kept ? "saved" : "kept until the player quits");
            const std::string label = shareLogin_.target.label;
            const bool priv = VaultManager::isPrivatePath(shareLogin_.uri);
            const std::string playAfter = shareLogin_.playAfter;
            const bool resumeBackground = shareLogin_.resumeBackgroundMusic;
            const bool keepHub = shareLogin_.keepHub;
            const int resumeScreen = shareLogin_.resumeMusicScreen;
            closeShareLogin(false);
            showNotice(kept ? "Signed in to " + label : "Signed in to " + label + ", but the password could not be saved",
                       !kept, priv);
            if (settings_.musicLibraryOn() && !priv) {  // (a library folder or a playlist on that share)
                musicIndex_.rescan();
                refreshMusicPlaylists();
            }
            if (!playAfter.empty()) playFromBrowser(playAfter);  // the video that asked for it
#ifdef PIXELVR_HAVE_MEDIA
            // The side panel's music that asked for it: its track again (the queue stays as it was).
            if (resumeBackground && backgroundRestoreSlot_ >= 0 && screens_[kBackgroundMusicSlot].musicNetworkPaused) {
                toggleBackgroundMusicPause();
                if (!keepHub && !musicTabShown()) browser_.setOpen(false);  // (open only for the sign-in)
            }
            if (resumeScreen >= 0 && isMusicScreen(resumeScreen) && screens_[resumeScreen].musicNetworkPaused) {
                screens_[resumeScreen].musicLibraryStart = true;
                playQueueTrack(resumeScreen, screens_[resumeScreen].queue.current());
                if (!musicTabShown()) browser_.setOpen(false);
            }
#endif
            return;
        }
        creds.dropSessionLogin(shareLogin_.target);
        std::fill(shareLogin_.pass.begin(), shareLogin_.pass.end(), '\0');
        shareLogin_.pass.clear();  // the user name stays
        PIXELVR_LOG_INFO("Share sign-in %s", asked ? "not accepted" : "failed (the folder did not open)");
        actionMenu_.error = asked ? "Not accepted: check the user name and password"
                                  : (browser_.status().empty() ? std::string("The share could not be opened")
                                                               : browser_.status());
        actionMenu_.errorField = 1;
        actionMenu_.selectedOption = 1;  // A types the password again
        updateShareLoginMenu();
        return;
    }
    if (shareLogin_.active) return;
    Browser::LoginNeed need;
    if (!browser_.takeLoginNeed(need)) return;
    // Asked right where the folder was opened; with something else on top the folder's own line says it.
    if (!browser_.isOpen() || need.uri != browser_.currentLocation() || actionMenu_.visible || textEntry_.active ||
        settings_.isOpen() || downloadsWindow_ || musicTabShown()) {
        return;
    }
    openShareLogin(need.uri, need.refused);
#endif
}

void App::openKeyboard(const std::string& prompt,
                       const std::string& initialText,
                       bool isPassword,
                       const XrInputState& in,
                       std::function<void(const std::string&)> onDone,
                       std::function<void()> onCancel) {
    (void)in;
    kbOnDone_ = std::move(onDone);
    kbOnCancel_ = std::move(onCancel);
    textEntry_ = {};
    kbRepeat_ = {};
    kbFieldDrag_ = false;
    textEntry_.active = true;
    textEntry_.prompt = prompt;
    textEntry_.text = initialText;
    textEntry_.cursor = initialText.size();
    textEntry_.password = isPassword;
    // "Show" chosen on a password of the player's own forms stays on for this session.
    textEntry_.reveal = isPassword && kbRevealSession_;
    // Buttons alone: the focus starts on the key that finishes for a filled-in text, else on "g".
    kbFocus_ = VulkanRenderer::keyboardKeyStart(!initialText.empty());
    kbNavOwns_ = false;
    kbNavHoverKey_ = -1;
    smbChain_ = false;
}

void App::openWebKeyboard(int slot, const BrowserHost::FocusEvent* field, const XrInputState& in) {
    openKeyboard("Typing on the page", field ? field->value : std::string(), field && field->password, in, nullptr);
    if (field) textEntry_.cursor = utf16ToByteOffset(field->value, field->cursor);
    textEntry_.reveal = false;          // a page's password is never shown by a remembered choice
    textEntry_.enterLabel = "Enter";    // sent to the page; the keyboard stays open
    kbWebSlot_ = slot;
}

void App::webCaretTo(std::size_t byteOffset) {
    if (kbWebSlot_ < 0) return;
    const std::string& t = textEntry_.text;
    const std::size_t from = std::min(textEntry_.cursor, t.size());
    const std::size_t to = std::min(byteOffset, t.size());
    int chars = 0;  // characters between the two (UTF-8 lead bytes)
    for (std::size_t i = std::min(from, to); i < std::max(from, to); ++i) {
        if ((static_cast<unsigned char>(t[i]) & 0xC0) != 0x80) ++chars;
    }
    for (int k = 0; k < chars; ++k) webHosts_[kbWebSlot_].key(to < from ? "Left" : "Right");
}

void App::commitKeyboard() {
    const std::string text = textEntry_.text;
    textEntry_ = {};
    kbWebSlot_ = -1;
    auto cb = std::move(kbOnDone_);
    kbOnDone_ = nullptr;
    kbOnCancel_ = nullptr;
    if (cb) cb(text);
    if (smbModal_.active && !textEntry_.active) {  // (the share form may have opened its next field)
        smbModal_.editingField = SmbModalState::Field::None;
        updateSmbModalMenu();
    }
    if (shareLogin_.active && !textEntry_.active) {
        shareLogin_.editingField = ShareLoginState::Field::None;
        updateShareLoginMenu();
    }
}

void App::cancelKeyboard() {
    textEntry_ = {};
    kbWebSlot_ = -1;
    auto cb = std::move(kbOnCancel_);
    kbOnDone_ = nullptr;
    kbOnCancel_ = nullptr;
    if (cb) cb();
    if (smbModal_.active) {
        smbModal_.editingField = SmbModalState::Field::None;
        updateSmbModalMenu();
    }
    if (shareLogin_.active) {
        shareLogin_.editingField = ShareLoginState::Field::None;
        updateShareLoginMenu();
    }
}

std::chrono::milliseconds App::repeatInterval(std::chrono::steady_clock::duration held) {
    using namespace std::chrono_literals;
    // ~11 steps/s at first, ~25 steps/s after a second of holding.
    return held < 1200ms ? 90ms : 40ms;
}

void App::moveTextCursor(int delta) {
    std::string& t = textEntry_.text;
    std::size_t& c = textEntry_.cursor;
    if (c > t.size()) c = t.size();
    if (kbWebSlot_ >= 0) {  // the page's caret moves too
        for (int k = 0; k < std::abs(delta); ++k) webHosts_[kbWebSlot_].key(delta < 0 ? "Left" : "Right");
    }
    for (; delta < 0 && c > 0; ++delta) {
        do { --c; } while (c > 0 && (static_cast<unsigned char>(t[c]) & 0xC0) == 0x80);
    }
    for (; delta > 0 && c < t.size(); --delta) {
        do { ++c; } while (c < t.size() && (static_cast<unsigned char>(t[c]) & 0xC0) == 0x80);
    }
}

void App::pressKeyboardKey(int key) {
    constexpr std::size_t kMaxChars = 256;
    std::string& t = textEntry_.text;
    std::size_t& c = textEntry_.cursor;
    if (c > t.size()) c = t.size();
    const int code = VulkanRenderer::keyboardKeyCode(key);
    textEntry_.peekStart = -1;  // any key ends the look at the last password character
    if (kbWebSlot_ >= 0) {
        // Typing into a page: every key goes to it at once; our field mirrors
        // it (corrected by the page's own value right after).
        BrowserHost& host = webHosts_[kbWebSlot_];
        if (code == 0 || code == 4) {
            const std::string ch = VulkanRenderer::keyboardKeyText(key, textEntry_.shift, textEntry_.symbols);
            if (!ch.empty()) host.text(ch);
        } else if (code == 1) {
            host.key("Backspace");
        } else if (code == 7) {
            host.key("Enter");  // stays open while the field keeps focus
            return;
        }
    }
    switch (code) {
        case 0:    // character
        case 4: {  // space
            const std::string ch = VulkanRenderer::keyboardKeyText(key, textEntry_.shift, textEntry_.symbols);
            if (!ch.empty() && t.size() < kMaxChars) {
                t.insert(c, ch);
                if (textEntry_.password) {
                    // The character just typed shows in clear for a second (a laser slip is seen at once).
                    textEntry_.peekStart = static_cast<int>(c);
                    textEntry_.peekLen = static_cast<int>(ch.size());
                    kbPeekUntil_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                }
                c += ch.size();
                if (!textEntry_.symbols && !textEntry_.capsLock) textEntry_.shift = false;  // one-shot shift
            }
            break;
        }
        case 1: {  // backspace: remove the whole UTF-8 character before the cursor
            if (c == 0) break;
            std::size_t p = c;
            do { --p; } while (p > 0 && (static_cast<unsigned char>(t[p]) & 0xC0) == 0x80);
            t.erase(p, c - p);
            c = p;
            break;
        }
        case 2:  // Shift: once = the next letter, twice = caps lock, a third time = off
            if (!textEntry_.shift) {
                textEntry_.shift = true;
                textEntry_.capsLock = false;
            } else if (!textEntry_.capsLock) {
                textEntry_.capsLock = true;
            } else {
                textEntry_.shift = false;
                textEntry_.capsLock = false;
            }
            break;
        case 3: textEntry_.symbols = !textEntry_.symbols; break;
        case 5: moveTextCursor(-1); break;
        case 6: moveTextCursor(1); break;
        case 7: commitKeyboard(); break;  // in the share form's chain: on to the next field
        case 8:
            smbChain_ = false;
            cancelKeyboard();
            break;
        case 9:  // "Done" pill: finish here, back to the share form
            smbChain_ = false;
            commitKeyboard();
            break;
        default: break;
    }
}

// ---------------------------------------------------------------------------
// Dock transport (video engine or a browser screen's page video)
// ---------------------------------------------------------------------------
bool App::curPaused() {
    if (cur().musicNetworkPaused) return true;
    if (cur().picture) return false;  // (the slideshow's own state: cur().show.playing())
    if (cur().web) {
        const BrowserHost::Media& m = webHosts_[selectedScreen_].media();
        return m.present && m.paused;
    }
#ifdef PIXELVR_HAVE_MEDIA
    return cur().engine.paused();
#else
    return false;
#endif
}

double App::curPosition() {
    if (cur().musicNetworkPaused) return 0.0;
    if (cur().picture) {  // a slideshow clip with a known length has the timeline
#ifdef PIXELVR_HAVE_MEDIA
        if (const MediaEngine* e = clipTimelineEngine(selectedScreen_)) return e->position();
#endif
        return 0.0;
    }
    if (cur().web) return webHosts_[selectedScreen_].media().position;
#ifdef PIXELVR_HAVE_MEDIA
    return cur().engine.position();
#else
    return 0.0;
#endif
}

double App::curDuration() {
    if (cur().musicNetworkPaused) return 0.0;
    if (cur().picture) {  // no timeline, except for a slideshow clip with a known length
#ifdef PIXELVR_HAVE_MEDIA
        if (const MediaEngine* e = clipTimelineEngine(selectedScreen_)) return e->duration();
#endif
        return 0.0;
    }
    if (cur().web) {
        const BrowserHost::Media& m = webHosts_[selectedScreen_].media();
        if (!m.present) return 0.0;
        if (m.live) return (m.seekEnd - m.seekStart > 30.0) ? m.seekEnd : 0.0;  // live edge at the end
        return m.duration;
    }
#ifdef PIXELVR_HAVE_MEDIA
    return cur().engine.duration();
#else
    return 0.0;
#endif
}

double App::curTimelineStart() {
    if (cur().web) {
        const BrowserHost::Media& m = webHosts_[selectedScreen_].media();
        return (m.present && m.live) ? m.seekStart : 0.0;
    }
    return 0.0;
}

int App::curLive() {
    if (!cur().web) return 0;
    const BrowserHost::Media& m = webHosts_[selectedScreen_].media();
    if (!m.present || !m.live) return 0;
    // Like YouTube: "behind" once more than a few seconds from the edge.
    return (m.seekEnd <= m.seekStart || m.seekEnd - m.position < 15.0) ? 2 : 1;
}

void App::curTogglePause() {
#ifdef PIXELVR_HAVE_MEDIA
    if (cur().musicNetworkPaused && !cur().queue.empty()) {
        {
            std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
            cur().musicPausedForHeadset = false;
            cur().musicPausedForVideo = false;
        }
        playQueueTrack(selectedScreen_, cur().queue.current());
        return;
    }
#endif
    if (cur().picture) {  // Play / Pause starts and stops the slideshow
        pictureToggleSlideshow(selectedScreen_);
        return;
    }
    if (cur().web) {
        webHosts_[selectedScreen_].mediaToggle();
        return;
    }
#ifdef PIXELVR_HAVE_MEDIA
    // Stopped because Steam's web helper holds the decoder: Play asks again, without the 60 s silence
    // the automatic ask keeps. Without a Steam holder it behaves as before.
    if (cur().engine.decoderFailed() && !decoderFree_) {
        bool steamHolds = false;
        for (const MediaEngine::DecoderHolder& hd : MediaEngine::decoderHolderList()) steamHolds |= hd.steamHelper;
        if (steamHolds) {
            askFreeDecoder(selectedScreen_, true);
            return;
        }
    }
    frameStepRepeat_.cancel();  // Play ends a held frame step (and the buttons seek again)
    std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
    if (cur().musicScreen) {
        cur().musicPausedForHeadset = false;
        cur().musicPausedForVideo = false;
    }
    cur().engine.togglePause();
#endif
}

// Streaming services run ads as a separate short video; seeking it from our
// timeline breaks the ad player and the film never starts. A kiosk page whose
// current video is under three minutes is left alone.
bool App::webSeekBlocked() const {
    const BrowserHost& host = webHosts_[selectedScreen_];
    const BrowserHost::Media& m = host.media();
    return host.kiosk() && m.present && !m.live && m.duration > 0.0 && m.duration < 180.0 &&
           host.startUrl().find("youtube.com") == std::string::npos;
}

bool App::finishLiveScrub(double target) {
    const int slot = liveScrubSlot_;
    liveScrubSlot_ = -1;
    liveScrub_.end();
#ifdef PIXELVR_HAVE_MEDIA
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) return false;
    ScreenState& sc = screens_[slot];
    if (!sc.engine.scrubbing()) return false;  // (closed or reopened meanwhile: nothing held)
    if (target >= 0.0 && slot != selectedScreen_) target = -1.0;  // (another screen took the gesture)
    sc.engine.endScrub(target);
    return target >= 0.0;
#else
    (void)slot;
    (void)target;
    return false;
#endif
}

void App::curSeek(double t) {
    scrubHoldPos_ = -1.0;  // a newer seek replaces any scrub display hold
    frameStepRepeat_.cancel();  // (and the frame steps still waiting)
    if (cur().picture) {
#ifdef PIXELVR_HAVE_MEDIA
        // A slideshow clip's timeline: one seek on release, into the clip the drag started on (the
        // slide may have changed meanwhile), and never onto its very end (a running slideshow would
        // advance at once).
        MediaEngine* e = clipTimelineEngine(selectedScreen_);
        ScreenState& sc = cur();
        if (e == nullptr || (scrubClipSlot_ == selectedScreen_ && scrubClipSerial_ != sc.picClipSerial)) return;
        // A stale end must not advance after this seek: neither one already reported nor one the decode
        // thread reports before it takes the seek (updatePictures ignores the end until it has).
        if (e->eof()) sc.picClipEofSeen = true;
        sc.picClipSeekPending = 36;  // (~0.5 s: the decode thread takes the seek well before)
        e->seek(clipSeekTarget(t, e->duration()));
#endif
        return;
    }
    if (cur().web) {
        if (!webSeekBlocked()) webHosts_[selectedScreen_].mediaSeek(t);
        return;
    }
#ifdef PIXELVR_HAVE_MEDIA
    cur().engine.seek(t);
#endif
}

void App::curSeekRelative(double d) {
    scrubHoldPos_ = -1.0;  // a newer seek replaces any scrub display hold
    frameStepRepeat_.cancel();
    if (cur().picture) {  // skip buttons, D-pad and stick steps: the previous / next picture
        pictureStep(selectedScreen_, d < 0 ? -1 : 1);
        return;
    }
    if (cur().web) {
        if (!webSeekBlocked()) webHosts_[selectedScreen_].mediaSeekRelative(d);
        return;
    }
#ifdef PIXELVR_HAVE_MEDIA
    cur().engine.seekRelative(d);
#endif
}

#ifdef PIXELVR_HAVE_MEDIA
// Frame-step mode (docs/FRAME_STEP.md): a paused, seekable video file on the selected screen. Never music
// (Previous / Next track), a picture or slideshow clip (previous / next picture), a web page, or a live /
// HLS / DASH stream (the engine's step support needs a seekable file with a video stream).
bool App::frameStepDockActive() {
    if (!frameStepEnabled()) return false;
    ScreenState& sc = cur();
    if (!sc.open || sc.opening || sc.web || sc.picture || sc.musicScreen || isMusicScreen(selectedScreen_) ||
        sc.engine.audioOnly()) {
        return false;
    }
    return sc.engine.frameStepState().available;
}

// The frame buttons' press / hold (FrameStepRepeat): one step per tap, also for taps made while a step runs;
// the other button takes over at once; a hold repeats after 0.4 s at up to 10 steps/s, evenly slower while the
// engine still decodes the pictures it will need.
void App::updateFrameStepHold(const XrInputState& in, std::chrono::steady_clock::time_point nowT, bool dockUp) {
    if (frameStepRepeat_.dir() == 0) return;
    if (!dockUp || frameStepRepeat_.slot() != selectedScreen_ || !frameStepDockActive()) {
        frameStepRepeat_.cancel();
        return;
    }
    MediaEngine& engine = cur().engine;
    using Status = MediaEngine::FrameStepStatus;
    const auto st = engine.frameStepState();
    const FrameStepRepeat::Engine es =
        st.status == Status::Busy ? FrameStepRepeat::Engine::Busy
        : engine.seekPending()    ? FrameStepRepeat::Engine::Seeking
        : (st.status == Status::Failed || st.status == Status::ResumeFailed) ? FrameStepRepeat::Engine::Failed
                                                                             : FrameStepRepeat::Engine::Ready;
    const int want = static_cast<int>(frameStepRepeat_.dir() < 0 ? VulkanRenderer::CtrlButton::SeekBack
                                                                 : VulkanRenderer::CtrlButton::SeekFwd);
    const bool held = in.selectHeld && renderer_.pointerButton() == want;
    const int d = frameStepRepeat_.update(nowT, held, es, std::chrono::milliseconds(std::llround(st.holdIntervalMs)));
    if (d == 0) return;
    engine.setStepDecodeBudget(stepDecodeBudget(selectedScreen_));  // (paces a scan while other screens play)
    if (!(d < 0 ? engine.stepBackward() : engine.stepForward())) {
        frameStepRepeat_.refused();  // (the frame step is not possible here: the plate says so)
        return;
    }
    if (frameStepRepeat_.lastWasRepeat()) {  // a held repeat: a light tick and the button dips, like a held key
        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.006f, 0.0f, 0.25f);
        renderer_.notifyPress();
    }
}

// The dock's frame-step look, once a frame: the seek buttons as frame buttons and the timecode plate.
void App::updateFrameStepDock(std::chrono::steady_clock::time_point nowT) {
    using namespace std::chrono_literals;
    using Status = MediaEngine::FrameStepStatus;
    VulkanRenderer::FrameStepDockView view;
    frameStepMode_ = frameStepDockActive();
    if (frameStepMode_) {
        const auto st = cur().engine.frameStepState();
        const int status = static_cast<int>(st.status);
        const bool busy = st.status == Status::Busy;
        if (busy && !frameStepWasBusy_) frameStepBusySince_ = nowT;
        frameStepWasBusy_ = busy;
        const bool failed = st.status == Status::Failed || st.status == Status::ResumeFailed;
        const bool refused = frameStepRepeat_.takeFailed();
        if (frameStepNoteSlot_ != selectedScreen_) {  // another screen: its old result is no news
            frameStepNoteSlot_ = selectedScreen_;
            frameStepNote_.clear();
        } else if ((failed && status != frameStepLastStatus_) || refused) {
            frameStepNote_ = st.status == Status::ResumeFailed ? "can't resume here" : "can't step";
            frameStepNoteUntil_ = nowT + 2s;
        }
        frameStepLastStatus_ = status;
        view.active = true;
        view.timecode = formatTimecode(st.position);
        // (Counted from the video's first frame: position is the raw stream time, which on MPEG-TS
        // and some MKV / MP4 starts well after 0.)
        view.frameLabel = frameLabel(st.position - cur().engine.videoStartTime(), cur().engine.frameRate());
        if (!frameStepNote_.empty() && nowT < frameStepNoteUntil_) view.note = frameStepNote_;
        view.busy = busy && nowT - frameStepBusySince_ >= 200ms;  // (cheap steps do not flicker)
        view.busyDir = st.direction;
    } else {
        frameStepWasBusy_ = false;
    }
    renderer_.setFrameStepDock(std::move(view));
}
#endif

// ---------------------------------------------------------------------------
// Multi-screen helpers
// ---------------------------------------------------------------------------
bool App::multiScreenEnabled() const {
    return settings_.multiScreen();
}

int App::openScreenCount() const {
    int n = 0;
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) n += slotActive(i) ? 1 : 0;
    return n;
}

int App::freeScreenSlot() const {
    for (int slot = 1; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        if (!slotActive(slot)) return slot;
    }
    return -1;
}

void App::installPlugin(const std::string& file) {
    plugins_.install(file);  // (goes on in the background: updatePlugins() has the result)
    // Under Plugins & Logs (no floating text): a new plugin is listed there, still off.
    browser_.setOpen(false);
    if (!settings_.isOpen() || !settings_.onInstalledPluginPage()) settings_.openPluginsPage();
    else settings_.refresh();
}

void App::updatePlugins() {
    std::vector<PluginScreenSnapshot> snap(VulkanRenderer::kMaxVideoSlots);
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        const ScreenState& sc = screens_[slot];
        PluginScreenSnapshot& s = snap[static_cast<size_t>(slot)];
        if (!sc.open || sc.path.empty()) {
            pluginNamePath_[slot].clear();
            pluginNameReal_[slot].clear();
        }
        s.selected = slot == selectedScreen_;
        s.audio = !sc.muted;
        if (sc.web && !sc.webSuspended) {
            s.kind = PluginScreenSnapshot::Kind::Web;
            continue;
        }
#ifdef PIXELVR_HAVE_MEDIA
        if (!sc.open || sc.path.empty()) continue;
        if (clipEngineOpening(sc)) continue;  // (its open thread owns the engine's fields)
        s.kind = PluginScreenSnapshot::Kind::Video;
        s.path = sc.path;
        const bool plex = sc.webSuspended;
        // Any encrypted file is a vault item, also one outside the vault folder (e.g. in a
        // folder moved out of the vault): plugins see it only with the vault grant.
        const bool encrypted = sc.path.size() > 5 &&
            sc.path.compare(sc.path.size() - 5, 5, vaultcrypto::kExtension) == 0;
        // Encrypted vault file: its real name (stored inside it), so scripts next to it
        // ("8 Mile.funscript") match by name. Read once per load, not every frame.
        if (pluginNamePath_[slot] != sc.path) {
            pluginNamePath_[slot] = sc.path;
            pluginNameReal_[slot] = PluginHost::sanitizePath(formatName(sc.path));
        }
        const std::string& clean = pluginNameReal_[slot];
        const std::string base = clean.substr(clean.find_last_of('/') + 1);
        s.fileName = plex ? (plexFiles_[slot].empty() ? plexTitles_[slot] : plexFiles_[slot]) : base;
        s.title = plex ? plexTitles_[slot] : base.substr(0, base.find_last_of('.'));
        if (plex) s.source = sc.plexService.empty() ? "plex" : sc.plexService;
        else if (sc.path.rfind("smb://", 0) == 0) s.source = "smb";
        else if (sc.path.rfind("sftp://", 0) == 0) s.source = "sftp";
        else if (sc.path.rfind("dav://", 0) == 0 || sc.path.rfind("davs://", 0) == 0) s.source = "webdav";
        else if (sc.path.find("://") != std::string::npos) s.source = "http";
        else s.source = "local";
        s.isPrivate = encrypted || VaultManager::isPrivatePath(sc.path);
        // A picture screen's slideshow clip is on its own engine; the video engine there is idle.
        const MediaEngine& e = (sc.picture && sc.clip.engine() != nullptr) ? *sc.clip.engine() : sc.engine;
        s.duration = e.duration();
        s.position = e.position();
        s.playing = !e.paused() && !e.eof();
        s.ended = e.eof();
        s.scrubbing = (slot == selectedScreen_) && pluginScrubbing_;
        s.content = sc.picture ? (sc.clip.engine() != nullptr ? "clip" : "picture") : e.audioOnly() ? "music" : "video";
        if (!sc.picture) {
            s.seeking = e.seekPending();
            // Sooner than the "Buffering..." text (sc.stalled): devices must not run on beside a still picture.
            s.buffering = s.playing && !s.scrubbing && !sc.opening &&
                          std::chrono::steady_clock::now() - sc.stallSince > pluginStallAfter(e.frameRate());
        }
        s.projection = sc.projection;
        s.stereo = sc.stereo;
#endif
    }
    PluginAppSnapshot app;
    app.focused = xr_.sessionFocused();
    app.worn = xr_.userPresent();
    app.vaultUnlocked = VaultManager::instance().isUnlocked();
    plugins_.update(snap, app);
    renderer_.setTransportHeat(plugins_.heatBins(selectedScreen_, 160));
    renderer_.setHeatStyle(settings_.heatStyle());
    {
        std::string label;
        float value = -1.0f;
        plugins_.gauge(label, value);
        renderer_.setPluginGauge(label, value);
    }
    PluginHost::ControlCommand cmd;
    while (plugins_.takeControl(cmd)) {
#ifdef PIXELVR_HAVE_MEDIA
        if (cmd.screen < 0 || cmd.screen >= VulkanRenderer::kMaxVideoSlots || !screens_[cmd.screen].open || screens_[cmd.screen].picture) continue;
        MediaEngine& e = screens_[cmd.screen].engine;
        if (cmd.action == "play") e.setPaused(false);
        else if (cmd.action == "pause") e.setPaused(true);
        else if (cmd.action == "seek") e.seek(cmd.position);
#endif
    }
    const auto now = std::chrono::steady_clock::now();
    std::string n;
    {
        std::string file, error;
        if (pluginRepo_.takeReady(file, error)) {
            if (error.empty()) {
                installPlugin(file);  // verified download: installs, shows the result under Plugins & Logs
            } else {
                settings_.openPluginsPage();
                settings_.showPluginNotice(error);
            }
        }
    }
    bool ok = false;
    while (plugins_.takeResult(n, ok)) {  // installed, updated, removed
        PIXELVR_LOG_INFO("Plugins: %s", log::shown(n).c_str());
        settings_.showPluginNotice(n);
        if (!(settings_.isOpen() && settings_.onPluginPage())) renderer_.setDockHint(n, 5.0f);
    }
    while (plugins_.takeNotice(n)) {
        // On the plugin pages' status line, and above the control panel (no floating text).
        settings_.showPluginNotice(n);
        if (!(settings_.isOpen() && settings_.onPluginPage())) renderer_.setDockHint(n, 5.0f);
    }
    static std::chrono::steady_clock::time_point nextPageRefresh{};
    if (settings_.isOpen() && settings_.onPluginPage() && now >= nextPageRefresh) {
        nextPageRefresh = now + std::chrono::milliseconds(500);
        settings_.refresh();  // plugin status lines change on their own
    }
}

void App::applyAudioFollow() {
    if (!settings_.audioFollow() || !multiScreenEnabled()) return;
    for (int s = 0; s < VulkanRenderer::kMaxVideoSlots; ++s) screens_[s].muted = (s != selectedScreen_);
}

void App::selectScreen(int slot) {
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) slot = 0;
    if (slot != selectedScreen_) {
        renderer_.clearScrubPreview();
        frameStepRepeat_.cancel();
    }
    selectedScreen_ = slot;
    applyAudioFollow();
    ScreenState& sc = cur();
    // The settings mirror always describes the selected screen, so the HUD,
    // format picker and track lists act on it.
    settings_.setProjectionMode(sc.projection);
    settings_.setStereoMode(sc.stereo);
    settings_.setLensShape(sc.lens);
#ifdef PIXELVR_HAVE_MEDIA
    if (sc.open && !sc.web && !sc.picture && !sc.openAbandoned) {
        std::vector<std::pair<int, std::string>> vlist, alist;
        for (const auto& st : sc.engine.videoStreams()) vlist.emplace_back(st.index, st.label);
        for (const auto& st : sc.engine.audioStreams()) alist.emplace_back(st.index, st.label);
        settings_.setStreams(vlist, alist, sc.engine.currentVideoStream(),
                             sc.engine.currentAudioStream());
    }
#endif
}

void App::applyPictureLayout(int slot, int stereo) {
#ifdef PIXELVR_HAVE_MEDIA
    ScreenState& sc = screens_[slot];
    if (stereo <= 0 || sc.stereo != 0 || sc.projection != 0 || sc.formatByHand) return;
    PIXELVR_LOG_INFO("Format from the picture: stereo %d for %s", stereo,
                     log::shown(VaultManager::forLog(sc.path)).c_str());
    if (slot == 0 && is_vr180_media(formatName(sc.path), sc.engine.width(), sc.engine.height(), stereo)) {
        selectScreen(0);  // (immersive plays alone; an extra screen stays flat)
        applyFormat(2, stereo);
        return;
    }
    sc.stereo = stereo;
    const auto st = static_cast<VulkanRenderer::StereoMode>(stereo);
    if (slot == 0) {
        renderer_.setStereoMode(st);  // the main screen uses the global mode
    } else {
        VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(slot);
        pl.stereo = st;
        renderer_.setScreenPlacement(slot, pl);
    }
    if (slot == selectedScreen_) settings_.setStereoMode(sc.stereo);
    applyLetterbox(slot);  // (top-bottom 3D: no crop; also the arrangement)
#else
    (void)slot;
    (void)stereo;
#endif
}

bool App::applyFormat(int projection, int stereo, const LensShape& lens) {
    if (selectedScreen_ > 0 && projection != 0) return false;  // extra screens are flat
    ScreenState& sc = cur();
#ifdef PIXELVR_HAVE_MEDIA
    // Frame-sequential on / off changes how the file is decoded: re-open it where it was.
    if (sc.open && !sc.web && !sc.picture && (stereo == 3) != sc.engine.frameSequential()) {
        const double pos = sc.engine.position();
        const bool paused = sc.engine.paused();
        sc.projection = projection;
        sc.stereo = stereo;
        sc.lens = lens;
        sc.engine.setFrameSequentialMode(stereo == 3 ? 1 : 0);
        loadMedia(sc.path, selectedScreen_, false, false, true);  // a reload: re-open where it was
        sc.openSeekPos = pos;
        sc.openStartPaused = paused;
        return true;
    }
#endif
    sc.projection = projection;
    sc.stereo = stereo;
    sc.lens = (projection == 2) ? lens : LensShape{};
    settings_.setProjectionMode(projection);
    settings_.setStereoMode(stereo);
    settings_.setLensShape(sc.lens);
    if (selectedScreen_ == 0) {
        renderer_.setProjectionMode(static_cast<VulkanRenderer::ProjectionMode>(projection));
        renderer_.setLensShape(sc.lens);
        renderer_.setStereoMode(rendererStereo(stereo));
#ifdef PIXELVR_HAVE_MEDIA
        if (projection != 0) {  // immersive plays alone
            for (int i = 1; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                if (!screens_[i].open) continue;
                if (screens_[i].picture) screens_[i].clip.setPausedAnyThread(true);  // (a slide's own engine)
                else screens_[i].engine.setPaused(true);
            }
        }
#endif
    } else {
        VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(selectedScreen_);
        pl.stereo = rendererStereo(stereo);
        renderer_.setScreenPlacement(selectedScreen_, pl);
    }
    applyLetterbox(selectedScreen_);  // (top-bottom 3D: no crop; after the projection, which decides whether it counts)
    return true;
}

void App::placeNewScreen(int slot) {
    renderer_.setScreenPlacement(slot, newScreenPlacement(slot));
}

VulkanRenderer::ScreenPlacement App::newScreenPlacement(int slot) const {
    // On the same arc as the open screens, just past the outermost one on its
    // side (screen 2 left, screen 3 right), so it is never hidden behind one.
    const float* pivot = renderer_.screenPivot();
    const float baseYaw = renderer_.screenYaw();
    const float pitch = renderer_.recenterPitch();
    const float dist = renderer_.screenDistance();
    const float curv = renderer_.screenCurvature();
    constexpr float kScale = 0.9f;
    const bool left = (slot == 1);
    float edge = 0.0f;  // outer edge yaw, relative to the view
    bool any = false;
    for (int s = 0; s < VulkanRenderer::kMaxVideoSlots; ++s) {
        if (s == slot || !screens_[s].open) continue;
        const VulkanRenderer::ScreenPlacement& o = renderer_.screenPlacement(s);
        float yaw = baseYaw;
        float scale = 1.0f;
        float c = curv;
        float d = dist;
        if (o.active) {
            yaw = o.yaw;
            scale = o.scale;
            c = o.curvature;
            const float dx = o.center[0] - pivot[0];
            const float dz = o.center[2] - pivot[2];
            d = std::sqrt(dx * dx + dz * dz);
        }
        const ScreenExtent e = screenExtent(screenEyeAspect(s), scale, c);
        const float half = std::atan(e.hx / std::max(d - e.ez, 0.5f));
        const float rel = wrapAngle(yaw - baseYaw);
        const float outer = left ? rel + half : rel - half;
        if (!any || (left ? outer > edge : outer < edge)) edge = outer;
        any = true;
    }
    const ScreenExtent me = screenExtent(screenEyeAspect(slot), kScale, curv);
    const float myHalf = std::atan(me.hx / std::max(dist - me.ez, 0.5f));
    const float gapA = 2.0f * kArrangeGap / dist;
    float rel = 0.0f;
    if (any) rel = left ? edge + gapA + myHalf : edge - gapA - myHalf;
    const float yaw = baseYaw + std::clamp(rel, -2.6f, 2.6f);
    VulkanRenderer::ScreenPlacement pl;
    pl.active = true;
    pl.yaw = yaw;
    pl.pitch = pitch;
    pl.center[0] = pivot[0] - std::sin(yaw) * std::cos(pitch) * dist;
    pl.center[1] = pivot[1] + std::sin(pitch) * dist;
    pl.center[2] = pivot[2] - std::cos(yaw) * std::cos(pitch) * dist;
    pl.scale = kScale;
    pl.curvature = curv;
    pl.stereo = rendererStereo(screens_[slot].stereo);
    return pl;
}

void App::recenterView(const XrInputState& in) {
    const float oldPivot[3] = {renderer_.screenPivot()[0], renderer_.screenPivot()[1],
                               renderer_.screenPivot()[2]};
    const float oldYaw = renderer_.screenYaw();
    renderer_.recenterScreen(in.headPos, in.headForward);
    // Single-screen mode: a screen dragged somewhere by hand comes back in front (its size kept).
    if (!multiScreenEnabled()) {
        VulkanRenderer::ScreenPlacement pl0 = renderer_.screenPlacement(0);
        if (pl0.active) {
            renderer_.setMainScreenScale(pl0.scale);
            pl0.active = false;
            renderer_.setScreenPlacement(0, pl0);
        }
        singleMoved_ = false;
        movingScreen_ = -1;
        return;
    }
    // Carry free-placed screens along: rotate them about the old view pivot by
    // the change in yaw, then move them with the pivot.
    const float* newPivot = renderer_.screenPivot();
    const float dYaw = renderer_.screenYaw() - oldYaw;
    const float c = std::cos(dYaw);
    const float sn = std::sin(dYaw);
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(slot);
        if (!pl.active) continue;
        const float rx = pl.center[0] - oldPivot[0];
        const float ry = pl.center[1] - oldPivot[1];
        const float rz = pl.center[2] - oldPivot[2];
        pl.center[0] = newPivot[0] + rx * c + rz * sn;
        pl.center[1] = newPivot[1] + ry;
        pl.center[2] = newPivot[2] - rx * sn + rz * c;
        pl.yaw += dYaw;
        renderer_.setScreenPlacement(slot, pl);
    }
    if (arrangementActive_) {
        arrangement_.yaw = renderer_.screenYaw();
        arrangement_.pitch = renderer_.recenterPitch();
        applyArrangement(arrangement_);
    }
}

bool App::decoderBudgetAllows(const std::string& path) const {
    // Rough hardware decode budget in pixels per second (~8K30 / 2x 4K60).
    // TODO(M5): calibrate on the Steam Frame and refine per codec.
    constexpr double kBudget = 1.0e9;
    double used = 0.0;
#ifdef PIXELVR_HAVE_MEDIA
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        const ScreenState& sc = screens_[i];
        if (sc.opening && !sc.web) {  // still loading: what its thumbnail says, else 1080p30
            double est = 1920.0 * 1080.0 * 30.0;
#ifdef PIXELVR_HAVE_FREETYPE
            ThumbnailCache::MediaMeta m;
            if (const_cast<ThumbnailCache&>(thumbnailCache_).getMeta(sc.path, m) && m.width > 0) {
                est = static_cast<double>(m.width) * m.height * (m.fps > 0.0 ? m.fps : 30.0);
            }
#endif
            used += est;
            continue;
        }
        if (!sc.open || sc.picture) continue;
        const double fps = sc.engine.frameRate() > 0.0 ? sc.engine.frameRate() : 30.0;
        used += static_cast<double>(sc.engine.width()) * sc.engine.height() * fps;
    }
#endif
    double add = 1920.0 * 1080.0 * 30.0;  // unknown file: assume 1080p30
#ifdef PIXELVR_HAVE_FREETYPE
    ThumbnailCache::MediaMeta meta;
    if (const_cast<ThumbnailCache&>(thumbnailCache_).getMeta(path, meta) && meta.width > 0) {
        add = static_cast<double>(meta.width) * meta.height * (meta.fps > 0.0 ? meta.fps : 30.0);
    }
#else
    (void)path;
#endif
    PIXELVR_LOG_INFO("Decoder budget: %.0f + %.0f of %.0f Mpx/s", used / 1e6, add / 1e6, kBudget / 1e6);
    return used + add <= kBudget;
}

double App::stepDecodeBudget(int slot) const {
    constexpr double kBudget = 1.0e9;  // (decoderBudgetAllows)
    constexpr double kMinBudget = 0.25e9;
    double used = 0.0;
    bool others = false;
#ifdef PIXELVR_HAVE_MEDIA
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        const ScreenState& sc = screens_[i];
        if (i == slot || !sc.open || sc.opening || sc.web || sc.picture || sc.engine.audioOnly() || sc.engine.paused()) continue;
        if (sc.engine.codecName().find("(hw)") == std::string::npos) continue;  // (software: not the Iris core)
        const double fps = sc.engine.frameRate() > 0.0 ? sc.engine.frameRate() : 30.0;
        used += static_cast<double>(sc.engine.width()) * sc.engine.height() * fps;
        others = true;
    }
#else
    (void)slot;
#endif
    return others ? std::max(kMinBudget, kBudget - used) : 0.0;
}

void App::openPlayTargetMenu(const std::string& path) {
    constexpr int kSlots = VulkanRenderer::kMaxVideoSlots;
    pendingPlayPath_ = path;
    actionMenu_.visible = true;
    actionMenu_.page = menupage::ScreenPicker;
    actionMenu_.title = "Play on which screen?";
    actionMenu_.subtitle = std::filesystem::path(path).filename().string();
    // One entry per screen slot ("Replace" = playing now, "Add" = empty, "-" = not offered), then
    // Cancel; the renderer draws them as live preview tiles.
    actionMenu_.options.clear();
    for (int slot = 0; slot < kSlots; ++slot) {
        actionMenu_.options.push_back(slotActive(slot) ? "Replace" : "Add");
    }
    actionMenu_.options.push_back("Cancel");
    actionMenu_.pickerWhere.assign(kSlots, std::string());
    actionMenu_.pickerWhereBrief.assign(kSlots, std::string());
    // A screen with music says what becomes of the music.
    actionMenu_.pickerReplace.assign(kSlots, std::string());
    actionMenu_.pickerReplaceBrief.assign(kSlots, std::string());
    for (int slot = 0; slot < kSlots; ++slot) {
        if (!isMusicScreen(slot)) continue;
        const std::size_t i = static_cast<std::size_t>(slot);
        const std::string n = std::to_string(slot + 1);
        if (opensAsMusic(path)) {
            actionMenu_.pickerReplace[i] = "Replace the music on screen " + n;
            actionMenu_.pickerReplaceBrief[i] = "Replace the music";
        } else if (canMinimizeMusic(slot)) {
            actionMenu_.pickerReplace[i] = "Play on screen " + n + " (the music moves to the side panel)";
            actionMenu_.pickerReplaceBrief[i] = "Music moves to panel";
        } else {
            actionMenu_.pickerReplace[i] = "Replace screen " + n + " (the music stops)";
            actionMenu_.pickerReplaceBrief[i] = "Music stops";
        }
    }
    // The new screen: the first free slot (the same test as the "Add" entries). It is focused first, so
    // A adds a screen and never replaces one by accident; without a free slot the selected screen is.
    int newSlot = -1;
    for (int slot = 0; slot < kSlots && newSlot < 0; ++slot) {
        if (!slotActive(slot)) newSlot = slot;
    }
    actionMenu_.selectedOption = newSlot >= 0 ? newSlot : selectedScreen_;
    actionMenu_.pickerAddBlocked = newSlot >= 0 && !decoderBudgetAllows(path);
    // Show the screens where they are (arranged or freely placed), seen from
    // the view. Only while all of them are reasonably in front: a screen far
    // to the side or behind would squeeze the preview, so the plain row of
    // tiles is used instead.
    constexpr float kMaxYawOff = 1.22f;    // ~70 degrees
    constexpr float kMaxPitchOff = 0.87f;  // ~50 degrees
    const float* pivot = renderer_.screenPivot();
    // (A layout that starts with the new screen is built around the view, as joinArrangement does.)
    const float anchorYaw = arrangementActive_ ? arrangement_.yaw : renderer_.screenYaw();
    const float anchorPitch = arrangementActive_ ? arrangement_.pitch : renderer_.recenterPitch();
    bool spatial = !(screens_[0].open && screens_[0].projection != 0);
    VulkanRenderer::ScreenPlacement pls[kSlots];
    auto mainPose = [&]() {  // the main screen on its recenter-anchored pose
        VulkanRenderer::ScreenPlacement pl;
        const float* fw = renderer_.screenForward();
        const float d = renderer_.screenDistance();
        for (int k = 0; k < 3; ++k) pl.center[k] = pivot[k] + fw[k] * d;
        pl.yaw = renderer_.screenYaw();
        pl.pitch = renderer_.recenterPitch();
        pl.scale = 1.0f;
        pl.curvature = renderer_.screenCurvature();
        pl.stereo = rendererStereo(screens_[0].stereo);
        pl.active = true;
        return pl;
    };
    for (int slot = 0; slot < kSlots && spatial; ++slot) {
        if (!screens_[slot].open && !screens_[slot].opening) continue;  // a loading screen has its place
        VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(slot);
        if (!pl.active) {
            if (slot > 0) continue;  // not placed (should not happen for an open screen)
            pl = mainPose();
        }
        const float dx = pl.center[0] - pivot[0];
        const float dy = pl.center[1] - pivot[1];
        const float dz = pl.center[2] - pivot[2];
        const float len = std::max(std::sqrt(dx * dx + dy * dy + dz * dz), 1e-3f);
        const float yawOff = wrapAngle(std::atan2(-dx, -dz) - anchorYaw);
        const float pitchOff = std::asin(std::clamp(dy / len, -1.0f, 1.0f)) - anchorPitch;
        if (std::fabs(yawOff) > kMaxYawOff || std::fabs(pitchOff) > kMaxPitchOff) spatial = false;
        pls[slot] = pl;
    }
    const screen_join::JoinInput join = joinInput(newSlot);
    screen_join::JoinPlan plan;
    const char* mode = !spatial ? "tiles" : (arrangementActive_ ? "layout" : "free");
    if (spatial && newSlot >= 0) {
        plan = screen_join::planJoin(join);
        if (!plan.layout) {
            // Free placement (a screen was moved out of the layout): every free slot where a new screen
            // would open (screen 2 left of the others, screen 3 right, the main screen in front). A slot
            // that still has its own place (a minimized music screen) opens there (loadMedia, openPicture
            // and loadWeb keep an active placement), so its tile and caption show that place.
            const auto spotOf = [&](int slot, const VulkanRenderer::ScreenPlacement& pl) {
                const float dx = pl.center[0] - pivot[0];
                const float dy = pl.center[1] - pivot[1];
                const float dz = pl.center[2] - pivot[2];
                const float len = std::max(std::sqrt(dx * dx + dy * dy + dz * dz), 1e-3f);
                screen_join::Spot s;
                s.slot = slot;
                s.x = -wrapAngle(std::atan2(-dx, -dz) - anchorYaw);  // (yaw grows to the left)
                s.y = std::asin(std::clamp(dy / len, -1.0f, 1.0f)) - anchorPitch;
                return s;
            };
            for (int slot = 0; slot < kSlots; ++slot) {
                if (slotActive(slot)) continue;
                const bool ownPlace = slot > 0 && renderer_.screenPlacement(slot).active;
                pls[slot] = slot == 0 ? (renderer_.screenPlacement(0).active ? renderer_.screenPlacement(0) : mainPose())
                            : ownPlace ? renderer_.screenPlacement(slot)
                                       : newScreenPlacement(slot);
                screen_join::Where w;
                if (ownPlace) {
                    std::vector<screen_join::Spot> others;
                    for (int s : join.busyLeftToRight) {
                        if (s != slot && pls[s].active) others.push_back(spotOf(s, pls[s]));
                    }
                    w = screen_join::describeFreeAt(spotOf(slot, pls[slot]), others);
                } else {
                    w = screen_join::describeFree(slot, join.busyLeftToRight);
                }
                actionMenu_.pickerWhere[static_cast<std::size_t>(slot)] = w.full;
                actionMenu_.pickerWhereBrief[static_cast<std::size_t>(slot)] = w.brief;
            }
        } else {
            // A layout (in use, or starting with this screen): every screen where it will sit once the
            // new one is added (nothing moves under the laser), the new one in the spot it joins. The
            // other free slots are not offered, so the preview always matches the result.
            mode = arrangementActive_ ? "layout" : "new layout";
            VulkanRenderer::ScreenPlacement live[kSlots];
            for (int slot = 0; slot < kSlots; ++slot) live[slot] = pls[slot];
            computeArrangement(plannedArrangement(plan), pls);
            for (int slot = 0; slot < kSlots; ++slot) {
                // (A screen on show outside the layout stays where it is.)
                if (!pls[slot].active && slotActive(slot)) pls[slot] = live[slot];
                if (slot != newSlot && !slotActive(slot)) actionMenu_.options[static_cast<std::size_t>(slot)] = "-";
            }
            const screen_join::Where w = screen_join::describe(plan, newSlot);
            actionMenu_.pickerWhere[static_cast<std::size_t>(newSlot)] = w.full;
            actionMenu_.pickerWhereBrief[static_cast<std::size_t>(newSlot)] = w.brief;
        }
        // Every offered "Add" must have its tile: otherwise the plain row of tiles (never a card beside
        // the preview again).
        for (int slot = 0; slot < kSlots && spatial; ++slot) {
            const VulkanRenderer::ScreenPlacement& pl = pls[slot];
            if (actionMenu_.options[static_cast<std::size_t>(slot)] != "Add") continue;
            if (!pl.active || !std::isfinite(pl.center[0]) || !std::isfinite(pl.center[1]) ||
                !std::isfinite(pl.center[2]) || !(pl.scale > 0.0f)) {
                PIXELVR_LOG_WARN("Screen picker: new screen %d has no place in the preview; row of tiles", slot + 1);
                spatial = false;
                mode = "tiles";
                for (int s = 0; s < kSlots; ++s) {
                    if (!slotActive(s)) actionMenu_.options[static_cast<std::size_t>(s)] = "Add";
                }
            }
        }
    }
    {
        // What the picker shows (no names): which state led to it, for a report from the headset.
        auto list = [](const std::vector<int>& v) {
            std::string out = "{";
            for (std::size_t i = 0; i < v.size(); ++i) out += (i ? "," : "") + std::to_string(v[i] + 1);
            return out + "}";
        };
        const auto at = std::find(plan.order.begin(), plan.order.end(), newSlot);
        const int pos = at != plan.order.end() ? static_cast<int>(at - plan.order.begin()) : -1;
        PIXELVR_LOG_INFO("Screen picker: %s, open %s, layout %s (preset %d), new screen %d at position %d of %s, stale %s%s",
                         mode, list(join.busyLeftToRight).c_str(), list(arrangement_.order).c_str(),
                         static_cast<int>(arrangement_.preset), newSlot + 1, pos, list(plan.order).c_str(),
                         list(plan.pruned).c_str(), actionMenu_.pickerAddBlocked ? ", no decoder capacity" : "");
    }
    if (spatial) {
        const bool snap = arrangementActive_ ? arrangement_.snap : (plan.layout && arrangement_.snap);
        renderer_.setArrangePreview(pls, pivot, anchorYaw, anchorPitch, -1, snap);
    }
    renderer_.setPickerSpatial(spatial);
}

bool App::looksImmersive(const std::string& path) {
    const std::string fmtName = formatName(path);
    if (isPictureFile(fmtName) || isAudioFile(fmtName) || hasExtension(fmtName, {".m3u", ".pls"})) return false;
    // What is known before opening: a format picked by hand, the name, then
    // the thumbnail worker's probe (metadata or picture size).
    if (!VaultManager::isPrivatePath(path)) {
        const PlaybackMemory::Entry* rem = playbackMemory_.find(path, PlaybackMemory::fingerprintOf(path));
        if (rem != nullptr && rem->projection >= 0) return rem->projection != 0;
    }
    VulkanRenderer::ProjectionMode p = VulkanRenderer::ProjectionMode::Flat;
    VulkanRenderer::StereoMode st = VulkanRenderer::StereoMode::Mono;
    bool fromName = false;
    const std::string name = formatName(path);  // an encrypted file's real name, never the random one
    LensShape lens;
    detect_format(name, p, st, fromName, lens);
    if (p != VulkanRenderer::ProjectionMode::Flat) return true;
#ifdef PIXELVR_HAVE_FREETYPE
    ThumbnailCache::MediaMeta tm;
    if (thumbnailCache_.getMeta(path, tm)) {
        if (tm.projectionHint > 0) return true;
        if (tm.height > 0 && is_vr180_media(name, tm.width, tm.height, tm.stereoHint)) return true;
    }
#endif
    return false;
}

void App::playFromBrowser(const std::string& path) {
    clearPendingMusicSource();  // (a start from the Music tab that never got a screen: this is a new one)
    if (refuseUnfinishedDownload(path)) {  // (before a screen picker or VR question)
        clearPendingPlayFolder();    // (refused: no playlist is waiting for this file)
        return;
    }
#ifdef PIXELVR_HAVE_MEDIA
    // A playlist still being read for the side panel gives way to anything else the user opens: when
    // its read ends it must not start the music and close the dialogs / hub of this newer open.
    if (panelPlaylistOpen_ && panelPlaylistOpen_->path != path) {
        panelPlaylistOpen_->playlist->cancelled.store(true, std::memory_order_release);
        panelPlaylistOpen_.reset();
    }
#endif
    if (path != pendingPlayFolderPath_) {
        // A file opened on its own is not part of a "Play Folder" playlist. The playlist of the screen
        // it opens on ends there (loadMedia, folder_media.hpp); the other screens keep theirs.
        clearPendingPlayFolder();
        // A Play Folder still looking into folders gives way too: it must not replace this file when done.
        if (folderPlayJob_) {
            folderPlayJob_->cancelled.store(true);
            folderPlayJob_.reset();
        }
    }
    // Music opens as background music with the side panel popped out (stage S3, owner decision D1): no
    // screen picker, no screen touched. (Vault music, and music while a music screen plays, go on here
    // or onto that screen.)
    if (openMusicRouted(path)) return;
    playOnScreenFromBrowser(path);
}

void App::playOnScreenFromBrowser(const std::string& path) {
    // With several screens available and something already playing, ask where.
    // While a 180/360 video plays it is alone, so a new file replaces it.
    const bool immersiveMain = screens_[0].open && screens_[0].projection != 0;
    if (immersiveMain) {
#ifdef PIXELVR_HAVE_MEDIA
        loadMedia(path, 0);
#endif
#ifdef PIXELVR_HAVE_FREETYPE
        if (!lastLoadFailed_) browser_.setOpen(false);
#endif
        return;
    }
    if (multiScreenEnabled() && openScreenCount() > 0 && looksImmersive(path)) {
        // 180/360 plays alone, so there is no screen to pick: say what happens.
        pendingPlayPath_ = path;
        actionMenu_.visible = true;
        actionMenu_.page = menupage::VrQuestion;
        actionMenu_.title = "Play the VR video?";
        actionMenu_.subtitle = vrQuestionText();
        actionMenu_.options = {"Play", "Cancel"};
        actionMenu_.selectedOption = 0;
        return;
    }
    if (multiScreenEnabled() && openScreenCount() > 0) {
        openPlayTargetMenu(path);
        return;
    }
#ifdef PIXELVR_HAVE_MEDIA
    loadMedia(path);
#endif
#ifdef PIXELVR_HAVE_FREETYPE
    if (!lastLoadFailed_) browser_.setOpen(false);
#endif
}

void App::ensureScreenPlacement(int slot) {
    VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(slot);
    if (pl.active) return;
    if (slot > 0) {
        placeNewScreen(slot);
        return;
    }
    // Main screen: take over its recenter-anchored pose.
    const float* pv = renderer_.screenPivot();
    const float* fw = renderer_.screenForward();
    const float d = renderer_.screenDistance();
    for (int k = 0; k < 3; ++k) pl.center[k] = pv[k] + fw[k] * d;
    pl.yaw = renderer_.screenYaw();
    pl.pitch = renderer_.recenterPitch();
    pl.scale = renderer_.mainScreenScale();  // (the size it has, e.g. from bumper + stick)
    pl.curvature = renderer_.screenCurvature();
    pl.stereo = rendererStereo(screens_[slot].stereo);
    pl.active = true;
    renderer_.setScreenPlacement(slot, pl);
}

void App::startGrabbingScreen(int slot, const XrInputState& in) {
    grabStartPlacement_ = renderer_.screenPlacement(slot);
    ensureScreenPlacement(slot);
    const VulkanRenderer::ScreenPlacement& pl = renderer_.screenPlacement(slot);
    const int hand = renderer_.pointerHand() == 0 ? 0 : 1;
    const float* hit = renderer_.pointerScreenHit();
    const float* origin = in.controllers[hand].position;
    const float dx = hit[0] - origin[0];
    const float dy = hit[1] - origin[1];
    const float dz = hit[2] - origin[2];
    // Keep the grabbed point under the laser: remember its distance along the
    // ray and the screen centre's offset from it.
    // (Up to 16 m: a cinema-size screen 10 m away is hit further off than that at its edges.)
    movingDistance_ = std::clamp(std::sqrt(dx * dx + dy * dy + dz * dz), 0.8f, 16.0f);
    for (int k = 0; k < 3; ++k) {
        grabOffset_[k] = pl.center[k] - hit[k];
        grabStart_[k] = pl.center[k];
    }
    grabStartScale_ = pl.scale;
    movingScreen_ = slot;
}

void App::applyLetterbox(int slot) {
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) return;
    ScreenState& sc = screens_[slot];
    // Top-bottom 3D has bars inside each half: the whole-frame measurement does not fit it.
    const float lb = (settings_.removeBlackBars() && sc.open && sc.stereo != 2) ? sc.letterbox : 0.0f;
    renderer_.setLetterbox(slot, lb);
    if (lb > 0.0f) PIXELVR_LOG_INFO("Letterbox: screen %d leaves out %.1f %% top and bottom", slot + 1, lb * 100.0f);
    fitScreenToPicture(slot);
}

float App::screenEyeAspect(int slot) const {
    float aspect = 16.0f / 9.0f;
#ifdef PIXELVR_HAVE_MEDIA
    const ScreenState& sc = screens_[slot];
    if (sc.picture) return renderer_.pictureAspect(slot);  // the picture's own shape
    if (sc.open && sc.engine.width() > 0 && sc.engine.height() > 0) {
        aspect = sc.engine.pixelAspect() * static_cast<float>(sc.engine.width()) /
                 static_cast<float>(sc.engine.height());
        if ((sc.stereo == 1 || sc.stereo == 3) && aspect >= 2.6f) aspect *= 0.5f;  // full SBS (FS3D arrives as full SBS)
        else if (sc.stereo == 2 && aspect <= 1.2f) aspect *= 2.0f;  // full TB
        aspect /= std::max(0.4f, 1.0f - 2.0f * renderer_.letterboxFor(slot));  // black bars left out
    }
#else
    (void)slot;
#endif
    return aspect;
}

void App::computeArrangement(const Arrangement& a,
                             VulkanRenderer::ScreenPlacement out[VulkanRenderer::kMaxVideoSlots]) const {
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) out[slot] = {};
    const int n = static_cast<int>(a.order.size());
    if (n == 0) return;
    ArrangePreset preset = a.preset;
    if (preset == ArrangePreset::TwoBelowOneAbove && n != 3) preset = ArrangePreset::SideBySide;

    // Rows of positions (top row first, each left to right) and base sizes.
    std::vector<std::vector<int>> rows;
    std::vector<screen_join::ScreenFit> fit(static_cast<std::size_t>(n));
    int anchorPos = -1;  // position centred on the view (else the middle of its row)
    switch (preset) {
        case ArrangePreset::SideBySide: {
            rows.emplace_back();
            for (int i = 0; i < n; ++i) rows.back().push_back(i);
            std::fill(fit.begin(), fit.end(), n >= 3 ? screen_join::kFitThreeBeside : screen_join::kFitTwoBeside);
            // The middle screen sits dead centre (in line with the controls);
            // wider or narrower side screens extend outward from it.
            if (n == 3) anchorPos = 1;
            break;
        }
        case ArrangePreset::Stacked:
            for (int i = 0; i < n; ++i) rows.push_back({i});
            std::fill(fit.begin(), fit.end(), n >= 3 ? screen_join::kFitThreeStacked : screen_join::kFitTwoStacked);
            break;
        case ArrangePreset::TwoBelowOneAbove:
            rows = {{0}, {1, 2}};
            std::fill(fit.begin(), fit.end(), screen_join::kFitTwoBelowOneAbove);
            break;
        case ArrangePreset::Cinema:
            // Main screen (position 0) big in front, the others smaller beside it.
            if (n >= 3) rows = {{1, 0, 2}};
            else if (n == 2) rows = {{1, 0}};
            else rows = {{0}};
            std::fill(fit.begin(), fit.end(), screen_join::kFitCinemaSide);
            fit[0] = screen_join::kFitCinemaMain;
            anchorPos = 0;
            break;
    }

    std::vector<float> scale(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        scale[i] = screen_join::fitScale(fit[i], screenEyeAspect(a.order[static_cast<std::size_t>(i)]));
    }
    if (n == 1) scale[0] = std::min(a.aloneScale, 4.0f / a.scale);  // (by hand: as big as a single screen gets)

    const float gap = a.snap ? 0.0f : kArrangeGap;
    std::vector<ScreenExtent> ext(static_cast<std::size_t>(n));
    std::vector<float> curv(static_cast<std::size_t>(n));
    // Browser screens are taller than video screens of the same width (the
    // page plus its toolbar); rows must make room for that.
    std::vector<float> hFactor(static_cast<std::size_t>(n), 1.0f);
    for (int i = 0; i < n; ++i) {
        const int slot = a.order[static_cast<std::size_t>(i)];
        curv[i] = a.curvature;
        hFactor[i] = renderer_.webScreenHeightFactor(slot);
        ext[i] = screenExtent(screenEyeAspect(slot), scale[i] * a.scale, curv[i]);
        ext[i].hy *= hFactor[i];
    }
    // Curved screens on a curved wall form one big curve: each screen bends
    // with the wall's radius (a.dist, centred on the viewer) instead of its own.
    const bool wallCurve = !a.flat && a.curvature > 0.005f && n > 1;
    std::vector<float> arcHalf(static_cast<std::size_t>(n), 0.0f);
    if (wallCurve) {
        for (int i = 0; i < n; ++i) {
            const float aspect = screenEyeAspect(a.order[static_cast<std::size_t>(i)]);
            arcHalf[i] = screenExtent(aspect, scale[i] * a.scale, 0.0f).hx;  // half the arc length
            curv[i] = std::min(1.0f, 2.0f * arcHalf[i] / (1.75f * a.dist));
            ext[i] = screenExtent(aspect, scale[i] * a.scale, curv[i]);
            ext[i].hy *= hFactor[i];
        }
    }
    // A slideshow's progress bar is right under its picture: the row below starts under the bar.
    std::vector<float> below(static_cast<std::size_t>(n), 0.0f);
    for (std::size_t r = 0; r + 1 < rows.size(); ++r) {
        for (int i : rows[r]) {
            if (!wantsProgressBarRoom(a.order[static_cast<std::size_t>(i)])) continue;
            below[i] = VulkanRenderer::kProgressBarRoom * scale[i] * a.scale;
            ext[i].hy += 0.5f * below[i];
        }
    }
    std::vector<float> rowHalf(rows.size(), 0.0f);
    for (std::size_t r = 0; r < rows.size(); ++r) {
        for (int i : rows[r]) rowHalf[r] = std::max(rowHalf[r], ext[i].hy);
    }
    // What a screen shows may change its shape at any time (a slideshow), and that must not move the others:
    // two screens beside each other meet at the middle of the view and grow outward from there, and how near
    // the edges of a row are comes from the row's usual 16:9 size, not from what its screens show just now.
    auto rowEdge = [&](const std::vector<int>& row) {
        if (row.size() == 1) return ext[row[0]];
        ScreenExtent widest;
        for (int i : row) {
            const float usual = screen_join::fitScale(fit[i], 16.0f / 9.0f) * a.scale;
            const ScreenExtent e = screenExtent(16.0f / 9.0f, usual, a.curvature);
            if (e.hx > widest.hx) widest = e;
        }
        return widest;
    };
    // The same up and down: two rows meet at eye level, of three the middle one stays there.
    const float top = rows.size() == 1   ? rowHalf[0]
                      : rows.size() == 2 ? 2.0f * rowHalf[0] + 0.5f * gap
                                         : 2.0f * rowHalf[0] + gap + rowHalf[1];
    // A screen lower than its row (a kiosk page beside a browser with its toolbar) sits against the
    // neighbouring row instead of in the middle of its own, so no gap opens between the rows: rows
    // below the first one line up at their top edge, the first row (when more follow) at its bottom.
    auto rowShift = [&](std::size_t r, int i) {
        if (rows.size() < 2) return 0.0f;
        const float slack = rowHalf[r] - ext[i].hy;
        return (r == 0 ? -slack : slack) + 0.5f * below[i];  // (the picture is above its bar)
    };
    const float* pivot = renderer_.screenPivot();
    auto put = [&](int pos, const float c[3], float yaw, float pitch, float roll = 0.0f) {
        const int slot = a.order[static_cast<std::size_t>(pos)];
        VulkanRenderer::ScreenPlacement& pl = out[slot];
        pl.active = true;
        for (int k = 0; k < 3; ++k) pl.center[k] = c[k];
        pl.yaw = yaw;
        pl.pitch = pitch;
        pl.roll = roll;
        pl.scale = scale[pos] * a.scale;
        pl.curvature = curv[pos];
        pl.stereo = rendererStereo(screens_[slot].stereo);
    };

    if (!a.flat) {
        // Curved wall: a cylinder around the viewer. Within a row each screen
        // turns to face the viewer and neighbours sit exactly the angle apart
        // their edges subtend (snapped edges touch); rows stack straight up.
        // The wall is laid out level and then tilted by a.pitch as one piece,
        // so neighbours stay edge to edge when it sits above or below the eyes
        // (tilting each screen on its own would splay them apart).
        const float sp = 0.0f;
        const float cp = 1.0f;
        const float tsp = std::sin(a.pitch);
        const float tcp = std::cos(a.pitch);
        float y = top;
        for (std::size_t r = 0; r < rows.size(); ++r) {
            const float rowY = y - rowHalf[r];
            y -= 2.0f * rowHalf[r] + gap;
            const std::vector<int>& row = rows[r];
            // Horizontal distance of the side-edge midpoints from the viewer: a
            // 16:9 screen sits at a.dist, narrower ones move back (wider ones come
            // forward) so all edges are equally far out and meet.
            const ScreenExtent edge = rowEdge(row);
            const float bz = std::max((a.dist - edge.ez) * cp - rowY * sp, 0.3f);
            const float edgeR2 = bz * bz + edge.hx * edge.hx;
            std::vector<float> di(row.size()), yawRel(row.size());
            const float gapY = wallCurve ? gap / a.dist : gap / bz;
            float yaw = 0.0f;
            float ref = 0.0f;
            for (std::size_t k = 0; k < row.size(); ++k) {
                const ScreenExtent& e = ext[row[k]];
                float half = 0.0f;
                if (wallCurve) {
                    // On the wall's cylinder: arc length / radius.
                    di[k] = a.dist;
                    half = arcHalf[row[k]] / a.dist;
                } else {
                    const float depth = std::sqrt(std::max(edgeR2 - e.hx * e.hx, 0.09f));
                    di[k] = e.ez + (depth + rowY * sp) / cp;
                    half = std::atan(e.hx / depth);
                }
                yawRel[k] = yaw - half;  // positive yaw = left, so walk toward negative
                yaw -= 2.0f * half + gapY;
                if (row[k] == anchorPos || row.size() == 1) ref = yawRel[k];
                else if (row.size() == 2 && k == 0 && row[1] != anchorPos) ref = yaw + 0.5f * gapY;  // where the two meet
            }
            for (std::size_t k = 0; k < row.size(); ++k) {
                // Pose = Ry(a.yaw) * Rx(a.pitch) * Ry(phi): turned phi around the
                // level wall, then the whole wall tilted and turned.
                const float phi = yawRel[k] - ref;
                const float sf = std::sin(phi), cf = std::cos(phi);
                const float sa = std::sin(a.yaw), ca = std::cos(a.yaw);
                auto toWorld = [&](float x, float y, float z, float o[3]) {
                    const float x1 = x * cf + z * sf, z1 = -x * sf + z * cf;   // Ry(phi)
                    const float y2 = y * tcp - z1 * tsp, z2 = y * tsp + z1 * tcp;  // Rx(pitch)
                    o[0] = x1 * ca + z2 * sa;                                    // Ry(a.yaw)
                    o[1] = y2;
                    o[2] = -x1 * sa + z2 * ca;
                };
                float lc[3], ex[3], ey[3], ez[3];
                toWorld(0.0f, rowY + rowShift(r, row[k]), -di[k], lc);
                toWorld(1.0f, 0.0f, 0.0f, ex);
                toWorld(0.0f, 1.0f, 0.0f, ey);
                toWorld(0.0f, 0.0f, 1.0f, ez);
                const float c[3] = {pivot[0] + lc[0], pivot[1] + lc[1], pivot[2] + lc[2]};
                // Back to yaw / pitch / roll (Ry * Rx * Rz): the screen normal
                // gives yaw and pitch, the right and up axes give the roll.
                const float yw = std::atan2(ez[0], ez[2]);
                const float pt = std::asin(std::clamp(-ez[1], -1.0f, 1.0f));
                const float rl = std::atan2(ex[1], ey[1]);
                put(row[k], c, yw, pt, rl);
            }
        }
    } else {
        // Flat wall: one plane facing the viewer, all screens turned alike.
        const float cy = std::cos(a.yaw), sy = std::sin(a.yaw);
        const float cp = std::cos(a.pitch), sp = std::sin(a.pitch);
        const float f[3] = {-sy * cp, sp, -cy * cp};
        const float rt[3] = {cy, 0.0f, -sy};
        const float up[3] = {rt[1] * f[2] - rt[2] * f[1], rt[2] * f[0] - rt[0] * f[2],
                             rt[0] * f[1] - rt[1] * f[0]};
        float y = top;
        for (std::size_t r = 0; r < rows.size(); ++r) {
            const float rowY = y - rowHalf[r];
            y -= 2.0f * rowHalf[r] + gap;
            const std::vector<int>& row = rows[r];
            const ScreenExtent edge = rowEdge(row);
            std::vector<float> xs(row.size());
            float x = 0.0f;
            float ref = 0.0f;
            for (std::size_t k = 0; k < row.size(); ++k) {
                xs[k] = x + ext[row[k]].hx;
                x += 2.0f * ext[row[k]].hx + gap;
                if (row[k] == anchorPos || row.size() == 1) ref = xs[k];
                else if (row.size() == 2 && k == 0 && row[1] != anchorPos) ref = x - 0.5f * gap;  // where the two meet
            }
            for (std::size_t k = 0; k < row.size(); ++k) {
                // Curved screens: the side edges of neighbours are equally near the viewer.
                const float toward = edge.ez - ext[row[k]].ez;
                const float lx = xs[k] - ref;
                float c[3];
                for (int j = 0; j < 3; ++j) {
                    c[j] = pivot[j] + f[j] * (a.dist - toward) + rt[j] * lx + up[j] * (rowY + rowShift(r, row[k]));
                }
                put(row[k], c, a.yaw, a.pitch);
            }
        }
    }
}

void App::askFreeDecoder(int slot, bool refused) {
#ifdef PIXELVR_HAVE_MEDIA
    const std::string path = screens_[slot].path;
    decoderFreeAskedPath_ = path;
    decoderFreeAskedAt_ = std::chrono::steady_clock::now();
    PIXELVR_LOG_INFO("Decoder question on screen %d: %s", slot + 1,
                     refused ? "the video cannot play until the decoder is free" : "the video would stutter");
    askConfirm("Free the Video Decoder?",
               refused
                   ? "A video in Steam's menu holds the headset's video decoder, so this one cannot play "
                     "until the decoder is free. Freeing it restarts Steam's web helper (Steam redraws its window)."
                   : "A video in Steam's menu holds the headset's video decoder, so this one would stutter. "
                     "Freeing it restarts Steam's web helper (Steam redraws its window).",
               "Free Decoder",
               [this, slot, path] {
                   PIXELVR_LOG_INFO("Decoder question on screen %d answered: free the decoder", slot + 1);
                   if (decoderFree_) {
                       // (One free at a time: a question restored from under another one can be
                       // answered while the first free is still running.)
                       PIXELVR_LOG_INFO("Decoder question on screen %d: a free is already running", slot + 1);
                       return;
                   }
                   auto state = std::make_shared<std::atomic<int>>(0);
                   decoderFree_ = DecoderFree{state, slot, path};
                   std::thread([state] { state->store(MediaEngine::freeDecoderFromSteam() ? 1 : 2); }).detach();
                   showNotice("Freeing the video decoder...");
               },
               refused ? "Not Now" : "Play Anyway",
               [slot] {
                   // (Also when the dialog goes away unseen: never end the helper without the yes.)
                   PIXELVR_LOG_INFO("Decoder question on screen %d answered: not now", slot + 1);
               });
#else
    (void)slot;
    (void)refused;
#endif
}

// The background "Free Decoder" finished: reopen the video where it was (now on the hardware).
void App::pollDecoderFree() {
#ifdef PIXELVR_HAVE_MEDIA
    if (!decoderFree_) return;
    const int st = decoderFree_->state->load();
    if (st == 0) return;
    const DecoderFree job = *decoderFree_;
    decoderFree_.reset();
    if (st != 1) {
        PIXELVR_LOG_WARN("Video decoder could not be freed (screen %d)", job.slot + 1);
        showNotice("The video decoder couldn't be freed. Restart SteamVR to free it", true);
        return;
    }
    ScreenState& sc = screens_[job.slot];
    if (!sc.open || sc.web || sc.picture || sc.path != job.path) {
        showNotice("Video decoder freed");  // that video was closed meanwhile: the next one gets it
        return;
    }
    const double pos = sc.engine.position();
    const bool paused = sc.engine.paused();
    decoderFreeAskedAt_ = std::chrono::steady_clock::now();  // a refusal again right away: no second dialog
    PIXELVR_LOG_INFO("Video decoder freed, reopening screen %d", job.slot + 1);
    loadMedia(job.path, job.slot, false, false, true);  // a reload of the playing file, not a new open
    screens_[job.slot].openSeekPos = pos;
    screens_[job.slot].openStartPaused = paused;
    showNotice("Video decoder freed: playing with the hardware decoder");
#endif
}

void App::askConfirm(const std::string& title, const std::string& text, const std::string& yesLabel,
                     std::function<void()> onYes, const std::string& noLabel, std::function<void()> onNo) {
    // Stacking over an open question saves that question's whole state with the parent (pushMenuParent),
    // so going back restores it; a question that replaces a dialog has nothing to save.
    const bool overConfirm = actionMenu_.visible && actionMenu_.page == menupage::Confirm;
    if (actionMenu_.visible) pushMenuParent(menupage::Confirm);  // Cancel / B go back to that dialog
    else menuStack_.clear();
    confirmYes_ = std::move(onYes);
    confirmNo_ = std::move(onNo);
    confirmShownSerial_ = inputFrameSerial_;  // (not answered by a press this same frame still delivers)
    confirmFolderDl_ = false;
#ifdef PIXELVR_HAVE_FREETYPE
    // Stacked over a network delete question, its folder check keeps running under this one (the flag
    // travels with the saved parent); a question that replaces it stops the check.
    if (confirmNetDelete_ && !overConfirm) browser_.cancelDeleteCheck();
#endif
    confirmNetDelete_ = false;
    confirmShareDelete_ = false;
    confirmEditorDelete_ = false;
    actionMenu_.visible = true;
    actionMenu_.page = menupage::Confirm;
    actionMenu_.title = title;
    actionMenu_.subtitle = text;
    actionMenu_.options.clear();
    actionMenu_.options.push_back(yesLabel);
    actionMenu_.options.push_back(noLabel);
    actionMenu_.selectedOption = 1;  // a stray press cancels
}

void App::askChoice(const std::string& title, const std::string& text, std::vector<std::string> options,
                    int focused, std::function<void(int)> onPicked) {
    // Like askConfirm, but three or more answers as a plain list (Keep / Delete / Cancel). B, the X
    // and the dialog going away all count as Cancel (-1); `focused` is highlighted at once.
    if (actionMenu_.visible) pushMenuParent(menupage::Choice);  // Cancel / B go back to that dialog
    else menuStack_.clear();
    choicePicked_ = std::move(onPicked);
    choiceShownSerial_ = inputFrameSerial_;  // (not answered by a press this same frame still delivers)
    confirmYes_ = nullptr;
    confirmNo_ = nullptr;
    confirmFolderDl_ = false;
    confirmNetDelete_ = false;
    confirmShareDelete_ = false;
    confirmEditorDelete_ = false;
    actionMenu_.visible = true;
    actionMenu_.page = menupage::Choice;
    actionMenu_.title = title;
    actionMenu_.subtitle = text;
    actionMenu_.options = std::move(options);
    actionMenu_.optionKinds.clear();
    actionMenu_.editingRow = -1;
    actionMenu_.selectedOption = std::clamp(focused, 0, static_cast<int>(actionMenu_.options.size()) - 1);
    actionMenu_.footer = buttonName(InputAction::Back) + ": Cancel";
}

void App::cancelChoice() {
    std::function<void(int)> picked = std::move(choicePicked_);
    choicePicked_ = nullptr;
    if (!restoreMenuParent(menupage::Choice)) actionMenu_.visible = false;
    if (picked) picked(-1);  // (cancelled: B, the X, or the dialog going away)
}

void App::askPluginDelete(int idx) {
    const auto& plist = plugins_.plugins();
    if (idx < 0 || idx >= static_cast<int>(plist.size())) return;
    const std::string id = plist[static_cast<size_t>(idx)].id;
    askConfirm("Delete Plugin?", "\"" + plist[static_cast<size_t>(idx)].name + "\" is removed from the player.",
               "Yes, Delete", [this, id] {
                   const auto& now = plugins_.plugins();  // (the list may have changed meanwhile)
                   for (size_t k = 0; k < now.size(); ++k) {
                       if (now[k].id != id) continue;
                       plugins_.uninstall(static_cast<int>(k));
                       settings_.openPluginsPage();
                       break;
                   }
               });
}

void App::openSettingPicker() {
    const auto& rows = settings_.rows();
    const int sel = settings_.selected();
    if (sel < 0 || sel >= static_cast<int>(rows.size())) return;
    const SettingsMenu::Row& r = rows[static_cast<std::size_t>(sel)];
    if (!r.picker || !r.enabled || r.options.empty()) return;
    settingPickerRowAction_ = r.action;
    actionMenu_ = {};
    actionMenu_.visible = true;
    actionMenu_.page = menupage::SettingPicker;
    actionMenu_.title = r.label;
    actionMenu_.subtitle = r.note;
    actionMenu_.options = r.options;
    actionMenu_.optionNotes = r.optionNotes;
    const int inUse = std::clamp(r.stepIdx, 0, static_cast<int>(r.options.size()) - 1);
    for (int i = 0; i < static_cast<int>(r.options.size()); ++i) actionMenu_.optionKinds.push_back(i == inUse ? 16 : 0);
    actionMenu_.selectedOption = inUse;  // A at once keeps it
    actionMenu_.footer = buttonName(InputAction::Back) + ": Cancel";
    menuStack_.clear();
}

void App::askShortcutDelete(int idx) {
    const auto& list = settings_.shortcuts();
    if (idx < 0 || idx >= static_cast<int>(list.size())) return;
    const std::string name = list[static_cast<size_t>(idx)].name;
    askConfirm("Delete Shortcut?", "\"" + name + "\" will be removed from the hub.", "Yes, Delete", [this, idx, name] {
        const auto& now = settings_.shortcuts();  // still the same one?
        if (idx < static_cast<int>(now.size()) && now[static_cast<size_t>(idx)].name == name) settings_.shortcutDelete(idx);
    });
}

// ---------------------------------------------------------------------------
// Dialogs with buttons alone: one step back, the share form, the panel toast.
// ---------------------------------------------------------------------------
void App::pushMenuParent(int childPage) {
    if (!actionMenu_.visible) return;
    if (menuStack_.size() >= 4) menuStack_.erase(menuStack_.begin());  // (never this deep)
    MenuParent parent{actionMenu_, childPage, pendingActionPath_};
    if (actionMenu_.page == menupage::Confirm) {  // a question stacked over this one must not lose it
        parent.confirmYes = confirmYes_;
        parent.confirmNo = confirmNo_;
        parent.confirmShownSerial = confirmShownSerial_;
        parent.confirmFolderDl = confirmFolderDl_;
        parent.confirmNetDelete = confirmNetDelete_;
        parent.confirmShareDelete = confirmShareDelete_;
        parent.confirmEditorDelete = confirmEditorDelete_;
    }
    if (actionMenu_.page == menupage::Choice) {  // (the same for a Choice question)
        parent.choicePicked = choicePicked_;
        parent.confirmShownSerial = choiceShownSerial_;
    }
    menuStack_.push_back(std::move(parent));
}

bool App::restoreMenuParent(int childPage) {
    if (menuStack_.empty() || menuStack_.back().childPage != childPage) return false;
    MenuParent parent = std::move(menuStack_.back());
    menuStack_.pop_back();
    actionMenu_ = std::move(parent.data);  // with the row that was highlighted
    actionMenu_.visible = true;
    pendingActionPath_ = parent.actionPath;
    if (actionMenu_.page == menupage::Confirm) {  // the question this one stacked over, whole again
        confirmYes_ = std::move(parent.confirmYes);
        confirmNo_ = std::move(parent.confirmNo);
        confirmShownSerial_ = parent.confirmShownSerial;
        confirmFolderDl_ = parent.confirmFolderDl;
        confirmNetDelete_ = parent.confirmNetDelete;
        confirmShareDelete_ = parent.confirmShareDelete;
        confirmEditorDelete_ = parent.confirmEditorDelete;
    }
    if (actionMenu_.page == menupage::Choice) {  // (the same for a Choice question)
        choicePicked_ = std::move(parent.choicePicked);
        choiceShownSerial_ = parent.confirmShownSerial;
    }
#ifdef PIXELVR_HAVE_FREETYPE
    if (actionMenu_.page == menupage::ShareEditor) updateSmbModalMenu();  // its fields as they are now
#endif
    return true;
}

bool App::menuBack() {
    if (!actionMenu_.visible) return false;
    if (actionMenu_.page == menupage::ShareEditor) {
        closeShareEditor(true);
        return true;
    }
    if (actionMenu_.page == menupage::ShareLogin) {
        closeShareLogin(true);  // one step back, with a notice
        return true;
    }
    if (actionMenu_.page == menupage::Confirm) {
        cancelConfirm();
        return true;
    }
    if (actionMenu_.page == menupage::Choice) {
        cancelChoice();
        return true;
    }
    if (actionMenu_.page == menupage::Chromium) {
        // As its last row: a running install goes on in the background.
        if (chromiumInstaller_.state() != ChromiumInstaller::State::Running) {
            chromiumInstaller_.reset();
            installWebSlot_ = -1;
        }
        actionMenu_.visible = false;
        return true;
    }
    if (actionMenu_.page == menupage::ScreenPicker || actionMenu_.page == menupage::VrQuestion) {
        clearPendingPlayFolder();  // one step back from "play where?" / "play the VR video?": nothing chosen
    }
    if (actionMenu_.page == menupage::FolderPlay) {
        // ("Which group?" B'd away: the folder's listing goes with it.)
        folderPlayDir_.clear();
        folderPlayPictures_.clear();
        folderPlayVideos_.clear();
        folderPlayVideoVr_.clear();
        folderPlayAudio_.clear();
    }
    if (actionMenu_.page == menupage::PlaylistPicker) {
        pendingPlaylistTracks_.clear();
        pendingPlaylistItems_.clear();
        pendingThisPlaylist_.reset();
        pendingThisPlaylistSlot_ = -1;
    }
    if (actionMenu_.page == menupage::PlaylistSaveFailed) playlistSaveFallback_.reset();
    if (!restoreMenuParent(actionMenu_.page)) actionMenu_.visible = false;  // a root page closes
    return true;
}

void App::cancelConfirm() {
    confirmYes_ = nullptr;
    if (confirmNo_) {
        std::function<void()> no = std::move(confirmNo_);
        confirmNo_ = nullptr;
        no();  // (cancelled: B, the second button, or the dialog going away)
    }
    confirmFolderDl_ = false;
#ifdef PIXELVR_HAVE_FREETYPE
    if (confirmNetDelete_) browser_.cancelDeleteCheck();  // Cancel while checking: the walk stops
#endif
    confirmNetDelete_ = false;
    confirmShareDelete_ = false;
    if (confirmEditorDelete_) {
        // Back to the share form as it was.
        confirmEditorDelete_ = false;
        actionMenu_.page = menupage::ShareEditor;
        actionMenu_.subtitle.clear();
        updateSmbModalMenu();
        actionMenu_.selectedOption = 9;
        return;
    }
    if (!restoreMenuParent(menupage::Confirm)) actionMenu_.visible = false;
}

bool App::smbModalChanged() const {
    const SmbModalState& a = smbModal_;
    const SmbModalState& b = smbModalOpened_;
    return a.protocol != b.protocol || a.port != b.port || a.host != b.host || a.share != b.share ||
           a.anon != b.anon || a.user != b.user || a.pass != b.pass || a.workgroup != b.workgroup ||
           a.label != b.label || a.savePass != b.savePass || a.vault != b.vault;
}

void App::closeShareEditor(bool ask) {
    if (ask && smbModal_.active && smbModalChanged()) {
        // Never throw away typed fields (a password among them) without a question. Keep Editing is
        // the default answer.
        askConfirm("Discard Changes?", "What was typed into this form is lost.", "Discard",
                   [this] { closeShareEditor(false); }, "Keep Editing");
        return;
    }
    smbModal_.active = false;
    smbModal_.editingField = SmbModalState::Field::None;
    smbChain_ = false;
    if (textEntry_.active) cancelKeyboard();
    if (!restoreMenuParent(menupage::ShareEditor)) actionMenu_.visible = false;  // back to File Actions, if from there
}

namespace {
// The share form's text fields in the order Enter walks them: server, share / folder, username,
// password (not for guest access), nickname. Workgroup / port keep their defaults mostly.
std::vector<int> smbChainOrder(bool anon) {
    std::vector<int> order = {0, 1};
    if (!anon) {
        order.push_back(3);
        order.push_back(4);
    }
    order.push_back(6);
    return order;
}
}  // namespace

int App::smbChainNext(int id) const {
    const std::vector<int> order = smbChainOrder(smbModal_.anon);
    const auto it = std::find(order.begin(), order.end(), id);
    if (it == order.end() || it + 1 == order.end()) return -1;
    return *(it + 1);
}

void App::openSmbField(int id, bool chain) {
#ifdef PIXELVR_HAVE_FREETYPE
    using F = SmbModalState::Field;
    const bool smb = smbModal_.protocol == "smb";
    F field = F::None;
    std::string label;  // the field's label on the form, with a note what empty means
    std::string value;
    bool isPass = false;
    switch (id) {
        case 0: field = F::Host; label = "Server / host"; value = smbModal_.host; break;
        case 1:
            field = F::Share;
            label = smb ? "Share (empty = all shares)" : "Folder (empty = start folder)";
            value = smbModal_.share;
            break;
        case 3: field = F::User; label = "Username"; value = smbModal_.user; break;
        case 4: field = F::Pass; label = "Password"; value = smbModal_.pass; isPass = true; break;
        case 5:
            if (smb) {
                field = F::Workgroup;
                label = "Workgroup / domain";
                value = smbModal_.workgroup;
            } else {
                field = F::Port;
                label = "Port (empty = default)";
                value = smbModal_.port;
            }
            break;
        case 6: field = F::Label; label = "Nickname"; value = smbModal_.label; break;
        default: return;
    }
    const std::vector<int> order = smbChainOrder(smbModal_.anon);
    const auto at = std::find(order.begin(), order.end(), id);
    const bool inChain = chain && at != order.end();
    std::string prompt = label;
    if (inChain) {
        prompt += "  (" + std::to_string(at - order.begin() + 1) + " of " + std::to_string(order.size()) + ")";
    }
    smbModal_.editingField = field;
    actionMenu_.selectedOption = id;
    openKeyboard(
        prompt, value, isPass, XrInputState{},
        [this, field, id](const std::string& text) {
            if (!smbModal_.active) return;
            if (field == SmbModalState::Field::Host) {
                std::string h = text;
                if (const std::size_t sch = h.find("://"); sch != std::string::npos) h = h.substr(sch + 3);
                while (!h.empty() && (std::isspace(static_cast<unsigned char>(h.front())) || h.front() == '/' || h.front() == '\\')) h.erase(h.begin());
                while (!h.empty() && (std::isspace(static_cast<unsigned char>(h.back())) || h.back() == '/' || h.back() == '\\')) h.pop_back();
                if (smbModal_.protocol != "smb") {  // "host:port"
                    const std::size_t colon = h.rfind(':');
                    if (colon != std::string::npos && h.find(':') == colon && colon + 1 < h.size() &&
                        h.find_first_not_of("0123456789", colon + 1) == std::string::npos) {
                        smbModal_.port = h.substr(colon + 1);
                        h = h.substr(0, colon);
                    }
                }
                smbModal_.host = h;
            } else if (field == SmbModalState::Field::Port) {
                std::string d;
                for (char c : text) {
                    if (c >= '0' && c <= '9') d += c;
                }
                smbModal_.port = d;
            } else if (field == SmbModalState::Field::Share) {
                std::string s = text;
                while (!s.empty() && (s.front() == '/' || s.front() == '\\')) s.erase(s.begin());
                while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
                smbModal_.share = s;
            } else if (field == SmbModalState::Field::User) {
                smbModal_.user = text;
            } else if (field == SmbModalState::Field::Pass) {
                smbModal_.pass = text;
            } else if (field == SmbModalState::Field::Workgroup) {
                smbModal_.workgroup = text.empty() ? "WORKGROUP" : text;
            } else if (field == SmbModalState::Field::Label) {
                smbModal_.label = text;
            }
            smbModal_.editingField = SmbModalState::Field::None;
            if (actionMenu_.errorField == id) {  // fixed: the complaint goes
                actionMenu_.error.clear();
                actionMenu_.errorField = -1;
            }
            updateSmbModalMenu();
            if (smbChain_) {  // Enter = Next: straight on to the next field
                smbChain_ = false;
                const int next = smbChainNext(id);
                if (next >= 0) openSmbField(next, true);
            }
        },
        [this]() {
            smbChain_ = false;
            if (smbModal_.active) {
                smbModal_.editingField = SmbModalState::Field::None;
                updateSmbModalMenu();
            }
        });
    smbChain_ = inChain && smbChainNext(id) >= 0;
    textEntry_.enterLabel = smbChain_ ? "Next" : "Done";
#else
    (void)id;
    (void)chain;
#endif
}

void App::navigateShareEditor(int dx, int dy, bool fresh) {
#ifdef PIXELVR_HAVE_FREETYPE
    // The form as drawn, row by row (option ids and their column, see the renderer's
    // hub::smbFieldWell / smbButton): Type, Server, Share | Nickname, Sign in, Username | Password,
    // Workgroup or Port, then the footer Delete | Save | Cancel. Fields that are off are skipped.
    struct Item {
        int id;
        float x;
    };
    // While the vault is unlocked Sign in shares its row with the "Vault share" switch (12).
    const bool vaultRow = VaultManager::instance().isUnlocked();
    std::vector<std::vector<Item>> rows = {{{10, 0.0f}}, {{0, 0.0f}}, {{1, -0.28f}, {6, 0.28f}}};
    if (vaultRow) rows.push_back({{2, -0.28f}, {12, 0.28f}});
    else rows.push_back({{2, 0.0f}});
    if (!smbModal_.anon) rows.push_back({{3, -0.28f}, {4, 0.28f}});
    if (smbModal_.anon) {
        rows.push_back({{5, -0.28f}});
    } else {
        rows.push_back({{5, -0.28f}, {11, 0.28f}});  // Workgroup or Port | Save password
    }
    std::vector<Item> footer;
    if (!smbModal_.isNew) footer.push_back({9, -0.455f});
    footer.push_back({7, 0.255f});
    footer.push_back({8, 0.465f});
    rows.push_back(footer);
    int r = -1, c = -1;
    for (std::size_t i = 0; i < rows.size() && r < 0; ++i) {
        for (std::size_t k = 0; k < rows[i].size(); ++k) {
            if (rows[i][k].id == actionMenu_.selectedOption) {
                r = static_cast<int>(i);
                c = static_cast<int>(k);
            }
        }
    }
    if (r < 0) {  // nothing (or a field that is off) highlighted: start at the server
        actionMenu_.selectedOption = 0;
        return;
    }
    if (dx != 0) {
        const int id = rows[static_cast<std::size_t>(r)][static_cast<std::size_t>(c)].id;
        if (id == 10) {  // Type: Left / Right pick the protocol
            static const char* const kProtocols[4] = {"smb", "sftp", "dav", "davs"};
            int cur = 0;
            for (int k = 0; k < 4; ++k) {
                if (smbModal_.protocol == kProtocols[k]) cur = k;
            }
            const int next = std::clamp(cur + dx, 0, 3);
            if (next != cur) {
                smbModal_.protocol = kProtocols[next];
                smbModal_.port.clear();
                updateSmbModalMenu();  // (its focus tick comes from navFeedbackEnd, like every step)
            }
        } else if (id == 2 && !vaultRow) {  // Sign in: Left = guest, Right = username & password
            // (With the vault switch beside it, Left / Right move between the two; A changes it.)
            const bool anon = dx < 0;
            if (anon != smbModal_.anon) {
                smbModal_.anon = anon;
                updateSmbModalMenu();
            }
        } else {
            const std::vector<Item>& row = rows[static_cast<std::size_t>(r)];
            const int nc = std::clamp(c + dx, 0, static_cast<int>(row.size()) - 1);
            actionMenu_.selectedOption = row[static_cast<std::size_t>(nc)].id;
            smbNavX_ = row[static_cast<std::size_t>(nc)].x;
        }
        return;
    }
    if (dy != 0) {
        const int n = static_cast<int>(rows.size());
        int nr = r + dy;
        if (nr < 0) nr = fresh ? n - 1 : 0;  // round to the other end on a fresh press only
        if (nr >= n) nr = fresh ? 0 : n - 1;
        if (nr == r) return;
        const std::vector<Item>& row = rows[static_cast<std::size_t>(nr)];
        std::size_t best = 0;
        float bestD = 1e9f;
        for (std::size_t k = 0; k < row.size(); ++k) {  // the column kept while going up / down
            const float d = std::fabs(row[k].x - smbNavX_);
            if (d < bestD) {
                bestD = d;
                best = k;
            }
        }
        actionMenu_.selectedOption = row[best].id;
        if (row.size() > 1) smbNavX_ = row[best].x;
    }
#else
    (void)dx;
    (void)dy;
    (void)fresh;
#endif
}

void App::stepListSelection(int dy, bool fresh) {
    const int maxOpt = static_cast<int>(actionMenu_.options.size()) - 1;
    if (maxOpt < 0) return;
    int sel = actionMenu_.selectedOption + dy;
    // Past the end: round to the other end on a fresh press; a held stick stops there.
    if (sel < 0) sel = fresh ? maxOpt : 0;
    if (sel > maxOpt) sel = fresh ? 0 : maxOpt;
    actionMenu_.selectedOption = sel;
}

void App::navigatePicker(int dx, int dy, bool fresh) {
    // "Play on which screen?": Left / Right walk the tiles in reading order (rows top first, each left to
    // right, as drawn), Up / Down go to the nearest tile in the row above / below, Down from the bottom
    // row to Cancel (option 3) and Up from Cancel back to the tile it came from.
    constexpr int kCancel = VulkanRenderer::kMaxVideoSlots;
    const std::vector<int> tiles = renderer_.pickerChoicesLeftToRight();
    int& sel = actionMenu_.selectedOption;
    if (sel == kCancel) {
        if (dy < 0 && !tiles.empty()) {  // Up: back to the tile it came from
            sel = (std::find(tiles.begin(), tiles.end(), pickerLastTile_) != tiles.end()) ? pickerLastTile_
                                                                                         : tiles.back();
        }
        return;
    }
    if (dy != 0) {
        const int to = renderer_.pickerVerticalStep(sel, dy);
        if (to == screen_picker::kBelow) {
            pickerLastTile_ = sel;
            sel = kCancel;
        } else if (to >= 0) {
            sel = to;
        }
        return;
    }
    if (dx != 0 && !tiles.empty()) {
        const int n = static_cast<int>(tiles.size());
        const auto it = std::find(tiles.begin(), tiles.end(), sel);
        int pos = (it == tiles.end()) ? (dx > 0 ? -1 : n) : static_cast<int>(it - tiles.begin());
        pos += dx;
        if (pos < 0) pos = fresh ? n - 1 : 0;
        if (pos >= n) pos = fresh ? 0 : n - 1;
        sel = tiles[static_cast<std::size_t>(pos)];
    }
}

void App::navigateArrange(int dx, int dy) {
    // Arrange Screens: the left column (layouts, then Snap edges and Style), the swap arrows in the
    // preview, then Apply and Cancel at the bottom right. Up / Down walk the column, Left / Right go
    // across; A on an arrow swaps those two screens.
    const int presets = std::max(0, static_cast<int>(actionMenu_.options.size()) - 4);
    const int colLast = presets + 1;  // Style
    const int apply = presets + 2;
    const int cancel = presets + 3;
    std::vector<int> arrows;
    for (int k = 0; k < renderer_.arrangeSwapCount(); ++k) arrows.push_back(renderer_.arrangeSwapId(k));
    int& sel = actionMenu_.selectedOption;
    const auto arrowAt = std::find(arrows.begin(), arrows.end(), sel);
    if (sel >= 100 && arrowAt == arrows.end()) {  // an arrow that is gone (the layout changed)
        sel = arrows.empty() ? apply : arrows.front();
        return;
    }
    if (sel < 0) {
        sel = 0;
        return;
    }
    if (sel <= colLast) {
        if (dy != 0) {
            const int m = colLast + 1;
            sel = ((sel + dy) % m + m) % m;
        }
        if (dx > 0) {
            arrangeColumnSel_ = sel;
            sel = arrows.empty() ? apply : arrows.front();
        }
        return;
    }
    if (arrowAt != arrows.end()) {
        const int k = static_cast<int>(arrowAt - arrows.begin()) + (dx != 0 ? dx : dy);
        if (k < 0) {
            sel = dx < 0 ? std::min(arrangeColumnSel_, colLast) : arrows.front();
        } else if (k >= static_cast<int>(arrows.size())) {
            sel = apply;
        } else {
            sel = arrows[static_cast<std::size_t>(k)];
        }
        return;
    }
    if (dx > 0 && sel == apply) {
        sel = cancel;
    } else if (dx < 0 && sel == cancel) {
        sel = apply;
    } else if (dx < 0 || dy < 0) {
        sel = arrows.empty() ? std::min(arrangeColumnSel_, colLast) : arrows.back();
    }
}

int App::keyboardKeyWithCode(int code) {
    for (int k = 0;; ++k) {
        const int c = VulkanRenderer::keyboardKeyCode(k);
        if (c < 0) return -1;
        if (c == code) return k;
    }
}

void App::updateNoticeToast(std::chrono::steady_clock::time_point now) {
    if (!hubNotice_.empty() &&
        (now >= hubNoticeUntil_ || (hubNoticePrivate_ && !VaultManager::instance().isUnlocked()))) {
        hubNotice_.clear();
    }
    if (hubNotice_.empty()) {
        renderer_.setPanelToast(std::string(), false, 0.0f);
        return;
    }
    // A short fade in and out.
    const float shown = std::chrono::duration<float>(now - hubNoticeSince_).count();
    const float left = std::chrono::duration<float>(hubNoticeUntil_ - now).count();
    renderer_.setPanelToast(hubNotice_, hubNoticeWarn_, std::clamp(std::min(shown, left) / 0.2f, 0.0f, 1.0f));
}

float App::loneScreenScale(int slot) const {
#ifdef PIXELVR_HAVE_MEDIA
    const ScreenState& sc = screens_[slot];
    if (sc.web || isMusicScreen(slot)) return 1.0f;  // (text and buttons: as big as they were made for)
#endif
    return screen_join::fitScale(screen_join::kFitAlone, screenEyeAspect(slot));
}

void App::applyScreenSize(bool reset) {
    if (reset) renderer_.setScreenDistance(settings_.screenDistance());
    const float was = renderer_.mainScreenScale();
    const float byHand = reset ? 1.0f : was / std::max(mainFitScale_, 0.1f);
    mainFitScale_ = loneScreenScale(0);
    renderer_.setMainScreenScale(mainFitScale_ * byHand);
    mainFitScale_ = renderer_.mainScreenScale() / std::max(byHand, 0.01f);  // (a limit it ran into is not by hand)
    if (!singleMoved_) return;
    // Dragged somewhere by hand: it stays there, with the new size.
    VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(0);
    pl.scale *= renderer_.mainScreenScale() / std::max(was, 0.1f);
    renderer_.setScreenPlacement(0, pl);
    singleSnap_[0] = renderer_.mainScreenScale();
}

void App::fitLoneScreen(Arrangement& a, bool newContent) const {
    if (a.order.empty()) return;
    const bool alone = a.order.size() == 1;
    if (a.alone != alone) {
        // A second screen comes, or only one is left: its usual place and size. (A big screen pushed far away
        // would leave the two of them tiny.)
        a.dist = settings_.screenDistance();
        a.scale = 1.0f;
        a.alone = alone;
        newContent = true;
    }
    // (While a video opens its shape is not known yet: the screen keeps its size.)
    if (alone && newContent && screens_[a.order[0]].open) a.aloneScale = loneScreenScale(a.order[0]);
}

void App::refitLoneScreen() {
    if (!arrangementActive_ || arrangement_.order.size() != 1) return;
    fitLoneScreen(arrangement_, true);
    applyArrangement(arrangement_);
}

void App::fitScreenToPicture(int slot) {
    if (slot == 0 && screens_[0].open) applyScreenSize(false);
    if (!arrangementActive_ || !inArrangement(slot)) return;
    if (arrangement_.order.size() == 1) refitLoneScreen();
    else applyArrangement(arrangement_);
}

void App::scaleLayout(float k, float most) {
    // (No further than the screen really grows: the stick would seem stuck on the way back.)
    if (arrangement_.order.size() == 1) most = std::min(most, 4.0f / std::max(arrangement_.aloneScale, 0.1f));
    arrangement_.scale = std::clamp(arrangement_.scale * k, 0.4f, most);
}

void App::applyArrangement(const Arrangement& wanted) {
    Arrangement a = wanted;
    fitLoneScreen(a, false);
    VulkanRenderer::ScreenPlacement pls[VulkanRenderer::kMaxVideoSlots];
    computeArrangement(a, pls);
    for (int slot : a.order) renderer_.setScreenPlacement(slot, pls[slot]);
    arrangementActive_ = !a.order.empty();
    arrangement_ = std::move(a);
}

bool App::wantsProgressBarRoom(int slot) const {
#ifdef PIXELVR_HAVE_MEDIA
    const ScreenState& sc = screens_[slot];
    return sc.open && sc.picture && sc.show.count() > 1 && settings_.slideshowProgressBar();
#else
    (void)slot;
    return false;
#endif
}

bool App::inArrangement(int slot) const {
    return std::find(arrangement_.order.begin(), arrangement_.order.end(), slot) != arrangement_.order.end();
}

screen_join::JoinInput App::joinInput(int slot) const {
    screen_join::JoinInput in;
    in.order = arrangement_.order;
    in.preset = static_cast<int>(arrangement_.preset);
    in.layoutActive = arrangementActive_;
    in.layoutBroken = arrangementBroken_;
    in.rowOfThreeChosen = rowOfThreeChosen_;
    int order[VulkanRenderer::kMaxVideoSlots];
    renderer_.screenOrderLeftToRight(order);
    for (int s : order) {
        if (slotActive(s)) in.busyLeftToRight.push_back(s);
    }
    in.slot = slot;
    return in;
}

App::Arrangement App::plannedArrangement(const screen_join::JoinPlan& plan) const {
    Arrangement a = arrangement_;
    if (!arrangementActive_) {
        // A new layout starts in front of the view (as joinArrangement does).
        a.yaw = renderer_.screenYaw();
        a.pitch = renderer_.recenterPitch();
        a.alone = plan.order.size() == 1;
        a.dist = a.alone ? renderer_.screenDistance() : settings_.screenDistance();
        a.scale = 1.0f;
        a.curvature = renderer_.screenCurvature();
    }
    a.order = plan.order;
    a.preset = static_cast<ArrangePreset>(plan.preset);
    fitLoneScreen(a, true);
    return a;
}

void App::joinArrangement(int slot) {
    if (!multiScreenEnabled()) return;
    if (screens_[0].open && screens_[0].projection != 0) return;  // immersive plays alone
    // The same plan the screen picker previewed (screen_join.hpp): a layout starts (side by side, edge to
    // edge unless the user picked another one) in front of the view with the screens already open, or the
    // new screen joins the one in use; free placement after a screen was moved out of the layout.
    const screen_join::JoinPlan plan = screen_join::planJoin(joinInput(slot));
    if (!plan.layout) return;
    for (int stale : plan.pruned) {
        // A slot with nothing on it any more (a minimized music screen's old place): out of the layout,
        // and its old place is no longer reserved (a later screen there gets a new one).
        VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(stale);
        pl.active = false;
        renderer_.setScreenPlacement(stale, pl);
    }
    if (!plan.pruned.empty()) PIXELVR_LOG_INFO("Layout: %zu stale position(s) dropped", plan.pruned.size());
    applyArrangement(plannedArrangement(plan));
}

void App::leaveArrangement(int slot) {
    if (!inArrangement(slot)) return;
    std::vector<int>& o = arrangement_.order;
    o.erase(std::find(o.begin(), o.end(), slot));
    if (arrangementActive_ && !o.empty()) applyArrangement(arrangement_);
    else arrangementActive_ = false;
    if (o.empty()) arrangementBroken_ = false;  // next screens start a fresh layout
}

void App::moveArrangementTo(int slot, const float target[3]) {
    // A few fixed-point steps: shift the anchor by the direction / distance
    // error of the grabbed screen until it lands on the target.
    const float* pv = renderer_.screenPivot();
    auto polar = [&](const float p[3], float& yaw, float& pitch, float& r) {
        const float dx = p[0] - pv[0];
        const float dy = p[1] - pv[1];
        const float dz = p[2] - pv[2];
        r = std::max(std::sqrt(dx * dx + dy * dy + dz * dz), 1e-3f);
        yaw = std::atan2(-dx, -dz);
        pitch = std::asin(std::clamp(dy / r, -1.0f, 1.0f));
    };
    float ty = 0.0f, tp = 0.0f, tr = 0.0f;
    polar(target, ty, tp, tr);
    VulkanRenderer::ScreenPlacement pls[VulkanRenderer::kMaxVideoSlots];
    for (int it = 0; it < 4; ++it) {
        computeArrangement(arrangement_, pls);
        float y = 0.0f, p = 0.0f, r = 0.0f;
        polar(pls[slot].center, y, p, r);
        arrangement_.yaw += wrapAngle(ty - y);
        arrangement_.pitch = std::clamp(arrangement_.pitch + (tp - p), -1.2f, 1.2f);
        arrangement_.dist = std::clamp(arrangement_.dist + (tr - r), 1.0f, 10.0f);
    }
    applyArrangement(arrangement_);
}

void App::showChromiumDialog() {
    actionMenu_.visible = true;
    actionMenu_.page = menupage::Chromium;
    actionMenu_.title = "Chromium needed";
    actionMenu_.options.clear();
    switch (chromiumInstaller_.state()) {
        case ChromiumInstaller::State::Running: {
            const int pct = chromiumInstaller_.percent();
            // At 100% flatpak still sets the app up for a few seconds.
            actionMenu_.subtitle = pct >= 100 ? std::string("Finishing the install...")
                                   : pct >= 0 ? "Installing Chromium... " + std::to_string(pct) + "%"
                                              : std::string("Installing Chromium...");
            actionMenu_.options = {"Hide", "Cancel install"};
            break;
        }
        case ChromiumInstaller::State::Failed:
            actionMenu_.subtitle = "Install failed: " + chromiumInstaller_.error();
            actionMenu_.options = {"Try again", "Close"};
            break;
        default:
            actionMenu_.subtitle = "YouTube and the web browser use Chromium. Install it from Flathub (about 185 MB)?";
            actionMenu_.options = {"Install Chromium", "Cancel"};
            break;
    }
    if (actionMenu_.selectedOption >= static_cast<int>(actionMenu_.options.size())) actionMenu_.selectedOption = 0;
}

void App::openWebScreen(const std::string& url, bool kiosk, bool forceIncognito) {
    settings_.close();
    downloadsWindow_ = false;
    pendingWebUrl_ = url;
    pendingWebKiosk_ = kiosk;
    pendingWebIncognito_ = forceIncognito;
    // A 180/360 video plays alone: the page replaces it, like a new file does.
    const bool immersiveMain = screens_[0].open && screens_[0].projection != 0;
    if (!immersiveMain && multiScreenEnabled() && openScreenCount() > 0) {
        // The picker lives in the Files hub (it is dismissed without it), like
        // picking a screen for a file; choosing a screen closes the hub.
#ifdef PIXELVR_HAVE_FREETYPE
        browser_.setOpen(true);
#endif
        openPlayTargetMenu(kWebPath);
        const bool wantIncog = !kiosk && (forceIncognito || settings_.privateBrowsing() ||
                                          (VaultManager::instance().isUnlocked() && settings_.vaultForceIncognito()));
        actionMenu_.subtitle = kiosk ? "YouTube" : (wantIncog ? "Web browser (Incognito)" : "Web browser");
        return;
    }
#ifdef PIXELVR_HAVE_FREETYPE
    browser_.setOpen(false);
#endif
    loadWeb(0, url, kiosk, forceIncognito);
}

void App::loadWeb(int slot, const std::string& url, bool kiosk, bool forceIncognito) {
    if (!multiScreenEnabled()) slot = 0;
    const bool wantIncognito = !kiosk && (forceIncognito || settings_.privateBrowsing() ||
                                          (VaultManager::instance().isUnlocked() && settings_.vaultForceIncognito()));
    if (screens_[slot].web && webHosts_[slot].kiosk() == kiosk && webHosts_[slot].incognito() == wantIncognito) {
        webHosts_[slot].openTab(url);
        selectScreen(slot);
        return;
    }
    yieldMusicScreen(slot);  // (music there plays on in the side panel)
    screens_[slot].videoPlaylist = false;  // a web page opens on this screen: its folder playlist ends
    if (slotActive(slot)) clearSlotKeepLayout(slot);  // also a load in flight
    BrowserHost::Options opt;
    opt.kiosk = kiosk;
    opt.incognito = wantIncognito;
    opt.accent = renderer_.themeHex(true);  // the toolbar in the UI's colours
    opt.text = renderer_.themeHex(false);
    if (!webHosts_[slot].start(url, 1280, 720, opt)) {
        PIXELVR_LOG_WARN("Web screen: browser helper unavailable");
        return;
    }
    ScreenState& sc = screens_[slot];
    sc.open = true;
    sc.web = true;
    sc.path = kWebPath;
    sc.projection = 0;
    sc.stereo = 0;
    sc.swapEyes = false;
    sc.muted = false;
    if (slot == 0) {
        applyScreenSize(false);  // (not the last video's)
        renderer_.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
        renderer_.setStereoMode(VulkanRenderer::StereoMode::Mono);
    } else {
        VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(slot);
        if (!pl.active) {
            placeNewScreen(slot);
            pl = renderer_.screenPlacement(slot);
        }
        pl.active = true;
        pl.stereo = VulkanRenderer::StereoMode::Mono;
        renderer_.setScreenPlacement(slot, pl);
    }
    renderer_.setWebSlot(slot, true);
    joinArrangement(slot);
    selectScreen(slot);
    webMouseDown_ = false;
    webHoverValid_ = false;
}

void App::openArrangeMenu() {
    if (screens_[0].open && screens_[0].projection != 0) return;  // immersive plays alone
    int order[VulkanRenderer::kMaxVideoSlots];
    renderer_.screenOrderLeftToRight(order);
    int n = 0;
    for (int slot : order) n += screens_[slot].open ? 1 : 0;
    arrangePresets_.clear();
    if (n >= 2) {
        if (n == 3) arrangePresets_.push_back(ArrangePreset::TwoBelowOneAbove);  // the standard for three
        arrangePresets_.push_back(ArrangePreset::SideBySide);
        arrangePresets_.push_back(ArrangePreset::Stacked);
        arrangePresets_.push_back(ArrangePreset::Cinema);
    }
    // Keep the snap / style choice of the last layout; build around the view.
    arrangeDraft_ = arrangement_;
    arrangeDraft_.yaw = renderer_.screenYaw();
    arrangeDraft_.pitch = renderer_.recenterPitch();
    arrangeDraft_.alone = false;  // (offered from two screens on)
    arrangeDraft_.dist = settings_.screenDistance();
    arrangeDraft_.scale = 1.0f;
    {
        // All screens of a layout share one curvature: the selected screen's.
        const VulkanRenderer::ScreenPlacement& sel = renderer_.screenPlacement(selectedScreen_);
        arrangeDraft_.curvature = sel.active ? sel.curvature : renderer_.screenCurvature();
    }
    ArrangePreset start = arrangePresets_.empty() ? ArrangePreset::SideBySide : arrangePresets_[0];
    if (arrangementActive_ &&
        std::find(arrangePresets_.begin(), arrangePresets_.end(), arrangement_.preset) != arrangePresets_.end()) {
        start = arrangement_.preset;
    }
    selectArrangePreset(start);
    actionMenu_.visible = true;
    actionMenu_.page = menupage::Arrange;
    actionMenu_.title = "Arrange Screens";
    actionMenu_.subtitle = n >= 2 ? "Pick a layout, use the arrows to swap screens, then Apply"
                                  : "Open a second screen to use a layout";
    actionMenu_.selectedOption = 0;
    refreshArrangeMenu();
}

void App::selectArrangePreset(ArrangePreset preset) {
    arrangeDraft_.preset = preset;
    int order[VulkanRenderer::kMaxVideoSlots];
    renderer_.screenOrderLeftToRight(order);
    std::vector<int> lr;  // open screens, left to right as they sit now
    for (int slot : order) {
        if (screens_[slot].open) lr.push_back(slot);
    }
    std::vector<int> sortedNow = lr;
    std::vector<int> sortedArr = arrangement_.order;
    std::sort(sortedNow.begin(), sortedNow.end());
    std::sort(sortedArr.begin(), sortedArr.end());
    if (arrangementActive_ && arrangement_.preset == preset && sortedNow == sortedArr) {
        arrangeDraft_.order = arrangement_.order;  // start from what is on show
    } else if ((preset == ArrangePreset::Cinema || preset == ArrangePreset::TwoBelowOneAbove) &&
               screens_[selectedScreen_].open) {
        // The selected screen becomes the main / top one.
        arrangeDraft_.order = {selectedScreen_};
        for (int slot : lr) {
            if (slot != selectedScreen_) arrangeDraft_.order.push_back(slot);
        }
    } else {
        arrangeDraft_.order = lr;
    }
}

void App::refreshArrangeMenu() {
    // Options: one per preset, then fixed ids (see the renderer's hub::arrangeButton).
    actionMenu_.options.clear();
    int presetIdx = -1;
    for (std::size_t i = 0; i < arrangePresets_.size(); ++i) {
        switch (arrangePresets_[i]) {
            case ArrangePreset::SideBySide: actionMenu_.options.push_back("Side by side"); break;
            case ArrangePreset::TwoBelowOneAbove: actionMenu_.options.push_back("Two below, one above"); break;
            case ArrangePreset::Stacked: actionMenu_.options.push_back("Stacked"); break;
            case ArrangePreset::Cinema: actionMenu_.options.push_back("Main + sides"); break;
        }
        if (arrangePresets_[i] == arrangeDraft_.preset) presetIdx = static_cast<int>(i);
    }
    actionMenu_.options.push_back(arrangeDraft_.snap ? "Snap edges: On" : "Snap edges: Off");
    actionMenu_.options.push_back(arrangeDraft_.flat ? "Style: Flat wall" : "Style: Curved");
    actionMenu_.options.push_back("Apply");
    actionMenu_.options.push_back("Cancel");

    VulkanRenderer::ScreenPlacement pls[VulkanRenderer::kMaxVideoSlots];
    if (presetIdx >= 0) computeArrangement(arrangeDraft_, pls);
    renderer_.setArrangePreview(pls, renderer_.screenPivot(), arrangeDraft_.yaw, arrangeDraft_.pitch,
                                presetIdx, arrangeDraft_.snap);
}

void App::openActionMenu() {
#ifdef PIXELVR_HAVE_FREETYPE
    const Browser::Entry* fe = browser_.focused();
    actionMenu_.visible = true;
    actionMenu_.page = menupage::Main;
    actionMenu_.selectedOption = 0;
    actionMenu_.options.clear();
    actionMenu_.dividerBefore = -1;
    actionMenu_.footer.clear();
    pendingActionPath_ = fe ? fe->path : std::string();  // the row the menu is for (the list may change)
    if (FileOps::instance().relocationPending() && browser_.inVault()) {
        actionMenu_.title = "Vault";
        actionMenu_.subtitle = "The vault is being moved: wait until that is done";
        actionMenu_.options.push_back("Cancel");
        return;
    }

    const bool inBookmarks = (browser_.currentPath() == "bookmarks://");
    if (inBookmarks) {
        actionMenu_.title = "Bookmarks";
        actionMenu_.subtitle = (fe && !fe->isBack) ? fe->label : "Bookmarks Overview";
        if (fe && !fe->isBack) {
            actionMenu_.options.push_back("Open Bookmark");
            actionMenu_.options.push_back("Remove Bookmark");
            actionMenu_.footer = buttonName(InputAction::Back) + ": Close";
        } else {
            actionMenu_.options.push_back("Cancel");
        }
        return;
    }

    // B / Y close it (and a click beside it): no Cancel row, a dim line says so instead.
    actionMenu_.footer = buttonName(InputAction::Back) + ": Close";
    const bool hasFocused = (fe != nullptr && !fe->isBack && fe->path != "smb://__add_share__" &&
                             (!fe->path.empty() || fe->isNetwork));
    if (!hasFocused) {
        // The folder itself: what the header buttons do, reachable by buttons.
        static const char* const kViewNames[3] = {"Large", "Grid", "List"};
        actionMenu_.title = "Options";
        actionMenu_.subtitle = browser_.onPlaylists() ? "Playlists" : browser_.currentPath();
        if (browser_.canCreateFolder() && !(FileOps::instance().relocationPending() && browser_.inVault())) {
            actionMenu_.options.push_back("New Folder");
        }
        actionMenu_.options.push_back(std::string("Sort: ") +
                                      kBrowserSortNames[(browser_.sortMode() % 3) * 2 +
                                                        (browser_.sortReversed() ? 1 : 0)]);
        actionMenu_.options.push_back(std::string("View: ") + kViewNames[browser_.viewMode() % 3]);
        if (browser_.onPlaylists()) return;
        actionMenu_.dividerBefore = static_cast<int>(actionMenu_.options.size());
        if (browser_.isCurrentBookmarked()) {
            actionMenu_.options.push_back("Remove from Bookmarks");
        } else {
            actionMenu_.options.push_back("Add to Bookmarks");
        }
        return;
    }

    // The entry's own rows first, starting with the one A would do (Play / Open), the rarer and
    // destructive ones after, then a line and the folder's bookmark row (it is not about the entry).
    actionMenu_.title = "Options";
    actionMenu_.subtitle = fe->label;

    if (browser_.onPlaylists()) {
        if (fe->isVideo) actionMenu_.options.push_back("Play");
        if (fe->playlistLink) {
            actionMenu_.options.push_back("Remove from Playlists");
        } else if (fe->isVideo) {
            actionMenu_.options.push_back("Rename");
            actionMenu_.options.push_back("Delete");
        }
        return;
    }

    const bool isSmbRoot = (browser_.currentPath() == "smb://" || browser_.currentPath().empty());
    const bool isSmbEntry = isRemotePath(fe->path);
    const bool isPluginFile = !fe->isDir && !isSmbEntry && fe->path.size() > 10 &&
                              fe->path.compare(fe->path.size() - 10, 10, ".pvrplugin") == 0;

    if (isSmbRoot && isSmbEntry) {
        actionMenu_.options.push_back("Open Share");
    } else if (fe->isDir || fe->isNetwork) {
        actionMenu_.options.push_back("Open");
    } else if (fe->isVideo) {
        actionMenu_.options.push_back("Play");
    } else if (isPluginFile) {
        actionMenu_.options.push_back("Install Plugin");
    }
    // "Play Folder" (docs/PICTURE_VIEWER.md 10.1): every picture / GIF / .webm of this folder in the
    // slideshow, or every video of the folder as a playlist (flat and 180 / 360 mixed). A FOLDER card has it too (its own contents, seen from its parent): local, in
    // the vault and inside a share (a workgroup / server / share row is no folder card). What is in it
    // is read on a worker once it is chosen; "nothing in it" then says so.
    const bool folderCard = fe->isDir && !fe->isBack && !fe->path.empty() &&
                            (fe->inShare || !isRemotePath(fe->path));
    {
        const FolderPlayKind playKind = (fe->isDir || fe->isNetwork) ? FolderPlayKind::None : folderPlayKind(fe->label);
        if (folderCard || playKind != FolderPlayKind::None) {
            actionMenu_.options.push_back("Play Folder");
        }
    }
    const bool musicFile = !fe->isDir && isAudioFile(fe->label);
    if (!fe->isDir && isPlaylistFile(fe->path) && !VaultManager::isPrivatePath(fe->path))
        actionMenu_.options.push_back("Add to Playlists");
    if (musicFile || folderCard) {
        actionMenu_.options.push_back("Add to Playlist");
        if (musicQueueTargetSlot() >= 0) {  // a music screen's queue, else the side panel's
            actionMenu_.options.push_back("Play Next");
            actionMenu_.options.push_back("Add to Queue");
        }
    }
    if (settings_.musicLibraryOn() && (folderCard || (isSmbRoot && isSmbEntry))) {
        // (Nothing for vault folders and what cannot be a library folder; inside one that is one: nothing to do.)
        std::string root;
        if (checkMusicRoot(fe->path, &root) == MusicRootCheck::Ok) {
            const std::string covering = musicIndex_.rootCovering(root);
            if (covering.empty()) actionMenu_.options.push_back("Add to Music Library");
            else if (covering == root) actionMenu_.options.push_back("Remove from Music Library");
        }
    }
    // Network entries download from here (this used to be the X button, which
    // is Recenter now).
    if (browser_.onNetwork() && !fe->isNetwork) {
        actionMenu_.options.push_back(fe->isDir ? "Download Folder" : "Download");
    }
    if (isSmbRoot && isSmbEntry) {
        actionMenu_.options.push_back("Edit Network Share");
        actionMenu_.options.push_back("Delete Network Share");
        actionMenu_.dividerBefore = static_cast<int>(actionMenu_.options.size());
        if (browser_.isBookmarked(fe->path)) {
            actionMenu_.options.push_back("Remove from Bookmarks");
        } else {
            actionMenu_.options.push_back("Add to Bookmarks");
        }
    } else {
        if (!browser_.onNetwork() && browser_.isFileActionTarget(*fe)) {
            if (fe && !fe->isDir && isVideoFile(fe->label) && !VaultManager::isPrivatePath(fe->path)) {  // nothing is stored for vault files
                actionMenu_.options.push_back("3D / VR Format");  // the same name as the menu it opens
            }
            actionMenu_.options.push_back("Move");
            actionMenu_.options.push_back("Copy");
            actionMenu_.options.push_back("Rename");
            const VaultManager& vm = VaultManager::instance();
            if (vm.isUnlocked() && vm.available() && !browser_.inVault() && !vaultcrypto::hasExtension(fe->path)) {
                actionMenu_.options.push_back("Move to Vault");
            }
            actionMenu_.options.push_back("Delete");
        } else if (browser_.isRemoteDeleteTarget(*fe)) {
            actionMenu_.options.push_back("Delete");  // a file / folder inside a network share
        }
        if (!fe->isNetwork) {
            actionMenu_.dividerBefore = static_cast<int>(actionMenu_.options.size());
            if (fe->isDir) {  // the folder itself
                actionMenu_.options.push_back(browser_.isBookmarked(fe->path) ? "Remove from Bookmarks" : "Add to Bookmarks");
            } else {  // a file: the folder it is in, said so
                actionMenu_.options.push_back(browser_.isCurrentBookmarked() ? "Remove Folder Bookmark" : "Bookmark This Folder");
            }
        }
    }
    if (actionMenu_.options.empty()) actionMenu_.options.push_back("Cancel");
#endif
}

// ---------------------------------------------------------------------------
// Move / Copy: choosing the target folder in the browser, and the footer notices.
// ---------------------------------------------------------------------------
namespace {

bool pathIsUnder(const std::string& p, const std::string& dir) {
    return p == dir || (p.size() > dir.size() && p.compare(0, dir.size(), dir) == 0 && p[dir.size()] == '/');
}

}  // namespace

void App::showNotice(const std::string& text, bool warn, bool priv, double seconds) {
    if (libraryInPanel_ && !priv) {  // (what was clicked is on the panel: it says it, not the hub)
        musicPanelNotice_ = text;
        musicPanelNoticeWarn_ = warn;
        musicPanelNoticeUntil_ = std::chrono::steady_clock::now() + std::chrono::seconds(warn ? 5 : 3);
        if (warn) xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.030f, 0.0f, 0.5f);
        return;
    }
    if (text != hubNotice_) {  // a new message (the same one again keeps its toast as it is)
        hubNoticeSince_ = std::chrono::steady_clock::now();
        if (warn) xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.030f, 0.0f, 0.5f);
    }
    hubNotice_ = text;
    hubNoticeWarn_ = warn;
    hubNoticePrivate_ = priv;
    hubNoticeUntil_ = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(static_cast<long long>(seconds * 1000.0));
}

void App::deleteNetworkEntry(const std::string& path) {
#ifdef PIXELVR_HAVE_FREETYPE
    const Browser::Entry* fe = browser_.focused();
    if (!fe || fe->path != path || !browser_.isRemoteDeleteTarget(*fe)) {
        showNotice("The folder changed meanwhile: nothing was deleted", true);
        return;
    }
    // A playing or paused file keeps its stream open on the share: stop it first (as Move asks).
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        if (slotActive(i) && !screens_[i].path.empty() && pathIsUnder(screens_[i].path, path)) {
            showNotice(fe->isDir ? "Stop the video first: a file in this folder is playing"
                                 : "Stop the video first: it is playing",
                       true);
            return;
        }
    }
    std::string why;
    if (!browser_.startRemoteDelete(*fe, why)) {
        showNotice(why, true);
        return;
    }
    networkDeletePath_ = path;
    std::string name = fe->label;
    while (!name.empty() && name.back() == '/') name.pop_back();
    // Stays until the result replaces it (a big folder over the network can take a while).
    showNotice("Deleting \"" + name + "\"...", false, VaultManager::isPrivatePath(path), 3600.0);
    xr_.triggerHaptic(0, 0.050f, 0.0f, 0.7f);
#endif
}

std::vector<std::string> App::sidecarPatterns() const {
    std::vector<std::string> pats = FileOps::defaultSidecarPatterns();
    for (const auto& p : plugins_.plugins()) {
        for (const std::string& s : p.sidecars) {
            if (std::find(pats.begin(), pats.end(), s) == pats.end()) pats.push_back(s);
        }
    }
    return pats;
}

void App::startPick(PickState::Kind kind, const Browser::Entry& e) {
#ifdef PIXELVR_HAVE_FREETYPE
    pick_ = {};
    if (FileOps::instance().relocationPending()) {
        showNotice("The vault is being moved: wait until that is done", true);
        return;
    }
    if (kind == PickState::Kind::Move) {
        // A playing file (or one inside a folder) keeps its reader open: stop it first.
        for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
            if (screens_[i].open && !screens_[i].path.empty() && pathIsUnder(screens_[i].path, e.path)) {
                showNotice("Stop the video first: it is playing", true);
                return;
            }
        }
    }
    pick_.kind = kind;
    pick_.srcPath = e.path;
    pick_.srcIsDir = e.isDir;
    pick_.srcLabel = e.label;
    while (!pick_.srcLabel.empty() && pick_.srcLabel.back() == '/') pick_.srcLabel.pop_back();
    if (!e.isDir) pick_.sidecars = FileOps::sidecarsOf(e.path, sidecarPatterns());
    if (kind == PickState::Kind::Move) {
        for (const std::string& sc : pick_.sidecars) {
            for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                if (screens_[i].open && screens_[i].path == sc) {
                    pick_ = {};
                    showNotice("Stop the video first: it is playing", true);
                    return;
                }
            }
        }
    }
    hubNotice_.clear();
#else
    (void)kind;
    (void)e;
#endif
}

void App::startDownloadDirPick() {
#ifdef PIXELVR_HAVE_FREETYPE
    pick_ = {};
    pick_.kind = PickState::Kind::DownloadDir;
    pick_.srcLabel = "downloads";
    const std::string start = settings_.downloadDir();
    settings_.close();
    downloadsWindow_ = false;
    std::error_code ec;
    if (!start.empty() && std::filesystem::is_directory(start, ec)) browser_.openPath(start);
    else browser_.openHome();
#endif
}

void App::startMusicFolderPick() {
#ifdef PIXELVR_HAVE_FREETYPE
    pick_ = {};
    pick_.kind = PickState::Kind::MusicLibraryRoot;
    settings_.close();
    downloadsWindow_ = false;
    musicLibraryOpen_ = false;
    hubNavZone_ = VulkanRenderer::kNavContent;
    browser_.openHome();
#endif
}

void App::startVaultMove(bool lockWhenDone) {
#ifdef PIXELVR_HAVE_FREETYPE
    VaultManager& vm = VaultManager::instance();
    if (!vm.isUnlocked()) return;
    if (FileOps::instance().busy()) {
        settings_.showStatus("Wait for the running move / copy to finish first.");
        return;
    }
    const bool toCard = vm.location() == VaultManager::Location::Internal;
    const std::string card = sdCardMount();
    if (toCard && card.empty()) {
        settings_.showStatus("Insert an SD card first.");
        return;
    }
    if (!vm.available()) {
        settings_.showStatus("Insert the SD card with your vault first.");
        return;
    }
    if (vm.migrating()) {
        settings_.setVaultMoveNotice("Wait until the vault files are encrypted, then move the vault.");
        return;
    }
    // A download from a vault share writes into the vault's download folder, which would stay
    // behind at the old place (outside the vault once it has moved).
    if (browser_.downloadingIntoVault()) {
        settings_.setVaultMoveNotice("Wait until downloads into the vault are done, then move the vault.");
        return;
    }
    // Vault films keep their readers open: close them, the files move.
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        if (slotActive(i) && VaultManager::isPrivatePath(screens_[i].path)) closeMedia(i);
    }
    if (picking()) cancelPick(false);
    FileOps::Request r;
    r.relocateVault = true;
    r.lockWhenDone = lockWhenDone;
    r.mode = FileOps::Mode::Copy;
    r.sources.push_back(vm.vaultDir());
    r.destDir = toCard ? VaultManager::cardVaultDirFor(card) : vm.internalVaultDir();
    r.toSdCard = toCard;
    if (toCard) {
        std::random_device rd;
        char id[17];
        for (int i = 0; i < 8; ++i) std::snprintf(id + 2 * i, 3, "%02x", static_cast<unsigned>(rd() & 0xFF));
        r.cardId = id;
    }
    r.label = "the vault";
    FileOps::instance().queue(r);
    settings_.setVaultMoveStatus("Moving the vault...");
    xr_.triggerHaptic(0, 0.050f, 0.0f, 0.7f);
    xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
#else
    (void)lockWhenDone;
#endif
}

void App::cancelPick(bool backToSettings) {
    const PickState::Kind was = pick_.kind;
    const bool wasDownloadDir = was == PickState::Kind::DownloadDir;
    pick_ = {};
    // Never silently: the footer (or Settings) says that nothing was moved / changed.
    if (was == PickState::Kind::Move) showNotice("Move cancelled: nothing was moved", false, false, 3.0);
    else if (was == PickState::Kind::Copy) showNotice("Copy cancelled: nothing was copied", false, false, 3.0);
    if (was == PickState::Kind::MusicLibraryRoot) {
        if (!backToSettings) return;  // (another tab, a closed hub)
        openMusicTab();
        openMusicSection(musiclib::Section::Folders);
        showNotice("No folder was added", false, false, 3.0);
        return;
    }
    if (wasDownloadDir && backToSettings) {
        settings_.open();
        settings_.setSection(SettingsMenu::kFilesWebSection);  // where the Download Folder row is
        // (Only here, on the page it is about: a Settings status line stays until replaced, and set
        // while Settings is closed it would hide the row reasons of every page opened later.)
        settings_.showStatus("The download folder was not changed.", std::chrono::seconds(6));
    } else if (wasDownloadDir) {
        showNotice("The download folder was not changed", false, false, 3.0);
    }
}

std::string App::pickReason() const {
#ifdef PIXELVR_HAVE_FREETYPE
    if (!picking()) return {};
    const std::string loc = browser_.currentLocation();
    if (browser_.isScanning()) return "Opening the folder...";
    if (pick_.kind == PickState::Kind::MusicLibraryRoot) {
        const std::string why = musicFolderReason(loc);
        return why.empty() && !browser_.lastScanOk() ? "The folder could not be opened" : why;
    }
    if (!browser_.canCreateFolder()) return "Open a folder on this headset";
    if (pick_.kind == PickState::Kind::DownloadDir) {
        if (browser_.inVault() || VaultManager::isPrivatePath(loc)) return "Downloads can't go into the vault";
        if (removableMissing(loc)) return "The SD card was removed";
        if (::access(loc.c_str(), W_OK) != 0) return "This folder is read-only";
        return {};
    }
    return FileOps::checkTarget(pick_.kind == PickState::Kind::Copy ? FileOps::Mode::Copy : FileOps::Mode::Move,
                                pick_.srcPath, pick_.srcIsDir, loc);
#else
    return {};
#endif
}

void App::confirmPick() {
#ifdef PIXELVR_HAVE_FREETYPE
    if (!picking()) return;
    if (pick_.kind == PickState::Kind::Move || pick_.kind == PickState::Kind::Copy) {
        if (FileOps::instance().relocationPending()) {
            showNotice("The vault is being moved: wait until that is done", true);
            return;
        }
        // Something may have started playing it since the pick began.
        if (pick_.kind == PickState::Kind::Move) {
            for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                if (!screens_[i].open || screens_[i].path.empty()) continue;
                bool hit = pathIsUnder(screens_[i].path, pick_.srcPath);
                for (const std::string& s : pick_.sidecars) hit = hit || screens_[i].path == s;
                if (hit) {
                    showNotice("Stop the video first: it is playing", true);
                    return;
                }
            }
        }
    }
    const std::string why = pickReason();
    if (!why.empty()) {
        showNotice(why, true);
        return;
    }
    const std::string loc = browser_.currentLocation();
    if (pick_.kind == PickState::Kind::MusicLibraryRoot) {
        if (!addMusicFolder(loc)) return;
        pick_ = {};
        openMusicTab();
        openMusicSection(musiclib::Section::Folders);
        xr_.triggerHaptic(1, 0.040f, 0.0f, 0.7f);
        return;
    }
    if (pick_.kind == PickState::Kind::DownloadDir) {
        settings_.setCustomDownloadDir(loc);
        browser_.setDownloadDir(settings_.downloadDir());
        showNotice("Downloads go to " + FileOps::placeName(loc) + " now");
        pick_ = {};
        settings_.open();
        settings_.setSection(SettingsMenu::kFilesWebSection);  // where the Download Folder row is
        xr_.triggerHaptic(1, 0.040f, 0.0f, 0.7f);
        return;
    }
    FileOps::Request r;
    r.mode = pick_.kind == PickState::Kind::Copy ? FileOps::Mode::Copy : FileOps::Mode::Move;
    r.sources.push_back(pick_.srcPath);
    for (const std::string& s : pick_.sidecars) r.sources.push_back(s);
    r.destDir = loc;
    r.label = pick_.srcLabel;
    FileOps::instance().queue(r);
    pick_ = {};
    xr_.triggerHaptic(0, 0.050f, 0.0f, 0.7f);
    xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
#endif
}

void App::openPickMenu() {
#ifdef PIXELVR_HAVE_FREETYPE
    if (!picking()) return;
    const bool dlDir = pick_.kind == PickState::Kind::DownloadDir;
    const bool copy = pick_.kind == PickState::Kind::Copy;
    const bool music = pick_.kind == PickState::Kind::MusicLibraryRoot;
    actionMenu_.visible = true;
    actionMenu_.page = menupage::Main;
    actionMenu_.options.clear();
    actionMenu_.dividerBefore = -1;
    actionMenu_.footer = buttonName(InputAction::Back) + ": Close";
    actionMenu_.title = music ? "Add Folder" : dlDir ? "Download Folder" : (copy ? "Copy" : "Move");
    pendingActionPath_.clear();
    // The confirm row first and preselected; when this folder can't take it, the reason is the
    // subtitle (choosing the row anyway shows it as a notice and the pick goes on).
    const std::string why = pickReason();
    const std::string here = music ? musiclib::folderName(browser_.currentLocation()) : FileOps::placeName(browser_.currentLocation());
    actionMenu_.subtitle = !why.empty() ? why
                         : music ? "Add \"" + here + "\" to the music library"
                         : dlDir ? "Downloads go to " + here
                         : std::string(copy ? "Copy " : "Move ") + "\"" + pick_.srcLabel + "\" to " + here;
    actionMenu_.options.push_back(dlDir || music ? "Use this folder" : (copy ? "Copy here" : "Move here"));
    if (!music && browser_.canCreateFolder() && !(FileOps::instance().relocationPending() && browser_.inVault())) {
        actionMenu_.options.push_back("New Folder");
    }
    actionMenu_.options.push_back(music ? "Stop Choosing" : dlDir ? "Keep the Old Folder" : (copy ? "Stop Copying" : "Stop Moving"));
    actionMenu_.selectedOption = 0;
#endif
}

void App::activateBrowserFocus() {
#ifdef PIXELVR_HAVE_FREETYPE
    const Browser::Entry* row = browser_.focused();
    if (row && row->playlistUnavailable) {
        showNotice("This playlist is unavailable", true);
        return;
    }
    const int hand = renderer_.pointerHand() == 0 ? 0 : 1;
    if (picking() && row && !row->isDir && !row->isBack && !row->isNetwork) {
        // Choosing a target folder: files don't open (and nothing plays meanwhile).
        xr_.triggerHaptic(hand, 0.015f, 0.0f, 0.3f);
        return;
    }
    if (row && !row->isDir && !row->isBack && !row->isNetwork && row->path.size() > 5 &&
        row->path.compare(row->path.size() - 5, 5, ".part") == 0 && refuseUnfinishedDownload(row->path)) {
        return;  // (the file being written right now: says so instead of doing nothing)
    }
    std::string playPath;
    const Browser::Result res = browser_.activate(playPath);
    if (res != Browser::Result::None) xr_.triggerHaptic(hand, 0.015f, 0.0f, 0.4f);
    if (picking() && res != Browser::Result::Navigated) {
        // only folders while choosing
    } else if (res == Browser::Result::AddSmbShare) {
        openSmbModal(true);
    } else if (res == Browser::Result::Play && !playPath.empty()) {
        playFromBrowser(playPath);
    } else if (res == Browser::Result::InstallPlugin) {
        installPlugin(playPath);
    }
#endif
}

int App::moveBrowserFocus(int dx, int dy, std::chrono::steady_clock::time_point now, bool fresh) {
#ifdef PIXELVR_HAVE_FREETYPE
    const int n = static_cast<int>(browser_.entries().size());
    // An empty folder: a fresh Left / Up still reaches the rail / header.
    if (n <= 0) return !fresh ? kNavEdgeNone : (dx < 0 ? kNavEdgeLeft : (dy < 0 ? kNavEdgeUp : kNavEdgeNone));
    const VulkanRenderer::BrowserViewMode mode = renderer_.browserViewMode();
    const bool list = mode == VulkanRenderer::BrowserViewMode::CompactList;
    const int cols = (mode == VulkanRenderer::BrowserViewMode::MiniCards) ? 4 : (list ? 1 : 3);
    const int perPage = (mode == VulkanRenderer::BrowserViewMode::MiniCards) ? 12 : (list ? 8 : 6);
    const int sel = std::clamp(browser_.selected(), 0, n - 1);
    int target = sel;
    if (dy != 0) {
        if (dy < 0 && sel < cols) {
            // The top row: a fresh Up goes on to the header; a held one stops here.
            return fresh ? kNavEdgeUp : kNavEdgeNone;
        }
        // Held for 1.5 s: a page per step, same column. The last row stops (no wrap).
        target = navHeldLong(now) ? sel + dy * perPage : sel + dy * cols;
    } else if (list) {
        // List view: left / right turn a page (up / down step a row). Left with the top of the list
        // in view (the first page) goes on to the rail.
        if (dx < 0 && renderer_.browserFirst() == 0) return fresh ? kNavEdgeLeft : kNavEdgeNone;
        target = sel + dx * perPage;
    } else {
        const int col = sel % cols + dx;
        if (col < 0) return fresh ? kNavEdgeLeft : kNavEdgeNone;  // the first column: the rail next
        if (col >= cols) return kNavEdgeNone;  // the row's end: a held push stops here
        target = sel + dx;
    }
    target = std::clamp(target, 0, n - 1);
    if (target == sel) return kNavEdgeNone;
    browser_.setSelected(target);
    renderer_.setBrowserSelected(target);
    renderer_.scrollBrowser(0);
#else
    (void)dx;
    (void)dy;
    (void)now;
    (void)fresh;
#endif
    return kNavEdgeNone;
}

void App::openNewFolderKeyboard(const XrInputState& in) {
#ifdef PIXELVR_HAVE_FREETYPE
    if (FileOps::instance().relocationPending() && browser_.inVault()) {
        showNotice("The vault is being moved: wait until that is done", true);
        return;
    }
    openKeyboard("New Folder", "", false, in, [this](const std::string& text) {
        std::string name = text;
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) name.erase(name.begin());
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
        if (!name.empty() && browser_.createFolder(name)) xr_.triggerHaptic(1, 0.040f, 0.0f, 0.6f);
    });
#else
    (void)in;
#endif
}

std::string App::buttonName(InputAction a) const {
    // Prefer the laser hand's button (the one the viewer holds), then the other hand's.
    const int laserHand = renderer_.laserOn(0) ? 0 : 1;
    const std::size_t idx = static_cast<std::size_t>(a);
    std::string found[2];
    if (idx < labelSources_.size()) {
        for (const std::string& p : labelSources_[idx]) {
            int hand = 1;
            std::string component, detail;
            if (!parseLabelSource(p, hand, component, detail) || hand < 0 || hand > 1) continue;
            if (!found[hand].empty()) continue;
            std::string key = labelComponentKey(component);
            if (key.empty()) continue;
            if (key.size() == 1) {
                key[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(key[0])));  // "a" -> "A"
            } else {
                key[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(key[0])));  // "trigger" -> "Trigger"
                if (key == "Dpad") key = "D-pad";
                if (detail == "up" || detail == "down" || detail == "left" || detail == "right") {
                    key += " " + detail;
                }
            }
            found[hand] = key;
        }
    }
    if (!found[laserHand].empty()) return found[laserHand];
    if (!found[1 - laserHand].empty()) return found[1 - laserHand];
    switch (a) {  // not bound to a button we can name: say what it is
        case InputAction::PlayOk: return "OK";
        case InputAction::Back: return "Back";
        case InputAction::Options: return "Options";
        default: return XrContext::actionLabel(a);
    }
}

void App::publishBrowserGuide() {
#ifdef PIXELVR_HAVE_FREETYPE
    const auto& ents = browser_.entries();
    const bool loading = browser_.isScanning() ||
                         (ents.size() == 1 && !ents[0].isBack && ents[0].path.empty() && ents[0].label == "Scanning...");
    // What the buttons do here, named after the buttons they are bound to.
    std::vector<VulkanRenderer::BrowserHint> hints;
    const Browser::Entry* fe = browser_.focused();
    const std::string ok = buttonName(InputAction::PlayOk);
    const std::string back = buttonName(InputAction::Back);
    const std::string opts = buttonName(InputAction::Options);
    // B goes up a folder; at a location's root it closes the hub (or stops choosing a folder).
    const bool hasUp = !ents.empty() && ents[0].isBack;
    // The button focus on the rail, a header button or the folder path (hub_nav.cpp): A presses it,
    // B goes back to the cards.
    const bool outside = hubNavZone_ != VulkanRenderer::kNavContent;
    if (outside) {
        hints.push_back({ok, "Press"});
        hints.push_back({back, "Back to the files"});
    } else if (picking()) {
        const bool dlDir = pick_.kind == PickState::Kind::DownloadDir || pick_.kind == PickState::Kind::MusicLibraryRoot;
        hints.push_back({ok, "Open folder"});
        hints.push_back({back, hasUp || loading ? "Up" : "Stop"});
        hints.push_back({opts, dlDir ? "Use this folder..." : (pick_.kind == PickState::Kind::Copy ? "Copy here..." : "Move here...")});
    } else {
        std::string a = "Open";
        if (fe && fe->isBack) a = "Up";
        else if (fe && !fe->isDir && !fe->isNetwork && fe->isVideo) a = browser_.onNetwork() ? "Stream" : "Play";
        if (!loading && fe) hints.push_back({ok, a});
        hints.push_back({back, hasUp || loading ? "Up" : "Close"});
        hints.push_back({opts, browser_.onNetwork() ? "Options (Download)" : "Options"});
        const std::string prev = buttonName(InputAction::Previous);
        const std::string next = buttonName(InputAction::Next);
        if (prev == next && prev != XrContext::actionLabel(InputAction::Previous)) {
            hints.push_back({prev + "s", "Tab"});  // both bumpers: "Bumpers"
        }
    }
    renderer_.setBrowserHints(std::move(hints));

    // The middle of the content area: still opening, or nothing there (and what to do).
    int real = 0;  // entries other than Up
    bool onlyAddShare = true;
    for (const Browser::Entry& e : ents) {
        if (e.isBack) continue;
        ++real;
        if (e.path != "smb://__add_share__") onlyAddShare = false;
    }
    const std::string& loc = browser_.currentLocation();
    std::string title, line;
    if (loading) {
        title = "Opening folder";
    } else if (real == 0 && !browser_.status().empty() && browser_.status().rfind("Cannot browse", 0) == 0) {
        title = "Can't open this folder";
        line = browser_.status();
    } else if (real == 0 && loc == "bookmarks://") {
        title = "No bookmarks yet";
        line = "Open a folder and choose Bookmark in the header (or " + opts + ": Bookmark This Folder)";
    } else if (real == 0 && browser_.onPlaylists()) {
        title = "No playlists yet";
        line = "Use Save as new in a music queue or Add to Playlists on a playlist file";
    } else if (real == 0) {
        title = "This folder is empty";
        line = back + ": Up" + (browser_.canCreateFolder() ? std::string("   |   + Folder to create one") : std::string());
    } else if (onlyAddShare && loc == "smb://") {
        title = "No network shares yet";
        line = "Choose + Add Network Share to add one (SMB, SFTP or WebDAV)";
    }
    renderer_.setBrowserMessage(title, line, loading);

    // Where the visible cards are: "13-18 of 500" (Up does not count).
    std::string readout;
    const int backs = (!ents.empty() && ents[0].isBack) ? 1 : 0;
    const int items = static_cast<int>(ents.size()) - backs;
    if (!loading && items > 0) {
        const VulkanRenderer::BrowserViewMode mode = renderer_.browserViewMode();
        const int perPage = (mode == VulkanRenderer::BrowserViewMode::MiniCards) ? 12
                          : (mode == VulkanRenderer::BrowserViewMode::CompactList) ? 8 : 6;
        const int first = renderer_.browserFirst();
        const int lo = std::max(1, first + 1 - backs);
        const int hi = std::min(items, first + perPage - backs);
        if (hi >= lo) {
            readout = (lo == hi ? std::to_string(lo) : std::to_string(lo) + "-" + std::to_string(hi)) + " of " +
                      std::to_string(items);
        }
    }
    renderer_.setBrowserReadout(readout);
#endif
}

void App::drainFileOps() {
#ifdef PIXELVR_HAVE_FREETYPE
    FileOps::Result res;
    bool any = false;
    while (FileOps::instance().takeResult(res)) {
        any = true;
        for (const FileOps::Moved& m : res.moved) {
            // Nothing about a file that went into the vault may stay in the public records.
            thumbnailCache_.forgetUnder(m.from);
            if (res.intoPrivate && !res.relocated) {
                playbackMemory_.forgetUnder(m.from);
                orientation_.forgetIf([&](const std::string& p) { return pathIsUnder(p, m.from); });
                letterboxDetector_.forgetUnder(m.from);
                browser_.dropBookmarksUnder(m.from);
                pathsToPruneFromPlaylistLinks_.push_back(m.from);
                musicForget({m.from}, true);
                prunePlaylistLinks_ = true;
                unlinkPlaylists([&](const std::string& p) { return pathIsUnder(p, m.from); });
                // The download folder went with it: downloads must not recreate it in plain.
                const std::string custom = settings_.customDownloadDir();
                if (!custom.empty() && pathIsUnder(custom, m.from)) {
                    settings_.setCustomDownloadDir("");
                    browser_.setDownloadDir(settings_.downloadDir());
                }
            } else {
                browser_.retargetBookmarks(m.from, m.to);
                orientation_.retarget(m.from, m.to);  // (a turned picture keeps its turn when it moves)
            }
        }
        if (!res.moved.empty()) playbackMemory_.save();
        const bool hide = res.privateText && !VaultManager::instance().isUnlocked();
        showNotice(hide ? (res.ok ? "Done" : "Stopped") : res.message, !res.ok && !hide, res.privateText);
        if (res.relocated) {
            musicPurgePrivate();  // (a folder that is the vault's now)
            renderer_.clearCardThumbnails();
            vaultCardSeen_ = VaultManager::instance().location() == VaultManager::Location::SdCard;
            // The browser may still show the old vault folder.
            for (const FileOps::Moved& m : res.moved) {
                if (browser_.isOpen() && pathIsUnder(browser_.currentLocation(), m.from)) browser_.openVault();
            }
            if (res.lockWhenDone && VaultManager::instance().isUnlocked()) {
                performVaultLock();  // the locked state is the confirmation: no notice names a vault
                hubNotice_.clear();
            } else {
                VaultManager::instance().recordActivity(std::chrono::steady_clock::now());  // not "idle since the start"
                settings_.refresh();
            }
        } else if (!res.ok && res.relocation && VaultManager::instance().isUnlocked()) {
            settings_.setVaultMoveNotice(res.message);
        }
    }
    if (any && browser_.isOpen()) browser_.rescan();  // moved files appear / disappear
    if (any) musicRescanAt_ = {};  // (the Music tab looks again when it is opened)
#endif
}

void App::updateBrowserFooter(std::chrono::steady_clock::time_point now) {
#ifdef PIXELVR_HAVE_FREETYPE
    VulkanRenderer::BrowserPickBar bar;
    std::string text;
    bool warn = false;
    // Choosing a folder only lives in the open file browser (tabs, a playing video, the menu end it).
    if (picking() && (!browser_.isOpen() || downloadsWindow_ || settings_.isOpen() || musicTabShown())) cancelPick(false);
    // A fresh notice (e.g. why Move was refused) wins over both passive pick reasons and the progress line.
    if (!hubNotice_.empty()) {
        if (now >= hubNoticeUntil_ || (hubNoticePrivate_ && !VaultManager::instance().isUnlocked())) {
            hubNotice_.clear();
        }
        // (A notice is shown as the panel's toast, see updateNoticeToast; the footer keeps the
        // standing status.)
    }
    if (picking()) {
        bar.active = true;
        const bool copy = pick_.kind == PickState::Kind::Copy;
        if (pick_.kind == PickState::Kind::DownloadDir) {
            bar.text = "Download folder: open the folder to use";
            bar.confirmLabel = "Use this folder";
        } else if (pick_.kind == PickState::Kind::MusicLibraryRoot) {
            bar.text = "Music library: open the folder to add";
            bar.confirmLabel = "Use this folder";
        } else {
            const int n = static_cast<int>(pick_.sidecars.size());
            std::string name = pick_.srcLabel;
            if (name.size() > 34) {  // keep the start and the end (the extension), bytes are fine for a cut
                std::size_t head = 20, tail = name.size() - 11;
                while (head > 0 && (static_cast<unsigned char>(name[head]) & 0xC0) == 0x80) --head;
                while (tail < name.size() && (static_cast<unsigned char>(name[tail]) & 0xC0) == 0x80) ++tail;
                name = name.substr(0, head) + "..." + name.substr(tail);
            }
            bar.text = std::string(copy ? "Copying " : "Moving ") + name +
                       (n > 0 ? " (+" + std::to_string(n) + (n == 1 ? " file)" : " files)") : std::string());
            bar.confirmLabel = copy ? "Copy here" : "Move here";
        }
        const std::string why = pickReason();
        bar.canConfirm = why.empty();  // (the footer's key caps say how to confirm: publishBrowserGuide)
        // Don't treat still standing in the starting folder as an error warning in the footer
        // (clicking the disabled "Move here" pill still shows the refusal notice via confirmPick()).
        if (text.empty() && !why.empty() && why != "Opening the folder..." && why != "It is already in this folder") {
            text = why;
            warn = true;
        }
    }
    const FileOps::Status st = FileOps::instance().status();
    const bool lockedNow = !VaultManager::instance().isUnlocked();
    // Speed and time left from the last few seconds (EMA), short so it fits the footer.
    static uint64_t sLastDone = 0;
    static double sSpeed = 0.0;
    static auto sLastAt = now;
    std::string rate;
    int pct = 0;
    if (st.busy) {
        const double dt = std::chrono::duration<double>(now - sLastAt).count();
        if (st.done < sLastDone) sLastDone = 0;  // a new job
        if (dt >= 0.5) {
            const double inst = static_cast<double>(st.done - sLastDone) / dt;
            sSpeed = sSpeed <= 0.0 ? inst : sSpeed * 0.7 + inst * 0.3;
            sLastDone = st.done;
            sLastAt = now;
        }
        pct = st.total > 0 ? std::min(100, static_cast<int>(100.0 * static_cast<double>(st.done) / static_cast<double>(st.total))) : 0;
        static std::string sRate;
        static auto sRateAt = now;
        char b[64];
        if (now - sRateAt < std::chrono::seconds(3) && !sRate.empty()) {
            rate = sRate;  // steady text: it changes every few seconds, not every frame
        } else if (sSpeed > 1e5 && st.total > st.done) {
            sRateAt = now;
            const double left = static_cast<double>(st.total - st.done) / sSpeed;
            if (left >= 3600) std::snprintf(b, sizeof b, "  %.0f MB/s  %dh %02dm left", sSpeed / 1e6, static_cast<int>(left / 3600), static_cast<int>(left / 60) % 60);
            else std::snprintf(b, sizeof b, "  %.0f MB/s  %d min left", sSpeed / 1e6, std::max(1, static_cast<int>(left / 60 + 0.5)));
            rate = sRate = b;
        }
    } else {
        sLastDone = 0;
        sSpeed = 0.0;
        sLastAt = now;
    }
    if (text.empty() && st.busy && !(lockedNow && (st.privateLabel || st.relocating))) {  // a lock says nothing
        text = std::string(st.relocating ? "Vault move" : (st.copy ? "Copying " : "Moving ") + st.label) + ": " +
               std::to_string(pct) + " %" + rate + (st.waiting > 0 ? "  +" + std::to_string(st.waiting) : std::string());
    }
    settings_.pollVaultMeasure();
    settings_.tickVaultMoveNotice();
    settings_.setVaultMoveStatus(st.busy && st.relocating && FileOps::instance().relocationCancelling()
        ? std::string("Stopping the vault move...")
        : st.busy && st.relocating
        ? "Moving the vault: " + std::to_string(pct) + " %" + rate +
              ". Auto-lock is paused during the transfer (you can take the headset off)."
        : std::string());
    renderer_.setBrowserPickBar(bar);
    renderer_.setBrowserNotice(text, warn);
#else
    (void)now;
#endif
}

int App::run() {
    using namespace std::chrono_literals;

    lastFrameHeartbeatMs_.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count(),
        std::memory_order_relaxed);
    watchdogRunning_.store(true);
    watchdogThread_ = std::thread(&App::watchdogLoop, this);
    // The frame loop's own stack when it freezes (docs/PICTURE_VIEWER.md 10.5): a hang in a decoder
    // close or a driver ioctl that no other thread can look at. Silent while frames come.
    stallWatchdog_.start();
    playbackMemory_.load();
    orientation_.load();
#ifdef PIXELVR_HAVE_FREETYPE
    // Thumbnails follow the turns the user made (their workers ask for each picture's orientation).
    thumbnailCache_.setOrientationLookup([this](const std::string& path, long long size, long long mtime) {
        return orientation_.target(path, size, mtime);
    });
#endif
    if (!benchScriptPath_.empty() && !startBench()) {
        exitRequested_ = true;  // fall through to the normal shutdown below
    }

    while (!exitRequested_) {
        if (pendingAutoLock_.exchange(false, std::memory_order_acquire)) {
            if (log::detailed()) PIXELVR_LOG_INFO("App: applying pending auto-lock");
            performVaultLock();
        }

        if (!xr_.pollEvents(exitRequested_) || exitRequested_) {
            break;
        }
#ifdef PIXELVR_HAVE_FREETYPE
        // Closing (beginClose): over once the download has ended. Not for ever: whatever still holds it
        // (a share that does not answer) is waited for below, when the picture is gone.
        // (Nor when the headset is taken off: the runtime may hand out no more frames then, and there is
        // no picture to keep going.)
        if (closing_ && (!browser_.downloadActive() || std::chrono::steady_clock::now() - closingAt_ > 5s ||
                         !xr_.userPresent() || !VrKeyboard::instance().isUserPresent())) break;
#endif
        // No frames run without a session: plugins still learn it lost focus, and the stall watchdog
        // must not call a frame loop that is not running "stalled". (A headset that is off *with* a
        // running session is idled by the other watchdog thread: this loop may be the very thing the
        // runtime has stopped then, so it cannot report its own absence.)
        stallWatchdog_.setIdle(!xr_.sessionRunning());
        if (!xr_.sessionRunning()) updatePlugins();

        if (xr_.sessionRunning()) {
            const auto now = std::chrono::steady_clock::now();
            ++inputFrameSerial_;  // (a dialog shown before the input phase must not be answered by this frame's press)
#ifdef PIXELVR_ENABLE_DEPTH3D
            refreshDepth3dModelStatus(now, false);
#endif
            const auto frameWallStart = now;  // (the whole iteration, for the slow-frame line)
            [[maybe_unused]] double frameFeedMs = 0.0;  // this frame's steps (the PERF window keeps its own sums)
            [[maybe_unused]] double frameViewMs = 0.0;
            lastFrameHeartbeatMs_.store(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now.time_since_epoch()).count(),
                std::memory_order_relaxed);
            stallWatchdog_.beat();
            // Compute frame delta-time for continuous seek (F4).
            float dt = 0.0f;
            if (lastFrameTime_.time_since_epoch().count() > 0) {
                dt = std::chrono::duration<float>(now - lastFrameTime_).count();
                if (dt > 1.5f) frameGapResume_ = true;  // (the frame loop stood still: headset off, a hitch)
                dt = std::clamp(dt, 0.0f, 0.1f);  // cap to avoid huge jumps
            }
            lastFrameTime_ = now;

            pollFolderPlay();  // ("Play Folder" on a folder card: its listing came back from the worker)
            pollPanelPlaylistOpen();  // (a playlist file opened for the music side panel was read)
            pollPlaylistOperations();
            updateMusicIndex();
            updateMusicSwitch();
            pictureOrientationUpdate();  // (turned pictures: the vault's store, finished writes)
#ifdef PIXELVR_HAVE_MEDIA
            pollMediaOpens(now);
            updatePictures(dt);
#ifdef PIXELVR_ENABLE_DEPTH3D
            updatePictureDepth(dt);
#endif
            pollSubtitleLookups();
            updateStalls(now);
            // Feed every open screen's newest frame into its renderer slot. Held
            // dma-buf frames are released when a decoder is about to seek so it
            // can reclaim its V4L2 capture buffers (otherwise it wedges).
            const auto feedT0 = std::chrono::steady_clock::now();
#ifdef PIXELVR_ENABLE_DEPTH3D
            releaseIneligibleDepth3DOwner();
            renderer_.setDepth3dAvailable(depth3dModelUsable());
            const Depth3DParams depth3dParams = depth3dEffectiveParams();
#endif
            for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
                ScreenState& sc = screens_[slot];
#ifdef PIXELVR_ENABLE_DEPTH3D
                const bool depth3dEligible = updateDepth3DScreen(slot, dt, depth3dParams);
                depth3dDropHeldFrame(slot);
#endif
#ifdef PIXELVR_ENABLE_DEPTH3D
                if (sc.open && sc.picture && sc.picClip && sc.picClipReady && !sc.clip.busy()) {
                    // A slideshow's clip: updatePictures() took and showed its newest frame.
                    if (MediaEngine* clip = sc.clip.engine()) {
                        depth3dNoteSeek(slot, *clip);
                        if (depth3dEligible) {
                            depth3dFeedEngine(slot, *clip, depth3dParams, now);
                            if (!clip->drmActive()) depth3dSubmitFrame(slot, now);
                        }
                    }
                } else if (depth3dOwnership_.activeScreen == slot && depth3dEffectiveEnabled() &&
                           depth3dClipFrameHeld(slot)) {
                    depth3dTakeMap(slot, 0.0f);  // the clip's last frame, held: 3D may be switched on over it
                    depth3dSubmitFrame(slot, now);
                }
#endif
                if (!sc.open || sc.web || sc.picture) continue;
                if (sc.engine.needsFrameRelease()) {
                    renderer_.releaseVideoFrame(slot, true);  // seeking: keep the picture up
                    sc.engine.confirmFrameRelease();
#ifdef PIXELVR_ENABLE_DEPTH3D
                    if (depth3dOwnership_.activeScreen == slot && depth3dWorker_) depth3dWorker_->reset();
                    sc.depth3dLastSubmitAt = {};
#endif
                }
#ifdef PIXELVR_ENABLE_DEPTH3D
                depth3dNoteSeek(slot, sc.engine);
                if (depth3dEligible) depth3dFeedEngine(slot, sc.engine, depth3dParams, now);
#endif
                // Video always takes the normal path unchanged so playback runs at its
                // native frame rate regardless of depth inference cadence.
                if (sc.engine.drmActive()) {
                    // Zero-copy dma-buf path: import the decoder's frame directly.
                    if (sc.engine.latestDrmFrame(sc.drmFrame)) {
                        renderer_.updateVideoDmabuf(sc.drmFrame, slot);
                        if (slot == selectedScreen_) ++perf5sPresented_;
                    }
                } else if (sc.engine.latestFrame(sc.frame)) {
                    renderer_.updateVideoTexture(sc.frame.width, sc.frame.height,
                                                 sc.frame.y.data(), sc.frame.uv.data(),
                                                 sc.frame.colorspace, sc.frame.fullRange, slot, sc.frame.hdr);
                    if (slot == selectedScreen_) ++perf5sPresented_;
#ifdef PIXELVR_ENABLE_DEPTH3D
                    if (depth3dEligible) depth3dSubmitFrame(slot, now);
#endif
                }
#ifdef PIXELVR_ENABLE_DEPTH3D
                else if (depth3dEligible && sc.engine.paused()) {
                    depth3dSubmitFrame(slot, now);  // (no new frame will come: 3D switched on over a paused video)
                }
#endif
            }
            frameFeedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - feedT0).count();
            perfFeedMs_ += frameFeedMs;
#endif
            const auto frameT0 = std::chrono::steady_clock::now();
            xr_.renderFrame(
                [this, &frameViewMs](uint32_t viewIndex, uint32_t imageIndex,
                       const XrView& view, const ViewSwapchain& swapchain) {
                    const auto viewT0 = std::chrono::steady_clock::now();
                    renderer_.renderView(viewIndex, imageIndex, view, swapchain);
                    const double dViewMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - viewT0).count();
                    frameViewMs += dViewMs;
                    perfViewCpuMs_ += dViewMs;
                },
                [this, &frameViewMs](XrContext& xr, const XrView* views, uint32_t viewCount,
                       std::vector<CompositionLayer>& out) {
                    const auto uiT0 = std::chrono::steady_clock::now();
                    renderer_.renderLayersBefore(xr, views, viewCount, out);
                    const double dUiMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - uiT0).count();
                    frameViewMs += dUiMs;
                    perfViewCpuMs_ += dUiMs;
                },
                [this, &frameViewMs](XrContext& xr, const XrView* views, uint32_t viewCount,
                       std::vector<CompositionLayer>& out) {
                    const auto scT0 = std::chrono::steady_clock::now();
                    renderer_.renderLayersAfter(xr, views, viewCount, out);
                    const double dScMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - scT0).count();
                    frameViewMs += dScMs;
                    perfViewCpuMs_ += dScMs;
                });
            perfFrameMs_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frameT0).count();

            // Apply controller input that renderFrame synced this frame.
            const auto nowT = std::chrono::steady_clock::now();
            XrInputState in = xr_.input();
            if (closing_) {  // (nothing can be started or opened any more)
                in.clearButtons();
                in.select = in.selectHeld = false;
                in.comboEdge = -1;
                in.thumbstickX = in.thumbstickY = in.thumbstickLX = in.thumbstickLY = in.thumbstickRX = in.thumbstickRY = 0.0f;
            }
            const XrInputState rawIn = in;
            if (look_.active()) quietForLook(in);  // (updateLookAround reads rawIn, once the combo gate is known)
#ifdef PIXELVR_HAVE_MEDIA
            // Plex / Jellyfin episodes: previous / next arrows on the screen while the laser is on it.
            for (int s = 0; s < VulkanRenderer::kMaxVideoSlots; ++s) {
                const ScreenState& es = screens_[s];
                renderer_.setScreenNav(s, (es.open && es.webSuspended && es.plexEpisode && !es.plexAwaitingNext) ||
                                              (es.open && es.picture && es.show.count() > 1));
                // A still picture's turn buttons (lower corners); a clip cannot be turned.
                // (Also while a turn runs: a quick second press lands on the button, never on the screen.)
                renderer_.setScreenRotate(s, es.open && es.picture && !es.picClip && (es.picLoaded || es.picJob));
                // The slideshow's progress bar: a running slideshow on a picture (not a clip, not a Play Once GIF:
                // those move on at their own end), with the setting on. Hidden while the headset is off.
                float prog = -1.0f;
                if (es.open && es.picture && !es.picClip && es.picLoaded && es.pic && settings_.slideshowProgressBar() &&
                    !playbackPausedForAbsence_.load(std::memory_order_relaxed)) {
                    prog = static_cast<float>(es.show.timedProgress());
                }
                renderer_.setScreenProgress(s, prog);
                if (const bool room = wantsProgressBarRoom(s); room != progressBarRoom_[s]) {
                    progressBarRoom_[s] = room;  // (a slideshow started or ended here, or the setting changed)
                    // (Screens that are not joined have a gap for it, and may have been sized by hand.)
                    if (groupedScreen(s)) applyArrangement(arrangement_);
                }
                renderer_.setScreenSkip(s, skipPillLabel(s));
                // (A flat screen carries its subtitle in its picture; 360 / 180 floats it below the view centre.)
                std::string subs;
                if (es.open && !es.web && !es.picture && !es.openAbandoned) {
                    es.engine.subtitleAt(es.engine.position(), subs);
                }
                renderer_.setScreenSubtitle(s, subs);
                // Picture subtitles (Blu-ray / DVD tracks): the picture that is on right now.
                std::shared_ptr<const MediaEngine::SubtitlePicture> pic;
                if (es.open && !es.web && !es.picture && !es.openAbandoned) {
                    // Text subtitles are laid out inside the visible picture: its shape, 1080 rows high.
                    // (360 / 180: the subtitle floats in view on its own, laid out as for a 16:9 picture.)
                    // (0.72 of a 16:9 frame: as wide as the floating subtitle may be, so libass wraps there.)
                    const float subAspect = es.projection == 0 ? screenEyeAspect(s) : 0.72f * 16.0f / 9.0f;
                    screens_[s].engine.setSubtitleFrame(
                        std::clamp(static_cast<int>(1080.0f * subAspect + 0.5f), 480, 3840) & ~1, 1080);
                    pic = es.engine.subtitlePictureAt(es.engine.position());
                }
                if (pic) {
                    renderer_.setScreenSubtitlePicture(s, pic->id, pic->rgba.data(), pic->w, pic->h, pic->x, pic->y,
                                                       pic->canvasW, pic->canvasH);
                    if (subs.empty()) subs = "#";  // (for the log line below)
                } else {
                    renderer_.setScreenSubtitlePicture(s, 0, nullptr, 0, 0, 0, 0, 0, 0);
                }
                if (!subs.empty() && !es.subtitleLogged) {  // once per choice: the first line that is drawn
                    screens_[s].subtitleLogged = true;
                    PIXELVR_LOG_INFO("Subtitles: first line on screen %d at %.1f s (%d characters)", s + 1,
                                     es.engine.position(), static_cast<int>(subs.size()));
                }
            }
            // Skips the marked part playing on screen `ks`; false when there is none.
            const auto skipPart = [&](int ks) {
                if (ks < 0 || ks >= VulkanRenderer::kMaxVideoSlots || !screens_[ks].open || !screens_[ks].webSuspended ||
                    screens_[ks].plexAwaitingNext) {
                    return false;
                }
                {
                    ScreenState& es = screens_[ks];
                    const double pos = es.engine.position();
                    for (const auto& m : es.plexMarkers) {
                        if (pos < m.start || pos >= m.end) continue;
                        const double dur = es.engine.duration();
                        const bool toTheEnd = m.credits && (dur <= 0.0 || m.end >= dur - 5.0);
                        if (toTheEnd && es.plexEpisode) {
                            // Credits that run to the end of an episode: on to the next one.
                            webHosts_[ks].plexNext(static_cast<int64_t>(pos * 1000.0));
                            es.plexAwaitingNext = true;
                            es.plexNavManual = true;
                            es.plexNextSince = nowT;
                            renderer_.setScreenTitle(ks, "Next episode...", 20.0f);
                        } else {
                            es.engine.seek(dur > 1.0 ? std::min(m.end, dur - 1.0) : m.end);
                        }
                        PIXELVR_LOG_INFO("Web play: %s skipped on screen %d", m.credits ? "credits" : "intro", ks + 1);
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
                        return true;
                    }
                }
                return false;
            };
            if (in.select) {
                int ks = -1;
                if (renderer_.screenSkipHit(ks) && screens_[ks].open && screens_[ks].webSuspended &&
                    !screens_[ks].plexAwaitingNext) {
                    skipPart(ks);
                    in.select = in.togglePlay = false;  // the pill took the trigger
                }
            }
            // A tap on the right bumper skips too (one-handed, no pointing). Counted when the bumper
            // is let go, and never after it served as a shift: held longer than a tap, a stick off
            // centre at any moment, or the other bumper held. Resizing or panning must not end in a skip.
            {
                const bool stickOff = std::fabs(in.thumbstickX) >= 0.15f || std::fabs(in.thumbstickY) >= 0.15f ||
                                      std::fabs(in.thumbstickLX) >= 0.15f || std::fabs(in.thumbstickRX) >= 0.15f;
                // (in.next is the tap itself: it arrives when the bumper is let go, and not at all after
                // a long hold or a button pressed with it.)
                // (Not panShiftLatched_: every bumper press on a video sets it. A stick off centre is
                // what makes the bumper a shift, and that is checked here.)
                const bool blocked = stickOff || in.previousHeld || browser_.isOpen() ||
                                     settings_.isOpen() || downloadsWindow_ || actionMenu_.visible;
                if (nextTapGate_.update(in.nextHeld, in.next, blocked)) {
                    // The selected screen first, else any screen showing the pill.
                    bool done = skipPart(selectedScreen_);
                    for (int s = 0; s < VulkanRenderer::kMaxVideoSlots && !done; ++s) done = skipPart(s);
                    // No skip pill: on to the next episode / track / video of the folder (flat).
                    if (!done && !textEntry_.active && backgroundRestoreSlot_ >= 0 && renderer_.miniPlayerFocused()) {
                        musicNext(kBackgroundMusicSlot);
                        done = true;
                    }
                    if (!done && !textEntry_.active) done = musicOnlyDockTrack(1);
                    if (!done && !textEntry_.active) done = stepVideo(selectedScreen_, 1);
                    if (done) in.next = false;  // the skip took the tap
                }
                // The left bumper's tap, by the same rules: previous episode / track / video of the folder.
                const bool prevBlocked = stickOff || in.nextHeld || browser_.isOpen() || settings_.isOpen() ||
                                         downloadsWindow_ || actionMenu_.visible || textEntry_.active;
                if (prevTapGate_.update(in.previousHeld, in.previous, prevBlocked)) {
                    bool done = false;
                    if (backgroundRestoreSlot_ >= 0 && renderer_.miniPlayerFocused()) {
                        musicPrevious(kBackgroundMusicSlot);
                        done = true;
                    }
                    if (!done) done = musicOnlyDockTrack(-1);
                    if (!done) done = stepVideo(selectedScreen_, -1);
                    if (done) in.previous = false;
                }
            }
            if (in.select) {
                int ns = -1, side = -1;
                if (renderer_.screenRotateHit(ns, side) && screens_[ns].picture) {
                    pictureTurn(ns, side == 0 ? -1 : 1);  // a turn button in the picture's lower corner
                    in.select = in.togglePlay = false;
                } else if (renderer_.screenNavHit(ns, side) && screens_[ns].picture) {
                    pictureStep(ns, side == 0 ? -1 : 1);  // the arrow on the picture's edge
                    in.select = in.togglePlay = false;
                } else if (renderer_.screenNavHit(ns, side) && screens_[ns].webSuspended && screens_[ns].plexEpisode &&
                    !screens_[ns].plexAwaitingNext) {
                    ScreenState& es = screens_[ns];
                    const int64_t ms = static_cast<int64_t>(es.engine.position() * 1000.0);
                    if (side == 0) webHosts_[ns].plexPrev(ms);
                    else webHosts_[ns].plexNext(ms);
                    es.plexAwaitingNext = true;
                    es.plexNavManual = true;
                    es.plexNextSince = nowT;
                    renderer_.setScreenTitle(ns, side == 0 ? "Previous episode..." : "Next episode...", 20.0f);
                    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
                    PIXELVR_LOG_INFO("Web play: %s episode asked for on screen %d", side == 0 ? "previous" : "next", ns + 1);
                    in.select = in.togglePlay = false;  // the arrow took the trigger
                }
            }
            if (controlsNoticePending_ && xr_.sessionFocused()) {  // once the user can see it
                controlsNoticePending_ = false;
                renderer_.setDockHint("Button choices moved to SteamOS: SteamVR Settings > Controllers. "
                                      "Your custom buttons were reset.",
                                      20.0f);
            }
#endif
            if (!in.selectHeld) volumeDragging_ = false;  // a volume-bar drag ends with the trigger
            {
                // Laser smoothing (One Euro): steady while the hand is still,
                // quick on fast moves. Everything downstream (hit tests, the
                // beam, grabbing) uses this ray.
                static const OneEuroParams kPos[4] = {{}, {6.0f, 20.0f, 2.5f}, {3.0f, 15.0f, 2.5f}, {2.0f, 10.0f, 2.5f}};
                static const OneEuroParams kRot[4] = {{}, {3.0f, 3.0f, 2.5f}, {1.5f, 2.5f, 2.5f}, {0.8f, 2.0f, 2.5f}};
                const int lvl = std::clamp(settings_.laserSmoothing(), 0, 3);
                for (int h = 0; h < 2; ++h) {
                    XrInputState::ControllerPose& c = in.controllers[h];
                    if (!c.active || lvl == 0) {
                        aimFilter_[h].reset();
                        continue;
                    }
                    aimFilter_[h].filter(c.position, c.orientation, dt, kPos[lvl], kRot[lvl]);
                }
            }

            // Vault unlock combo gate: a full grip press held on either hand (or a
            // combo in progress / just released). Decided before anything reads
            // the buttons, so a combo step (B = Back, ...) can't also act on the
            // keyboard, a grab or a web page. comboEdge itself is never cleared.
            const bool gripFullHeld = in.gripFullPressHeld[0] || in.gripFullPressHeld[1];
            static bool sPrevGripFullHeld = false;
            if (gripFullHeld != sPrevGripFullHeld) {
                if (!gripFullHeld && sPrevGripFullHeld) {
                    lastGripFullRelease_ = nowT;
                }
                sPrevGripFullHeld = gripFullHeld;
                // (Detailed logs only: by default nothing marks when a combo may be entered.)
                if (log::detailed()) {
                    PIXELVR_LOG_INFO("Grip full press state changed: %s (L val: %.2f, R val: %.2f)",
                                     gripFullHeld ? "HELD" : "RELEASED", in.gripValue[0], in.gripValue[1]);
                }
            }
            const bool gripGracePeriod = (lastGripFullRelease_.time_since_epoch().count() > 0) &&
                                         ((nowT - lastGripFullRelease_) < 300ms);
            const bool comboActive = VaultManager::instance().isComboEntryActive(nowT);
            const bool comboGate = gripFullHeld || comboActive || gripGracePeriod;
            const bool recordingCombo = VaultManager::instance().isRecordingCombo();
            // While a new combo is being recorded only comboEdge (the symbols) and
            // Select (the Cancel row) act: no button may close or leave Settings.
            if (comboGate || recordingCombo) in.clearButtons();
            updateLookAround(rawIn, comboGate || recordingCombo, nowT, in);

            // In-app keyboard (text entry). It owns all controller input while open:
            // the trigger presses the key under the laser; the stick / D-pad move a key focus
            // that A types; X deletes, Y finishes; the arrow keys and pointing into the text move
            // the cursor; Back / Main Menu cancel.
            const bool kbOpen = textEntry_.active;
            if (kbOpen) {
                if (in.back || in.mainMenu) {
                    smbChain_ = false;
                    cancelKeyboard();
                } else {
                    using namespace std::chrono_literals;
                    const int hand = renderer_.pointerHand() == 0 ? 0 : 1;
                    {
                        // Stick and D-pad: the key focus, key by key (a first step, then repeat while held).
                        float sx = in.thumbstickX;
                        float sy = in.thumbstickY;
                        if (in.dpadUpHeld) sy = 1.0f;
                        else if (in.dpadDownHeld) sy = -1.0f;
                        if (in.dpadRightHeld) sx = 1.0f;
                        else if (in.dpadLeftHeld) sx = -1.0f;
                        const int fdy = navStep(sy, nowT);
                        const int fdx = navStepX(sx, nowT);
                        if (fdx != 0 || fdy != 0) {
                            kbFocus_ = VulkanRenderer::keyboardKeyNeighbour(kbFocus_, fdx, fdy);
                            kbNavOwns_ = true;
                            kbNavHoverKey_ = renderer_.keyboardKeyHovered();
                            xr_.triggerHaptic(hand, 0.006f, 0.0f, 0.25f);
                        }
                    }

                    const int key = renderer_.keyboardKeyHovered();
                    // The laser takes the focus over once it is on another key than when the stick moved
                    // it (a beam resting on the sheet does not undo the stick's steps).
                    if (key >= 0 && (!kbNavOwns_ || key != kbNavHoverKey_)) {
                        kbNavOwns_ = false;
                        const int kc = VulkanRenderer::keyboardKeyCode(key);
                        if (kc != 8 && kc != 9) kbFocus_ = key;  // (not the prompt-line pills)
                    }
                    if (in.togglePlay && kbFocus_ >= 0) {
                        // A types the key with the focus rim, wherever the laser is.
                        xr_.triggerHaptic(hand, 0.015f, 0.0f, 0.45f);
                        pressKeyboardKey(kbFocus_);
                    } else if (in.recenter) {
                        xr_.triggerHaptic(hand, 0.015f, 0.0f, 0.45f);
                        pressKeyboardKey(keyboardKeyWithCode(1));  // X: delete the character before the cursor
                    } else if (in.options) {
                        xr_.triggerHaptic(hand, 0.015f, 0.0f, 0.45f);
                        smbChain_ = false;  // Y: done (in the share form: back to the form, not the next field)
                        pressKeyboardKey(keyboardKeyWithCode(7));
                    }

                    const bool pressed = in.select && textEntry_.active;
                    if (pressed && textEntry_.password && renderer_.keyboardRevealHovered()) {
                        textEntry_.reveal = !textEntry_.reveal;
                        if (kbWebSlot_ < 0) kbRevealSession_ = textEntry_.reveal;  // kept for the session
                        xr_.triggerHaptic(hand, 0.015f, 0.0f, 0.45f);
                    } else if (pressed && key >= 0) {
                        xr_.triggerHaptic(hand, 0.015f, 0.0f, 0.45f);
                        pressKeyboardKey(key);
                        // Cursor arrows and Delete repeat while the trigger is held.
                        const int code = VulkanRenderer::keyboardKeyCode(key);
                        if (textEntry_.active && (code == 1 || code == 5 || code == 6)) {
                            kbRepeat_.key = key;
                            kbRepeat_.start = nowT;
                            kbRepeat_.next = nowT + 380ms;
                        }
                    } else if (kbRepeat_.key >= 0) {
                        if (!in.selectHeld || key != kbRepeat_.key) {
                            kbRepeat_.key = -1;  // released or pointer moved off the key
                        } else if (nowT >= kbRepeat_.next) {
                            kbRepeat_.next = nowT + repeatInterval(nowT - kbRepeat_.start);
                            pressKeyboardKey(kbRepeat_.key);
                            xr_.triggerHaptic(hand, 0.006f, 0.0f, 0.25f);
                        }
                    }

                    // Click into the text field to place the cursor there; keep
                    // the trigger held and sweep to drag it.
                    if (pressed && renderer_.keyboardFieldHovered()) {
                        const int pos = renderer_.keyboardCursorAtPointer();
                        if (pos >= 0) {
                            webCaretTo(static_cast<std::size_t>(pos));
                            textEntry_.cursor = static_cast<std::size_t>(pos);
                            kbFieldDrag_ = true;
                            xr_.triggerHaptic(hand, 0.010f, 0.0f, 0.35f);
                        }
                    } else if (kbFieldDrag_) {
                        if (!in.selectHeld) {
                            kbFieldDrag_ = false;
                        } else if (renderer_.keyboardFieldHovered()) {
                            const int pos = renderer_.keyboardCursorAtPointer();
                            if (pos >= 0 && static_cast<std::size_t>(pos) != textEntry_.cursor) {
                                webCaretTo(static_cast<std::size_t>(pos));
                                textEntry_.cursor = static_cast<std::size_t>(pos);
                                xr_.triggerHaptic(hand, 0.004f, 0.0f, 0.2f);
                            }
                        }
                    }
                }
                in.thumbstickX = 0.0f;
                in.thumbstickY = 0.0f;
                in.select = false;
                in.selectHeld = false;
                in.clearButtons();  // every action is the keyboard's while it is open
                if (smbModal_.active && smbModal_.editingField != SmbModalState::Field::None) {
                    updateSmbModalMenu();
                }
                if (shareLogin_.active && shareLogin_.editingField != ShareLoginState::Field::None) {
                    updateShareLoginMenu();
                }
            }
            renderer_.setKeyboardModal(textEntry_.active, textEntry_.prompt, textEntry_.text,
                                       textEntry_.password, nullptr,
                                       static_cast<int>(textEntry_.cursor));
            renderer_.setKeyboardModes(textEntry_.shift, textEntry_.symbols);
            renderer_.setKeyboardReveal(textEntry_.password, textEntry_.password && textEntry_.reveal);
            if (textEntry_.peekStart >= 0 && nowT >= kbPeekUntil_) textEntry_.peekStart = -1;
            renderer_.setKeyboardExtras(textEntry_.active ? kbFocus_ : -1, textEntry_.enterLabel, textEntry_.capsLock,
                                        textEntry_.active && smbChain_, textEntry_.peekStart, textEntry_.peekLen);

            // Multi-screen grab: while the trigger is held on an unlocked screen it
            // follows the laser (grab point stays under it) and turns to face the
            // viewer. Stick up/down = distance, left/right = size; release drops it.
            if (movingScreen_ >= 0) {
                VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(movingScreen_);
                if (!pl.active || !screens_[movingScreen_].open) {
                    movingScreen_ = -1;
                } else {
                    const int hand = (renderer_.laserOn(0) && !renderer_.laserOn(1)) ? 0 : 1;
                    const auto& ctl = in.controllers[hand];
                    if (ctl.active) {
                        const bool group = groupedScreen(movingScreen_);
                        if (std::fabs(in.thumbstickY) > 0.2f) {
                            movingDistance_ = std::clamp(movingDistance_ + in.thumbstickY * dt * 1.5f, 1.0f, 16.0f);
                        }
                        if (std::fabs(in.thumbstickX) > 0.2f) {
                            const float k = 1.0f + in.thumbstickX * dt * 0.8f;
                            if (group) scaleLayout(k, 2.2f);
                            else pl.scale = std::clamp(pl.scale * k, 0.35f, 4.0f);
                        }
                        const float fwdLocal[3] = {0.0f, 0.0f, -1.0f};
                        float fwd[3];
                        quatRotate(ctl.orientation, fwdLocal, fwd);
                        for (int k = 0; k < 3; ++k) {
                            pl.center[k] = ctl.position[k] + fwd[k] * movingDistance_ + grabOffset_[k];
                        }
                        if (group) {
                            // Snapped screens move as one wall, edges kept together.
                            moveArrangementTo(movingScreen_, pl.center);
                            pl = renderer_.screenPlacement(movingScreen_);
                        }
                        const float d[3] = {pl.center[0] - in.headPos[0], pl.center[1] - in.headPos[1],
                                            pl.center[2] - in.headPos[2]};
                        const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                        if (len > 1e-3f && !group) {
                            pl.yaw = std::atan2(-d[0], -d[2]);
                            pl.pitch = std::asin(std::clamp(d[1] / len, -1.0f, 1.0f));
                            pl.roll = 0.0f;
                        }
                        if (!group) renderer_.setScreenPlacement(movingScreen_, pl);
                    }
                    // Releasing the trigger drops the screen (Back / Main Menu too).
                    if (!in.selectHeld || in.back || in.mainMenu) {
                        // Moving one screen of an unsnapped layout ends that layout
                        // (new screens then get the default placement).
                        if (!groupedScreen(movingScreen_) && inArrangement(movingScreen_)) {
                            const float mx = pl.center[0] - grabStart_[0];
                            const float my = pl.center[1] - grabStart_[1];
                            const float mz = pl.center[2] - grabStart_[2];
                            if (mx * mx + my * my + mz * mz > 0.02f * 0.02f ||
                                std::fabs(pl.scale - grabStartScale_) > 0.01f) {
                                arrangementActive_ = false;
                                arrangementBroken_ = true;
                            }
                        }
                        if (!multiScreenEnabled() && movingScreen_ == 0) {
                            // Single screen, let go without a real move: it was a click. The screen goes
                            // back exactly (the grab turned it to face the head) and the controls hide,
                            // as a click on the picture always did.
                            const float mx = pl.center[0] - grabStart_[0];
                            const float my = pl.center[1] - grabStart_[1];
                            const float mz = pl.center[2] - grabStart_[2];
                            if (mx * mx + my * my + mz * mz <= 0.02f * 0.02f &&
                                std::fabs(pl.scale - grabStartScale_) <= 0.01f) {
                                renderer_.setScreenPlacement(0, grabStartPlacement_);
                                singleMoved_ = grabStartSingleMoved_;
                                if (!in.back && !in.mainMenu) dismissHud(in, nowT);
                            }
                        }
                        movingScreen_ = -1;
                        xr_.triggerHaptic(hand, 0.030f, 0.0f, 0.5f);
                    }
                }
                in.select = false;
                in.selectHeld = false;
                in.clearButtons();  // the grab owns the input
                in.thumbstickX = 0.0f;
                in.thumbstickY = 0.0f;
                in.thumbstickLX = in.thumbstickLY = 0.0f;  // (no scrub or 30 s step from resizing it)
                in.thumbstickRX = in.thumbstickRY = 0.0f;
                lastControllerActivity_ = nowT;
            }

            // Web browser screen: page frames in, laser as the mouse while the
            // screens are locked (unlocked, trigger grabs it like any screen).
            // Trigger = click (a press only becomes a drag after moving past a
            // small slop, so laser jitter doesn't select text), thumbstick =
            // scroll, B = back. Close it with the dock's X like any screen.
            BrowserHost::tickIdle();
            // Chromium install: progress in its dialog; when done, open the
            // browser screen that asked for it.
            {
                const ChromiumInstaller::State before = chromiumInstaller_.state();
                chromiumInstaller_.poll();
                const ChromiumInstaller::State now = chromiumInstaller_.state();
                const bool dialogUp = actionMenu_.visible && actionMenu_.page == menupage::Chromium;
                if (now == ChromiumInstaller::State::Done) {
                    chromiumInstaller_.reset();
                    if (dialogUp) actionMenu_.visible = false;
#ifdef PIXELVR_HAVE_FREETYPE
                    browser_.setOpen(false);
#endif
                    if (installWebSlot_ >= 0 && !screens_[installWebSlot_].open) {
                        loadWeb(installWebSlot_, installWebUrl_, installWebKiosk_);
                        installWebSlot_ = -1;
                    } else if (installWebSlot_ >= 0) {
                        // Something plays there now (the dialog was hidden):
                        // don't replace it, ask.
                        installWebSlot_ = -1;
                        if (multiScreenEnabled()) {
                            openWebScreen(installWebUrl_, installWebKiosk_);  // which screen?
                        } else {
                            actionMenu_.visible = true;
                            actionMenu_.page = menupage::Chromium;
                            actionMenu_.title = "Chromium is installed";
                            actionMenu_.subtitle = installWebKiosk_ ? "Open YouTube now? It replaces what is playing."
                                                                    : "Open the browser now? It replaces what is playing.";
                            actionMenu_.options = {installWebKiosk_ ? "Open YouTube" : "Open browser", "Not now"};
                            actionMenu_.selectedOption = 0;
                        }
                    }
                } else if (now == ChromiumInstaller::State::Failed && before == ChromiumInstaller::State::Running) {
                    showChromiumDialog();  // show why, offer to try again
                } else if (now == ChromiumInstaller::State::Running && dialogUp) {
                    showChromiumDialog();  // progress
                }
            }
            for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
                if (!screens_[slot].web && !screens_[slot].webSuspended) continue;
                BrowserHost& host = webHosts_[slot];
                host.setPlexNative(true);  // Plex videos always play in our player
                host.poll();
                // The page behind a Plex video went away: keep the video playing;
                // returning to the dead page then closes the screen below.
                if (!host.running() && screens_[slot].webSuspended) continue;
                if (!host.running()) {  // helper or Chromium died
                    const std::string why = host.lastError();
                    const bool missing = why.rfind("Chromium is not installed", 0) == 0;
                    if (missing) {  // remember what to open once it is installed
                        installWebSlot_ = slot;
                        installWebUrl_ = host.startUrl();
                        installWebKiosk_ = host.kiosk();
                    }
                    closeMedia(slot);
#ifdef PIXELVR_HAVE_FREETYPE
                    if (missing) {
                        showChromiumDialog();  // offer to install it right here
                    } else if (!why.empty()) {
                        browser_.setStatus("Browser: " + why);
                        browser_.setOpen(true);
                    }
#endif
                    continue;
                }
                if (const uint8_t* rgba = host.takeFrame()) {
                    const float before = renderer_.webScreenHeightFactor(slot);
                    renderer_.updateWebFrame(slot, rgba, host.frameWidth(), host.frameHeight());
                    // The page's height (toolbar shown / hidden, first frame) is
                    // only known now: re-lay the arrangement around it.
                    if (arrangementActive_ && std::fabs(renderer_.webScreenHeightFactor(slot) - before) > 1e-3f &&
                        std::find(arrangement_.order.begin(), arrangement_.order.end(), slot) !=
                            arrangement_.order.end()) {
                        applyArrangement(arrangement_);
                    }
                }
                BrowserHost::PlexPlay plexPlay;
                while (host.takePlexPlay(plexPlay)) {
                    // (A screen that finished an episode takes the next one's hand-off too.)
                    if (!screens_[slot].web && !screens_[slot].plexAwaitingNext) continue;
                    // Plex Web restores the play queue another window is already playing natively.
                    const std::string item = plexPlay.url.substr(0, plexPlay.url.find('?'));
                    bool playing = false;
                    for (int o = 0; o < VulkanRenderer::kMaxVideoSlots; ++o) {
                        const std::string& op = screens_[o].path;
                        playing = playing || (o != slot && screens_[o].webSuspended && op.substr(0, op.find('?')) == item);
                    }
                    if (playing) host.plexRelease();
                    else beginWebPlay(slot, plexPlay);
                }
                // Hand-offs waiting for the server (a sleeping disk can take 15 s+): start them
                // once the first bytes arrived; the frame loop never waits on the network.
                for (size_t p = 0; p < pendingWebPlays_.size();) {
                    PendingWebPlay& pw = pendingWebPlays_[p];
                    if (pw.slot != slot) {
                        ++p;
                        continue;
                    }
                    const int st = pw.state->load();
                    const bool timedOut = std::chrono::steady_clock::now() - pw.since > std::chrono::seconds(90);
                    if (!screens_[slot].web && !screens_[slot].webSuspended) {
                        pendingWebPlays_.erase(pendingWebPlays_.begin() + static_cast<long>(p));  // page closed meanwhile
                    } else if (!screens_[slot].web && !screens_[slot].plexAwaitingNext) {
                        pendingWebPlays_.erase(pendingWebPlays_.begin() + static_cast<long>(p));  // returned to the page meanwhile
                    } else if (st != 0 || timedOut) {
                        const BrowserHost::PlexPlay play = pw.play;
                        pendingWebPlays_.erase(pendingWebPlays_.begin() + static_cast<long>(p));
                        if (st == 1) {
                            startPlexPlay(slot, play);
                        } else {
                            PIXELVR_LOG_WARN("Web play: the server did not send \"%s\"", log::shown(play.title).c_str());
                            renderer_.setScreenTitle(slot, "The server did not start the video. Try again.", 6.0f, true);
                            host.plexRelease();
                        }
                    } else {
                        ++p;
                    }
                }
                BrowserHost::SaveFile saveFile;
                while (host.takeSaveFile(saveFile)) {
                    browser_.setDownloadDir(settings_.downloadDir());
                    browser_.startDownload(saveFile.url, saveFile.name, false);
                }
                // Text fields: a click into one opens the keyboard, which then
                // types straight into the page; it closes when the field does.
                BrowserHost::FocusEvent fe;
                while (host.takeFocusEvent(fe)) {
                    if (fe.focused && kbWebSlot_ == slot) {
                        textEntry_.text = fe.value;
                        textEntry_.cursor = utf16ToByteOffset(fe.value, fe.cursor);
                        if (textEntry_.password != fe.password) textEntry_.reveal = false;
                        textEntry_.password = fe.password;
                    } else if (fe.focused && fe.byClick && !textEntry_.active && slot == webMouseSlot_) {
                        openWebKeyboard(slot, &fe, in);
                    } else if (!fe.focused && kbWebSlot_ == slot) {
                        cancelKeyboard();
                    }
                }
                int fieldCursor = 0;
                std::string fieldValue;
                if (host.takeFieldValue(fieldCursor, fieldValue) && kbWebSlot_ == slot) {
                    textEntry_.text = fieldValue;
                    textEntry_.cursor = utf16ToByteOffset(fieldValue, fieldCursor);
                }
            }
            const bool hubShown = hubIsOpen();
            // In menus the D-pad steps like the stick: a full stick push while
            // held, so navStep / navStepX give it the same first step and repeat.
            if ((hubShown || actionMenu_.visible) && !textEntry_.active &&
                movingScreen_ < 0) {
                const float dy = in.dpadUpHeld ? 1.0f : (in.dpadDownHeld ? -1.0f : 0.0f);
                const float dx = in.dpadRightHeld ? 1.0f : (in.dpadLeftHeld ? -1.0f : 0.0f);
                if (dy != 0.0f && std::fabs(in.thumbstickY) < 0.5f) in.thumbstickY = dy;
                if (dx != 0.0f && std::fabs(in.thumbstickX) < 0.5f) in.thumbstickX = dx;
                dpadRepeatDir_ = 0;  // the playback repeat starts afresh
            }
            bool laserOnWeb = false;  // the D-pad leaves web pages alone (for now)
            (void)laserOnWeb;
            if (!hubShown && !actionMenu_.visible && !textEntry_.active && !screensUnlocked_ &&
                movingScreen_ < 0) {
                constexpr float kClickSlop = 16.0f;  // page pixels
                int ws = -1;
                float u = 0.0f, v = 0.0f;
                const bool onWeb = renderer_.webPointer(ws, u, v) && screens_[ws].web;
                laserOnWeb = onWeb;
                const float rawStickY = in.thumbstickY;  // before the page takes it (latch below)
                // A press stays with the screen it started on.
                if (onWeb && !webMouseDown_ && ws != webMouseSlot_) {
                    webMouseSlot_ = ws;
                    webHoverValid_ = false;
                }
                BrowserHost* host = (webMouseSlot_ >= 0 && screens_[webMouseSlot_].web) ? &webHosts_[webMouseSlot_]
                                                                                       : nullptr;
                if (host && onWeb && ws == webMouseSlot_) {
                    const float rx = u * static_cast<float>(host->frameWidth());
                    const float ry = v * static_cast<float>(host->frameHeight());
                    if (!webHoverValid_) {
                        webMouseX_ = rx;
                        webMouseY_ = ry;
                        webHoverValid_ = true;
                    } else {  // light smoothing against hand jitter
                        webMouseX_ += (rx - webMouseX_) * 0.5f;
                        webMouseY_ += (ry - webMouseY_) * 0.5f;
                    }
                    if (in.select) {
                        if (webMouseSlot_ != selectedScreen_) selectScreen(webMouseSlot_);
                        webDownX_ = webMouseX_;
                        webDownY_ = webMouseY_;
                        webDragging_ = false;
                        host->mouseMove(webDownX_, webDownY_);
                        host->mouseDown(webDownX_, webDownY_);
                        webMouseDown_ = true;
                        in.select = false;
                        in.togglePlay = false;
                    } else if (webMouseDown_) {
                        const float dx = webMouseX_ - webDownX_;
                        const float dy = webMouseY_ - webDownY_;
                        if (!webDragging_ && dx * dx + dy * dy > kClickSlop * kClickSlop) webDragging_ = true;
                        if (webDragging_) host->mouseMove(webMouseX_, webMouseY_);
                    } else {
                        host->mouseMove(webMouseX_, webMouseY_);
                    }
                    if (std::fabs(in.thumbstickY) > 0.2f) {
                        webWheelAccum_ += in.thumbstickY * dt * 1800.0f;  // wheel units (120 per notch)
                        const int steps = static_cast<int>(webWheelAccum_);
                        if (steps != 0) {
                            host->wheel(webMouseX_, webMouseY_, steps);
                            webWheelAccum_ -= static_cast<float>(steps);
                        }
                    }
                    // On a page the stick never moves the screen, also below the
                    // scroll threshold (the screen push starts at 0.15).
                    in.thumbstickY = 0.0f;
                    if (in.back) {  // browser Back, and nothing else
                        host->back();
                        in.back = false;
                    }
                } else if (!onWeb) {
                    webHoverValid_ = false;
                }
                // The stick stays with the page while it is held after scrolling
                // there, and briefly after the laser leaves: a frame where the hit
                // test slips off the screen (Plex's menus reach its edge) must not
                // nudge the screen.
                const bool stickHeld = std::fabs(rawStickY) > 0.15f;
                if (onWeb) {
                    webStickUntil_ = nowT + std::chrono::milliseconds(400);
                    if (stickHeld) webStickLatched_ = true;
                }
                if (!stickHeld) webStickLatched_ = false;
                if (!onWeb && (webStickLatched_ || nowT < webStickUntil_)) in.thumbstickY = 0.0f;
                if (host && webMouseDown_ && !in.selectHeld) {
                    // A press that never left the slop is a clean click where it started.
                    if (webDragging_) host->mouseUp(webMouseX_, webMouseY_);
                    else host->mouseUp(webDownX_, webDownY_);
                    webMouseDown_ = false;
                    webDragging_ = false;
                }
            }

#ifdef PIXELVR_HAVE_MEDIA
            // Music view on a screen: queue rows are clickable, and the stick scrolls
            // the queue while pointing at it (transport controls live on the dock).
            // With the hub open only the side panel beside it.
            const bool dialogUp = actionMenu_.visible || textEntry_.active;
            // (The place the laser hit it at: not on the frame the hub opens or closes.)
            const bool laserOnMusicPanel = renderer_.musicPanelFocused() && renderer_.musicPanelBesideHub() == hubShown;
            const bool panelHasStick =
                hubStick_.update(in.thumbstickX, in.thumbstickY, hubShown && !dialogUp && laserOnMusicPanel,
                                 in.dpadUpHeld || in.dpadDownHeld || in.dpadLeftHeld || in.dpadRightHeld);
            if (dialogUp) {  // a dialog over the panel ends what was being dragged there (nothing lands)
                musicPanelSeeking_ = musicPanelSeekLyrics_ = musicPanelVolumeDrag_ = false;
                if (musicDragSlot_ == VulkanRenderer::kMusicPanelViewSlot) endMusicDrag();
            }
            // The hub closed under a panel drag while the screens are unlocked or moving: the block below
            // is skipped, so the release would never be seen. End the drag here (nothing lands).
            if (!dialogUp && !comboGate && !hubShown && (screensUnlocked_ || movingScreen_ >= 0)) {
                musicPanelSeeking_ = musicPanelSeekLyrics_ = musicPanelVolumeDrag_ = false;
                if (musicDragSlot_ == VulkanRenderer::kMusicPanelViewSlot) endMusicDrag();
            }
            if (!dialogUp && !comboGate && (hubShown || (!screensUnlocked_ && movingScreen_ < 0))) {
                int ms = -1;
                const int mh = renderer_.musicHover(ms);
                if (hubShown && ms != VulkanRenderer::kMusicPanelViewSlot) ms = -1;
                // The side panel's bars follow the laser while the trigger is held (a seek lands on release).
                if (musicPanelSeeking_ || musicPanelVolumeDrag_) {
                    ScreenState& bgd = screens_[kBackgroundMusicSlot];
                    const MusicPanelLayout& pl = renderer_.musicPanelLayout();
                    const bool onPanel = renderer_.musicPanelFocused();
                    if (in.selectHeld && backgroundRestoreSlot_ >= 0) {
                        if (onPanel && musicPanelSeeking_) {
                            musicPanelSeekFrac_ =
                                musicPanelProgressAt(pl, renderer_.musicPanelPointerX(), musicPanelSeekLyrics_);
                        }
                        if (onPanel && musicPanelVolumeDrag_) {
                            bgd.volume = musicPanelVolumeAt(pl, renderer_.musicPanelPointerX());
                            if (bgd.volume > 0.0f) bgd.muted = false;
                        }
                    } else {
                        if (musicPanelSeeking_ && backgroundRestoreSlot_ >= 0 && bgd.open && !bgd.opening) {
                            const double dur = bgd.engine.duration();
                            if (dur > 0.0) bgd.engine.seek(std::clamp<double>(musicPanelSeekFrac_, 0.0, 1.0) * dur);
                        }
                        musicPanelSeeking_ = false;
                        musicPanelSeekLyrics_ = false;
                        musicPanelVolumeDrag_ = false;
                    }
                }
                // R5: a maximized music screen's timeline follows the laser while the trigger is held (on that
                // screen); the seek lands on release.
                if (musicScreenSeekSlot_ >= 0) {
                    const int ss = musicScreenSeekSlot_;
                    if (!isMusicScreen(ss) || !renderer_.musicLayoutValid(ss)) {
                        musicScreenSeekSlot_ = -1;
                    } else if (in.selectHeld) {
                        if (ms == ss) {
                            musicScreenSeekFrac_ = musicScreenProgressAt(
                                renderer_.musicLayout(ss), static_cast<MusicPanelTab>(screens_[ss].musicTab),
                                renderer_.musicScreenPointerX());
                        }
                    } else {
                        ScreenState& ssc = screens_[ss];
                        if (ssc.open && !ssc.opening && !ssc.musicNetworkPaused) {
                            const double dur = ssc.engine.duration();
                            if (dur > 0.0) ssc.engine.seek(std::clamp<double>(musicScreenSeekFrac_, 0.0, 1.0) * dur);
                        }
                        musicScreenSeekSlot_ = -1;
                        updateMusicView(ss);
                    }
                }
                // A maximized screen's volume bar follows the laser while the trigger is held (on that screen).
                if (musicScreenVolumeSlot_ >= 0) {
                    const int vs = musicScreenVolumeSlot_;
                    if (!isMusicScreen(vs) || !renderer_.musicLayoutValid(vs) || !in.selectHeld) {
                        musicScreenVolumeSlot_ = -1;
                    } else if (ms == vs) {
                        ScreenState& vsc = screens_[vs];
                        vsc.volume = musicScreenVolumeAt(renderer_.musicLayout(vs), renderer_.musicScreenPointerX());
                        if (vsc.volume > 0.0f) vsc.muted = false;
                    }
                }
                // R3: a lifted queue row follows the laser while the trigger is held; on release it lands in the
                // gap the renderer worked out (off the list or B: nothing moves). Near the list's top / bottom
                // edge the list scrolls a row every 0.25 s.
                if (musicDragSlot_ >= 0) {
                    const int ds = musicDragSlot_;
                    const bool dragPanel = ds == VulkanRenderer::kMusicPanelViewSlot;
                    const bool viewOk = dragPanel ? (backgroundRestoreSlot_ >= 0 && renderer_.musicPanelShown() &&
                                                     musicPanelTab_ == static_cast<int>(MusicPanelTab::Queue))
                                                  : (isMusicScreen(ds) &&
                                                     screens_[ds].musicTab == static_cast<int>(MusicPanelTab::Queue));
                    const MusicQueueLayout* dl = renderer_.musicQueueLayout(ds);
                    ScreenState& dsc = screens_[ds];
                    int gap = -1, edge = 0;
                    const bool inside = renderer_.musicDragTarget(ds, gap, edge);
                    if (!viewOk || !dl || dsc.queue.empty() || in.back) {
                        if (in.back) in.back = false;  // (B cancels the drag only)
                        endMusicDrag();
                    } else if (in.selectHeld) {
                        const auto nowD = std::chrono::steady_clock::now();
                        if (inside && edge != 0 && nowD >= musicDragNextScroll_) {
                            MusicQueueState st{dsc.queue.size(), dsc.queue.current(), dsc.musicPlayedFolded,
                                               dsc.musicScroll.first + edge};
                            dsc.musicScroll.first = clampMusicQueueFirstItem(*dl, st);
                            dsc.musicScroll.revealPending = false;
                            musicDragNextScroll_ = nowD + std::chrono::milliseconds(250);
                        }
                        in.thumbstickY = 0.0f;
                    } else {
                        const int count = dsc.queue.size();
                        const int from = musicDragRow_;
                        const int to = inside && gap >= 0 ? musicQueueDropTarget(from, gap, count) : from;
                        endMusicDrag();
                        if (to != from && dsc.queue.moveTrackTo(from, to)) {
                            xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.020f, 0.0f, 0.5f);
                        }
                        updateMusicView(ds);
                    }
                }
                // The music side panel (stage S2): the background music's queue / lyrics, its own controls.
                const bool panelHere = ms == VulkanRenderer::kMusicPanelViewSlot && backgroundRestoreSlot_ >= 0 &&
                                       !screens_[kBackgroundMusicSlot].queue.empty() && renderer_.musicPanelShown() &&
                                       laserOnMusicPanel;
                if (hubShown && panelHere) {
                    // A is OK in the hub: on the panel it clicks what the laser is on, unless the buttons own
                    // the focus (then it is the hub's focused item's). A trigger pull here is the laser's too.
                    if (in.togglePlay && !in.select && laserFocus_.laserOwns()) in.select = true;
                    if (in.select) {
                        in.togglePlay = false;
                        laserFocus_.take();
                    }
                }
                if (panelHere && in.select && handleMusicPanelClick(mh, in)) {
                    in.select = false;
                    in.togglePlay = false;
                }
                if (isMusicScreen(ms) || panelHere) {
                    ScreenState& sc = screens_[ms];
                    using VR = VulkanRenderer;
                    int editRow = -1, editAction = -1, gripRow = -1;
                    // Set when the panel's queue was emptied: stopBackgroundMusic() retired the
                    // ScreenState `sc` refers to, so nothing below may touch it this frame.
                    bool panelMusicStopped = false;
                    if (panelHere && in.select && mh == kMusicHitPanelBody) {
                        in.select = false;  // (the bare panel: nothing behind it gets the click)
                        in.togglePlay = false;
                    } else if (!panelHere && in.select && mh == VR::kMusicMinimize) {
                        // The music screen's "Minimize": back to the side panel (as the dock's Minimize pill).
                        if (ms != selectedScreen_) selectScreen(ms);
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
                        in.select = false;
                        in.togglePlay = false;
                        if (!minimizeMusic()) showNotice("This music can't go to the side panel", true);
                        panelMusicStopped = true;  // (the screen's state moved: nothing below touches `sc`)
                    } else if (!panelHere && in.select && handleMusicScreenClick(ms, mh)) {
                        // R5: the screen's tabs, transport, timeline, Up next, Current line.
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
                        in.select = false;
                        in.togglePlay = false;
                    } else if (in.select && (mh == VR::kMusicSavePlaylist || mh == VR::kMusicSaveNewPlaylist)) {
                        if (!panelHere && ms != selectedScreen_) selectScreen(ms);
                        if (mh == VR::kMusicSavePlaylist) {
                            saveLinkedPlaylist(ms, sc.linkedPlaylist);
                        } else {
                            openSavePlaylistAsNew({ms, sc.queue.generation()}, in);
                        }
                        in.select = false;
                        in.togglePlay = false;
                    } else if (in.select && mh == VR::kMusicPlayedBar) {
                        // R2 (decision 4): the played rows fold into one bar; the list keeps its place.
                        const MusicQueueState before{sc.queue.size(), sc.queue.current(), sc.musicPlayedFolded,
                                                     sc.musicScroll.first};
                        sc.musicPlayedFolded = !sc.musicPlayedFolded;
                        sc.musicScroll.first = musicQueueFirstAfterFold(before, sc.musicPlayedFolded);
                        sc.musicScroll.revealPending = false;
                        updateMusicView(ms);
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
                        in.select = false;
                        in.togglePlay = false;
                    } else if (in.select && decodeMusicQueueGripHit(mh, gripRow)) {
                        // R3: the grip lifts the row (drag and drop; the trigger stays held).
                        if (!panelHere && ms != selectedScreen_) selectScreen(ms);
                        if (sc.queue.size() > 1 && gripRow >= 0 && gripRow < sc.queue.size()) {
                            musicDragSlot_ = ms;
                            musicDragRow_ = gripRow;
                            musicDragPath_ = sc.queue.track(gripRow).path;
                            musicDragNextScroll_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
                            renderer_.setMusicDrag(ms, gripRow);
                            updateMusicView(ms);
                            xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
                        }
                        in.select = false;
                        in.togglePlay = false;
                    } else if (in.select && decodeMusicQueueEditHit(mh, editRow, editAction)) {
                        if (!panelHere && ms != selectedScreen_) selectScreen(ms);
                        if (editAction == 0 || editAction == 1) {
                            const bool moved = sc.queue.moveTrack(editRow, editAction == 0 ? -1 : 1);
                            if (!moved) showNotice("That queue row cannot move further", true);
                        } else {
                            const bool removedCurrent = editRow == sc.queue.current();
                            if (sc.queue.removeTrack(editRow)) {
                                if (removedCurrent && panelHere) {
                                    if (sc.queue.empty()) {
                                        stopBackgroundMusic();
                                        panelMusicStopped = true;
                                    } else {
                                        playBackgroundTrack(sc.queue.current());
                                    }
                                } else if (removedCurrent) {
                                    if (sc.queue.empty()) closeMedia(ms);
                                    else playQueueTrack(ms, sc.queue.current());
                                }
                            }
                        }
                        updateMusicView(ms);
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
                        in.select = false;
                        in.togglePlay = false;
                    } else if (in.select && mh >= 0 && mh < VR::kMusicList) {
                        if (panelHere) {
                            playBackgroundTrack(mh);  // a row of the side panel's queue
                        } else {
                            if (ms != selectedScreen_) selectScreen(ms);
                            playQueueTrack(ms, mh);  // a queue row
                        }
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
                        in.select = false;
                        in.togglePlay = false;
                    }
                    if (panelHere && in.select) {  // (the rest of the panel: nothing behind it gets the click)
                        in.select = false;
                        in.togglePlay = false;
                    }
                    int hoverRow = -1, hoverAction = -1, hoverLib = -1;
                    const bool overLibrary = panelHere && !panelMusicStopped &&
                                             musicPanelTab_ == static_cast<int>(MusicPanelTab::Library) &&
                                             (mh == kMusicHitPanelBody || decodeMusicLibraryHit(mh, hoverLib));
                    const bool hoveringQueue = (!hubShown || panelHasStick) &&
                                               (overLibrary || mh == VR::kMusicList || (mh >= 0 && mh < VR::kMusicList) ||
                                                mh == VR::kMusicPlayedBar || decodeMusicQueueGripHit(mh, hoverRow) ||
                                                decodeMusicQueueEditHit(mh, hoverRow, hoverAction));
                    if (in.previousHeld || in.nextHeld || panShiftLatched_) {
                        musicScrollAccum_ = 0.0f;
                    }
                    if (!panelMusicStopped &&
                        musicQueueScrollTakesStick(hoveringQueue, in.thumbstickY, in.previousHeld,
                                                   in.nextHeld, panShiftLatched_) &&
                        sc.musicLyricsTab && sc.musicLyrics.synced) {
                        // Lyrics plan 3.5: synced lyrics glide with the stick (a free view; the song no
                        // longer moves it until Current line or 8 s without the stick). Stick up = earlier.
                        sc.musicLyricStick -= in.thumbstickY * dt * kLyricStickLinesPerSec;
                        musicScrollAccum_ = 0.0f;
                        in.thumbstickY = 0.0f;
                    } else if (!panelMusicStopped &&
                        musicQueueScrollTakesStick(hoveringQueue, in.thumbstickY, in.previousHeld,
                                                   in.nextHeld, panShiftLatched_)) {
                        // Rows per second at full tilt; the panel's Library, a long list, three times that
                        // once the stick is held for a second.
                        const float speed = overLibrary && musicPanelScrollHeld_ > 1.0f ? 27.0f : 9.0f;
                        musicPanelScrollHeld_ = overLibrary ? musicPanelScrollHeld_ + dt : 0.0f;
                        musicScrollAccum_ += in.thumbstickY * dt * speed;
                        const int steps = static_cast<int>(musicScrollAccum_);
                        if (steps != 0) {
                            if (overLibrary) {
                                musicPanelView_.scrollLines(-steps, settings_.uiTextScale());
                            } else if (sc.musicLyricsTab) {
                                // MU1 stage 6: scroll plain lyrics by their top line (synced ones glide above).
                                const int total = static_cast<int>(sc.musicLyricLines.size());
                                sc.musicLyricsScroll =
                                    std::clamp(sc.musicLyricsScroll - steps, 0, std::max(0, total - 1));
                            } else {
                                // R2: the queue list scrolls by items (bar, rows, header).
                                MusicQueueState st{sc.queue.size(), sc.queue.current(), sc.musicPlayedFolded,
                                                   sc.musicScroll.first - steps};
                                const MusicQueueLayout* ql = renderer_.musicQueueLayout(ms);
                                sc.musicScroll.first =
                                    ql ? clampMusicQueueFirstItem(*ql, st)
                                       : std::clamp(st.firstItem, 0, std::max(0, musicQueueItemCount(st) - 1));
                                sc.musicScroll.revealPending = false;
                            }
                            musicScrollAccum_ -= static_cast<float>(steps);
                        }
                        in.thumbstickY = 0.0f;
                    } else {
                        musicPanelScrollHeld_ = 0.0f;
                    }
                }
                // The panel's stick, and any stick while something is dragged on it, never reaches the hub.
                if (hubShown && (panelHasStick || musicPanelSeeking_ || musicPanelVolumeDrag_ ||
                                 musicDragSlot_ == VulkanRenderer::kMusicPanelViewSlot)) {
                    in.thumbstickX = in.thumbstickY = 0.0f;
                }
            }
#endif

            // Custom combo recording listener (active while recording new 6-button combo in Settings > Vault)
            // The four face actions record the symbols (comboEdge is never cleared;
            // every other button was cleared at the combo gate above).
            if (recordingCombo) {
                if (in.comboEdge >= 0) {
                    const bool finished = VaultManager::instance().feedRecordButton(in.comboEdge);
                    if (finished) {
                        xr_.triggerHaptic(0, 0.050f, 0.0f, 0.8f);
                        xr_.triggerHaptic(1, 0.050f, 0.0f, 0.8f);
                    } else {
                        xr_.triggerHaptic(0, 0.020f, 0.0f, 0.4f);
                        xr_.triggerHaptic(1, 0.020f, 0.0f, 0.4f);
                    }
                    settings_.refresh();
                    if (finished) settings_.showStatus("The new combination is " + VaultManager::instance().comboString() + ".",
                                                           std::chrono::seconds(15));  // (it stands nowhere else on the page)
                }
            }

            // Suppress laser pointer hovering, clicking, and dim the laser beam during combo entry
            renderer_.setPointerSuppressed(comboGate);

            // Whirligig-style Quick Path controller button shortcut
            const bool quickPathPressed = !comboGate && !recordingCombo && !kbOpen && in.bookmarks;
            if (quickPathPressed) {
                browser_.openBookmarks();
                downloadsWindow_ = false;
                musicLibraryOpen_ = false;
                settings_.close();
                browser_.setOpen(true);
                xr_.triggerHaptic(1, 0.040f, 0.0f, 0.6f);
            }

            // Focus (grip + stick up / down, used in 3D 180 / 360 playback below): the stick's Y while a
            // full grip press is held, kept before the combo gate clears the sticks. The combo
            // itself is face buttons only, so the stick is free for this.
            // A light press (the analog value, the Frame's grip has one) or the full press.
            const bool gripForFocus = !recordingCombo && (gripFullHeld || in.gripValue[0] >= kFocusGripValue ||
                                                          in.gripValue[1] >= kFocusGripValue);
            focusStickY_ = gripForFocus ? in.thumbstickY : 0.0f;
            if (gripForFocus) {
                focusGripMaxStick_ = std::max(focusGripMaxStick_, std::fabs(in.thumbstickY));
                if (!focusGripHeld_) focusGripStartDeg_ = manualFocusDeg_;
            } else if (focusGripHeld_) {
                if (std::fabs(manualFocusDeg_) < 0.5f) manualFocusDeg_ = 0.0f;  // near 0: exactly 0
                // (No file: only how the control was used, to see why it may not react.)
                if (log::detailed())
                PIXELVR_LOG_INFO("Focus grip released: stick max %.2f, grip %.2f / %.2f, Focus %+.1f -> %+.1f deg",
                                 focusGripMaxStick_, in.gripValue[0], in.gripValue[1], focusGripStartDeg_,
                                 manualFocusDeg_);
                focusGripMaxStick_ = 0.0f;
            }
            focusGripHeld_ = gripForFocus;
            if (comboGate && !recordingCombo) {
                const int h = in.gripFullPressHeld[1] ? 1 : 0;
                if (const int b = in.comboEdge; b >= 0) {
                    // Never logged (not even with detailed logs): which button, and whether it was right.
                    auto res = VaultManager::instance().feedInput(b, true, nowT);
                    using Fb = VaultManager::ComboFeedback;
                    const Fb fb = VaultManager::instance().comboFeedback();
                    const bool done = res == VaultManager::ComboResult::Unlocked ||
                                      res == VaultManager::ComboResult::Locked;
                    if (!done && (fb == Fb::EveryPress ||
                                  (fb == Fb::CorrectSteps && res == VaultManager::ComboResult::StepMatched))) {
                        xr_.triggerHaptic(h, 0.015f, 0.0f, 0.4f);
                    }
                    if (res == VaultManager::ComboResult::Unlocked) {
                        if (fb != Fb::Off) xr_.triggerHaptic(h, 0.060f, 0.0f, 0.9f);
                        renderer_.setVaultUnlocked(true);
                        if (settings_.isOpen()) {
                            settings_.refresh();
                        } else {
                            downloadsWindow_ = false;
                            musicLibraryOpen_ = false;
                            settings_.close();
                            browser_.openVault();
                        }
                    } else if (res == VaultManager::ComboResult::Locked) {
                        if (fb != Fb::Off) xr_.triggerHaptic(h, 0.060f, 0.0f, 0.7f);
                        performVaultLock();
                    }
                }
                // Suppress normal button, trigger, and thumbstick functions while combo is active
                // (the buttons were already cleared above).
                in.select = false;
                in.selectHeld = false;
                in.thumbstickX = 0.0f;
                in.thumbstickY = 0.0f;
                in.thumbstickLX = 0.0f;
                in.thumbstickLY = 0.0f;
                in.thumbstickRX = 0.0f;
                in.thumbstickRY = 0.0f;
            }

            // "Options" opens / closes File Actions for the focused entry (it does
            // nothing in Settings).
            const bool actionBtnPressed = !settings_.isOpen() && !comboGate && !recordingCombo && in.options;

            // Grip full-press click: activate laser pointer on this hand.
            // Exactly one controller has an active laser pointer at any time.
            // The press itself opens the combo gate (gripFullPressDown implies
            // gripFullPressHeld), so only an entry already in progress blocks it.
            if (!recordingCombo && !comboActive) {
                for (int h = 0; h < 2; ++h) {
                    if (in.gripFullPressDown[h]) {
                        if (!renderer_.laserOn(h)) {
                            renderer_.setLaserOn(h, true);
                            xr_.triggerHaptic(h, 0.035f, 0.0f, 0.6f);
                            if (log::detailed())
                            PIXELVR_LOG_INFO("Laser switched to %s controller",
                                             h == 0 ? "left" : "right");
                        }
                    }
                }
            }
            bool interacted = false;
            bool browserOpen = false;
            bool settingsOpen = false;

            // Fetch the runtime-provided controller models once a controller is
            // tracked (for left 0 and right 1 hands).
            if (in.controllers[0].active || in.controllers[1].active) {
                renderModels_.poll();
                for (int h = 0; h < 2; ++h) {
                    if (!controllerModelLoaded_[h] && renderModels_.assetReady(h)) {
                        controllerModelLoaded_[h] =
                            renderer_.loadControllerModel(h, renderModels_.gltf(h));
                    }
                }
            }

            // Drive each model's per-node animation (button presses, trigger pull,
            // thumbstick tilt) from the runtime's render-model state.
            for (int h = 0; h < 2; ++h) {
                if (controllerModelLoaded_[h]) {
                    std::vector<RenderModelSystem::NodeState> ns;
                    if (renderModels_.nodeStates(h, xr_.displayTime(), ns)) {
                        const auto& names = renderModels_.nodeNames(h);
                        std::vector<VulkanRenderer::NodeStateVis> vis;
                        vis.reserve(ns.size());
                        for (std::size_t i = 0; i < ns.size(); ++i) {
                            VulkanRenderer::NodeStateVis v;
                            v.name = (i < names.size()) ? names[i] : std::string();
                            for (int k = 0; k < 3; ++k) v.pos[k] = ns[i].pos[k];
                            for (int k = 0; k < 4; ++k) v.quat[k] = ns[i].quat[k];
                            v.visible = ns[i].visible;
                            vis.push_back(v);
                        }
                        renderer_.setControllerNodeStates(h, vis);
                    }
                }
            }

            // Live settings + place the screen in front on first head tracking.
            for (int s = 0; s < VulkanRenderer::kMaxVideoSlots; ++s) renderer_.setSwapEyes(s, screens_[s].swapEyes);
            {
                // The dock's Loop pill: for the selected screen while it shows a video (not a web page or
                // music; nothing read from an engine whose open is still running), and on a picture screen
                // the slideshow's GIFs & Clips "Play Once / Loop".
                const ScreenState& ls = cur();
                const bool video = ls.open && !ls.opening && !ls.openAbandoned && !ls.web && !ls.picture &&
                                   !ls.engine.audioOnly();
                const bool pic = ls.open && ls.picture;
                renderer_.setLoopPill(video || pic, pic ? settings_.slideshowGifLoop() : ls.loop);
            }
            updateMusicDock();
            renderer_.setSoftHighlights(settings_.softHighlights());
            renderer_.setHdrConversion(settings_.hdrVideos(), settings_.hdrBrightnessGain());
            scrubPreview_.setHdrConversion(settings_.hdrVideos(), settings_.hdrBrightnessGain());
            updateStereoShift();
            pollDecoderFree();
            renderer_.setDrawModels(settings_.drawModels());
            renderer_.setUiAppearance(settings_.uiTextScale(),
                                      settings_.uiTextRgb(),
                                      settings_.uiAccentRgb(),
                                      settings_.uiDistance());
            renderer_.setAmbilightIntensity(settings_.ambilightIntensity());
            renderer_.setAmbilightReach(settings_.glowReach());
            renderer_.setAmbilightAllScreens(settings_.ambilightAllScreens());
            {
                // Passthrough: what the eye picture is cleared with and how the runtime shows it.
                passthrough::Input pt;
                pt.on = settings_.passthrough();
                pt.offered = xr_.alphaBlendOffered();
                using Projection = VulkanRenderer::ProjectionMode;
                const Projection proj = renderer_.projectionMode();
                pt.content = proj == Projection::Flat          ? passthrough::Content::Flat
                             : proj == Projection::Equirect180 ? passthrough::Content::Sphere180
                                                               : passthrough::Content::Sphere360;
                pt.opening = screens_[0].opening;
                pt.expectImmersive = screens_[0].openImmersive;
                pt.dimPercent = settings_.passthroughDimming();
                for (int k = 0; k < 3; ++k) pt.room[k] = settings_.roomColor()[k];
                pt.look = look_.active();
                pt.screensPercent = settings_.passthroughScreens();
                pt.lookDimPercent = settings_.passthroughLookDimming();
                const passthrough::Output out = passthroughBlend_.update(pt, dt);
                renderer_.setRoomColor(out.clear);
                renderer_.setLookAround(out.look, out.scene);
                xr_.setAlphaBlend(out.alphaBlend);
                settings_.setPassthroughOffered(pt.offered, xr_.alphaBlendRefused());
            }
            {
                std::vector<VulkanRenderer::RailShortcut> rail;
                for (const SettingsMenu::RailShortcut& sc : settings_.railShortcuts()) {
                    rail.push_back({sc.name, sc.kiosk});
                }
                renderer_.setRailShortcuts(rail);
            }
            renderer_.setUiFollowMode(settings_.uiFollowMode());
            renderer_.setPanelCurve(settings_.panelCurve());
            renderer_.setUiOpacity(settings_.uiOpacity());
            renderer_.setPanelStyle(settings_.panelStyle());

            // Multi-screen bookkeeping: turning the setting off returns to the
            // classic single main screen; audio follows the chosen mode.
            if (!multiScreenEnabled()) {
                for (int slot = 1; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
                    if (slotActive(slot)) closeMedia(slot);
                }
                if (selectedScreen_ != 0) selectScreen(0);
                if (singleMoved_ && movingScreen_ < 0 &&
                    (renderer_.mainScreenScale() != singleSnap_[0] || renderer_.screenDistance() != singleSnap_[1] ||
                     renderer_.screenCurvature() != singleSnap_[2])) {
                    // Size, distance or curve were set in Settings / on the dock: those are the standard
                    // screen's, so the dragged one goes back in front and takes them.
                    VulkanRenderer::ScreenPlacement pl0 = renderer_.screenPlacement(0);
                    if (pl0.active && renderer_.mainScreenScale() == singleSnap_[0]) renderer_.setMainScreenScale(pl0.scale);
                    singleMoved_ = false;
                }
                if (!singleMoved_) {  // (a screen dragged by hand in single-screen mode keeps its place)
                    if (renderer_.screenPlacement(0).active) {
                        VulkanRenderer::ScreenPlacement pl0 = renderer_.screenPlacement(0);
                        pl0.active = false;
                        renderer_.setScreenPlacement(0, pl0);
                    }
                    movingScreen_ = -1;
                }
                arrangementActive_ = false;
                arrangementBroken_ = false;
                arrangement_.order.clear();
            }
#ifdef PIXELVR_HAVE_MEDIA
            for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
                ScreenState& sc = screens_[slot];
                if (!sc.open) continue;
                // Each screen plays its own audio; mute / volume per screen (the
                // audio-follow button just sets the mutes on selection). A slideshow clip stays silent
                // until its first frame is on the screen, and while the slideshow is paused (it keeps
                // animating like a GIF then, but a paused picture screen plays no sound).
                const bool mute = sc.muted ||
                                  (sc.picture && sc.picClip &&
                                   (!sc.picClipReady || !sc.show.playing() || picturesHeld()));
                if (sc.web) {
                    webHosts_[slot].setMuted(mute);
                    webHosts_[slot].setVolume(sc.volume);
                    continue;
                }
                if (sc.webSuspended && updatePlexPlayback(slot)) continue;
                // A picture screen's sound is its slideshow clip's, on the clip's own engine (a video
                // engine on a picture screen is idle); anything else is the screen's video engine.
                MediaEngine* sound = sc.picture ? sc.clip.engine() : &sc.engine;
                if (sound != nullptr) {
                    sound->setMuted(mute);
                    sound->setVolume(sc.volume);
                }
                // Music: the next track, gapless when the engine has it ready, else when one ends.
                // (A picture screen is never a music queue, and while its clip's open runs, the
                // engine's audioOnly is not read: see clipEngineOpening.)
                if (!sc.picture && sc.engine.audioOnly() && !sc.queue.empty()) updateGapless(slot);
            }
            updateBackgroundMusicPolicy();
            updateMusicPanel();
            if (backgroundRestoreSlot_ >= 0) {
                {
                    // The background music's volume / mute (set from the music-only dock).
                    ScreenState& bgv = screens_[kBackgroundMusicSlot];
                    if (bgv.open && !bgv.opening) {
                        bgv.engine.setMuted(bgv.muted);
                        bgv.engine.setVolume(bgv.volume);
                    }
                }
                updateGapless(kBackgroundMusicSlot);
            }
            for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
                updateMusicView(slot);
                ScreenState& sc = screens_[slot];
                if (sc.letterboxPending && sc.open) {
                    float lb = 0.0f;
                    if (letterboxDetector_.result(sc.path, lb)) {
                        sc.letterboxPending = false;
                        sc.letterbox = lb;
                        applyLetterbox(slot);
                    }
                }
                ThumbnailCache::MediaMeta tm;
                if (sc.formatPending && sc.open && isRemotePath(sc.path) &&
                    std::chrono::steady_clock::now() - sc.formatAskedAt >= std::chrono::seconds(1)) {
                    // (Again every second: the worker drops what nobody asks for any more.)
                    sc.formatAskedAt = std::chrono::steady_clock::now();
                    long long size = -1, mtime = -1;
                    if (pictureListedStamp(sc.path, size, mtime)) thumbnailCache_.requestRemote(sc.path, size, mtime, true);
                }
                if (sc.formatPending && sc.open && thumbnailCache_.getMeta(sc.path, tm) &&
                    (tm.stereoHint >= 0 || !isRemotePath(sc.path))) {
                    // The picture check finished after the file opened. (A share's thumbnail that failed halfway leaves
                    // no answer yet: it is made again later.)
                    sc.formatPending = false;
                    applyPictureLayout(slot, tm.stereoHint);
                }
            }
            renderer_.setVolumeDisplay(dockState().volume, dockState().muted);
            renderer_.setAudioFollow(settings_.audioFollow());
#endif
            renderer_.setMultiScreen(multiScreenEnabled() && openScreenCount() > 0, selectedScreen_);
            if (!multiScreenEnabled() || openScreenCount() == 0) screensUnlocked_ = false;
            renderer_.setScreenControls(multiScreenEnabled() && slotActive(selectedScreen_), selectedScreen_ + 1,
                                        cur().muted, screensUnlocked_,
                                        screensUnlocked_ ? numbersWhileUnlocked_ : settings_.screenNumbers());
            renderer_.setBrowserViewMode(static_cast<VulkanRenderer::BrowserViewMode>(browser_.viewMode()));
            renderer_.setBrowserBookmarked(browser_.isBookmarked(
                browser_.onPlaylists() ? playlistStore_.root() : browser_.currentPath()));
            renderer_.setBrowserCanCreateFolder(browser_.canCreateFolder());
#ifdef PIXELVR_HAVE_FREETYPE
            drainFileOps();
            updateBrowserFooter(nowT);
            updateNoticeToast(nowT);
            {
                // Vault on the SD card: pulled while unlocked -> lock the whole vault (user decision);
                // put back while its placeholder is shown -> show the vault.
                VaultManager& vm = VaultManager::instance();
                static auto sNextCardCheck = nowT;
                if (vm.isUnlocked() && vm.location() == VaultManager::Location::SdCard && nowT >= sNextCardCheck) {
                    sNextCardCheck = nowT + std::chrono::milliseconds(700);
                    const bool here = vm.available();
                    if (here) {
                        vaultCardSeen_ = true;
                        if (browser_.currentLocation() == Browser::kVaultMissing) {
                            const bool wasOpen = browser_.isOpen();
                            browser_.openVault();
                            if (!wasOpen) browser_.setOpen(false);
                        }
                    } else if (vaultCardSeen_) {
                        performVaultLock();
                        showNotice("SD card removed", true);
                    }
                }
            }
#endif
            {
                // Vault page: keep the encryption progress current.
                static int sMigShown = -2;
                const VaultManager& vm = VaultManager::instance();
                const int mig = vm.migrating() ? vm.migrationDone() : -1;
                if (mig != sMigShown) {
                    sMigShown = mig;
                    if (settings_.section() == 4) settings_.refresh();
                }
            }
            {
                static std::string sCrumbLoc;
                if (browser_.currentLocation() != sCrumbLoc) {  // path levels only change with the folder
                    sCrumbLoc = browser_.currentLocation();
                    std::vector<std::string> labels;
                    for (const Browser::Crumb& c : browser_.crumbs()) labels.push_back(c.label);
                    renderer_.setBrowserCrumbs(std::move(labels));
                }
            }
#ifdef PIXELVR_HAVE_FREETYPE
            {
                // The order and the view belong to the folder shown (the Browser keeps them).
                renderer_.setBrowserSort(browser_.sortMode(), browser_.sortReversed());
            }
#endif
            if (!didInitialRecenter_ && in.headValid) {
                renderer_.setScreenDistance(settings_.screenDistance());
                applyScreenSize(true);
                renderer_.recenterScreen(in.headPos, in.headForward);  // initial
                renderer_.setScreenCurvature(settings_.screenCurvature());
                if (arrangementActive_) {  // (a file given at the start is placed before this)
                    arrangement_.dist = renderer_.screenDistance();
                    applyArrangement(arrangement_);
                }
                didInitialRecenter_ = true;
            }

            // Controller activity: moving a controller past a small threshold (or
            // any button/stick input) keeps the laser, models and controls shown;
            // after a few seconds of stillness they fade away.
            const bool wasHudDismissed = hudDismissed_;
            const auto timeSinceDismiss = nowT - hudDismissTime_;
            const bool inDismissCooldown = hudDismissed_ && (timeSinceDismiss < std::chrono::milliseconds(500));
            bool activity = false;
            for (int h = 0; h < 2; ++h) {
                const auto& c = in.controllers[h];
                if (!c.active) {
                    activityAnchorValid_[h] = false;
                    continue;
                }
                if (!activityAnchorValid_[h]) {
                    activityAnchorValid_[h] = true;
                    for (int k = 0; k < 3; ++k) activityAnchorPos_[h][k] = c.position[k];
                    for (int k = 0; k < 4; ++k) activityAnchorOrient_[h][k] = c.orientation[k];
                    continue;
                }
                float dp = 0.0f;
                for (int k = 0; k < 3; ++k) {
                    const float d = c.position[k] - activityAnchorPos_[h][k];
                    dp += d * d;
                }
                float od = 0.0f;
                for (int k = 0; k < 4; ++k) od += c.orientation[k] * activityAnchorOrient_[h][k];
                const float moveDist = std::sqrt(dp);
                const float rotDiff = std::fabs(od);

                if (hudDismissed_) {
                    // Controller movement MUST NEVER un-hide the HUD when dismissed.
                    // Keep activity anchors updated so they don't accumulate delta.
                    for (int k = 0; k < 3; ++k) activityAnchorPos_[h][k] = c.position[k];
                    for (int k = 0; k < 4; ++k) activityAnchorOrient_[h][k] = c.orientation[k];
                } else if (moveDist > 0.06f || rotDiff < 0.985f) {
                    // Normal threshold: filters micro-tremors from resting hands.
                    // Settings > Menus can keep a moved hand from bringing faded controls
                    // back while watching (rolling over in bed); shown ones stay up while it moves.
                    const bool engagedNow = (nowT - lastControllerActivity_) < std::chrono::milliseconds(3000);
                    if (settings_.moveShowsUi() || engagedNow || hubShown || actionMenu_.visible ||
                        textEntry_.active) {
                        activity = true;
                    }
                    for (int k = 0; k < 3; ++k) activityAnchorPos_[h][k] = c.position[k];
                    for (int k = 0; k < 4; ++k) activityAnchorOrient_[h][k] = c.orientation[k];
                }
            }
            // While watching media with the HUD hidden (either dismissed or auto-faded),
            // stick actions (scrub, +-30s step, screen distance, 180/360 zoom/tilt/pan),
            // Recenter (X), +-30s skip, and Bumper hold (pan/tilt shift) execute silently
            // without waking the HUD or clearing hudDismissed_.
            const bool watching = !hubShown && !actionMenu_.visible && !textEntry_.active;
            const bool hudCurrentlyShown = !hudDismissed_ && renderer_.controlBarVisible();
            const bool rawStickX = std::fabs(in.thumbstickX) > 0.25f || std::fabs(in.thumbstickLX) > 0.25f ||
                                   std::fabs(in.thumbstickRX) > 0.25f;
            const bool rawStickY = std::fabs(in.thumbstickY) > 0.25f || std::fabs(in.thumbstickLY) > 0.25f ||
                                   std::fabs(in.thumbstickRY) > 0.25f;
            const bool rawStickMoved = rawStickX || rawStickY;
            // Settings > Menus (off = any stick use brings the controls back, as always):
            // left / right is scrub and skip; up / down is distance and zoom; with a bumper held in
            // 360/180 both axes pan and tilt the view, which goes with zoom.
            // In 360/180 the view gestures (zoom, bumper + stick pan / tilt) never brought the
            // controls back and still don't; there one push counts by its main direction, as the
            // action code takes it.
            const bool sphereNow = settings_.projectionMode() != 0;
            const bool panShift = sphereNow && (in.previousHeld || in.nextHeld || panShiftLatched_);
            const bool quietX = panShift ? true : settings_.silentScrub();
            const bool quietY = sphereNow ? true : settings_.silentZoom();
            bool wakeX = rawStickX, wakeY = rawStickY;
            if (sphereNow) {
                const float ax = std::max({std::fabs(in.thumbstickX), std::fabs(in.thumbstickLX), std::fabs(in.thumbstickRX)});
                const float ay = std::max({std::fabs(in.thumbstickY), std::fabs(in.thumbstickLY), std::fabs(in.thumbstickRY)});
                wakeX = rawStickX && ax >= ay;
                wakeY = rawStickY && ay > ax;
            }
            const bool stickMoved = !watching || hudCurrentlyShown
                                        ? rawStickMoved
                                        : ((wakeX && !quietX) || (wakeY && !quietY));
            // Only the digital full grip press or an action wakes the HUD (a soft
            // squeeze from a resting hand doesn't). Show / Hide UI toggles it
            // explicitly below; the combo gate and the keyboard consumed theirs.
            const bool toggleUiPressed = in.toggleUi;
            in.toggleUi = false;
            // Back with the controls hidden does nothing at all (it must not
            // bring them back only for the next Back to hide them again).
            const bool backPressed = in.back;
            if (hudDismissed_) in.back = false;
            const bool recenterPressed = in.recenter;
            const bool skipBackPressed = in.skipBack;
            const bool skipFwdPressed = in.skipForward;
            const bool prevPressed = in.previous;
            const bool nextPressed = in.next;
            const bool musicActive = isMusicScreen(selectedScreen_) || musicOnlyDock();
            const bool quietRecenter = watching && settings_.silentRecenter();
            const bool quietSkip = watching && settings_.silentScrub();
            // The bumper as a shift: 360 / 180 pans and tilts (never wakes the controls); flat video /
            // music changes the screen's size (quiet when zoom / distance is set to stay quiet).
            const bool quietBumper = watching &&
                                     (sphereNow || ((cur().open || musicActive) && !cur().web && settings_.silentZoom()));
            const bool silentPlaybackAction = (quietRecenter && recenterPressed) ||
                                              (quietSkip && (skipBackPressed || skipFwdPressed)) ||
                                              (quietBumper && (prevPressed || nextPressed));
            if (quietRecenter) in.recenter = false;
            if (quietSkip) {
                in.skipBack = false;
                in.skipForward = false;
            }
            if (quietBumper) {
                in.previous = false;
                in.next = false;
            }
            const bool anyActionPressed = in.anyButton();
            in.back = backPressed;
            in.recenter = recenterPressed;
            in.skipBack = skipBackPressed;
            in.skipForward = skipFwdPressed;
            in.previous = prevPressed;
            in.next = nextPressed;
            bool anyButtonPressed = (anyActionPressed ||
                                     in.gripFullPressDown[0] || in.gripFullPressDown[1] ||
                                     stickMoved);
            if (!inDismissCooldown && in.select) {
                anyButtonPressed = true;
            }

            if (anyButtonPressed) {
                activity = true;
                if (!inDismissCooldown) {
                    hudDismissed_ = false;
                }
            } else if (!hudDismissed_ && (in.select || in.selectHeld || (hudCurrentlyShown && silentPlaybackAction))) {
                activity = true;
            }
            if (activity) {
                lastControllerActivity_ = nowT;
                VaultManager::instance().recordActivity(nowT);
            } else if (rawStickMoved || silentPlaybackAction) {
                VaultManager::instance().recordActivity(nowT);
            }
            pauseOnRemoval_.store(settings_.pauseOnRemoval(), std::memory_order_relaxed);
            for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
                const ScreenState& sc = screens_[slot];
                // (A picture screen with a .webm clip has its engine's sound: kind 3, paused on removal.)
                const int kind = (!sc.open || (sc.picture && !sc.picClip)) ? 0
                                 : sc.picture                     ? 3
                                 : sc.web                         ? 2
                                                                  : 1;
                screenKind_[slot].store(kind, std::memory_order_release);
            }
            VulkanRenderer::setKeyboardLayout(settings_.keyboardLayout());
            pauseLivestreams_.store(settings_.pauseLivestreams(), std::memory_order_relaxed);
            if (!FileOps::instance().relocationPending() &&
                VaultManager::instance().tick(nowT, in.headValid && xr_.sessionFocused())) {
                performVaultLock();
            }
            // Show / Hide UI: the player HUD on / off (ignored with the hub open).
            if (toggleUiPressed && !hubShown && !actionMenu_.visible) {
                if (!hudDismissed_ && renderer_.controlBarVisible()) {
                    dismissHud(in, nowT);
                } else {  // shown like any wake
                    hudDismissed_ = false;
                    lastControllerActivity_ = nowT;
                    VaultManager::instance().recordActivity(nowT);
                }
            }
            // Aiming at the dock keeps it up (reading the scrub preview or a chapter, deciding on a
            // pill): it fades 3 s after the laser leaves it, not under the cursor. A laser that rests on
            // one spot lets it go after 20 s all the same (a controller lying on the bed must not hold it
            // up for ever); moving to another button or along the timeline counts afresh.
            {
                const int key = renderer_.dockHoverKey();
                // On the timeline (keys 100..199, one per twentieth) a beam resting on a boundary
                // flickers between two neighbours: that is still resting. dockHoverKey_ is the key the
                // 20 s window started on, so only moving two twentieths or more away counts afresh.
                const bool onTimeline = key >= 100 && key < 200;
                const bool wasTimeline = dockHoverKey_ >= 100 && dockHoverKey_ < 200;
                const bool tremor = onTimeline && wasTimeline && std::abs(key - dockHoverKey_) <= 1;
                if (key != dockHoverKey_ && !tremor) {
                    dockHoverKey_ = key;
                    dockHoverSince_ = nowT;
                }
                if (key >= -1 && !hudDismissed_ && nowT - dockHoverSince_ < std::chrono::seconds(20)) {
                    lastControllerActivity_ = nowT;
                }
            }
            const bool controllersEngaged =
                (nowT - lastControllerActivity_) < std::chrono::milliseconds(3000);

#ifdef PIXELVR_HAVE_FREETYPE
            // Main Menu: open the hub, or close everything that is open.
            if (in.mainMenu) {
                in.mainMenu = false;
                if (browser_.isOpen() || settings_.isOpen() || downloadsWindow_ || actionMenu_.visible) {
                    closeHub();
                } else {
                    browser_.open();  // last tab / location
                }
            }
            // Show Controls: the floating button labels on / off, remembered like
            // Settings > Controllers > Button Labels. (The keyboard and the
            // combo gate consumed it.) The Buttons pages stay in Settings.
            if (in.showControls) {
                in.showControls = false;
                settings_.setButtonLabels(!settings_.buttonLabels());
                PIXELVR_LOG_INFO("Button labels %s", settings_.buttonLabels() ? "on" : "off");
            }
            hubNavBack(in);  // B with the button focus on the rail / header: back into the content
            // Back: one step back, never opens anything. (The keyboard, a grab and
            // a web page under the laser took theirs already.)
            if (in.back) {
                in.back = false;
                const int backHand = renderer_.pointerHand() == 0 ? 0 : 1;
                if (actionMenu_.visible) {
                    // A page opened from another one goes back to it; the share form asks before what
                    // was typed is thrown away; a question answers "Cancel".
                    menuBack();
                    xr_.triggerHaptic(backHand, 0.025f, 0.0f, 0.5f);
                } else if (downloadsWindow_) {
                    closeHub();  // the tab's top level: B closes the hub (not back to the folder below)
                    xr_.triggerHaptic(backHand, 0.025f, 0.0f, 0.5f);
                } else if (settings_.isOpen()) {
                    // Up one level on a sub-page; from a top-level page B closes the hub.
                    if (!settings_.navigateBack()) closeHub();
                    xr_.triggerHaptic(backHand, 0.025f, 0.0f, 0.5f);
                } else if (musicTabShown()) {
                    if (!musicLibraryBack()) closeHub();  // (a section's own page is the tab's top level)
                    xr_.triggerHaptic(backHand, 0.025f, 0.0f, 0.5f);
                } else if (browser_.isOpen()) {
                    // A folder still loading shows a lone "Scanning..." row (no Up
                    // entry): it is not the root, so ignore Back until it lands.
                    // (The scan thread can finish before this frame's poll.)
                    const auto& ents = browser_.entries();
                    const bool loading = browser_.isScanning() ||
                                         (ents.size() == 1 && !ents[0].isBack && ents[0].path.empty() &&
                                          ents[0].label == "Scanning...");
                    if (loading) {
                        // still loading: ignore
                    } else if (!ents.empty() && ents[0].isBack) {
                        // Up a folder, like the header's Up button.
                        browser_.setSelected(0);
                        std::string playPath;
                        browser_.activate(playPath);
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.025f, 0.0f, 0.5f);
                    } else if (picking()) {  // the root while choosing a folder: stop choosing
                        cancelPick();
                    } else {  // the root of a location: close the hub
                        closeHub();
                        xr_.triggerHaptic(backHand, 0.025f, 0.0f, 0.5f);
                    }
                } else if (cur().opening) {
#ifdef PIXELVR_HAVE_MEDIA
                    if (!returnFromPlex(selectedScreen_)) closeMedia(selectedScreen_);
#endif
                    if (openScreenCount() == 0) browser_.open();
                } else if (cur().open && cur().web && !cur().webSuspended) {
                    // A web page as the selected screen: B is always its page back, wherever the laser
                    // is (the dock hides with View / bumper + Menu / its own button there).
                    webHosts_[selectedScreen_].back();
                } else if ((cur().open || cur().musicNetworkPaused) && renderer_.controlBarVisible()) {
                    dismissHud(in, nowT);  // HUD shown during playback: hide it
                }
            }
            // Previous / Next in the hub: the rail tabs (Files, Downloads,
            // Settings, then the web shortcuts), wrapping. On the Buttons pages
            // they turn the page first, then move on past the first / last one.
            if ((in.previous || in.next) && (browser_.isOpen() || settings_.isOpen() || downloadsWindow_) &&
                !actionMenu_.visible) {
                const int dir = in.next ? 1 : -1;
                if (!(settings_.isOpen() && settings_.turnButtonsPage(dir, false))) cycleHubTab(dir);
                in.previous = in.next = false;
            }
            // Downloads run on their own thread and keep going while the browser
            // is closed; poll every frame so completion is handled regardless of
            // whether the panel is visible.
            browser_.setDownloadDir(settings_.downloadDir());
            if (!closing_) {  // (closing: a stopped download is no news, and nothing opens any more)
                std::string donePath;
                if (browser_.poll(donePath) == Browser::Result::Play &&
                    !donePath.empty()) {
#ifdef PIXELVR_HAVE_MEDIA
                    if (!openMusicRouted(donePath)) {  // (music: the side panel, beside the main menu)
                        loadMedia(donePath);
                        browser_.setOpen(false);
                    }
#else
                    browser_.setOpen(false);
#endif
                }
            }
            {
                // A network delete (Options > Delete on a share) ended: replaces its "Deleting" notice.
                std::string msg;
                bool ok = false;
                bool priv = false;
                if (browser_.takeRemoteDeleteResult(msg, ok, priv)) {
                    showNotice(msg, !ok, priv, ok ? 6.0 : 10.0);
                    // (Not after a failure: a next scan finds what is gone of the folder.)
                    if (ok && !networkDeletePath_.empty()) musicForget({networkDeletePath_}, false);
                    networkDeletePath_.clear();
                }
            }
            pollShareLogin();  // a folder that asks for a login; the result of Sign In
            updatePlugins();
            // "Finish Downloads, Then Close": once the transfers are done the player closes by
            // itself. A failed one keeps it open and says so; something playing asks once more.
            // A vault download's finished files are encrypted in the background: the close waits for
            // that (stopping it would lose them), and for a job whose thread ended between two polls
            // (its result is not in the list yet).
            {
                bool jobOpen = false, failedNew = false;
                for (const auto& j : browser_.downloadJobs()) {
                    jobOpen = jobOpen || j.state == 0 || j.state == 4;
                    failedNew = failedNew || (j.state == 2 && j.failSerial > closeFailMark_);
                }
                const dlmodel::CloseStep step = dlmodel::closeStep(
                    closeWhenDone_ || closeWhenStored_, closeWhenStored_,
                    browser_.downloadActive(), browser_.hasQueuedDownloads(),
                    VaultManager::instance().storingDownloads(), jobOpen, failedNew, mediaPlayingNow());
                if (step == dlmodel::CloseStep::kFailed) {
                    closeWhenDone_ = false;
                    closeWhenStored_ = false;
                    showNotice("A download failed: the player stays open", true);
                } else if (step == dlmodel::CloseStep::kAskPlaying) {
                    closeWhenDone_ = false;
                    closeWhenStored_ = false;
                    askConfirm("Close Player?", "The downloads are finished. Close the player now?",
                               "Close Player", [this] { beginClose(); });
                } else if (step == dlmodel::CloseStep::kClose) {
                    closeWhenDone_ = false;
                    closeWhenStored_ = false;
                    beginClose();
                }
            }
            if (browser_.downloadActive()) {
                downloadToastText_ = browser_.downloadText();
                downloadToast_ = nowT + std::chrono::seconds(10);
                // Show the downloads window on the rising edge only if the user
                // is not already browsing; do not close the browser.
                if (!dlWasActive_) {
                    dlWasActive_ = true;
                    if (!browser_.isOpen()) downloadsWindow_ = true;
                }
            } else {
                dlWasActive_ = false;
            }
            const bool dlRecent = browser_.downloadActive() || browser_.hasQueuedDownloads() || nowT < downloadToast_;
            bool dlFailed = false;
            for (const auto& j : browser_.downloadJobs()) {
                if (j.state == 2) dlFailed = true;
            }
            // No head-locked download text (it followed the view); progress lives
            // in the Downloads window and the control-bar badge.
            const bool dlAnyActive = browser_.downloadActive() || browser_.hasQueuedDownloads();
            // The head-locked line carries short notices instead (software
            // decoding because another process holds the hardware decoder).
            // (No head-locked text line: messages go on their screen or above the control panel.)
            renderer_.setDownloadsBadge(dlAnyActive,
                                        !dlAnyActive &&
                                            browser_.hasDownloads() && dlRecent,
                                        !dlAnyActive && dlFailed);
            // Downloads window: job rows plus action buttons at the bottom; a folder's open files
            // are rows of their own under it.
            std::vector<std::string> drows;
            std::vector<std::string> dbtns;
            if (browser_.downloadActive() || browser_.hasQueuedDownloads()) {
                dbtns.push_back(browser_.downloadHeld() ? "Resume All" : "Pause All");
                dbtns.push_back("Stop Active");
            }
            dbtns.push_back("Clear Completed");
            if (closeWhenDone_ || closeWhenStored_) dbtns.push_back("Cancel Close");
            dlFooterBtns_ = dbtns;
            std::vector<VulkanRenderer::DownloadItem> djList;
            dlRows_.clear();
            int activeDlCount = 0;
            {
                const auto& jobs = browser_.downloadJobs();
                // A folder stays open only while its job is there (a vault lock takes its jobs away).
                for (auto it = dlExpanded_.begin(); it != dlExpanded_.end();) {
                    bool live = false;
                    for (const auto& j : jobs) {
                        if (j.id == *it) {
                            live = true;
                            break;
                        }
                    }
                    if (live) ++it;
                    else it = dlExpanded_.erase(it);
                }
                // A size as the rows show it.
                auto sizeText = [](long long bytes) {
                    char b[32];
                    if (bytes >= 1048576) std::snprintf(b, sizeof(b), "%.1f MB", bytes / 1048576.0);
                    else if (bytes >= 1024) std::snprintf(b, sizeof(b), "%.0f KB", bytes / 1024.0);
                    else std::snprintf(b, sizeof(b), "%lld B", bytes);
                    return std::string(b);
                };
                for (std::size_t i = 0; i < jobs.size(); ++i) {
                    const auto& j = jobs[i];
                    if (j.state == 0 || j.state == 4) ++activeDlCount;
                    std::string nm = j.name;
                    if (nm.size() > 30) nm = nm.substr(0, 29) + "~";
                    char buf[192];
                    VulkanRenderer::DownloadItem di;
                    di.label = j.name;
                    di.state = j.state;
                    di.canRetry = dlmodel::jobRetryable(j);  // (its Retry button only when it can retry)
                    di.paused = (j.state == 0 && browser_.downloadPaused());
                    // A folder row counts the files that were not stopped (a stopped file is passed
                    // over): its total is theirs, so the bar reaches 100%.
                    const long long rowTotal = dlmodel::folderRowTotal(j);
                    dlmodel::FolderCount fc;
                    if (j.isDir && !j.files.empty()) fc = dlmodel::countFolder(j);
                    di.progress = (rowTotal > 0) ? static_cast<float>(static_cast<double>(j.bytes) / static_cast<double>(rowTotal))
                                                : (j.state == 1 ? 1.0f : 0.0f);
                    if (j.state == 0) {
                        const int pct =
                            rowTotal > 0 ? static_cast<int>(j.bytes * 100 / rowTotal) : 0;
                        const double speedMb = browser_.downloadSpeed() / (1024.0 * 1024.0);
                        std::string etaStr = "";
                        if (rowTotal > 0 && !browser_.downloadPaused() && browser_.downloadSpeed() >= 100.0 * 1024.0) {
                            double eta = static_cast<double>(rowTotal - j.bytes) / browser_.downloadSpeed();
                            if (eta < 0.0) eta = 0.0;
                            const int secs = static_cast<int>(eta);
                            char ebuf[32];
                            std::snprintf(ebuf, sizeof(ebuf), " \xB7 ETA %02d:%02d", secs / 60, secs % 60);
                            etaStr = ebuf;
                        } else if (browser_.downloadPaused()) {
                            etaStr = " \xB7 [PAUSED]";
                        }
                        char det[160];
                        if (speedMb > 0.05) {
                            std::snprintf(det, sizeof(det), "Downloading \xB7 %.1f / %.1f MB (%d%%) \xB7 %.1f MB/s%s",
                                          j.bytes / 1048576.0, rowTotal / 1048576.0, pct, speedMb, etaStr.c_str());
                        } else {
                            std::snprintf(det, sizeof(det), "Downloading \xB7 %.1f / %.1f MB (%d%%)%s",
                                          j.bytes / 1048576.0, rowTotal / 1048576.0, pct, etaStr.c_str());
                        }
                        if (j.listing) {  // (no sizes to show yet)
                            std::snprintf(det, sizeof(det), "Looking for files \xB7 %zu found%s", j.files.size(), etaStr.c_str());
                        }
                        di.detail = det;
                        std::snprintf(buf, sizeof(buf), "%s  %s", nm.c_str(), det);
                    } else if (j.state == 1) {
                        std::snprintf(buf, sizeof(buf), "%s  done", nm.c_str());
                        if (j.intoVault) {
                            // (Never a path in the vault. Such rows leave the list when the vault locks.)
                            char mb[32];
                            std::snprintf(mb, sizeof(mb), "%.1f MB \xB7 ", rowTotal / 1048576.0);
                            di.detail = std::string("Completed \xB7 ") + (rowTotal > 0 ? mb : "") + "Stored in the vault";
                        } else if (rowTotal > 0) {
                            // Where this job went (not the current setting), shortened like a path in the UI.
                            std::string where = std::filesystem::path(j.localPath).parent_path().string();
                            if (const char* home = std::getenv("HOME"); home && *home && where.rfind(home, 0) == 0) {
                                where = "~" + where.substr(std::strlen(home));
                            }
                            const std::string card = sdCardMount();
                            if (!card.empty() && where.rfind(card, 0) == 0) where = "SD card" + where.substr(card.size());
                            char mb[32];
                            std::snprintf(mb, sizeof(mb), "%.1f MB", rowTotal / 1048576.0);
                            di.detail = std::string("Completed \xB7 ") + mb + " \xB7 Stored in " + where;
                        } else {
                            di.detail = "Completed \xB7 Stored locally";
                        }
                    } else if (j.state == 3) {
                        std::snprintf(buf, sizeof(buf), "%s  stopped", nm.c_str());
                        di.detail = "Paused / Stopped";
                    } else if (j.state == 4) {
                        std::snprintf(buf, sizeof(buf), "%s  queued", nm.c_str());
                        di.detail = "Queued in download queue (click to cancel)";
                    } else {
                        std::snprintf(buf, sizeof(buf), "%s  failed", nm.c_str());
                        di.detail = j.error.empty() ? std::string("Transfer Failed") : "Failed \xB7 " + j.error;
                    }
                    // A folder row: the arrow that opens its files, and what the run counts.
                    const bool expandable = j.isDir && !j.listFailed && (!j.files.empty() || j.listing);
                    const bool expanded = expandable && dlExpanded_.find(j.id) != dlExpanded_.end();
                    di.job = static_cast<int>(i);
                    di.jobState = j.state;
                    di.expandable = expandable;
                    di.expanded = expanded;
                    if (j.isDir && !j.files.empty()) {
                        const bool wholePaused = (j.state == 0 && browser_.downloadPaused());
                        const std::string fd = dlmodel::folderDetail(j, fc, wholePaused);
                        if (!fd.empty() && !j.listing) {  // (still being read: its line says so)
                            di.detail = fd;
                            if (fd == "Paused") di.paused = true;  // its "Resume" resumes the files
                            else if (j.intoVault) di.detail += " \xB7 Stored in the vault";
                        }
                    }
                    drows.push_back(buf);
                    djList.push_back(std::move(di));
                    dlRows_.push_back({static_cast<int>(i), -1});
                    if (!expanded) continue;
                    // The open folder's files, each with its name, size, progress and state.
                    for (std::size_t f = 0; f < j.files.size(); ++f) {
                        const Browser::DownloadFile& ff = j.files[f];
                        VulkanRenderer::DownloadItem fi;
                        fi.label = dlmodel::fileDisplayName(ff);
                        fi.state = j.state;
                        fi.jobState = j.state;
                        fi.job = static_cast<int>(i);
                        fi.file = static_cast<int>(f);
                        fi.fileState = ff.state;
                        fi.progress = dlmodel::fileProgress(ff);
                        fi.fileButtons = (j.state == 0);  // per-file buttons only while the job runs
                        std::string det = sizeText(ff.size);
                        const std::string st = dlmodel::fileStateText(ff, ff.bytes);
                        if (!st.empty()) det += " \xB7 " + st;
                        fi.detail = det;
                        djList.push_back(std::move(fi));
                        dlRows_.push_back({static_cast<int>(i), static_cast<int>(f)});
                    }
                }
            }
            renderer_.setActiveDownloadCount(activeDlCount);
            renderer_.setClosePending(closeWhenDone_ || closeWhenStored_);
            // The note is one line under the PIXEL VR name (vulkan_renderer.cpp): short
            // wordings, the full sentence is in the Close Player question.
            renderer_.setCloseNote(closeWhenStored_ ? "Closes when stored"
                                                    : (closeWhenDone_ ? "Closes after downloads"
                                                                      : ""));
            const bool dlWin = downloadsWindow_ && !settings_.isOpen();
            renderer_.setDownloads(
                dlWin, "Downloads", drows,
                browser_.downloadActive()
                    ? browser_.downloadText()
                    : "D-pad: Select  |  Right: Open  |  A: Play / Pause  |  Y: Options  |  B: Back",
                dbtns, djList);

            // Folder-download confirmation (the shared confirm dialog): its text shows the size so far.
            if (confirmFolderDl_ && !(actionMenu_.visible && actionMenu_.page == menupage::Confirm)) confirmFolderDl_ = false;
            if (confirmYes_ && !(actionMenu_.visible && actionMenu_.page == menupage::Confirm)) {
                // The dialog went away unseen (the hub closed over it, another page replaced it): it
                // counts as answered "no" - never as a yes.
                confirmYes_ = nullptr;
                if (confirmNo_) {
                    std::function<void()> no = std::move(confirmNo_);
                    confirmNo_ = nullptr;
                    no();
                }
            }
            if (choicePicked_ && !(actionMenu_.visible && actionMenu_.page == menupage::Choice)) {
                // (The same for a Choice question: gone unseen counts as Cancel.)
                std::function<void(int)> picked = std::move(choicePicked_);
                choicePicked_ = nullptr;
                picked(-1);
            }
            if (confirmNetDelete_ && !(actionMenu_.visible && actionMenu_.page == menupage::Confirm)) {
                confirmNetDelete_ = false;  // closed some other way: the check stops (no-op once the delete took it)
                browser_.cancelDeleteCheck();
            }
            if (confirmNetDelete_) {
                const int st = browser_.deleteCheckState();
                if (st == 2) {
                    actionMenu_.subtitle = networkDeleteQuestion(netDeleteLabel_, true, true, &browser_.deleteCheckResult());
                } else if (st == 1) {
                    const int n = browser_.deleteCheckProgress();
                    actionMenu_.subtitle = n > 0 ? "Checking the folder... (" + std::to_string(n) + " items)" : "Checking the folder...";
                } else {
                    cancelConfirm();  // (the check went away: nothing to ask)
                    actionMenu_.visible = false;
                }
            }
            if (confirmFolderDl_) {
                char sz[96];
                std::snprintf(sz, sizeof(sz), "%.2f GB%s", browser_.measuredSize() / 1073741824.0,
                              browser_.measuring() ? " (still counting...)" : "");
                actionMenu_.subtitle = "\"" + pendingDlName_ + "\"  -  " + sz;
            }

            publishMusicLibrary();  // (the Music tab's page, or hidden)
            publishPanelLibrary();
            // Publish the browser panel when Files tab is active in the Hub
            if (browser_.isOpen() && !dlWin && !settings_.isOpen() && !musicTabShown()) {
                // Prioritize visible cards on current page so their thumbnails decode immediately
                const int visFirst = renderer_.browserFirst();
                const int visibleSlots = (renderer_.browserViewMode() == VulkanRenderer::BrowserViewMode::BigCards) ? 6 : 12;
                // A local folder's card: its mosaic (the members are asked for here, only for cards on screen).
                // (Also when the scan found no media: the folder's cached mosaic may be from when it had some —
                // asking with the empty roster drops it.) First to last: these queue up one behind the other.
                for (int idx = std::max(0, visFirst); idx < visFirst + visibleSlots && idx < static_cast<int>(browser_.entries().size()); ++idx) {
                    const auto& e = browser_.entries()[idx];
                    if (e.isDir && !e.inShare && !isRemotePath(e.path) && !e.path.empty()) {
                        thumbnailCache_.requestLocalFolder(e.path, e.previewMembers, e.mtime, /*highPriority=*/true);
                    }
                }
                // Last to first: each one asked for here goes to the front of the queue, so they come in reading order.
                for (int s = visibleSlots - 1; s >= 0; --s) {
                    const int idx = visFirst + s;
                    if (idx >= 0 && idx < static_cast<int>(browser_.entries().size())) {
                        const auto& e = browser_.entries()[idx];
                        const std::string thumbTarget = !e.previewPath.empty()
                            ? e.previewPath
                            : (e.isVideo ? e.path : "");
                        if (!thumbTarget.empty() && !isRemotePath(thumbTarget)) {
                            thumbnailCache_.request(thumbTarget, /*highPriority=*/true);
                        } else if (thumbTarget == e.path && isRemotePath(thumbTarget)) {
                            // A video on a share: keyed by the size and date the listing gave.
                            thumbnailCache_.requestRemote(thumbTarget, e.size, e.mtime, /*highPriority=*/true);
                        } else if (thumbTarget.empty() && e.isDir && e.inShare) {
                            thumbnailCache_.requestRemoteFolder(e.path, e.mtime, /*highPriority=*/true);
                        }
                    }
                }

                std::vector<VulkanRenderer::BrowserItem> items;
                items.reserve(browser_.entries().size());
                // The Up card says where it leads ("Up to Videos").
                std::string upName = "Up";
                {
                    const std::vector<Browser::Crumb> crumbs = browser_.crumbs();
                    if (browser_.currentLocation() == "bookmarks://") upName = "Up to Home";
                    else if (crumbs.size() >= 2) upName = "Up to " + crumbs[crumbs.size() - 2].label;
                }
                for (const auto& e : browser_.entries()) {
                    VulkanRenderer::BrowserItem item;
                    item.name = e.isBack ? upName : e.label;
                    item.detail = e.detail;
                    item.isDir = e.isDir;
                    item.isVideo = e.isVideo;
                    item.isBack = e.isBack;
                    item.path = e.path;
                    // A folder's card is one picture: the mosaic kept under the folder's own address
                    // (a file's card is its own thumbnail).
                    item.previewPath = (e.isDir && !e.path.empty()) ? e.path : e.previewPath;

                    const std::string thumbTarget = !e.previewPath.empty()
                        ? e.previewPath
                        : (e.isVideo ? e.path : "");

                    ThumbnailCache::MediaMeta meta{};
                    bool hasMeta = false;
                    if (e.isDir && !e.inShare && !isRemotePath(e.path) && !e.path.empty()) {
                        // A local folder: its mosaic (composed from the members already made; the
                        // visible cards ask for the missing ones). An empty roster (no media in it any
                        // more) drops a mosaic cached from when it had some.
                        thumbnailCache_.requestLocalFolder(e.path, e.previewMembers, e.mtime);
                    }
                    if (!thumbTarget.empty() && !isRemotePath(thumbTarget)) {
                        thumbnailCache_.request(thumbTarget);
                        hasMeta = thumbnailCache_.getMeta(thumbTarget, meta);
                    } else if (thumbTarget == e.path && isRemotePath(thumbTarget)) {
                        thumbnailCache_.requestRemote(thumbTarget, e.size, e.mtime);
                        hasMeta = thumbnailCache_.getMeta(thumbTarget, meta);
                    } else if (thumbTarget.empty() && e.isDir && e.inShare) {
                        // A folder on a share: a mosaic of its pictures / videos, under its address.
                        thumbnailCache_.requestRemoteFolder(e.path, e.mtime);
                        hasMeta = thumbnailCache_.getMeta(e.path, meta);
                    }

                    // Same order as opening the file: a format picked by hand, a layout in
                    // the name, the file's 3D tag / picture check, else flat by resolution.
                    auto layoutBadge = [](int proj, int st) -> std::string {
                        if (proj == 2) return st > 0 ? "VR180 3D" : "VR180";
                        if (proj == 1) return st > 0 ? "VR360 3D" : "VR360";
                        if (st == 1) return "3D SBS";
                        if (st == 2) return "3D TB";
                        if (st == 3) return "3D FS";
                        return {};  // flat 2D: resolution badge
                    };
                    auto classifyMediaBadge = [&](const std::string& pathOrName, int w, int h) -> std::string {
                        const std::string lower = to_lower(pathOrName);
                        if (isAudioFile(pathOrName)) {  // music: its format ("2D" says nothing about it)
                            std::string ext = std::filesystem::path(lower).extension().string();
                            if (!ext.empty()) ext.erase(0, 1);
                            for (char& c : ext) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                            return ext.empty() ? "MUSIC" : ext;
                        }
                        const PlaybackMemory::Entry* byHand =
                            VaultManager::isPrivatePath(pathOrName) ? nullptr : playbackMemory_.find(pathOrName);
                        const bool manual = byHand != nullptr && byHand->projection >= 0 && byHand->stereo >= 0;
                        if (manual) {
                            const std::string b = layoutBadge(byHand->projection, byHand->stereo);
                            if (!b.empty()) return b;
                        }
                        auto flatBadge = [&]() -> std::string {
                            if (w >= 7000 || h >= 3500 || contains(lower, "8k") || contains(lower, "4320p")) return "8K";
                            if (w >= 3600 || h >= 2000 || contains(lower, "4k") ||
                                contains(lower, "2160p") || contains(lower, "uhd")) return "4K";
                            if (w >= 2500 || h >= 1400 || contains(lower, "1440p") || contains(lower, "2k")) return "1440p";
                            if (w >= 1800 || h >= 1000 || contains(lower, "1080p") || contains(lower, "fhd")) return "1080p";
                            if (w >= 1200 || h >= 700 || contains(lower, "720p")) return "720p";
                            return "2D";
                        };
                        if (manual) return flatBadge();
                        const bool is180 = is_vr180_media(pathOrName, w, h, hasMeta ? meta.stereoHint : -1);
                        const bool is360 = !is180 && is_vr360_media(pathOrName, w, h);
                        const bool isTb  = contains(lower, "_tb") || contains(lower, "-tb") ||
                                           contains(lower, "_ou") || contains(lower, "overunder") ||
                                           contains(lower, "htab") || nameSays3dVertical(lower);
                        const bool isSbs = contains(lower, "sbs") || contains(lower, "_lr") ||
                                           contains(lower, "sidebyside") || contains(lower, "3d");

                        if (is180) {
                            if (w >= 7000 || h >= 3500 || contains(lower, "8k") || contains(lower, "3600") || contains(lower, "4320")) {
                                return "VR180 8K";
                            }
                            if (w >= 5000 || h >= 2500 || contains(lower, "6k") || contains(lower, "5k") ||
                                contains(lower, "2880") || contains(lower, "2700") || contains(lower, "5400") || contains(lower, "5760")) {
                                return "VR180 6K";
                            }
                            if (w >= 3600 || h >= 1800 || contains(lower, "4k") || contains(lower, "2160") || contains(lower, "1920")) {
                                return "VR180 4K";
                            }
                            return (isSbs || isTb) ? "VR180 3D" : "VR180";
                        }

                        if (is360) {
                            if (w >= 7000 || h >= 3500 || contains(lower, "8k")) {
                                return "VR360 8K";
                            }
                            if (w >= 5000 || h >= 2500 || contains(lower, "6k")) {
                                return "VR360 6K";
                            }
                            if (w >= 3600 || h >= 1800 || contains(lower, "4k")) {
                                return "VR360 4K";
                            }
                            return (isSbs || isTb) ? "VR360 3D" : "VR360";
                        }

                        if (contains(lower, "fs3d") || contains(lower, "frame sequential")) return "3D FS";
                        if (isTb)  return "3D TB";
                        if (isSbs) return "3D SBS";
                        if (hasMeta) {  // 3D tag in the file, else the picture check
                            const std::string b = layoutBadge(std::max(0, meta.projectionHint), meta.stereoHint);
                            if (!b.empty()) return b;
                        }
                        return flatBadge();
                    };

                    if (e.isBack) {
                        item.tag = "UP";
                    } else if (e.isNetwork) {
                        item.tag = "NETWORK";
                    } else if (e.isDir) {
                        // Folders always show FOLDER in the badge; format of contained
                        // video is added to the detail line below.
                        item.tag = "FOLDER";
                        if (!e.previewPath.empty()) {
                            std::string previewName = e.previewPath;
                            if (vaultcrypto::hasExtension(previewName)) {  // encrypted: judge by its real name
                                auto it = badgeNameCache_.find(e.previewPath);
                                if (it == badgeNameCache_.end()) {
                                    if (badgeNameCache_.size() > 2000) badgeNameCache_.clear();
                                    it = badgeNameCache_.emplace(e.previewPath, formatName(e.previewPath)).first;
                                }
                                previewName = it->second;
                                if (vaultcrypto::hasExtension(previewName)) previewName = "video";  // name not readable
                            }
                            const std::string innerFmt = classifyMediaBadge(
                                previewName, hasMeta ? meta.width : 0, hasMeta ? meta.height : 0);
                            if (!item.detail.empty()) {
                                item.detail = innerFmt + " \xB7 " + item.detail;
                            } else {
                                item.detail = innerFmt;
                            }
                        } else if (e.inShare && hasMeta) {
                            // A folder on a share, once its card has a picture: judged by that video.
                            const std::string video = thumbnailCache_.remoteFolderVideo(e.path);
                            const std::string innerFmt = classifyMediaBadge(video.empty() ? e.path : video, meta.width, meta.height);
                            item.detail = item.detail.empty() ? innerFmt : innerFmt + " \xB7 " + item.detail;
                        }
                    } else if (e.isVideo) {
                        // An encrypted file is judged by its real name (the label), never the random one.
                        const std::string& judged =
                            (e.path.empty() || vaultcrypto::hasExtension(e.path)) ? e.label : e.path;
                        item.tag = classifyMediaBadge(judged, hasMeta ? meta.width : 0, hasMeta ? meta.height : 0);
                        if (isPictureFile(judged)) {
                            // A picture is never 3D here; only a 360/180 picture keeps its VR badge.
                            if (item.tag.rfind("VR", 0) != 0) item.tag = isGifFile(judged) ? "GIF" : "PHOTO";
                            else if (item.tag.size() > 6) item.tag = item.tag.substr(0, 5);
                        }
                    } else {
                        item.tag = "FILE";
                    }

                    // Format file size
                    if (e.size > 0) {
                        char sbuf[32];
                        constexpr long long kGB = 1024LL * 1024LL * 1024LL;
                        constexpr long long kMB = 1024LL * 1024LL;
                        if (e.size >= kGB) {
                            std::snprintf(sbuf, sizeof(sbuf), "%.2f GB", static_cast<double>(e.size) / static_cast<double>(kGB));
                        } else if (e.size >= kMB) {
                            std::snprintf(sbuf, sizeof(sbuf), "%.1f MB", static_cast<double>(e.size) / static_cast<double>(kMB));
                        } else {
                            std::snprintf(sbuf, sizeof(sbuf), "%.0f KB", static_cast<double>(e.size) / 1024.0);
                        }
                        item.sizeTag = sbuf;
                    } else if (e.isDir) {
                        item.sizeTag = "Folder";
                    } else if (e.isBack) {
                        item.sizeTag = "";
                    } else {
                        item.sizeTag = "--";
                    }

                    if (hasMeta) {
                        if (meta.durationSec > 0.5) {
                            const int tot = static_cast<int>(meta.durationSec + 0.5);
                            const int h = tot / 3600, m = (tot % 3600) / 60, s = tot % 60;
                            char dbuf[24];
                            if (h > 0) std::snprintf(dbuf, sizeof(dbuf), "%d:%02d:%02d", h, m, s);
                            else std::snprintf(dbuf, sizeof(dbuf), "%d:%02d", m, s);
                            item.durationTag = dbuf;
                        }
                        if (meta.width > 0 && meta.height > 0) {
                            char specBuf[96];
                            if (meta.fps > 1.0) {
                                std::snprintf(specBuf, sizeof(specBuf), "%dx%d \xB7 %.0f FPS",
                                              meta.width, meta.height, meta.fps);
                            } else {
                                std::snprintf(specBuf, sizeof(specBuf), "%dx%d",
                                              meta.width, meta.height);
                            }
                            if (!item.detail.empty()) {
                                item.detail = std::string(specBuf) + " \xB7 " + item.detail;
                            } else {
                                item.detail = specBuf;
                            }
                            char rbuf[48];
                            if (meta.fps > 1.0) {
                                std::snprintf(rbuf, sizeof(rbuf), "%dx%d %.0ffps", meta.width, meta.height, meta.fps);
                            } else {
                                std::snprintf(rbuf, sizeof(rbuf), "%dx%d", meta.width, meta.height);
                            }
                            item.resolutionTag = rbuf;
                        }
                    }
                    if (e.isVideo) {
                        const std::string& jn = (e.path.empty() || vaultcrypto::hasExtension(e.path)) ? e.label : e.path;
                        if (item.durationTag.empty() && !isPictureFile(jn)) item.durationTag = "--";
                        if (item.resolutionTag.empty()) item.resolutionTag = "--";
                    }
                    items.push_back(std::move(item));
                }

                renderer_.setBrowserNetwork(browser_.onNetwork());
                renderer_.setBrowserQuickFilter(browser_.activeFilter());
                // Only real status messages go here; the renderer draws the
                // controls hint itself on the right of the footer.
                std::string status = browser_.status();
                if (status == "Scanning...") status.clear();  // the content area says "Opening folder" itself
                renderer_.setListColumnVisibility(
                    settings_.listShowFormat(),
                    settings_.listShowRes(),
                    settings_.listShowSize(),
                    settings_.listShowDuration()
                );
                int restoredFirst = 0;
                if (browser_.consumeRestoredFirst(restoredFirst)) {
                    renderer_.setBrowserFirst(restoredFirst);
                }
                renderer_.setBrowserItems(true, browser_.title(), items,
                                         browser_.selected(), status);
                publishBrowserGuide();  // footer key caps, empty / loading message, "13-18 of 500"
                if (!browser_.isScanning()) {
                    browser_.setFirst(renderer_.browserFirst());
                }

                // Feed ready thumbnails to the visible slots (6 for BigCards, 12 for MiniCards, 8 for List)
                const int curFirst = renderer_.browserFirst();
                const int totalItems = static_cast<int>(items.size());
                const int numSlots = (renderer_.browserViewMode() == VulkanRenderer::BrowserViewMode::BigCards) ? 6 :
                                     (renderer_.browserViewMode() == VulkanRenderer::BrowserViewMode::MiniCards ? 12 : 8);
                for (int slot = 0; slot < numSlots; ++slot) {
                    const int idx = curFirst + slot;
                    if (idx >= 0 && idx < totalItems) {
                        // (A folder on a share: its picture is kept under the folder's own address.)
                        const std::string thumbTarget = !items[idx].previewPath.empty()
                            ? items[idx].previewPath
                            : ((items[idx].isVideo || (items[idx].isDir && isRemotePath(items[idx].path))) ? items[idx].path : "");
                        if (!thumbTarget.empty()) {
                            std::vector<uint8_t> rgba;
                            uint64_t version = 0;
                            if (thumbnailCache_.get(thumbTarget, rgba, &version)) {
                                // A folder's mosaic is composed again as its members arrive: its version
                                // changes, so the card shows the newer picture (not only once per path).
                                renderer_.updateCardThumbnail(slot, thumbTarget, rgba.data(), ThumbnailCache::kWidth,
                                                              ThumbnailCache::kHeight, version);
                            } else {
                                // No picture (any more): a card still holding this path's old one would
                                // keep drawing it (e.g. a folder whose media were deleted).
                                renderer_.clearCardThumbnail(slot, thumbTarget);
                            }
                        }
                    }
                }
                browserOpen = true;
            } else {
                renderer_.setBrowserItems(false, "", {}, 0, "");
                browserOpen = musicTabShown();
            }
            // (The format can change under the open menu: the picture check, the playlist's next video.)
            if (actionMenu_.visible && actionMenu_.page == menupage::Format) refreshFormatMenu();
            renderer_.setActionMenu(actionMenu_);
#endif

            // Buttons pages: re-read the live bindings when they open, after focus
            // returns or the profile changes, and about once a second while shown
            // (SteamVR can switch bindings without telling the app).
            {
                const bool shown = settings_.isOpen() && settings_.showingButtons();
                if (shown && (!buttonsPageShown_ || xr_.bindingsGeneration() != bindingsGenSeen_ ||
                              (xr_.sessionFocused() && nowT - lastControlsReadT_ > std::chrono::seconds(1)))) {
                    refreshControlsInfo();
                    lastControlsReadT_ = nowT;
                }
                buttonsPageShown_ = shown;
                const bool plugPager = settings_.isOpen() && settings_.pluginPages() > 1;
                renderer_.setSettingsPager(shown ? settings_.buttonsPage() : (plugPager ? settings_.pluginPage() : -1),
                                           shown ? settings_.buttonsPages() : (plugPager ? settings_.pluginPages() : 0));
                renderer_.setSettingsStatusWarn(shown && controlsWarn_);
            }
            // Settings panel overlay
            if (settings_.isOpen()) {
                std::vector<VulkanRenderer::SettingsRowVis> sRows;
                sRows.reserve(settings_.rows().size());
                for (const auto& r : settings_.rows()) {
                    VulkanRenderer::SettingsRowVis v;
                    v.label = r.label;
                    v.value = r.value;
                    v.kind = static_cast<int>(r.kind);
                    v.steps = r.steps;
                    v.stepIdx = r.stepIdx;
                    v.enabled = r.enabled;
                    v.options = r.options;
                    v.group = r.group;
                    if (r.picker) {
                        // Too many / too long options for the row: "Name / value >", a press opens the picker.
                        v.kind = static_cast<int>(SettingsMenu::Kind::Action);
                        v.steps = 0;
                        v.stepIdx = 0;
                        v.options.clear();
                    }
                    if (!r.enabled) v.reason = r.reason;
                    sRows.push_back(std::move(v));
                }
                renderer_.setSettingsSection(settings_.section());
                renderer_.setSettingsCompact(settings_.compactPage());
                // Where the button focus is: on the page's selected row, or on the section list.
                renderer_.setSettingsFocus(settings_.railPos(), settings_.railFocusPos(), settings_.pickerFocus());
                renderer_.setColorPicker(settings_.colorPickerTarget(), settings_.pickerHue(), settings_.pickerSat(),
                                         settings_.pickerVal(), settings_.pickerAdjusted(),
                                         colorDragZone_ >= 0 ? colorDragZone_ : settings_.pickerGrab());
                renderer_.setSettingsHeaderButton(settings_.headerButton());
                renderer_.setSettingsCrumbTargets(settings_.crumbTargets());
                renderer_.setSettings(true, settings_.title(), sRows,
                                      settings_.selected(), settings_.status());
                settingsOpen = true;
            } else {
                renderer_.setSettings(false, "", {}, 0, "");
            }

            // Feed controller poses to the renderer (models, pointer ray, cursor);
            // it raycasts the pointer against UI panels and reports hit rows/buttons.
            {
                // Align each controller model to its runtime render-model space
                // (where the system draws the real controller).
                for (int h = 0; h < 2; ++h) {
                    if (!in.controllers[h].gripActive) continue;
                    float mPos[3], mQuat[4];
                    if (renderModels_.locate(h, xr_.appSpace(), xr_.displayTime(), mPos, mQuat)) {
                        const float* gq = in.controllers[h].gripOrientation;
                        const float* gt = in.controllers[h].gripPosition;
                        const float giq[4] = {-gq[0], -gq[1], -gq[2], gq[3]};
                        float git[3];
                        quatRotate(giq, gt, git);
                        git[0] = -git[0]; git[1] = -git[1]; git[2] = -git[2];
                        composePose(git, giq, mPos, mQuat, modelCorrPos_[h], modelCorrQuat_[h]);
                        modelCorrValid_[h] = true;
                    }
                }
                const bool uiPanelActive = browserOpen || settingsOpen ||
                                           downloadsWindow_ || actionMenu_.visible || smbModal_.active;
                // The Transport HUD is only visible during playback when the
                // Unified Spatial Hub and modals are closed.
                const bool barBlocked = browserOpen || settingsOpen || downloadsWindow_ ||
                                        actionMenu_.visible || smbModal_.active;
                // Controls (buttons + timeline) show only while a controller is
                // actively moving; they fade after a few seconds of stillness.
                renderer_.setControlBar(!barBlocked && controllersEngaged && !hudDismissed_ && !look_.active() &&
                                        (in.controllers[0].active ||
                                         in.controllers[1].active));
#ifdef PIXELVR_ENABLE_DEPTH3D
                if (depth3dPanelShouldClose(depth3dPanelOpen_, renderer_.controlBarVisible(),
                                            depth3dDockToggleActive(), depth3dPanelMediaPath_ == depth3dPanelMedia())) {
                    depth3dPanelOpen_ = false;
                }
                renderer_.setDepth3dTuningPanel(depth3dPanelOpen_ && depth3dDockToggleActive(),
                                                depth3dEffectiveParams(), depth3dTuningDragSlider_);
#endif
                // Keep laser active when UI panels, activity, or virtual keyboard are active!
                // While typing on the in-app keyboard, make sure a laser is on
                // (on whichever hand is active) so keys can always be pointed at.
                const bool kbActive = textEntry_.active;
                if (kbActive && !renderer_.laserOn(0) && !renderer_.laserOn(1)) {
                    if (in.controllers[1].active) renderer_.setLaserOn(1, true);
                    else if (in.controllers[0].active) renderer_.setLaserOn(0, true);
                }
                const bool showLaser = (uiPanelActive || (controllersEngaged && !hudDismissed_ && !look_.active()) || kbActive);
                // Build each controller's render state: corrected model pose,
                // low-pass smoothed (the raw hand pose jitters), while the aim
                // pose stays raw so the laser remains responsive.
                auto build = [&](int h) {
                    const XrInputState::ControllerPose& c = in.controllers[h];
                    VulkanRenderer::ControllerVis v;
                    v.active = c.active && showLaser;
                    for (int k = 0; k < 3; ++k) v.position[k] = c.position[k];
                    for (int k = 0; k < 4; ++k) v.orientation[k] = c.orientation[k];
                    v.gripActive = c.gripActive;
                    float gp[3], gq[4];
                    v.modelSpace = c.gripActive && modelCorrValid_[h];
                    if (c.gripActive && modelCorrValid_[h]) {
                        composePose(c.gripPosition, c.gripOrientation,
                                    modelCorrPos_[h], modelCorrQuat_[h], gp, gq);
                    } else {
                        for (int k = 0; k < 3; ++k) gp[k] = c.gripPosition[k];
                        for (int k = 0; k < 4; ++k) gq[k] = c.gripOrientation[k];
                    }
                    if (c.gripActive) {
                        const float a = 0.4f;  // lower = smoother (more lag)
                        if (!modelSmoothInit_[h]) {
                            modelSmoothInit_[h] = true;
                            for (int k = 0; k < 3; ++k) modelSmoothPos_[h][k] = gp[k];
                            for (int k = 0; k < 4; ++k) modelSmoothQuat_[h][k] = gq[k];
                        } else {
                            for (int k = 0; k < 3; ++k)
                                modelSmoothPos_[h][k] +=
                                    (gp[k] - modelSmoothPos_[h][k]) * a;
                            quatNlerp(modelSmoothQuat_[h], gq, a,
                                      modelSmoothQuat_[h]);
                        }
                        for (int k = 0; k < 3; ++k)
                            v.gripPosition[k] = modelSmoothPos_[h][k];
                        for (int k = 0; k < 4; ++k)
                            v.gripOrientation[k] = modelSmoothQuat_[h][k];
                    } else {
                        for (int k = 0; k < 3; ++k) v.gripPosition[k] = gp[k];
                        for (int k = 0; k < 4; ++k) v.gripOrientation[k] = gq[k];
                    }
                    return v;
                };
                renderer_.setControllers(build(0), build(1));
            }
            updateButtonLabels(nowT, laserOnWeb);
            // Laser or buttons: who moves the highlight in the lists below (and so where A acts and
            // its ring shows).
            updateLaserFocus(in);
            // Click feedback on the panel: the ring under the laser, or for A on the focused element
            // (and the focus ticks of the menu input below, navFeedbackEnd).
            navFeedbackBegin(in, nowT);

            // Spatial haptic feedback on pointer hover transitions
            static int lastBrowserHov = -1;
            static int lastPageBtnHov = -1;
            static int lastSidebarHov = -1;
            static int lastSettingsHov = -1;
            static int lastSettingsPagerHov = -1;
            static int lastCtrlBtnHov = -1;
            const int curBrowserHov = renderer_.browserHovered();
            const int curPageBtnHov = renderer_.browserPageBtnHovered();
            const int curSidebarHov = renderer_.browserSidebarHovered();
            const int curSettingsHov = renderer_.settingsHovered();
            const int curSettingsPagerHov = renderer_.settingsPagerHovered();
            const int curCtrlBtnHov = renderer_.pointerButton();
            const int pH = renderer_.pointerHand();
            const int activeH = (pH >= 0 && pH <= 1) ? pH : 1;

            if (settings_.hoverHapticsEnabled() &&
                ((curBrowserHov != lastBrowserHov && curBrowserHov >= 0) ||
                 (curPageBtnHov != lastPageBtnHov && curPageBtnHov >= 0) ||
                 (curSidebarHov != lastSidebarHov && curSidebarHov >= 0) ||
                 (curSettingsHov != lastSettingsHov && curSettingsHov >= 0) ||
                 (curSettingsPagerHov != lastSettingsPagerHov && curSettingsPagerHov >= 0) ||
                 (curCtrlBtnHov != lastCtrlBtnHov && curCtrlBtnHov >= 0))) {
                xr_.triggerHaptic(activeH, 0.008f, 0.0f, settings_.hoverHapticsStrength());
            } else if (settings_.hoverHapticsEnabled()) {
                // Everything else that reacts to the laser: one id per target, a tick when it changes to a
                // new one (keyboard keys, dialog buttons, download cards and their buttons, path parts,
                // the hub's close button, the header button, the parts of a settings row, the music queue).
                int musicSlot = -1;
                const int music = renderer_.musicHover(musicSlot);
                auto id = [](int group, int v) { return v >= 0 ? group * 1000 + v + 1 : 0; };
                int target = id(1, renderer_.keyboardKeyHovered());
                if (!target && renderer_.keyboardRevealHovered()) target = 2900;
                if (!target) target = id(3, renderer_.actionMenuBtnHovered());
                if (!target) target = id(4, renderer_.actionMenuKeyHovered());
                if (!target) target = id(5, renderer_.downloadsJobButtonHovered());
                if (!target) target = id(6, renderer_.downloadsButtonHovered());
                if (!target) target = id(7, renderer_.downloadsHovered());
                if (!target) target = id(22, renderer_.downloadsArrowHovered());
                if (!target) target = id(8, renderer_.browserCrumbHovered());
                if (!target) target = id(9, renderer_.settingsCrumbHovered());
                if (!target && renderer_.musicLibraryHovered() >= 0) target = 10000000 + renderer_.musicLibraryHovered();
                if (!target && renderer_.hubCloseHovered()) target = 10900;
                if (!target && renderer_.settingsHeaderButtonHovered()) target = 11900;
                if (!target && curSettingsHov >= 0) target = id(12, renderer_.settingsSegmentHovered());
                if (!target) target = id(19, renderer_.colorPickerZone());
                if (!target && musicSlot >= 0 && music >= 0 && music != VulkanRenderer::kMusicList &&
                    music != kMusicHitPanelBody) {
                    target = id(13 + musicSlot, music);
                }
#ifdef PIXELVR_ENABLE_DEPTH3D
                if (!target && renderer_.depth3dTuningVisible() && depth3dTuningDragSlider_ < 0) {
                    const Depth3DTuningHit th = renderer_.depth3dTuningHit();
                    if (th.onReset) target = 20900;
                    else if (th.slider >= 0 && th.step >= 0) target = id(21 + th.slider, th.step);
                }
#endif
                static int lastTarget = 0;
                if (target != lastTarget && target != 0) {
                    xr_.triggerHaptic(activeH, 0.008f, 0.0f, settings_.hoverHapticsStrength());
                }
                lastTarget = target;
            }
            lastBrowserHov = curBrowserHov;
            lastPageBtnHov = curPageBtnHov;
            lastSidebarHov = curSidebarHov;
            lastSettingsHov = curSettingsHov;
            lastSettingsPagerHov = curSettingsPagerHov;
            lastCtrlBtnHov = curCtrlBtnHov;

            // One focus per screen, last input wins: the trigger acts on what the laser points at; A
            // acts on the button focus, or on what the laser points at only while the laser owns the
            // focus (it moved since the last stick / D-pad step). A beam resting on a button does not
            // take A away from the focused one.
            const bool laserActs = in.select || laserFocus_.laserOwns();
#ifdef PIXELVR_HAVE_FREETYPE
            // Unified Spatial Hub left navigation rail clicks (shared across Files, Downloads, Settings)
            const bool hubActive = (browserOpen || settingsOpen || downloadsWindow_) &&
                                   !actionMenu_.visible;
            // The rail item under the laser, while the laser owns the focus (else -1).
            const int sbHover = laserActs ? renderer_.browserSidebarHovered() : -1;
            // The hub's close button (top right): like the Menu button, for laser-only use.
            if (hubActive && (in.togglePlay || in.select) && laserActs && renderer_.hubCloseHovered()) {
                closeHub();
                xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.025f, 0.0f, 0.5f);
                in.select = in.togglePlay = false;
                interacted = true;
            }
            // The rail with buttons: Left at the content's edge focuses it, A presses the focused item.
            const int railButtonPress = updateHubNav(in, nowT, sbHover, hubActive);
            if (const int railItem = railButtonPress >= 0 ? railButtonPress : ((in.togglePlay || in.select) ? sbHover : -1);
                hubActive && railItem >= 0) {
                const int sbHover = railItem;  // the laser's rail item, or the focused one A pressed
                if ((sbHover >= 10 && sbHover < 10 + static_cast<int>(settings_.railShortcuts().size())) ||
                    (sbHover >= 20 && sbHover < 20 + static_cast<int>(settings_.railShortcuts().size()))) {
                    // A web shortcut tab (Settings > Files & Web > Shortcuts): a streaming
                    // service as a kiosk page, or the full browser (with optional Incog badge).
                    const bool forceIncog = (sbHover >= 20);
                    const int scIdx = forceIncog ? (sbHover - 20) : (sbHover - 10);
                    const SettingsMenu::RailShortcut sc = settings_.railShortcuts()[scIdx];
                    if (!sc.url.empty()) {
                        if (log::detailed()) {
                            PIXELVR_LOG_INFO("Shortcut \"%s\": opening %s (forceIncog=%d)", sc.name.c_str(), sc.url.c_str(),
                                             forceIncog ? 1 : 0);
                        } else {
                            PIXELVR_LOG_INFO("Shortcut: opening");
                        }
                        openWebScreen(sc.url, sc.kiosk, forceIncog);
                    } else {
                        // No address yet (e.g. the user's Jellyfin server): ask for it, save it, open it.
                        PIXELVR_LOG_INFO("Shortcut \"%s\": no address set, asking", log::shown(sc.name).c_str());
                        const int idx = sc.index;
                        const bool kiosk = sc.kiosk;
                        openKeyboard(sc.name + " address (e.g. 192.168.1.10:8096)", "", false, in,
                                     [this, idx, kiosk, forceIncog](const std::string& t) {
                                         settings_.setShortcutUrl(idx, t);
                                         const auto& list = settings_.shortcuts();
                                         if (idx >= 0 && idx < static_cast<int>(list.size()) && !list[static_cast<size_t>(idx)].url.empty()) {
                                             PIXELVR_LOG_INFO("Shortcut: opening %s", log::shown(list[static_cast<size_t>(idx)].url).c_str());
                                             openWebScreen(list[static_cast<size_t>(idx)].url, kiosk, forceIncog);
                                         }
                                     });
                    }
                } else if (sbHover == hub_rail::kMusicId) {
                    openMusicTab();
                } else if (sbHover == 0) {
                    // Main Tab: Files
                    downloadsWindow_ = false;
                    musicLibraryOpen_ = false;
                    settings_.close();
                    if (!browser_.isOpen()) browser_.open();
                } else if (sbHover == 1) {
                    // Main Tab: Downloads
                    if (picking()) cancelPick(false);
                    settings_.close();
                    browser_.setOpen(true);
                    downloadsWindow_ = true;
                } else if (sbHover == 2) {
                    // Main Tab: Settings
                    if (picking()) cancelPick(false);
                    downloadsWindow_ = false;
                    settings_.open();
                } else if ((sbHover >= 3 && sbHover <= 8) ||
                           (sbHover >= VulkanRenderer::kSettingsRail7HoverId && sbHover <= VulkanRenderer::kSettingsRail7HoverId + 1)) {
                    // (The 7th and 8th entry have ids of their own.)
                    const int sub = sbHover >= VulkanRenderer::kSettingsRail7HoverId
                                        ? 6 + sbHover - VulkanRenderer::kSettingsRail7HoverId : sbHover - 3;
                    if (settings_.isOpen()) {
                        settings_.openRailSection(sub);
                    } else if (downloadsWindow_) {
                        if (sub <= 2) renderer_.setDownloadsFilter(sub);
                    } else if (musicTabShown()) {
                        if (sub < musiclib::kSectionCount) openMusicSection(musiclib::kSections[static_cast<std::size_t>(sub)]);
                    } else if (browser_.isOpen()) {
                        const int place = hub_rail::filesPlaceAt(sub, settings_.musicLibraryOn());
                        if (place == 0) browser_.openHome();
                        else if (place == 1) browser_.openVideos();
                        else if (place == 2) browser_.openMusic();
                        else if (place == hub_rail::kPlaylistsPlace) browser_.openPlaylists(playlistStore_.root());
                        else if (place == 4) browser_.openNetwork();
                        else if (place == 5) browser_.openDownloads();
                        else if (place == 6) browser_.openBookmarks();
                        else if (place == 7 && VaultManager::instance().isUnlocked()) browser_.openVault();
                    }
                } else if (sbHover == 9) {
                    // Lock Vault button
                    if (VaultManager::instance().isUnlocked()) {
                        xr_.triggerHaptic(0, 0.050f, 0.0f, 0.7f);
                        xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
                        performVaultLock();
                    }
                } else if (sbHover == hub_rail::kPowerId) {
                    // The power button: always asks first.
                    askClosePlayer();
                    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.025f, 0.0f, 0.5f);
                }
                interacted = true;
                // The rail took this click: a menu it just opened (screen
                // picker) must not take it too and pick a screen on its own.
                in.select = false;
                in.togglePlay = false;
            }

            // Downloads view interaction inside Unified Spatial Hub
            // Buttons: the D-pad / stick moves a focused row (the list scrolls to keep it in view; the
            // laser moving onto a row focuses it too), A runs its main action, Y opens its Options.
            if (dlWin && !actionMenu_.visible) {
                updateDownloadsNav(in, nowT, sbHover);
            } else if (dlScrollDrag_) {
                dlScrollDrag_ = false;
                renderer_.setDownloadsScrollDragged(false);
            }
            if (dlWin && (in.select || in.togglePlay) && laserActs && sbHover < 0) {
                const int bi = renderer_.downloadsButtonHovered();
                if (bi >= 0) {
                    // The footer buttons, read by their label (their places shift with what is there).
                    const std::string label =
                        (bi < static_cast<int>(dlFooterBtns_.size())) ? dlFooterBtns_[static_cast<std::size_t>(bi)] : "";
                    if (label == "Pause All" || label == "Resume All") browser_.pauseOrResumeDownload();
                    else if (label == "Stop Active") askStopDownload();  // asks first
                    else if (label == "Clear Completed") browser_.clearFinished();
                    else if (label == "Cancel Close") { closeWhenDone_ = false; closeWhenStored_ = false; }
                    interacted = true;
                    in.select = in.togglePlay = false;  // (the question it may open must not take this press)
                } else {
                    const int hov = renderer_.downloadsHovered();  // a row index into dlRows_
                    const int arrow = renderer_.downloadsArrowHovered();
                    const int jobBtn = renderer_.downloadsJobButtonHovered();
                    const auto& jobs = browser_.downloadJobs();
                    if (hov >= 0 && hov < static_cast<int>(dlRows_.size())) {
                        const dlmodel::Row row = dlRows_[static_cast<std::size_t>(hov)];
                        if (row.job >= 0 && row.job < static_cast<int>(jobs.size())) {
                            const auto& j = jobs[static_cast<std::size_t>(row.job)];
                            bool acted = true;
                            if (arrow == hov && row.file < 0) {
                                toggleDownloadExpanded(j.id);  // the folder's arrow opens / closes it
                            } else if (row.file >= 0) {
                                // A file row: only its small buttons (Pause / Resume, Stop) act.
                                // No question: nothing whole is lost. A click on its name does nothing.
                                acted = jobBtn >= 0 && fileRowHasControls(row);
                                if (acted) {
                                    const int fs = j.files[static_cast<std::size_t>(row.file)].state;
                                    const bool held = fs == Browser::kFilePaused || fs == Browser::kFileStopped;
                                    if (jobBtn == 1) browser_.stopFile(row.file);
                                    else if (held) browser_.resumeFile(row.file);
                                    else browser_.pauseFile(row.file);
                                }
                            } else if (jobBtn == 1) {
                                // Per-job X: the active transfer is stopped after a question (its part
                                // is deleted); other rows go at once (queued items leave the queue, a
                                // failed row's part goes: a retry starts over anyway).
                                if (j.state == 0) {
                                    askStopDownload();
                                    in.select = in.togglePlay = false;
                                } else {
                                    browser_.removeJob(row.job);
                                }
                            } else if (jobBtn == 0 && (j.state == 2 || j.state == 3) && dlmodel::jobRetryable(j)) {
                                browser_.retryJob(row.job);  // same place as before; refused while its SD card is out
                            } else if (jobBtn == 0 && j.state == 0) {
                                browser_.pauseOrResumeDownload();
                            } else if (j.state == 1 && !j.localPath.empty()) {
                                // Play / open it like the row's A button (never a plain copy in the
                                // vault's download folder, nor a file a download still writes).
                                openFinishedDownload(row.job, in);
                            } else {
                                acted = false;
                            }
                            if (acted) {
                                xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.020f, 0.0f, 0.4f);
                                interacted = true;
                            }
                        }
                    }
                }
            }

            // File Action Submenu or Files view interaction inside Unified Spatial Hub
            if (!actionMenu_.visible && !menuStack_.empty()) menuStack_.clear();  // (closed: no way back)
            if (actionMenu_.visible) {
                // (A question asked with askConfirm() belongs to whatever page asked it, Settings included.)
                // (A download's Options menu belongs to the Downloads tab: it stays while that is shown.)
                if (!confirmYes_ && !choicePicked_ &&
                    (actionMenu_.page == menupage::SettingPicker ? !settings_.isOpen() :
                     actionMenu_.page == menupage::DownloadJob ? !dlWin :
                     actionMenu_.page == menupage::Library ? !musicTabShown() :
                     // (Asked after a save from the music panel, which stands beside every page.)
                     actionMenu_.page == menupage::PlaylistSaveFailed ? false :
                     actionMenu_.page == menupage::Choice ? false :  // a question: stays until answered
                    ((!browser_.isOpen() && actionMenu_.page != menupage::Format && actionMenu_.page != menupage::Arrange && actionMenu_.page != menupage::Chromium &&
                      actionMenu_.page != menupage::Tracks && actionMenu_.page != menupage::FolderPlay &&
                      actionMenu_.page != menupage::PlaylistPicker &&
                      actionMenu_.page != menupage::VrQuestion) ||
                     downloadsWindow_ || settings_.isOpen()))) {
                    // (The VR question also comes from a playlist step while a video plays: no browser.)
                    if (actionMenu_.page == menupage::ScreenPicker || actionMenu_.page == menupage::VrQuestion) {
                        clearPendingPlayFolder();  // the browser went away under "play where?"
                    }
                    actionMenu_.visible = false;
                } else {
                    const Browser::Entry* fe = browser_.focused();

                    // Y (Options): the same one step back as B. Not in the share form (what was typed
                    // would be gone at a touch).
                    if (actionBtnPressed) {
                        if (actionMenu_.page != menupage::ShareEditor && actionMenu_.page != menupage::ShareLogin) {
                            menuBack();
                            xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.025f, 0.0f, 0.5f);
                        }
                    } else if (actionMenu_.page == menupage::Main || actionMenu_.page == menupage::MoveTo || actionMenu_.page >= menupage::Format) {
                        const int dy = navStep(in.thumbstickY, nowT);
                        const bool freshY = navLastFresh_;
                        if (actionMenu_.page == menupage::ScreenPicker || actionMenu_.page == menupage::Arrange) {
                            // Choices side by side: Left / Right go across them.
                            const int dx = navStepX(in.thumbstickX, nowT);
                            const bool fresh = dx != 0 ? navLastFresh_ : freshY;
                            if (actionMenu_.page == menupage::ScreenPicker) navigatePicker(dx, dy, fresh);
                            else navigateArrange(dx, dy);
                        } else if (dy != 0) {
                            stepListSelection(dy, freshY);
                        }
                        const int hov = renderer_.actionMenuBtnHovered();
                        const bool pickerBar = actionMenu_.page == menupage::SettingPicker && hov >= VulkanRenderer::kPickerScrollUp;
                        if (hov >= 0 && laserFocus_.laserOwns() && !pickerBar) actionMenu_.selectedOption = hov;
                        if (actionMenu_.page == menupage::Tracks) {  // what the selected row is, in a sentence
                            const int selRow = actionMenu_.selectedOption;
                            actionMenu_.subtitle = (selRow >= 0 && selRow < static_cast<int>(trackRows_.size()))
                                                       ? trackRows_[static_cast<std::size_t>(selRow)].help : std::string();
                        }
                        // The laser's click: on a row = that row; on the dialog beside the rows = nothing;
                        // on its X or beside the dialog = one step back. A answers with the highlighted row.
                        if (in.select && hov < 0) {
                            in.select = false;
                            if (renderer_.actionMenuCloseHovered() || !renderer_.actionMenuInside()) {
                                menuBack();
                                xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.025f, 0.0f, 0.5f);
                                in.togglePlay = false;
                                interacted = true;
                            }
                        }

                        if (in.select || in.togglePlay) {
                            // The trigger answers with the row under the beam, A with the highlighted row.
                            int chosen = (hov >= 0 && (in.select || laserFocus_.laserOwns())) ? hov : actionMenu_.selectedOption;
                            if (pickerBar && chosen == hov) {
                                // "More above / below": one option further (the list scrolls with it).
                                stepListSelection(hov == VulkanRenderer::kPickerScrollUp ? -1 : 1, false);
                                xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
                                chosen = -1;
                            }
                            if (actionMenu_.page == menupage::Arrange && chosen >= 100) {
                                // Swap arrow between two screens in the preview.
                                const int sa = (chosen - 100) / 3;
                                const int sb = (chosen - 100) % 3;
                                std::vector<int>& o = arrangeDraft_.order;
                                auto ia = std::find(o.begin(), o.end(), sa);
                                auto ib = std::find(o.begin(), o.end(), sb);
                                if (ia != o.end() && ib != o.end()) {
                                    std::iter_swap(ia, ib);
                                    refreshArrangeMenu();
                                    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.020f, 0.0f, 0.45f);
                                }
                                actionMenu_.selectedOption = chosen;  // (stays on the arrow: A again swaps back)
                                chosen = -1;
                            }
                            if (chosen >= 0 && chosen < static_cast<int>(actionMenu_.options.size())) {
                                const std::string opt = actionMenu_.options[chosen];
                                if (actionMenu_.page == menupage::Main) {
                                    const bool pickMenu = picking();  // Options while choosing a folder (openPickMenu)
                                    if (opt == "Play" || opt == "Open" || opt == "Install Plugin") {
                                        // What A does on the card, for the entry the menu was opened for.
                                        actionMenu_.visible = false;
                                        if (!fe || fe->path != pendingActionPath_) {
                                            showNotice("The folder changed meanwhile: choose it again", true);
                                        } else {
                                            laserFocus_.hold();
                                            activateBrowserFocus();
                                        }
                                    } else if (opt == "Play Folder") {
                                        actionMenu_.visible = false;
                                        if (!fe || fe->path != pendingActionPath_) {
                                            showNotice("The folder changed meanwhile: choose it again", true);
                                        } else if (fe->isDir) {
                                            playFolderCard(fe->path);  // (the folder's own contents, read on a worker)
                                        } else {
                                            playFolder(fe->path);
                                        }
                                    } else if (opt == "Add to Playlists" || opt == "Remove from Playlists") {
                                        actionMenu_.visible = false;
                                        if (!fe || fe->path != pendingActionPath_) {
                                            showNotice("The list changed meanwhile: choose the playlist again", true);
                                        } else {
                                            const auto action = opt == "Add to Playlists" ? PlaylistLibraryAction::AddLink
                                                                                         : PlaylistLibraryAction::RemoveLink;
                                            changePlaylistLibrary(action, fe->path);
                                        }
                                    } else if (opt == "Add to Playlist" || opt == "Play Next" || opt == "Add to Queue") {
                                        actionMenu_.visible = false;
                                        if (!fe || fe->path != pendingActionPath_) {
                                            showNotice("The folder changed meanwhile: choose it again", true);
                                        } else if (fe->isDir) {
                                            const auto purpose = opt == "Add to Playlist" ? FolderPlayJob::Purpose::AddToPlaylist
                                                               : opt == "Play Next" ? FolderPlayJob::Purpose::PlayNext
                                                                                    : FolderPlayJob::Purpose::AddToQueue;
                                            playFolderCard(fe->path, purpose, musicQueueTargetSlot());
                                        } else if (isAudioFile(fe->label)) {
                                            if (opt == "Add to Playlist") {
                                                openPlaylistPicker({fe->path});
                                            } else if (const int qs = musicQueueTargetSlot(); qs >= 0) {
                                                // (The side panel's queue refuses vault tracks.)
                                                addTracksToMusicQueue(qs, {fe->path}, opt == "Play Next", false);
                                            }
                                        }
                                    } else if (opt == "Add to Music Library" || opt == "Remove from Music Library") {
                                        actionMenu_.visible = false;
                                        if (!fe || fe->path != pendingActionPath_) {
                                            showNotice("The folder changed meanwhile: choose it again", true);
                                        } else if (opt == "Add to Music Library") {
                                            addMusicFolder(fe->path);
                                        } else {
                                            removeMusicFolder(fe->path);
                                        }
                                    } else if (pickMenu && (opt == "Move here" || opt == "Copy here" || opt == "Use this folder")) {
                                        actionMenu_.visible = false;
                                        confirmPick();  // (refused: the reason as a notice, the pick goes on)
                                    } else if (pickMenu && (opt == "Stop Moving" || opt == "Stop Copying" ||
                                                            opt == "Stop Choosing" || opt == "Keep the Old Folder")) {
                                        actionMenu_.visible = false;
                                        cancelPick();
                                    } else if (opt == "New Folder") {
                                        actionMenu_.visible = false;
                                        openNewFolderKeyboard(in);
                                    } else if (opt.rfind("Sort: ", 0) == 0) {
                                        // Steps through all six orders (each one and its reverse: buttons alone
                                        // must reach every one); the menu stays open to show the new one.
                                        // The choice counts for the folder shown only.
                                        const int s = ((browser_.sortMode() % 3) * 2 +
                                                       (browser_.sortReversed() ? 1 : 0) + 1) % 6;
                                        browser_.setSortMode(s / 2, s % 2 == 1);
                                        renderer_.setBrowserFirst(0);
                                        actionMenu_.options[static_cast<std::size_t>(chosen)] =
                                            std::string("Sort: ") + kBrowserSortNames[s];
                                        actionMenu_.selectedOption = chosen;
                                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.025f, 0.0f, 0.5f);
                                    } else if (opt.rfind("View: ", 0) == 0) {
                                        static const char* const kViewNames[3] = {"Large", "Grid", "List"};
                                        const int mode = (browser_.viewMode() + 1) % 3;
                                        browser_.setViewMode(mode);
                                        renderer_.setBrowserViewMode(static_cast<VulkanRenderer::BrowserViewMode>(mode));
                                        renderer_.scrollBrowser(0);
                                        actionMenu_.options[static_cast<std::size_t>(chosen)] = std::string("View: ") + kViewNames[mode];
                                        actionMenu_.selectedOption = chosen;
                                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.025f, 0.0f, 0.5f);
                                    } else if (opt == "Bookmark This Folder" || opt == "Remove Folder Bookmark") {
                                        // A file's menu: the folder it is in (never the file's own name as the label).
                                        const std::string cur = browser_.currentPath();
                                        if (opt == "Remove Folder Bookmark") browser_.removeBookmark(cur);
                                        else browser_.addBookmark(cur);
                                        renderer_.setBrowserBookmarked(browser_.isBookmarked(cur));
                                        xr_.triggerHaptic(0, 0.050f, 0.0f, 0.7f);
                                        xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
                                        actionMenu_.visible = false;
                                    } else if (opt == "Download" || opt == "Download Folder") {
                                        actionMenu_.visible = false;
                                        downloadFocusedEntry();
                                    } else if (opt == "Open Share" || opt == "Open Bookmark") {
                                        std::string playPath;
                                        actionMenu_.visible = false;  // before: the picker may reopen it
                                        if (browser_.activate(playPath) == Browser::Result::Play && !playPath.empty()) {
                                            playFromBrowser(playPath);
                                        }
                                    } else if (opt == "Edit Network Share") {
                                        if (fe) {
                                            pushMenuParent(menupage::ShareEditor);  // B / Cancel come back here
                                            openSmbModal(false, fe->path);
                                        }
                                    } else if (opt == "Delete Network Share") {
                                        // A saved share and its login: never on a single click.
                                        if (fe && fe->path == pendingActionPath_) {
                                            pushMenuParent(menupage::Confirm);  // Cancel comes back to this menu
                                            confirmShareDelete_ = true;
                                            confirmEditorDelete_ = false;
                                            actionMenu_.page = menupage::Confirm;
                                            actionMenu_.title = "Delete Network Share?";
                                            actionMenu_.subtitle = "Deletes the saved share \"" + fe->label + "\" and its login.";
                                            actionMenu_.options.clear();
                                            actionMenu_.options.push_back("Yes, Delete");
                                            actionMenu_.options.push_back("Cancel");
                                            actionMenu_.selectedOption = 1;
                                        } else {
                                            actionMenu_.visible = false;
                                        }
                                    } else if (opt == "Go to Bookmarks" || opt == "Go to Quick Path") {
                                        browser_.openBookmarks();
                                        actionMenu_.visible = false;
                                    } else if (opt == "Add to Bookmarks" || opt == "Add Folder to Bookmarks" ||
                                               opt == "Set as Quick Path" || opt == "Set Folder as Quick Path") {
                                        const std::string targetPath = (fe && fe->isDir) ? fe->path : browser_.currentPath();
                                        // A file's label would name the FOLDER bookmark after the file (in the
                                        // vault: its real name, written to the plain bookmarks file).
                                        browser_.addBookmark(targetPath, (fe && fe->isDir) ? fe->label : "");
                                        xr_.triggerHaptic(0, 0.060f, 0.0f, 0.8f);
                                        xr_.triggerHaptic(1, 0.060f, 0.0f, 0.8f);
                                        actionMenu_.visible = false;
                                    } else if (opt == "Remove Bookmark" || opt == "Remove from Bookmarks") {
                                        const std::string targetPath = (fe && !fe->isBack) ? fe->path : browser_.currentPath();
                                        browser_.removeBookmark(targetPath);
                                        xr_.triggerHaptic(0, 0.050f, 0.0f, 0.7f);
                                        xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
                                        actionMenu_.visible = false;
                                    } else if (opt == "Move to Vault") {
                                        actionMenu_.visible = false;
                                        if (fe && fe->path != pendingActionPath_) {
                                            showNotice("The folder changed meanwhile: nothing was moved", true);
                                        } else if (fe && browser_.isFileActionTarget(*fe)) {
                                            startPick(PickState::Kind::Move, *fe);  // checks playing files, collects sidecars
                                            if (picking()) {
                                                FileOps::Request r;
                                                r.mode = FileOps::Mode::Move;
                                                r.sources.push_back(pick_.srcPath);
                                                for (const std::string& s : pick_.sidecars) r.sources.push_back(s);
                                                r.destDir = VaultManager::instance().vaultDir();
                                                r.label = pick_.srcLabel;
                                                const std::string why = FileOps::checkTarget(r.mode, r.sources[0], pick_.srcIsDir, r.destDir);
                                                pick_ = {};
                                                if (why.empty()) {
                                                    FileOps::instance().queue(r);
                                                    xr_.triggerHaptic(0, 0.050f, 0.0f, 0.7f);
                                                    xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
                                                } else {
                                                    showNotice(why, true);
                                                }
                                            }
                                        }
                                    } else if (opt == "3D / VR Format" || opt == "Change 3D / VR Format") {
                                        pushMenuParent(menupage::Format);  // B / Close come back to this menu
                                        openFormatMenuFor(pendingActionPath_, fe ? fe->label : "");
                                    } else if (opt == "Move" || opt == "Copy") {
                                        actionMenu_.visible = false;
                                        if (fe && fe->path != pendingActionPath_) {
                                            showNotice("The folder changed meanwhile: choose it again", true);
                                        } else if (fe && browser_.isFileActionTarget(*fe)) {
                                            startPick(opt == "Move" ? PickState::Kind::Move : PickState::Kind::Copy, *fe);
                                            if (picking()) xr_.triggerHaptic(1, 0.040f, 0.0f, 0.6f);
                                        }
                                    } else if (opt == "Rename" && browser_.onPlaylists()) {
                                        actionMenu_.visible = false;
                                        if (fe && fe->path == pendingActionPath_ && fe->isVideo && !fe->playlistLink) {
                                            openKeyboard("Rename Playlist", std::filesystem::path(fe->path).stem().string(),
                                                         false, in, [this, path = fe->path](const std::string& name) {
                                                changePlaylistLibrary(PlaylistLibraryAction::RenameFile, path, name);
                                            });
                                            textEntry_.enterLabel = "Rename";
                                        }
                                    } else if (opt == "Rename") {
                                        actionMenu_.visible = false;
                                        if (fe && browser_.isFileActionTarget(*fe)) {
                                            pendingActionPath_ = fe->path;
                                            std::string curName = fe->label;
                                            while (!curName.empty() && (curName.back() == '/' || curName.back() == '\\')) {
                                                curName.pop_back();
                                            }
                                            const bool isDir = fe->isDir;
                                            openKeyboard(
                                                isDir ? "Rename Folder" : "Rename File",
                                                curName,
                                                false,
                                                in,
                                                [this](const std::string& newText) {
                                                    std::string clean = newText;
                                                    while (!clean.empty() && (std::isspace(static_cast<unsigned char>(clean.front())) || clean.front() == '/' || clean.front() == '\\')) {
                                                        clean.erase(clean.begin());
                                                    }
                                                    while (!clean.empty() && (std::isspace(static_cast<unsigned char>(clean.back())) || clean.back() == '/' || clean.back() == '\\')) {
                                                        clean.pop_back();
                                                    }
                                                    const Browser::Entry* still = browser_.focused();
                                                    if (!still || still->path != pendingActionPath_) {
                                                        // The list changed while typing: never rename another file.
                                                        showNotice("The folder changed meanwhile: nothing was renamed", true);
                                                    } else if (!clean.empty()) {
                                                        if (browser_.renameFocused(clean)) {
                                                            xr_.triggerHaptic(0, 0.050f, 0.0f, 0.7f);
                                                            xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
                                                        }
                                                    }
                                                });
                                            textEntry_.enterLabel = "Rename";  // the key says what it does
                                        }
                                    } else if (opt == "Delete" && browser_.onPlaylists()) {
                                        if (!fe || fe->path != pendingActionPath_ || !fe->isVideo || fe->playlistLink) {
                                            actionMenu_.visible = false;
                                            showNotice("The list changed meanwhile: choose the playlist again", true);
                                        } else {
                                            askConfirm("Delete Playlist?", "\"" + fe->label + "\" is deleted permanently.",
                                                       "Yes, Delete", [this, path = fe->path] {
                                                changePlaylistLibrary(PlaylistLibraryAction::DeleteFile, path);
                                            });
                                        }
                                    } else if (opt == "Delete" && browser_.onNetwork()) {
                                        // A file / folder on a network share: the same question; the
                                        // answer deletes it in the background (deleteNetworkEntry).
                                        if (!fe || fe->path != pendingActionPath_ || !browser_.isRemoteDeleteTarget(*fe)) {
                                            actionMenu_.visible = false;
                                            showNotice("The folder changed meanwhile: nothing was deleted", true);
                                        } else if (browser_.remoteDeleteActive()) {
                                            actionMenu_.visible = false;  // (asked before the question, not after)
                                            showNotice("Wait until the other delete has finished", true);
                                        } else if (Browser::needsDeleteCheck(*fe)) {
                                            // An SMB folder: walked for server-side links first (in the
                                            // background); the question then says what was found.
                                            std::string why;
                                            if (!browser_.startDeleteCheck(*fe, why)) {
                                                actionMenu_.visible = false;
                                                showNotice(why, true);
                                            } else {
                                                const std::string delPath = fe->path;
                                                askConfirm("Delete Folder?", "Checking the folder...", "Yes, Delete",
                                                           [this, delPath] { deleteNetworkEntry(delPath); });
                                                confirmNetDelete_ = true;
                                                netDeleteLabel_ = fe->label;
                                            }
                                        } else {
                                            const std::string delPath = fe->path;
                                            askConfirm(fe->isDir ? "Delete Folder?" : "Delete File?",
                                                       networkDeleteQuestion(fe->label, fe->isDir, false, nullptr),
                                                       "Yes, Delete", [this, delPath] { deleteNetworkEntry(delPath); });
                                        }
                                    } else if (opt == "Delete") {
                                        pushMenuParent(menupage::Confirm);  // Cancel comes back to this menu
                                        confirmShareDelete_ = false;
                                        confirmEditorDelete_ = false;
                                        pendingActionPath_ = fe ? fe->path : std::string();
                                        actionMenu_.page = menupage::Confirm;
                                        actionMenu_.title = (fe && fe->isDir) ? "Delete Folder?" : "Delete File?";
                                        actionMenu_.subtitle = "\"" + (fe ? fe->label : "") + "\"" +
                                                               ((fe && fe->isDir) ? " and everything in it are deleted permanently."
                                                                                  : " is deleted permanently.");
                                        actionMenu_.options.clear();
                                        actionMenu_.options.push_back("Yes, Delete");
                                        actionMenu_.options.push_back("Cancel");
                                        actionMenu_.selectedOption = 1; // Default to Cancel for safety
                                    } else if (opt == "Cancel") {
                                        actionMenu_.visible = false;
                                    }
                                } else if (actionMenu_.page == menupage::FolderPlay) {
                                    // Play Folder on a folder that has pictures & clips AND videos: which
                                    // group to play (docs/PICTURE_VIEWER.md 10.1). Nothing to cancel back
                                    // to: the browser's Options were closed before the listing ran.
                                    actionMenu_.visible = false;
                                    const std::string dir = folderPlayDir_;
                                    FolderPlayGroups groups;
                                    groups.pictures = std::move(folderPlayPictures_);
                                    groups.videos = std::move(folderPlayVideos_);
                                    groups.videoVr = std::move(folderPlayVideoVr_);
                                    folderPlayDir_.clear();
                                    folderPlayPictures_.clear();
                                    folderPlayVideos_.clear();
                                    folderPlayVideoVr_.clear();
                                    groups.audio = std::move(folderPlayAudio_);
                                    folderPlayAudio_.clear();
                                    // (From the first: a folder asked about has no start.)
                                    if (opt.rfind("Play Pictures", 0) == 0) {
                                        if (!groups.pictures.empty()) startFolderPictures(groups.pictures.front(), groups.pictures);
                                    } else if (opt == "Play Videos" || opt == "Play All Videos") {
                                        startFolderVideos(groups.videos);
                                    } else if (opt == "Only Flat Videos" || opt == "Only VR Videos") {
                                        startFolderVideos(folderPlayVideosFor(groups, opt == "Only VR Videos" ? 1 : 0));
                                    } else if (opt == "Play Music") {
                                        startFolderMusic(groups.audio);
                                    }
                                    (void)dir;
                                } else if (actionMenu_.page == menupage::SettingPicker) {
                                    // The pick: applied by the settings input block like a click on that option.
                                    actionMenu_.visible = false;
                                    settingsPickedAct_ = settings_.pickOption(settingPickerRowAction_, chosen);
                                    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.020f, 0.0f, 0.4f);
                                    in.select = in.togglePlay = false;
                                    interacted = true;
                                } else if (actionMenu_.page == menupage::PlaylistPicker) {
                                    choosePlaylistPicker(chosen, in);
                                } else if (actionMenu_.page == menupage::PlaylistSaveFailed) {
                                    choosePlaylistSaveFallback(chosen == 0, in);
                                } else if (actionMenu_.page == menupage::VrQuestion) {
                                    // 180/360 with other screens open.
                                    actionMenu_.visible = false;
                                    if (opt != "Play") clearPendingPlayFolder();  // (no playlist waits for it)
                                    if (opt == "Play") {
                                        for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                                            if (!yieldMusicScreen(i) && screens_[i].open) closeMedia(i);
                                        }
#ifdef PIXELVR_HAVE_MEDIA
                                        loadMedia(pendingPlayPath_, 0);
                                        if (lastLoadFailed_) clearPendingPlayFolder();
#endif
#ifdef PIXELVR_HAVE_FREETYPE
                                        if (!lastLoadFailed_) browser_.setOpen(false);
#endif
                                    }
                                } else if (actionMenu_.page == menupage::Chromium) {
                                    // Chromium install dialog.
                                    if (opt == "Open YouTube" || opt == "Open browser") {
                                        actionMenu_.visible = false;
                                        openWebScreen(installWebUrl_, installWebKiosk_);
                                    } else if (opt == "Install Chromium" || opt == "Try again") {
                                        chromiumInstaller_.reset();
                                        chromiumInstaller_.start();
                                        showChromiumDialog();
                                    } else if (opt == "Cancel install") {
                                        chromiumInstaller_.cancel();
                                        chromiumInstaller_.reset();
                                        installWebSlot_ = -1;
                                        actionMenu_.visible = false;
                                    } else {  // Cancel / Close / Hide (the install keeps going)
                                        if (chromiumInstaller_.state() != ChromiumInstaller::State::Running) {
                                            chromiumInstaller_.reset();
                                            installWebSlot_ = -1;
                                        }
                                        actionMenu_.visible = false;
                                    }
                                } else if (actionMenu_.page == menupage::Tracks) {
                                    // Tracks: pick one; the file reloads at the same position.
                                    actionMenu_.visible = false;
#ifdef PIXELVR_HAVE_MEDIA
                                    if (chosen < static_cast<int>(trackRows_.size()) && cur().open) {
                                        const TrackRow tr = trackRows_[static_cast<std::size_t>(chosen)];
                                        if (tr.openFormat) {
                                            openFormatMenu();
                                        } else if (tr.unusable) {
                                            renderer_.setScreenTitle(selectedScreen_, "This subtitle format can't be shown", 5.0f);
                                        } else if (tr.subtitle) {  // at once, no reload
                                            cur().engine.setSubtitleStream(tr.index);
                                            cur().subtitleChoice = cur().engine.subtitleStream();
                                            cur().subtitleLogged = false;
                                            // Picked by hand: this wins over the preferred-subtitles setting, and
                                            // is kept for this file (also "off"). Never for vault files or a
                                            // Plex / Jellyfin play.
                                            cur().subtitleAuto = false;
                                            if (!cur().webSuspended && !cur().path.empty() &&
                                                !VaultManager::isPrivatePath(cur().path)) {
                                                playbackMemory_.setSubtitle(cur().path, cur().subtitleChoice,
                                                                            cur().fingerprint);
                                                playbackMemory_.save();
                                            }
                                            cur().subWantedServerId = -1;  // the viewer's own choice stands
                                            cur().subWantedIndex = -1;
                                            PIXELVR_LOG_INFO("Subtitles: screen %d %s (track %d)", selectedScreen_ + 1,
                                                             cur().subtitleChoice < 0 ? "off" : "on", cur().subtitleChoice);
                                            // Lines already on screen at this moment come with a tiny seek.
                                            if (cur().subtitleChoice >= 0 && cur().subtitleChoice < MediaEngine::kExternalSubtitleBase) {
                                                cur().engine.seek(cur().engine.position());
                                            }
                                        } else if (tr.audio) {
                                            settings_.setSelectedAudioStream(tr.index);
                                            if (tr.index != cur().engine.currentAudioStream()) switchTracks(false);
                                        } else {
                                            settings_.setSelectedVideoStream(tr.index);
                                            if (tr.index != cur().engine.currentVideoStream()) switchTracks(false);
                                        }
                                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.5f);
                                    }
#endif
                                } else if (actionMenu_.page == menupage::Format) {
                                    chooseFormatRow(opt);
                                } else if (actionMenu_.page == menupage::Arrange) {
                                    // 0..P-1 = presets, then Snap, Style, Apply, Cancel.
                                    const int presetCount = static_cast<int>(arrangePresets_.size());
                                    const int id = chosen - presetCount;
                                    if (chosen < presetCount) {
                                        selectArrangePreset(arrangePresets_[static_cast<std::size_t>(chosen)]);
                                        refreshArrangeMenu();
                                    } else if (id == 0) {
                                        arrangeDraft_.snap = !arrangeDraft_.snap;
                                        refreshArrangeMenu();
                                    } else if (id == 1) {
                                        arrangeDraft_.flat = !arrangeDraft_.flat;
                                        refreshArrangeMenu();
                                    } else if (id == 2) {
                                        if (presetCount > 0) {
                                            applyArrangement(arrangeDraft_);
                                            if (arrangeDraft_.order.size() == 3) {  // what a third screen joins next time
                                                if (arrangeDraft_.preset == ArrangePreset::SideBySide) rowOfThreeChosen_ = true;
                                                else if (arrangeDraft_.preset == ArrangePreset::TwoBelowOneAbove) rowOfThreeChosen_ = false;
                                            }
                                            xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.030f, 0.0f, 0.5f);
                                        }
                                        actionMenu_.visible = false;
                                    } else {
                                        actionMenu_.visible = false;
                                    }
                                } else if (actionMenu_.page == menupage::ScreenPicker) {
                                    // Screen picker: 0..2 = screen slot tile, 3 = Cancel.
                                    if (chosen < VulkanRenderer::kMaxVideoSlots) {
                                        const bool occupied = slotActive(chosen);
                                        if (!occupied && !decoderBudgetAllows(pendingPlayPath_)) {
                                            actionMenu_.subtitle = "Not enough decoder capacity - close a screen first";
                                        } else {
                                            if (pendingPlayPath_ == kWebPath) {
                                                loadWeb(chosen, pendingWebUrl_, pendingWebKiosk_, pendingWebIncognito_);
                                            } else if (pendingPictureFolder_ && pendingPlayPath_ == pendingPicturePath_) {
                                                // Play Folder's pictures & clips: the slideshow, playing, on the
                                                // chosen screen (with the folder's list when it was read already).
                                                const std::vector<std::string> list = std::move(pendingPictureList_);
                                                pendingPictureFolder_ = false;
                                                pendingPictureList_.clear();
                                                openPicture(pendingPlayPath_, chosen, /*startPlaying=*/true,
                                                            list.empty() ? nullptr : &list);
                                            } else {
#ifdef PIXELVR_HAVE_MEDIA
                                                loadMedia(pendingPlayPath_, chosen);
#endif
                                            }
                                            actionMenu_.visible = false;
                                            if (!lastLoadFailed_) browser_.setOpen(false);
                                        }
                                    } else {
                                        // Cancel: no screen chosen, so a "Play Folder" it was for is
                                        // abandoned (opening that file alone later must not resume it).
                                        clearPendingPlayFolder();
                                        actionMenu_.visible = false;
                                    }
                                } else if (actionMenu_.page == menupage::DownloadJob) {
                                    chooseDownloadMenu(opt, in);  // a download's Options (Downloads tab)
                                } else if (actionMenu_.page == menupage::Library) {
                                    chooseLibraryMenu(opt, in);
                                } else if (actionMenu_.page == menupage::Choice) {
                                    // A question with three or more answers: the row picked is the answer.
                                    if (choiceShownSerial_ == inputFrameSerial_) {
                                        // Shown earlier in this very frame loop iteration: the press this
                                        // frame still delivers must not answer it unseen (swallowed).
                                        in.select = in.togglePlay = false;
                                    } else {
                                        std::function<void(int)> picked = std::move(choicePicked_);
                                        choicePicked_ = nullptr;
                                        const int answer = chosen;
                                        if (!restoreMenuParent(menupage::Choice)) actionMenu_.visible = false;
                                        if (picked) picked(answer);
                                        in.select = in.togglePlay = false;  // the page under must not get this press
                                    }
                                }
                            }
                            interacted = true;
                        }
                    } else if (actionMenu_.page == menupage::Confirm) {
                        const int dx = navStepX(in.thumbstickX, nowT);
                        const int dy = navStep(in.thumbstickY, nowT);
                        if (dx != 0 || dy != 0) {
                            actionMenu_.selectedOption = (actionMenu_.selectedOption == 0) ? 1 : 0;
                        }
                        const int hov = renderer_.actionMenuBtnHovered();
                        // (A beam resting on "Delete" since the dialog opened does not override Cancel.)
                        if (hov >= 0 && laserFocus_.laserOwns()) actionMenu_.selectedOption = hov;
                        // The laser's click: on a button = that button; on the dialog beside the buttons =
                        // nothing; on its X or outside the dialog = Cancel. (A answers with the highlighted button.)
                        if (in.select && hov < 0 && renderer_.actionMenuInside() && !renderer_.actionMenuCloseHovered()) {
                            in.select = false;
                        }
                        const bool clickedOutside = in.select && hov < 0;  // the X, beside the dialog, or into the room

                        if ((in.select || in.togglePlay) && confirmShownSerial_ == inputFrameSerial_) {
                            // The question appeared earlier in this very frame loop iteration (a decoder
                            // gave up in updateStalls, before the input phase): the press this frame still
                            // delivers must not answer it unseen. It is swallowed, not answered.
                            in.select = in.togglePlay = false;
                        } else if (in.select || in.togglePlay) {
                            int chosen = (hov >= 0 && in.select) ? hov : (clickedOutside ? 1 : actionMenu_.selectedOption);
                            const Browser::Entry* del = browser_.focused();
                            if (chosen != 0) {
                                // Cancel (also B): back to the dialog the question was asked from, if any.
                                cancelConfirm();
                                in.select = in.togglePlay = false;  // the page under the dialog must not get this press
                            } else if (confirmNetDelete_ && browser_.deleteCheckState() != 2) {
                                in.select = in.togglePlay = false;  // still checking the folder: Yes waits
                            } else if (confirmYes_) {
                                std::function<void()> yes = std::move(confirmYes_);
                                confirmYes_ = nullptr;
                                confirmNo_ = nullptr;  // (answered yes: the no callback is dropped)
                                if (!menuStack_.empty() && menuStack_.back().childPage == menupage::Confirm &&
                                    menuStack_.back().data.page == menupage::Confirm) {
                                    // A question stacked over another question (the decoder question
                                    // over an open dialog): answering it goes back to the one under
                                    // it, with that one's own answer callbacks restored.
                                    restoreMenuParent(menupage::Confirm);
                                } else {
                                    actionMenu_.visible = false;
                                    if (!menuStack_.empty() && menuStack_.back().childPage == menupage::Confirm) {
                                        menuStack_.pop_back();  // answered: not back to where it was asked
                                    }
                                }
                                if (chosen == 0) {
                                    yes();
                                    xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
                                }
                                in.select = in.togglePlay = false;  // the page under the dialog must not get this press
                            } else if (confirmFolderDl_) {
                                confirmFolderDl_ = false;
                                if (chosen == 0 && !folderDlPath_.empty()) {
                                    browser_.startDownload(folderDlPath_, pendingDlName_, true);
                                }
                                actionMenu_.visible = false;
                            } else if (confirmEditorDelete_) {
                                confirmEditorDelete_ = false;
                                if (chosen == 0) {
                                    deleteSmbModal();
                                    xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
                                } else {  // back to the editor
                                    actionMenu_.page = menupage::ShareEditor;
                                    actionMenu_.subtitle.clear();
                                    updateSmbModalMenu();
                                    actionMenu_.selectedOption = 9;
                                }
                            } else if (confirmShareDelete_) {
                                confirmShareDelete_ = false;
                                if (chosen == 0 && del && del->path == pendingActionPath_) {
                                    deleteShareEntry(del->path);
                                    browser_.openNetwork();
                                    xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
                                }
                                actionMenu_.visible = false;
                            } else if (chosen == 0 && (!del || del->path != pendingActionPath_ || !browser_.isFileActionTarget(*del))) {
                                showNotice("The folder changed meanwhile: nothing was deleted", true);
                                actionMenu_.visible = false;
                            } else if (chosen == 0) {
                                std::string delName;
                                const std::string delPath = del->path;
                                if (browser_.deleteFocused(delName)) {
                                    musicForget({delPath}, false);
                                    xr_.triggerHaptic(0, 0.050f, 0.0f, 0.7f);
                                    xr_.triggerHaptic(1, 0.050f, 0.0f, 0.7f);
                                }
                                actionMenu_.visible = false;
                            } else {
                                actionMenu_.visible = false;
                            }
                            interacted = true;
                        }
                    } else if (actionMenu_.page == menupage::ShareLogin) {
                        // Sign-in dialog: Up / Down from row to row, Left / Right on the switch (off / on)
                        // and between Sign In and Cancel.
                        const int dy = navStep(in.thumbstickY, nowT);
                        const bool freshY = navLastFresh_;
                        const int dx = navStepX(in.thumbstickX, nowT);
                        if (dx != 0 || dy != 0) navigateShareLogin(dx, dy, freshY);
                        const int hov = renderer_.actionMenuBtnHovered();
                        if (hov >= 0 && laserFocus_.laserOwns()) actionMenu_.selectedOption = hov;
                        // A click beside the fields does nothing (it holds what was typed).
                        if (in.select && hov < 0) in.select = false;
                        if (in.select || in.togglePlay) {
                            const int chosen =
                                (hov >= 0 && (in.select || laserFocus_.laserOwns())) ? hov : actionMenu_.selectedOption;
                            if (chosen >= 0) {
                                xr_.triggerHaptic(0, 0.025f, 0.0f, 0.5f);
                                xr_.triggerHaptic(1, 0.025f, 0.0f, 0.5f);
                            }
                            if (chosen == 4) {
                                closeShareLogin(true);
                            } else if (!shareLogin_.busy) {  // (while signing in only Cancel acts)
                                if (chosen == 0 || chosen == 1) {
                                    openShareLoginField(chosen, chosen == 0);  // the user name's Enter goes on to the password
                                } else if (chosen == 2) {
                                    shareLogin_.savePass = !shareLogin_.savePass;
                                    updateShareLoginMenu();
                                } else if (chosen == 3) {
                                    submitShareLogin();
                                }
                            }
                            interacted = true;
                        }
                    } else if (actionMenu_.page == menupage::ShareEditor) {
                        // Network share form. The stick / D-pad walk it as it is drawn: Up / Down from row
                        // to row, Left / Right inside a row (on Type and Sign in they change the choice).
                        const int dy = navStep(in.thumbstickY, nowT);
                        const bool freshY = navLastFresh_;
                        const int dx = navStepX(in.thumbstickX, nowT);
                        if (dx != 0 || dy != 0) navigateShareEditor(dx, dy, freshY);
                        const int hov = renderer_.actionMenuBtnHovered();
                        if (hov >= 0 && laserFocus_.laserOwns()) actionMenu_.selectedOption = hov;
                        // A click that misses every field does nothing, also beside the form (it holds what
                        // was typed); A edits the highlighted field.
                        if (in.select && hov < 0) in.select = false;

                        if (in.select || in.togglePlay) {
                            int chosen = (hov >= 0 && (in.select || laserFocus_.laserOwns())) ? hov : actionMenu_.selectedOption;
                            // The segment under the laser picks that choice only on the row the press acts
                            // on, and only while the laser acts (else A steps the focused row's choice).
                            const int laserSeg = (hov == chosen && (in.select || laserFocus_.laserOwns()))
                                                     ? renderer_.actionMenuKeyHovered() : -1;
                            if (chosen >= 0) {
                                xr_.triggerHaptic(0, 0.025f, 0.0f, 0.5f);
                                xr_.triggerHaptic(1, 0.025f, 0.0f, 0.5f);

                                if (chosen == 0 || chosen == 1 || chosen == 5 || chosen == 6 ||
                                    ((chosen == 3 || chosen == 4) && !smbModal_.anon)) {
                                    // Its keyboard; Enter goes on to the next field (server, share,
                                    // username, password, nickname).
                                    openSmbField(chosen, true);
                                } else if (chosen == 2) {
                                    // Pointing at a segment picks it; stick + A toggles.
                                    const int seg = laserSeg;
                                    smbModal_.anon = (seg >= 0) ? (seg == 0) : !smbModal_.anon;
                                    updateSmbModalMenu();
                                } else if (chosen == 11 && !smbModal_.anon) {
                                    // Save password: on / off (off = asked when the share opens)
                                    smbModal_.savePass = !smbModal_.savePass;
                                    updateSmbModalMenu();
                                } else if (chosen == 12 && VaultManager::instance().isUnlocked()) {
                                    // Vault share: on / off (on = only listed while the vault is unlocked)
                                    smbModal_.vault = !smbModal_.vault;
                                    if (actionMenu_.errorField == 12) {
                                        actionMenu_.error.clear();
                                        actionMenu_.errorField = -1;
                                    }
                                    updateSmbModalMenu();
                                } else if (chosen == 7) {
                                    // Save SMB Share
                                    saveSmbModal();
                                } else if (chosen == 8) {
                                    // Cancel (footer button or header X): asks first when something was changed
                                    closeShareEditor(true);
                                } else if (chosen == 9 && !smbModal_.isNew) {
                                    // The same question as "Delete Network Share" in the file menu;
                                    // Cancel comes back to the editor as it was.
                                    confirmEditorDelete_ = true;
                                    confirmShareDelete_ = false;
                                    actionMenu_.page = menupage::Confirm;
                                    actionMenu_.title = "Delete Network Share?";
                                    actionMenu_.subtitle = "Deletes the saved share \"" + smbModal_.host +
                                                           (smbModal_.share.empty() ? "" : "/" + smbModal_.share) + "\" and its login.";
                                    actionMenu_.options.clear();
                                    actionMenu_.options.push_back("Yes, Delete");
                                    actionMenu_.options.push_back("Cancel");
                                    actionMenu_.selectedOption = 1;
                                } else if (chosen == 10) {
                                    static const char* const kProtocols[4] = {"smb", "sftp", "dav", "davs"};
                                    const int seg = laserSeg;
                                    int cur = 0;
                                    for (int k = 0; k < 4; ++k) {
                                        if (smbModal_.protocol == kProtocols[k]) cur = k;
                                    }
                                    const std::string next = kProtocols[seg >= 0 ? seg : (cur + 1) % 4];
                                    if (next != smbModal_.protocol) {
                                        smbModal_.protocol = next;
                                        smbModal_.port.clear();
                                    }
                                    updateSmbModalMenu();
                                }
                            }
                            interacted = true;
                        }
                    }
                }
            } else if (actionBtnPressed && dlWin) {
                openDownloadMenu();  // the focused download's Options
                interacted = true;
            } else if (musicTabShown()) {
                if (actionBtnPressed) {
                    const int item = hubNavZone_ == VulkanRenderer::kNavContent ? musicLibraryView_.subjectItem() : -1;
                    openLibraryMenu(item >= 0 ? librarySubjectOfItem(item) : librarySubjectOfPage());
                    interacted = true;
                } else {
                    updateMusicLibraryNav(in, nowT, sbHover, laserActs, interacted);
                }
            } else if (actionBtnPressed && browser_.isOpen() && !downloadsWindow_ &&
                       !settings_.isOpen()) {
                // While choosing a folder Y is still Options: its menu confirms (first row), makes a
                // folder or stops; nothing is thrown away by Y alone.
                if (picking()) openPickMenu();
                else openActionMenu();
                interacted = true;
            } else if (browser_.isOpen() && !browser_.isScanning() && !downloadsWindow_ &&
                       !settings_.isOpen()) {
                // Stick / D-pad: rows keep their column; see moveBrowserFocus. Past the first column /
                // the top row (a fresh press) the focus goes on to the rail / header.
                const int dy = navStep(in.thumbstickY, nowT);
                const int dx = navStepX(in.thumbstickX, nowT);
                if (dy != 0 || dx != 0) {
                    if (const int edge = moveBrowserFocus(dx, dy, nowT, navLastFresh_); edge != kNavEdgeNone) {
                        hubNavLeaveContent(edge);
                    }
                }

                // The scrollbar: a click or a drag moves the list (and the focus with it, so it stays on screen).
                if (in.select && renderer_.browserScrollbarHovered() && sbHover < 0) {
                    browserScrollDrag_ = true;
                    in.select = false;
                    in.togglePlay = false;
                    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
                }
                if (browserScrollDrag_ && !in.selectHeld) browserScrollDrag_ = false;
                if (float frac = 0.0f; browserScrollDrag_ && renderer_.browserScrollbarPointer(frac)) {
                    const int oldFirst = renderer_.browserFirst();
                    const int newFirst = renderer_.scrollBrowserTo(frac);
                    if (newFirst != oldFirst) {
                        const int n = static_cast<int>(browser_.entries().size());
                        browser_.setSelected(std::clamp(browser_.selected() - oldFirst + newFirst, 0, std::max(0, n - 1)));
                        browser_.setFirst(newFirst);
                    }
                    interacted = true;
                }

                // Check header pagination & action buttons (or A on the one the button focus is on)
                // (The laser's header button / path part only while the laser owns the focus: else A
                // goes to the focused card or the focused header button.)
                const int pbHover = headerPress_ >= 0 ? headerPress_ : (laserActs ? renderer_.browserPageBtnHovered() : -1);
                const int crumbHover = crumbPress_ >= 0 ? crumbPress_
                                       : ((headerPress_ >= 0 || !laserActs) ? -1 : renderer_.browserCrumbHovered());
                if ((in.togglePlay || in.select) && crumbHover >= 0 && sbHover < 0) {
                    browser_.openCrumb(crumbHover);  // jump to that level of the folder path
                    xr_.triggerHaptic(1, 0.025f, 0.0f, 0.5f);
                    interacted = true;
                } else if ((in.togglePlay || in.select) && pbHover >= 0 && sbHover < 0) {
                    constexpr int kSortSeg = 10, kViewSeg = 13;  // the header's segment ids (renderer hub layout)
                    if (pbHover == 7) {
                        confirmPick();
                    } else if (pbHover == 8) {
                        cancelPick();
                        xr_.triggerHaptic(1, 0.025f, 0.0f, 0.5f);
                    } else if (pbHover >= kViewSeg && pbHover < kViewSeg + 3) {
                        // View mode: Large (0), Grid (1), List (2), picked directly. The choice counts
                        // for the folder shown only.
                        const int mode = pbHover - kViewSeg;
                        if (mode != browser_.viewMode()) {
                            browser_.setViewMode(mode);
                            renderer_.setBrowserViewMode(static_cast<VulkanRenderer::BrowserViewMode>(mode));
                            renderer_.scrollBrowser(0);
                        }
                        xr_.triggerHaptic(1, 0.025f, 0.0f, 0.5f);
                    } else if (pbHover >= kSortSeg && pbHover < kSortSeg + 3) {
                        // Sort order: Name, Newest, Largest, picked directly. Another one starts in its
                        // usual direction; the one already picked flips (Z-A, Oldest, Smallest).
                        // (A on the focused segment comes here too.) Remembered for the folder shown.
                        const int seg = pbHover - kSortSeg;
                        if (seg != browser_.sortMode()) browser_.setSortMode(seg, false);
                        else browser_.setSortMode(seg, !browser_.sortReversed());
                        renderer_.setBrowserFirst(0);
                        renderer_.scrollBrowser(0);
                        xr_.triggerHaptic(1, 0.025f, 0.0f, 0.5f);
                    } else if (pbHover == 6) {
                        openNewFolderKeyboard(in);
                    } else if (pbHover == 3) {
                        const std::string cur = browser_.onPlaylists() ? playlistStore_.root() : browser_.currentPath();
                        if (cur != "bookmarks://") {
                            if (browser_.isBookmarked(cur)) {
                                browser_.removeBookmark(cur);
                                renderer_.setBrowserBookmarked(false);
                                xr_.triggerHaptic(1, 0.040f, 0.0f, 0.5f);
                            } else {
                                browser_.addBookmark(cur);
                                renderer_.setBrowserBookmarked(true);
                                xr_.triggerHaptic(1, 0.040f, 0.0f, 0.7f);
                            }
                        }
                    }
                    interacted = true;
                } else if (sbHover < 0 && !browserScrollDrag_) {
                    // One focus, last input wins: the card under the laser takes it only while the laser
                    // owns it (it moved, or the trigger was pulled); a stick / D-pad step keeps it.
                    const int hovered = renderer_.browserHovered();
                    if (hovered >= 0 && laserFocus_.laserOwns()) {
                        renderer_.setBrowserSelected(hovered);
                        browser_.setSelected(hovered);
                    }
                    // The trigger opens the card under the beam; A the focused card, wherever the beam is
                    // (not on a header button, the path or the rail: those took the press above).
                    const bool byTrigger = in.select && hovered >= 0 && renderer_.pointerButton() < 0;
                    // (The music strip takes no A: a beam resting on its title or seek bar is no reason to do nothing.)
                    const bool byA = in.togglePlay;
                    if (byTrigger || byA) {
                        if (byA) laserFocus_.hold();  // a folder opened by A keeps the focus it is left with
                        activateBrowserFocus();
                        interacted = true;
                    }
                }
            }
            if ((browser_.isOpen() || downloadsWindow_) && in.recenter && in.headValid) {
                recenterView(in);
            }

#endif

            if (settings_.isOpen() && !actionMenu_.visible) updateColorPicker(in);  // (also with the laser on the rail: a drag goes on)
            // (A dialog over it takes the input. A laser on the rail: the rail took its press above, the
            // stick still works the page.)
            if (settings_.isOpen() && !actionMenu_.visible) {
                // Stick / D-pad: rows, values, the section list (the Buttons pages: left / right turns the page).
                SettingsMenu::Action stepAct = SettingsMenu::Action::None;
                const bool stepped = settingsButtons(in, nowT, stepAct);
                // Header pager (< n / m >) on the Buttons pages.
                if (const int pg = renderer_.settingsPagerHovered(); pg >= 0 && (in.select || in.togglePlay) && laserActs) {
                    if (settings_.turnButtonsPage(pg == 0 ? -1 : 1, true)) {
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.025f, 0.0f, 0.5f);
                    }
                    in.select = in.togglePlay = false;
                }

                // The header path: a click on a parent page goes there.
                if (const int crumbTo = renderer_.settingsCrumbHovered(); crumbTo >= 0 && (in.select || in.togglePlay) && laserActs) {
                    if (settings_.navigateUpTo(crumbTo)) xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.025f, 0.0f, 0.5f);
                    in.select = in.togglePlay = false;
                }
                const int hovered = renderer_.settingsHovered();
                settings_.notePointer((in.select || laserFocus_.laserOwns()) ? hovered : -1);  // a resting beam does not take the section list's focus away
                // A click on a row, or the laser owning the focus on one: the focus is there, not on the
                // section list (read live: a stick step this frame gave the focus to the buttons).
                if (hovered >= 0 && (in.select || laserFocus_.laserOwns())) settings_.leaveRail();
                if (hovered >= 0 && laserFocus_.laserOwns()) {  // (a resting beam does not undo a D-pad step)
                    renderer_.setSettingsSelected(hovered);
                    settings_.setSelected(hovered);
                }
                if (in.select && renderer_.settingsHeaderButtonHovered()) {  // "Install plugins"
                    settings_.openPluginStore();
                    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
                    in.select = in.togglePlay = false;
                }
                // Shortcut list: a held trigger on a line's handle drags it; the drop point
                // follows the laser and the list (= rail) order changes on release.
                settings_.tickShortcuts();
                settings_.tickPlugins();
                const auto& setRows = settings_.rows();
                auto shortcutRowAt = [&](int r) {
                    return settings_.compactPage() && r >= 0 && r < static_cast<int>(setRows.size()) &&
                           setRows[static_cast<size_t>(r)].kind == SettingsMenu::Kind::Shortcut;
                };
                if (shortcutDragFrom_ >= 0) {
                    if (!settings_.compactPage()) {
                        shortcutDragFrom_ = shortcutDragTo_ = -1;
                    } else if (in.selectHeld) {
                        if (shortcutRowAt(hovered)) shortcutDragTo_ = hovered;
                    } else {
                        const int from = setRows[static_cast<size_t>(shortcutDragFrom_)].data;
                        const int to = shortcutRowAt(shortcutDragTo_) ? setRows[static_cast<size_t>(shortcutDragTo_)].data : from;
                        PIXELVR_LOG_INFO("Shortcuts: moved %d -> %d", from, to);
                        settings_.shortcutMove(from, to);
                        shortcutDragFrom_ = shortcutDragTo_ = -1;
                    }
                    in.select = in.togglePlay = false;  // the drag owns the trigger
                }
                renderer_.setSettingsDrag(shortcutDragFrom_, shortcutDragTo_);
                if (in.select && settings_.compactPage() && hovered >= 0 && hovered < static_cast<int>(setRows.size()) &&
                    setRows[static_cast<size_t>(hovered)].kind == SettingsMenu::Kind::PluginLine) {
                    const int idx = setRows[static_cast<size_t>(hovered)].data;
                    switch (renderer_.settingsSegmentHovered()) {
                        case 1: settings_.pluginToggle(idx); break;
                        case 4:  // the green Update button
                            if (settings_.pressPluginUpdate(idx) == SettingsMenu::Action::InstallPluginPackage) {
                                installPlugin(settings_.pluginPackageToInstall());
                            }
                            break;
                        case 3: askPluginDelete(idx); break;
                        default: settings_.pluginEdit(idx); break;  // Edit, or the name / status
                    }
                    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
                    in.select = in.togglePlay = false;
                }
                if (in.select && shortcutRowAt(hovered)) {
                    const int idx = setRows[static_cast<size_t>(hovered)].data;
                    switch (renderer_.settingsSegmentHovered()) {
                        case 0: shortcutDragFrom_ = shortcutDragTo_ = hovered; break;  // the grab handle
                        case 1: settings_.shortcutToggle(idx); break;
                        case 3: askShortcutDelete(idx); break;
                        default: settings_.shortcutEdit(idx); break;  // Edit, or the name / address
                    }
                    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
                    in.select = in.togglePlay = false;
                }
                // Trigger activates the selection made by the laser or the stick;
                // Play / OK activates the selected row, pointed at or not; Left / Right changed a value
                // (stepped): applied the same way.
                const bool listPage = settings_.compactPage();
                // The row under the laser counts for this press only while the laser owns the focus (then
                // it is also the selected row); else A acts on the row the buttons selected.
                const int laserRow = laserActs ? hovered : -1;
                // List pages draw the button selection too: A acts on it. A shortcut or plugin line opens
                // its page, like a click on its name. (A dialog page starts on its Back button, so a
                // quick second press never starts "Move vault" or "Install".)
                bool listA = false;
                if (listPage && in.togglePlay && laserRow < 0 && !settings_.railFocus()) {
                    const int s = settings_.selected();
                    const bool pluginLine = s >= 0 && s < static_cast<int>(setRows.size()) &&
                                            setRows[static_cast<size_t>(s)].kind == SettingsMenu::Kind::PluginLine;
                    if (shortcutRowAt(s) || pluginLine) {
                        const int idx = setRows[static_cast<size_t>(s)].data;
                        if (pluginLine) settings_.pluginEdit(idx);
                        else settings_.shortcutEdit(idx);
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
                        in.togglePlay = false;
                    } else {
                        listA = true;
                    }
                }
#ifdef PIXELVR_ENABLE_DEPTH3D
                if (in.options && settings_.onResettableDepth3DRow()) {
                    if (settings_.resetSelectedDepth3DRow()) {
                        const int pH = renderer_.pointerHand();
                        xr_.triggerHaptic((pH >= 0 && pH <= 1) ? pH : 1, 0.020f, 0.0f, 0.4f);
                    }
                }
#endif
                // (An option picked in the picker dialog: applied here like a click on it.)
                const SettingsMenu::Action pickedAct = std::exchange(settingsPickedAct_, SettingsMenu::Action::None);
                if (pickedAct != SettingsMenu::Action::None || stepped ||
                    (((in.select && (hovered >= 0 || std::fabs(in.thumbstickY) > 0.25f)) || in.togglePlay) &&
                     (!listPage || laserRow >= 0 || listA))) {
                    const int seg = (!stepped && laserRow >= 0) ? renderer_.settingsSegmentHovered() : -1;
                    auto act = pickedAct != SettingsMenu::Action::None ? pickedAct
                             : stepped ? stepAct : (seg >= 0) ? settings_.activateSegment(seg) : settings_.press();
                    if (act == SettingsMenu::Action::OpenSettingPicker) {
                        openSettingPicker();
                        in.select = in.togglePlay = false;
                    }
#ifdef PIXELVR_ENABLE_DEPTH3D
                        if (act == SettingsMenu::Action::ToggleDepth3D) syncDepth3DPreference();
                        if (act == SettingsMenu::Action::EnterDepth3D) {
                            refreshDepth3dModelStatus(now, true);
                        }
#endif
                        if (act == SettingsMenu::Action::PickDownloadFolder) {
                            startDownloadDirPick();
                        } else if (act == SettingsMenu::Action::StartVaultMoveLock) {
                            startVaultMove(true);
                        } else if (act == SettingsMenu::Action::StartVaultMoveUnlock) {
                            startVaultMove(false);
                        } else if (act == SettingsMenu::Action::CancelVaultMove) {
                            if (FileOps::instance().relocationPending()) {
                                FileOps::instance().cancelRelocation();
                                settings_.setVaultMoveStatus("Stopping vault move...");
                                xr_.triggerHaptic(0, 0.040f, 0.0f, 0.6f);
                                xr_.triggerHaptic(1, 0.040f, 0.0f, 0.6f);
                            }
                        } else if (act == SettingsMenu::Action::RemoveShortcut) {
                            askShortcutDelete(settings_.shortcutIdx());
                        } else if (act == SettingsMenu::Action::RemovePlugin) {
                            askPluginDelete(settings_.pluginIndex());
                        } else if (act == SettingsMenu::Action::CycleDistance) {
                            renderer_.setScreenDistance(settings_.screenDistance());
                            if (arrangementActive_) {
                                arrangement_.dist = renderer_.screenDistance();
                                applyArrangement(arrangement_);
                            }
                        } else if (act == SettingsMenu::Action::CycleCurvature) {
                            renderer_.setScreenCurvature(settings_.screenCurvature());
                            if (arrangementActive_) {
                                arrangement_.curvature = renderer_.screenCurvature();
                                applyArrangement(arrangement_);
                            }
                        }
#ifdef PIXELVR_HAVE_MEDIA
                        else if (act == SettingsMenu::Action::PickLanguage) {
                            switchTracks(true);
                        }
#endif
                        else if (act == SettingsMenu::Action::EditShortcutName || act == SettingsMenu::Action::AddShortcut) {
                            // Add opens the new entry's page and asks for its name straight away.
                            const int idx = settings_.shortcutIdx();
                            const auto& list = settings_.shortcuts();
                            const std::string cur = (act == SettingsMenu::Action::AddShortcut || idx < 0 ||
                                                     idx >= static_cast<int>(list.size()))
                                                        ? std::string()
                                                        : list[static_cast<size_t>(idx)].name;
                            openKeyboard("Shortcut name", cur, false, in,
                                         [this, idx](const std::string& t) { settings_.setShortcutName(idx, t); });
                        } else if (act == SettingsMenu::Action::EditShortcutUrl) {
                            const int idx = settings_.shortcutIdx();
                            const auto& list = settings_.shortcuts();
                            const std::string cur = (idx >= 0 && idx < static_cast<int>(list.size())) ? list[static_cast<size_t>(idx)].url
                                                                                                         : std::string();
                            openKeyboard("Shortcut address (e.g. 192.168.1.10:8096 or https://...)", cur, false, in,
                                         [this, idx](const std::string& t) { settings_.setShortcutUrl(idx, t); });
                        } else if (act == SettingsMenu::Action::ToggleRemoveBlackBars) {
                            for (int s = 0; s < VulkanRenderer::kMaxVideoSlots; ++s) applyLetterbox(s);
                        } else if (act == SettingsMenu::Action::InstallRepoPlugin) {
                            const auto entries = pluginRepo_.entries();
                            const int ei = settings_.repoEntryToInstall();
                            if (ei >= 0 && ei < static_cast<int>(entries.size())) {
                                pluginRepo_.download(entries[static_cast<size_t>(ei)]);
                                settings_.refresh();
                                settings_.showStatus("Downloading " + entries[static_cast<size_t>(ei)].name + "...");
                            }
                        } else if (act == SettingsMenu::Action::InstallPluginPackage) {
                            if (!settings_.pluginPackageToInstall().empty()) installPlugin(settings_.pluginPackageToInstall());
                        } else if (act == SettingsMenu::Action::EditPluginText) {
                            openKeyboard("Plugin setting", settings_.editingPluginText(), false, in,
                                         [this](const std::string& t) { settings_.submitPluginText(t); });
                        }
                        else if (act == SettingsMenu::Action::ToggleHoverHaptics) {
                            const int pH = renderer_.pointerHand();
                            const int activeH = (pH >= 0 && pH <= 1) ? pH : 1;
                            xr_.triggerHaptic(activeH, 0.020f, 0.0f, settings_.hoverHapticsEnabled() ? settings_.hoverHapticsStrength() : 0.2f);
                        } else if (act == SettingsMenu::Action::CycleHoverHapticsStrength) {
                            const int pH = renderer_.pointerHand();
                            const int activeH = (pH >= 0 && pH <= 1) ? pH : 1;
                            xr_.triggerHaptic(activeH, 0.025f, 0.0f, settings_.hoverHapticsStrength());
                        }
                }
                if (in.recenter && in.headValid) {
                    recenterView(in);
                }
            }

            navFeedbackEnd();  // a tick for each focus step the menu input above made (or the end tick)
            renderer_.setLaserOwnsFocus(laserFocus_.laserOwns());  // (which focus the menus draw)

            // Cinema Transport Dock is only active when the Unified Spatial Hub is closed.
            const bool barOk = !browserOpen && !settingsOpen && !downloadsWindow_ &&
                               !actionMenu_.visible && !smbModal_.active;
            // The thumbnail filmstrip above the dock: presses / stick / laser drags on it are its own
            // (before the screen drag and the dock below), and a press selects that picture / video.
            // (The sticks are sorted every frame: a push that began on the strip stays the strip's until the
            // stick is back in the middle, wherever the laser is by then.)
            const bool stripOk = barOk && !wasHudDismissed;
            const float stripStick = filmstripStick_.update(
                stripOk && !comboGate && renderer_.filmstripActive() && renderer_.pointerOnFilmstrip(),  // (gate shut: an old answer)
                scrubbing_,
                {rawIn.thumbstickLX, rawIn.thumbstickLY, rawIn.thumbstickRX, rawIn.thumbstickRY},
                {in.thumbstickLX, in.thumbstickLY, in.thumbstickRX, in.thumbstickRY, in.thumbstickX, in.thumbstickY});
            if (stripOk) filmstripInput(selectedScreen_, in, stripStick);
            // Multi-screen: point at a screen and pull the trigger to select it; the
            // dock (including its screen row) then controls that screen.
            // Single-screen mode has no lock: trigger-drag on the video moves it (not a web page or the
            // music view, which take the trigger themselves, and not 360 / 180).
            if (barOk && !wasHudDismissed && !multiScreenEnabled() && movingScreen_ < 0 && in.select &&
                renderer_.pointerScreen() == 0 &&
                renderer_.pointerButton() < 0 && !renderer_.pointerOnTimeline() && cur().open && !cur().web &&
                settings_.projectionMode() == 0
#ifdef PIXELVR_HAVE_MEDIA
                && !clipEngineOpening(cur()) && !isMusicScreen(selectedScreen_)
#endif
                ) {
                int hitSlot = -1;
                if (!renderer_.screenSkipHit(hitSlot)) {
                    grabStartSingleMoved_ = singleMoved_;
                    singleMoved_ = true;
                    singleSnap_[0] = renderer_.mainScreenScale();
                    singleSnap_[1] = renderer_.screenDistance();
                    singleSnap_[2] = renderer_.screenCurvature();
                    startGrabbingScreen(0, in);
                    in.select = false;
                    interacted = true;
                }
            }
            if (multiScreenEnabled()) singleMoved_ = false;  // multi-screen has its own lock
            if (barOk && multiScreenEnabled() && movingScreen_ < 0) {
                const int ps = renderer_.pointerScreen();
                if (ps >= 0 && renderer_.pointerButton() < 0 && !renderer_.pointerOnTimeline()) {
                    if (in.select) {
                        if (ps != selectedScreen_) selectScreen(ps);
                        if (screensUnlocked_) startGrabbingScreen(ps, in);
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.020f, 0.0f, 0.45f);
                        in.select = false;
                        interacted = true;
                    }
                }
            }
            // The music strip's seek bar (the dock's or the hub's) follows the laser while the trigger is held; the seek lands on
            // release (one seek per drag, as on the dock's timeline).
            if (stripSeeking_) {
                ScreenState& bgs = screens_[kBackgroundMusicSlot];
                const bool live = backgroundRestoreSlot_ >= 0 && bgs.open && !bgs.opening && !bgs.musicNetworkPaused;
                // (The hub opened or closed meanwhile: that bar is gone, the last place counts.)
                if (live && in.selectHeld && renderer_.musicStripAtHub() == stripSeekAtHub_) {
                    float f = 0.0f;
                    if (renderer_.musicStripSeekFracAtPointer(f)) stripSeekFrac_ = f;
                    lastControllerActivity_ = std::chrono::steady_clock::now();  // (the dock stays while dragged)
                } else {
                    if (live) {
                        const double dur = bgs.engine.duration();
                        if (dur > 0.0) bgs.engine.seek(std::clamp<double>(stripSeekFrac_, 0.0, 1.0) * dur);
                    }
                    stripSeeking_ = false;
                }
            }
            const int miniButton = renderer_.pointerButton();
            if (in.select && backgroundRestoreSlot_ >= 0 &&
                miniButton >= VulkanRenderer::kMiniPlayerPrevious && miniButton <= VulkanRenderer::kMusicStripSeek) {
                if (miniButton == VulkanRenderer::kMusicStripSeek) {
                    ScreenState& bgs = screens_[kBackgroundMusicSlot];
                    float f = 0.0f;
                    if (bgs.open && !bgs.opening && !bgs.musicNetworkPaused && bgs.engine.duration() > 0.0 &&
                        renderer_.musicStripSeekFracAtPointer(f)) {
                        stripSeeking_ = true;
                        stripSeekAtHub_ = renderer_.musicStripAtHub();
                        stripSeekFrac_ = f;
                        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
                    }
                } else if (miniButton == VulkanRenderer::kMusicStripArrow) {
                    // The strip's panel button (the dock's cover / title too): pops the music side panel out or
                    // back in, beside the dock or the hub (which stays).
                    applyMusicUiEvent(MusicUiEvent::ArrowTab);
                    updateMusicPanel();
                } else if (miniButton == VulkanRenderer::kMiniPlayerClose) {
                    stopBackgroundMusic();
                } else if (miniButton == VulkanRenderer::kMiniPlayerPlayPause) {
                    toggleBackgroundMusicPause();
                } else if (miniButton == VulkanRenderer::kMiniPlayerPrevious) {
                    musicPrevious(kBackgroundMusicSlot);
                } else if (miniButton == VulkanRenderer::kMiniPlayerNext) {
                    musicNext(kBackgroundMusicSlot);
                }
                in.select = false;
                interacted = true;
            }
            if (barOk && renderer_.controlBarVisible() && !wasHudDismissed) {
                // Point-and-click the media control bar with the trigger.
                const int btn = renderer_.pointerButton();
                // Only the trigger clicks the bar: Play / OK always plays / pauses
                // during playback, wherever the laser points.
                if (in.select && btn >= 0) {
                    PIXELVR_LOG_INFO("control bar click: button=%d", btn);
                    const auto cb = static_cast<VulkanRenderer::CtrlButton>(btn);
                    if (musicOnlyDockClick(cb)) {
                        // The music-only dock: its transport is the background music's.
                    } else if (cb == VulkanRenderer::CtrlButton::Stop) {
#ifdef PIXELVR_HAVE_MEDIA
                        if (!returnFromPlex(selectedScreen_)) closeMedia();
#endif
#ifdef PIXELVR_HAVE_FREETYPE
                        if (openScreenCount() == 0) browser_.open();  // large file selection
#endif
                    } else if (cur().picture && cb == VulkanRenderer::CtrlButton::Recenter) {
                        pictureToggleLoop();  // "Loop": GIFs & Clips play once / loop (the turn buttons are on the screen)
                    } else if (cur().picture && cb == VulkanRenderer::CtrlButton::AudioToggle) {
                        pictureCycleInterval();  // "Every 5 s": 3 -> 5 -> 10 -> 20 -> 3
                    } else if (cur().picture && cb == VulkanRenderer::CtrlButton::FormatToggle) {
                        // (2D Flat: the immersive 180 / 360 view of a picture is the next step)
#ifdef PIXELVR_ENABLE_DEPTH3D
                        const Depth3DSlide slide = depth3dDockMode(selectedScreen_);
                        if (slide != Depth3DSlide::None && renderer_.depth3dGearHovered()) {
                            toggleDepth3DPanel();
                        } else if (slide == Depth3DSlide::Still) {
                            toggleDepth3DPictures();
                        } else if (slide == Depth3DSlide::Clip) {
                            toggleDepth3D();
                        }
#endif
                    } else if (isMusicScreen(selectedScreen_) && cb == VulkanRenderer::CtrlButton::Recenter) {
#ifdef PIXELVR_HAVE_MEDIA
                        cur().queue.cycleRepeat();
                        settings_.setMusicRepeat(static_cast<int>(cur().queue.repeat()));
                        const MusicDockInfo md =
                            describeMusicDock(true, cur().queue.shuffle(), cur().queue.repeat());
                        renderer_.setScreenTitle(selectedScreen_, md.repeatLabel, 2.0f);
                        updateMusicView(selectedScreen_);
#endif
                    } else if (cb == VulkanRenderer::CtrlButton::Recenter) {
                        // On a video screen the free left pill is "Loop" (Recenter is the X button now).
                        ScreenState& ls = cur();
                        if (ls.open && !ls.web && !ls.engine.audioOnly()) {
                            ls.loop = !ls.loop;
                            renderer_.setScreenTitle(selectedScreen_, ls.loop ? "Loop on" : "Loop off", 2.0f);
                        }
                    } else if (cb == VulkanRenderer::CtrlButton::Files) {
#ifdef PIXELVR_HAVE_FREETYPE
                        browser_.open();
#endif
                    }
#ifdef PIXELVR_HAVE_MEDIA
                    else if ((cur().open || cur().musicNetworkPaused) &&
                             cb == VulkanRenderer::CtrlButton::PlayPause) {
                        curTogglePause();
                    } else if (frameStepMode_ && (cb == VulkanRenderer::CtrlButton::SeekBack ||
                                                  cb == VulkanRenderer::CtrlButton::SeekFwd)) {
                        // Paused video: the seek buttons step one frame (issued by updateFrameStepHold below,
                        // which also repeats while the trigger stays held).
                        frameStepRepeat_.press(cb == VulkanRenderer::CtrlButton::SeekBack ? -1 : 1, selectedScreen_,
                                               nowT);
                    } else if (isMusicScreen(selectedScreen_) &&
                               cb == VulkanRenderer::CtrlButton::SeekBack) {
                        musicPrevious(selectedScreen_);
                    } else if (isMusicScreen(selectedScreen_) &&
                               cb == VulkanRenderer::CtrlButton::SeekFwd) {
                        musicNext(selectedScreen_);
                    } else if (cur().open &&
                               cb == VulkanRenderer::CtrlButton::SeekBack) {
                        curSeekRelative(-10.0);
                    } else if (cur().open &&
                               cb == VulkanRenderer::CtrlButton::SeekFwd) {
                        curSeekRelative(10.0);
                    } else if (cur().web && cb == VulkanRenderer::CtrlButton::FormatToggle) {
                        webHosts_[selectedScreen_].toggleFullscreen();  // F11
                    } else if (cur().web && cb == VulkanRenderer::CtrlButton::AudioToggle) {
                        if (!textEntry_.active) {
                            openWebKeyboard(selectedScreen_, nullptr, in);
                            webHosts_[selectedScreen_].requestFocusReport();  // fill in the field, if any
                        }
                    } else if (isMusicScreen(selectedScreen_) && cb == VulkanRenderer::CtrlButton::FormatToggle) {
                        const bool on = !cur().queue.shuffle();
                        cur().queue.setShuffle(on);
                        settings_.setMusicShuffle(on);
                        renderer_.setScreenTitle(selectedScreen_, on ? "Shuffle: On" : "Shuffle: Off", 2.0f);
                        updateMusicView(selectedScreen_);
                    } else if (isMusicScreen(selectedScreen_) && cb == VulkanRenderer::CtrlButton::AudioToggle) {
                        minimizeMusic();
                    } else if (cb == VulkanRenderer::CtrlButton::FormatToggle) {
#ifdef PIXELVR_ENABLE_DEPTH3D
                        if (depth3dDockToggleActive()) {
                            if (renderer_.depth3dGearHovered()) {
                                toggleDepth3DPanel();
                            } else {
                                toggleDepth3D();
                            }
                        } else
#endif
                        {
                            openFormatMenu();
                        }
                    } else if (cb == VulkanRenderer::CtrlButton::AudioToggle) {
                        openTracksMenu();
                    } else if (cb == VulkanRenderer::CtrlButton::ScreenToggle) {
                        if (settings_.projectionMode() == 0 &&
                            (selectedScreen_ > 0 || renderer_.screenPlacement(selectedScreen_).active)) {
                            VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(selectedScreen_);
                            pl.curvature = (pl.curvature >= 0.99f) ? 0.0f : std::min(1.0f, pl.curvature + 0.25f);
                            if (groupedScreen(selectedScreen_)) {
                                // A snapped wall bends together; on a curved wall the
                                // curve follows the wall, so it is just on / off there.
                                const bool wall = !arrangement_.flat && arrangement_.order.size() > 1;
                                arrangement_.curvature = !wall ? pl.curvature
                                                       : (arrangement_.curvature > 0.005f ? 0.0f : 1.0f);
                                applyArrangement(arrangement_);
                            } else {
                                renderer_.setScreenPlacement(selectedScreen_, pl);
                            }
                        } else if (settings_.projectionMode() == 0) {
                            settings_.setCurvatureIdx(settings_.curvatureIdx() + 1);
                            renderer_.setScreenCurvature(settings_.screenCurvature());
                        } else {
                            // 360 / 180 "Reset Horizon": tilt, pan and zoom back to none AND the view
                            // re-aimed level in front of where you look (the dock comes along). It only
                            // undid tilt / pan / zoom before, so with none set a click changed nothing
                            // visible (user report: "doesn't do anything").
                            renderer_.setSpherePitch(0.0f);
                            renderer_.setSphereYawOffset(0.0f);
                            renderer_.setSphereZoom(1.0f);
                            if (in.headValid) {
                                XrInputState level = in;
                                level.headForward[1] = 0.0f;  // level: the horizon straight ahead, not the gaze pitch
                                if (std::fabs(level.headForward[0]) + std::fabs(level.headForward[2]) < 1e-3f) {
                                    // Looking straight up / down: keep the current direction, just level it.
                                    const float yaw = renderer_.screenYaw();
                                    level.headForward[0] = -std::sin(yaw);
                                    level.headForward[2] = -std::cos(yaw);
                                }
                                recenterView(level);
                            }
                            // Said above the dock as well, for when nothing needed to move.
                            renderer_.setDockHint("View reset: level, in front of you", 2.5f);
                        }
                    } else if (cb == VulkanRenderer::CtrlButton::HideHud) {
                        dismissHud(in, nowT);
                    } else if (cb == VulkanRenderer::CtrlButton::Volume) {
                        // On the bar: jump there and follow while the trigger is
                        // held; on the speaker icon: mute / unmute.
                        const float lv = renderer_.volumeLevelAtPointer(false);
                        if (lv >= 0.0f) {
                            cur().volume = lv;
                            if (lv > 0.0f) cur().muted = false;
                            volumeDragging_ = true;
                        } else {
                            cur().muted = !cur().muted;
                        }
                    } else if (cb == VulkanRenderer::CtrlButton::ScreenAudioFollow) {
                        settings_.setAudioFollow(!settings_.audioFollow());
                        if (settings_.audioFollow()) {
                            applyAudioFollow();
                        } else {
                            for (ScreenState& s : screens_) s.muted = false;  // back to all screens heard
                        }
                    } else if (cb == VulkanRenderer::CtrlButton::ScreenLock) {
                        screensUnlocked_ = !screensUnlocked_;
                        numbersWhileUnlocked_ = true;
                    } else if (cb == VulkanRenderer::CtrlButton::ScreenNumbers) {
                        if (screensUnlocked_) numbersWhileUnlocked_ = !numbersWhileUnlocked_;  // for this move only
                        else settings_.setScreenNumbers(!settings_.screenNumbers());
                    } else if (cb == VulkanRenderer::CtrlButton::ScreenLayout) {
                        openArrangeMenu();
                    } else if (cb == VulkanRenderer::CtrlButton::ScreenClose) {
                        if (!returnFromPlex(selectedScreen_)) closeMedia(selectedScreen_);
#ifdef PIXELVR_HAVE_FREETYPE
                        if (openScreenCount() == 0) browser_.open();
#endif
                    }
#endif
                    interacted = true;
                }
                // Click outside the control dock in empty space immediately hides the HUD
                if (in.select && !renderer_.pointerActive()) {
                    dismissHud(in, nowT);
                    interacted = true;
                }
                if (in.select && renderer_.pointerOnTimeToggle()) {
                    if (curLive() != 0) webHosts_[selectedScreen_].mediaGoLive();  // "LIVE": back to the edge
                    else renderer_.toggleTimeDisplay();  // total <-> time remaining
                    interacted = true;
                }
#ifdef PIXELVR_ENABLE_DEPTH3D
                if (depth3dPanelOpen_ && depth3dDockToggleActive()) {
                    const Depth3DTuningHit th = renderer_.depth3dTuningHit();
                    if (in.select && th.onPanel) {
                        const int activeHand = (renderer_.pointerHand() == 0) ? 0 : 1;
                        if (th.onClose) {
                            depth3dPanelOpen_ = false;
                            depth3dTuningDragSlider_ = -1;
                        } else if (th.onReset) {
                            settings_.resetDepth3DDefaults();
                            renderer_.setScreenTitle(selectedScreen_, "3D settings reset", 2.0f);
                            xr_.triggerHaptic(activeHand, 0.020f, 0.0f, 0.45f);
                        } else if (th.slider >= 0 && th.step >= 0) {
                            depth3dTuningDragSlider_ = th.slider;
                            if (settings_.setDepth3dSliderStep(th.slider, th.step, /*saveNow=*/false)) {
                                depth3dTuningDragDirty_ = true;
                            }
                            xr_.triggerHaptic(activeHand, 0.015f, 0.0f, 0.40f);
                        }
                        interacted = true;
                    }
                }
#endif
            }
#ifdef PIXELVR_HAVE_MEDIA
            updateFrameStepHold(in, nowT, barOk && renderer_.controlBarVisible() && !wasHudDismissed);
#endif
#ifdef PIXELVR_ENABLE_DEPTH3D
            // Continue or finish an active 3D tuning slider drag (saves once on release).
            if (depth3dTuningDragSlider_ >= 0) {
                const bool canDrag = barOk && !wasHudDismissed && renderer_.controlBarVisible() &&
                                     depth3dPanelOpen_ && depth3dDockToggleActive() && in.selectHeld;
                if (canDrag) {
                    const int step = renderer_.depth3dTuningDragStep(depth3dTuningDragSlider_);
                    if (step >= 0 && settings_.setDepth3dSliderStep(depth3dTuningDragSlider_, step, /*saveNow=*/false)) {
                        depth3dTuningDragDirty_ = true;
                        const int activeHand = (renderer_.pointerHand() == 0) ? 0 : 1;
                        const float str = settings_.hoverHapticsEnabled() ? settings_.hoverHapticsStrength() : 0.25f;
                        xr_.triggerHaptic(activeHand, 0.008f, 0.0f, str);
                    }
                    interacted = true;
                } else {
                    if (depth3dTuningDragDirty_) {
                        settings_.saveConfig();
                        depth3dTuningDragDirty_ = false;
                    }
                    depth3dTuningDragSlider_ = -1;
                }
            }
#endif
            // Viewpoint / transport controls only when no panel is open (the
            // thumbstick drives in-panel navigation otherwise).
            if (barOk && !browserOpen) {
                const bool hudShown = !wasHudDismissed && renderer_.controlBarVisible();
                const bool sphereMode = settings_.projectionMode() != 0;
                // The shift stays on until the sticks are back in the middle: letting go of the
                // bumper first must not turn the rest of a pan into a scrub or a 30 s step.
                const bool sticksCentred = std::fabs(in.thumbstickX) < 0.2f && std::fabs(in.thumbstickY) < 0.2f &&
                                           std::fabs(in.thumbstickLX) < 0.2f && std::fabs(in.thumbstickRX) < 0.2f;
                // Right stick: a push that starts up / down (distance, size, zoom) must not scrub from a
                // little sideways drift, and a scrub must not move the screen: the other direction has a
                // wide dead zone (0.6) until the stick is back in the middle.
                {
                    const float rx = std::fabs(in.thumbstickRX), ry = std::fabs(in.thumbstickRY);
                    const bool shiftOn = in.previousHeld || in.nextHeld || panShiftLatched_;
                    if (rx < 0.15f && ry < 0.15f) stickAxis_ = 0;
                    else if (stickAxis_ == 0 && std::max(rx, ry) > 0.25f) stickAxis_ = ry > rx ? 1 : 2;
                    else if (stickAxis_ == 1 && rx >= 0.6f) stickAxis_ = 2;  // (no flapping at the limit)
                    if (shiftOn) {
                        // bumper + stick: size, or pan and tilt together: both directions as they are
                    } else if (stickAxis_ == 1 && rx < 0.6f) {
                        if (std::fabs(in.thumbstickX - in.thumbstickRX) < 1e-4f) in.thumbstickX = 0.0f;
                        in.thumbstickRX = 0.0f;
                    } else if (stickAxis_ == 2 && ry < 0.6f) {
                        if (std::fabs(in.thumbstickY - in.thumbstickRY) < 1e-4f) in.thumbstickY = 0.0f;
                        in.thumbstickRY = 0.0f;
                    }
                }
                // Flat video / picture / music: the bumper turns the stick's up / down from distance into size
                // (a web page keeps its own keys).
                // With background music and no screen open the sticks are the music's (musicOnlyDockStep): a
                // held bumper stops them there too, and up / down moves no (invisible) screen.
                const bool musicOnly = musicOnlyDock();
                const bool flatShiftOk = musicOnly || (!sphereMode && (cur().open || cur().musicNetworkPaused) && !cur().web
#ifdef PIXELVR_HAVE_MEDIA
                                         && !clipEngineOpening(cur())
#endif
                                                      );
                const bool bumperHeldNow = (sphereMode || flatShiftOk) && (in.previousHeld || in.nextHeld);
                if (bumperHeldNow) panShiftLatched_ = true;
                else if (sticksCentred || !(sphereMode || flatShiftOk)) panShiftLatched_ = false;
                const bool bumperShift = bumperHeldNow || panShiftLatched_;
                if (bumperShift) seekStepArmed_ = false;
                if (in.recenter && in.headValid) {
                    recenterView(in);
                    if (hudShown) interacted = true;
                }
                // Dragging the volume bar (started by a click on it above).
                if (volumeDragging_) {
                    const float lv = in.selectHeld ? renderer_.volumeLevelAtPointer(true) : -1.0f;
                    if (lv < 0.0f) {
                        volumeDragging_ = false;
                    } else {
                        dockState().volume = lv;
                        if (lv > 0.0f) dockState().muted = false;
                        interacted = true;
                    }
                }
                // Pointing at the VOLUME pill, the stick sets this screen's volume (the background
                // music's in a music-only dock).
                if (hudShown &&
                    renderer_.pointerButton() == static_cast<int>(VulkanRenderer::CtrlButton::Volume) &&
                    std::fabs(in.thumbstickX) > 0.15f && dt > 0.0f) {
                    ScreenState& vs = dockState();
                    vs.volume = std::clamp(vs.volume + in.thumbstickX * dt * 0.6f, 0.0f, 1.0f);
                    if (vs.volume > 0.0f) vs.muted = false;
                    // The stick is taken: no screen push, scrubbing or seeking meanwhile.
                    in.thumbstickY = 0.0f;
                    in.thumbstickX = in.thumbstickLX = in.thumbstickRX = 0.0f;
                    interacted = true;
                }
                // Viewpoint: flat screens move nearer/farther (thumbstick Y);
                // immersive 360/180 uses thumbstick Y to zoom by default, and
                // holding Bumper (Previous/Next) + thumbstick X/Y pans yaw and tilts pitch.
                if (!sphereMode) {
                    if (musicOnly) {
                        // (no screen to move or resize)
                    } else if (bumperShift && std::fabs(in.thumbstickY) > 0.15f && dt > 0.0f) {
                        // Size, at the distance it has: snapped screens grow together (their relative
                        // sizes stay), a free screen or the single one on its own.
                        const float k = 1.0f + in.thumbstickY * dt * 0.8f;
                        if (groupedScreen(selectedScreen_)) {
                            scaleLayout(k, 3.0f);
                            applyArrangement(arrangement_);
                        } else if (selectedScreen_ > 0 || renderer_.screenPlacement(selectedScreen_).active) {
                            VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(selectedScreen_);
                            pl.scale = std::clamp(pl.scale * k, 0.35f, 4.0f);
                            renderer_.setScreenPlacement(selectedScreen_, pl);
                        } else {
                            renderer_.setMainScreenScale(renderer_.mainScreenScale() * k);
                        }
                        if (hudShown) interacted = true;
                    } else if (bumperShift) {
                        // (shift held: up / down is size only)
                    } else if (in.thumbstickY > 0.15f || in.thumbstickY < -0.15f) {
                        if (groupedScreen(selectedScreen_)) {
                            // Snapped layout: the whole wall moves nearer / farther.
                            arrangement_.dist = std::clamp(arrangement_.dist + in.thumbstickY * 0.04f, 1.0f, 10.0f);
                            applyArrangement(arrangement_);
                        } else if (selectedScreen_ > 0 || renderer_.screenPlacement(selectedScreen_).active) {
                            // Free-placed screen: push it along the line from the head.
                            VulkanRenderer::ScreenPlacement pl = renderer_.screenPlacement(selectedScreen_);
                            float d[3] = {pl.center[0] - in.headPos[0], pl.center[1] - in.headPos[1],
                                          pl.center[2] - in.headPos[2]};
                            const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                            if (len > 1e-3f) {
                                const float nl = std::clamp(len + in.thumbstickY * 0.04f, 1.0f, 10.0f);
                                for (int k = 0; k < 3; ++k) pl.center[k] = in.headPos[k] + d[k] / len * nl;
                                renderer_.setScreenPlacement(selectedScreen_, pl);
                            }
                        } else {
                            renderer_.adjustScreenDistance(in.thumbstickY * 0.04f);
                        }
                        if (hudShown) interacted = true;
                    }
                    // When pointing at the Screen Curve pill on the HUD, thumbstick X smoothly adjusts curvature!
                    if (hudShown &&
                        renderer_.pointerButton() == static_cast<int>(VulkanRenderer::CtrlButton::ScreenToggle) &&
                        std::fabs(in.thumbstickX) > 0.15f && dt > 0.0f) {
                        renderer_.adjustScreenCurvature(in.thumbstickX * dt * 0.65f);
                        in.thumbstickX = in.thumbstickLX = in.thumbstickRX = 0.0f;  // no scrubbing too
                        interacted = true;
                    }
                } else if (dt > 0.0f && !musicOnly) {
                    // 360/180: unshifted Stick Y zooms (consistent with Flat screen distance);
                    // holding Bumper + Stick X/Y pans yaw and tilts pitch. Silent when HUD is hidden.
                    bool viewChanged = false;
                    if (std::fabs(focusStickY_) > 0.15f && cur().open && rendererStereo(cur().stereo) != VulkanRenderer::StereoMode::Mono) {
                        // Grip + stick up / down: Focus, the two eye pictures slid apart (up = the
                        // picture farther), 8 degrees a second at full push.
                        manualFocusDeg_ = std::clamp(manualFocusDeg_ + focusStickY_ * dt * 8.0f,
                                                     kManualFocusMinDeg, kManualFocusMaxDeg);
                        // (Back to 0 is easy: a value near it snaps there when the grip is let go,
                        // see focusGripHeld_; never here, a frame's step is only about 0.1 deg.)
                        viewChanged = true;
                    } else if (bumperHeldNow) {
                        if (std::fabs(in.thumbstickY) > 0.15f) renderer_.adjustSpherePitch(in.thumbstickY * dt * 0.6f);
                        if (std::fabs(in.thumbstickX) > 0.15f) renderer_.adjustSphereYaw(in.thumbstickX * dt * 0.6f);
                    } else if (!bumperShift && !scrubbing_ && std::fabs(in.thumbstickY) > 0.15f &&
                               std::fabs(in.thumbstickY) > std::fabs(in.thumbstickX)) {
                        // Zoom only on a mostly vertical push: a scrub (left / right) never zooms too.
                        renderer_.adjustSphereZoom(in.thumbstickY * dt * 0.6f);
                        viewChanged = true;
                    }
                    if (viewChanged) {
                        // What it is now, while it changes (a zoom of 1 shows the picture at 100 %).
                        char buf[64];
                        const int zoomPct = static_cast<int>(std::lround(100.0f / std::max(renderer_.sphereZoom(), 0.01f)));
                        if (rendererStereo(cur().stereo) != VulkanRenderer::StereoMode::Mono) {
                            std::snprintf(buf, sizeof(buf), "Zoom %d %%  \xC2\xB7  Focus %+.0f\xC2\xB0", zoomPct,
                                          static_cast<double>(manualFocusDeg_));
                        } else {
                            std::snprintf(buf, sizeof(buf), "Zoom %d %%", zoomPct);
                        }
                        renderer_.setScreenTitle(0, buf, 1.5f);
                    }
                    if (hudShown && (std::fabs(in.thumbstickY) > 0.15f || (bumperShift && std::fabs(in.thumbstickX) > 0.15f))) {
                        interacted = true;
                    }
                }
#ifdef PIXELVR_HAVE_MEDIA
                if (in.togglePlay && (cur().open || cur().musicNetworkPaused)) {
                    curTogglePause();
                    interacted = true;
                } else if (in.togglePlay && musicOnlyDock()) {
                    toggleBackgroundMusicPause();  // (the music-only dock's Play)
                    interacted = true;
                }
                // D-pad: Up / Down = volume of the selected screen, Left / Right =
                // seek 10 s like the dock buttons; held, it repeats. On web pages only
                // the volume (the page has its own way to seek).
                {
                    using namespace std::chrono_literals;
                    const bool held[5] = {false, in.dpadUpHeld, in.dpadDownHeld, in.dpadLeftHeld, in.dpadRightHeld};
                    int dir = in.dpadUp ? 1 : in.dpadDown ? 2 : in.dpadLeft ? 3 : in.dpadRight ? 4 : 0;
                    if ((cur().web || laserOnWeb) && (dir == 3 || dir == 4 || (dir == 0 && dpadRepeatDir_ >= 3))) {
                        dir = 0;
                        dpadRepeatDir_ = 0;
                    } else if (dir != 0) {
                        dpadRepeatDir_ = dir;
                        dpadNextRepeat_ = nowT + 350ms;
                    } else if (dpadRepeatDir_ != 0 && held[dpadRepeatDir_]) {
                        if (nowT >= dpadNextRepeat_) {
                            dpadNextRepeat_ = nowT + 200ms;
                            dir = dpadRepeatDir_;
                        }
                    } else {
                        dpadRepeatDir_ = 0;
                    }
                    if (dir != 0 && musicOnlyDockPad(dir)) {
                        hudDismissed_ = false;  // the dock shows the level / the time
                        interacted = true;
                    } else if ((dir == 1 || dir == 2) && cur().open) {
                        cur().volume = std::clamp(cur().volume + (dir == 1 ? 0.05f : -0.05f), 0.0f, 1.0f);
                        if (cur().volume > 0.0f) cur().muted = false;
                        hudDismissed_ = false;  // the dock shows the level
                        interacted = true;
                    } else if ((dir == 3 || dir == 4) && cur().open) {
                        curSeekRelative(dir == 3 ? -10.0 : 10.0);
                        hudDismissed_ = false;  // the dock shows the time
                        interacted = true;
                    }
                }
                // Actions with no default binding (SteamVR chords / long presses):
                // each runs what its dock button or menu entry does.
                if (in.mute) {
                    dockState().muted = !dockState().muted;
                    interacted = true;
                }
                if (in.stop && slotActive(selectedScreen_)) {
                    if (!returnFromPlex(selectedScreen_)) closeMedia();
#ifdef PIXELVR_HAVE_FREETYPE
                    if (openScreenCount() == 0) browser_.open();
#endif
                    interacted = true;
                }
                if (in.nextScreen || in.previousScreen) {
                    selectNextScreen(in.nextScreen ? 1 : -1);
                    interacted = true;
                }
                if ((in.skipBack || in.skipForward) && cur().open) {
                    curSeekRelative(in.skipForward ? 30.0 : -30.0);
                    if (hudShown) interacted = true;
                } else if ((in.skipBack || in.skipForward) && musicOnlyDockSeek(in.skipForward ? 30.0 : -30.0)) {
                    if (hudShown) interacted = true;
                }
                if (in.lockScreens && multiScreenEnabled() && cur().open) {
                    screensUnlocked_ = !screensUnlocked_;
                    numbersWhileUnlocked_ = true;
                    interacted = true;
                }
                if (in.audioTrack && !cur().web) {
                    cycleAudioTrack();
                    interacted = true;
                }
                if (in.format3d && cur().open && !cur().web && !cur().picture && !isMusicScreen(selectedScreen_)) {
                    openFormatMenu();
                    interacted = true;
                }
                // After a scrub commits on a web screen, the bar keeps showing the
                // target until the page reports a position near it (its time trails
                // the seek) or a moment has passed, so it never flicks back first.
                // Local files need no hold: the engine reports the target itself.
                const auto shownPosition = [&]() {
                    const double p = curPosition();
                    if (scrubHoldPos_ < 0.0 || !cur().web) return p;
                    if (scrubHoldScreen_ != selectedScreen_ || nowT >= scrubHoldUntil_ ||
                        std::fabs(p - scrubHoldPos_) < 0.5) {
                        scrubHoldPos_ = -1.0;  // caught up (or gave up): follow the player
                        return p;
                    }
                    return scrubHoldPos_;
                };
                // A slideshow clip with a known length has the video timeline too (drag / right stick;
                // the left stick and the D-pad keep stepping the slides).
                bool clipTimeline = false;
#ifdef PIXELVR_HAVE_MEDIA
                clipTimeline = cur().picture && clipTimelineEngine(selectedScreen_) != nullptr;
#endif
                if (cur().open && (!cur().picture || clipTimeline)) {
                    // Unified stick mapping across Flat and 360/180 (when Bumper is not held):
                    // Left stick X steps -/+30s (not on a picture screen's clip); Right stick X scrubs continuously.
                    constexpr double kStep = 30.0;
                    const bool stepPush = std::fabs(in.thumbstickLX) >= std::fabs(in.thumbstickLY);
                    if (!stepPush || cur().picture) {
                        // a zoom push: no step
                    } else if (!bumperShift && in.thumbstickLX > 0.6f && seekStepArmed_) {
                        curSeekRelative(kStep);
                        seekStepArmed_ = false;
                        if (hudShown) interacted = true;
                    } else if (!bumperShift && in.thumbstickLX < -0.6f && seekStepArmed_) {
                        curSeekRelative(-kStep);
                        seekStepArmed_ = false;
                        if (hudShown) interacted = true;
                    } else if (std::fabs(in.thumbstickLX) < 0.3f) {
                        seekStepArmed_ = true;
                    }

                    // Scrub: accumulate a target while dragging and commit it with a
                    // single seek on release. Seeking continuously floods the
                    // hardware decoder (a reopen each) and stalls it; one seek per
                    // gesture stays responsive.
                    bool scrubInput = false;
                    const bool timelineDrag = !wasHudDismissed && renderer_.pointerOnTimeline() && in.selectHeld;
                    if (timelineDrag && curDuration() > 0.0) {
                        scrubTarget_ = curTimelineStart() + renderer_.pointerScrub() * (curDuration() - curTimelineStart());
                        scrubInput = true;
                    } else if (!bumperShift && std::fabs(in.thumbstickRX) > 0.15f && dt > 0.0f &&
                               curDuration() > 0.0 &&
                               (!sphereMode || scrubbing_ || std::fabs(in.thumbstickRX) >= std::fabs(in.thumbstickRY))) {
                        if (!scrubbing_) scrubTarget_ = shownPosition();
                        const float ax = in.thumbstickRX;
                        const float t = (std::fabs(ax) - 0.15f) / 0.85f;
                        const double rate =
                            std::copysign(static_cast<double>(t * t) * 60.0, ax);
                        scrubTarget_ = std::clamp(scrubTarget_ + rate * dt, curTimelineStart(), curDuration());
                        scrubInput = true;
                    }
                    // Plugins (device outputs) pause while the user scrubs: stick or timeline drag.
                    pluginScrubbing_ = scrubInput || timelineDrag;
                    if (scrubInput && !scrubbing_) {
                        scrubClipSlot_ = cur().picture ? selectedScreen_ : -1;
#ifdef PIXELVR_HAVE_MEDIA
                        scrubClipSerial_ = cur().picClipSerial;
                        // Live scrub: a local video's own pictures while scrubbing (not a web page, a
                        // picture's clip, music, or a live / HLS / DASH stream: the engine refuses those).
                        finishLiveScrub(-1.0);  // (an older one still held: back where it began)
                        frameStepRepeat_.cancel();
                        ScreenState& ls = cur();
                        if (!ls.picture && !ls.web && !ls.opening && !ls.musicScreen && !ls.musicNetworkPaused &&
                            !isMusicScreen(selectedScreen_) && !ls.engine.audioOnly() && ls.engine.beginScrub()) {
                            liveScrubSlot_ = selectedScreen_;
                            liveScrub_.begin(ls.engine.position(), nowT);
                        }
#endif
                    }
#ifdef PIXELVR_HAVE_MEDIA
                    // At most one preview running (LiveScrubThrottle): on the screen's hardware session 0.25 s of
                    // media and 40 ms apart; on the CPU 1 s apart, ~90 ms apart and the CPU idle at least as
                    // long as the last one took, plus one that decodes on to a position held still.
                    if (scrubInput && liveScrubSlot_ == selectedScreen_) {
                        MediaEngine& le = cur().engine;
                        liveScrub_.setParams(le.scrubUsesHardware() ? LiveScrubThrottle::kHardware : LiveScrubThrottle::kSoftware);
                        const bool busy = le.scrubPreviewBusy();
                        if (liveScrub_.due(scrubTarget_, nowT, busy)) {
                            if (le.scrubPreview(scrubTarget_)) liveScrub_.requested(scrubTarget_, nowT);
                        } else if (liveScrub_.restDue(scrubTarget_, nowT, busy) && le.scrubPreview(scrubTarget_, true)) {
                            liveScrub_.requested(scrubTarget_, nowT, true);
                        }
                    }
#endif
                    if (scrubInput) {
                        scrubbing_ = true;
                        if (hudShown || timelineDrag) interacted = true;
                    } else if (scrubbing_) {
                        // Commit the scrub with one exact seek (a live scrub plays on if it played before).
                        if (!finishLiveScrub(scrubTarget_)) curSeek(scrubTarget_);
                        scrubbing_ = false;
                        if (cur().web && !webSeekBlocked()) {  // only when the seek was sent
                            scrubHoldPos_ = scrubTarget_;
                            scrubHoldScreen_ = selectedScreen_;
                            scrubHoldUntil_ = nowT + std::chrono::milliseconds(1500);
                        }
                        scrubClipSlot_ = -1;
                    }
                } else if (musicOnlyDock()) {
                    // The music-only dock's timeline is the background music's: a laser drag, one seek on
                    // release (as on a screen).
                    ScreenState& bgs = screens_[kBackgroundMusicSlot];
                    const double bgDur = bgs.open && !bgs.opening && !bgs.musicNetworkPaused ? bgs.engine.duration() : 0.0;
                    const bool timelineDrag = !wasHudDismissed && renderer_.pointerOnTimeline() && in.selectHeld;
                    if (timelineDrag && bgDur > 0.0) {
                        scrubTarget_ = renderer_.pointerScrub() * bgDur;
                        scrubbing_ = true;
                        scrubClipSlot_ = -1;
                        interacted = true;
                    } else if (scrubbing_) {
                        if (bgDur > 0.0) bgs.engine.seek(std::clamp(scrubTarget_, 0.0, bgDur));
                        scrubbing_ = false;
                    }
                    if (musicOnlyDockStep(in.thumbstickLX, in.thumbstickLY, bumperShift) && hudShown) interacted = true;
                    pluginScrubbing_ = false;
                } else if (scrubbing_) {
                    // The clip under a drag went away (it ended, failed, or the slide changed): no seek.
                    scrubbing_ = false;
                    pluginScrubbing_ = false;
                    scrubClipSlot_ = -1;
                }
                if (interacted) {
                    lastControllerActivity_ = nowT;
                }
                // The music-only dock (background music, no screen): its transport is the music's.
                ScreenState* bgDock = musicOnlyDock() ? &screens_[kBackgroundMusicSlot] : nullptr;
                const bool paused = bgDock ? (!bgDock->open || bgDock->opening || bgDock->musicNetworkPaused ||
                                              bgDock->engine.paused())
                                           : (cur().open && curPaused()) || cur().opening || cur().musicNetworkPaused;
                const bool controlsUp =
                    (slotActive(selectedScreen_) || bgDock != nullptr) && !hudDismissed_ && !look_.active() &&
                    (paused || (controllersEngaged && (in.controllers[0].active ||
                                                       in.controllers[1].active)));
                float progress = 0.0f;
                double elapsed = 0.0, total = 0.0;
                if (bgDock) {
                    const double d = bgDock->open && !bgDock->opening && !bgDock->musicNetworkPaused
                                         ? bgDock->engine.duration() : 0.0;
                    if (d > 0.0) {
                        total = d;
                        elapsed = scrubbing_ ? scrubTarget_ : bgDock->engine.position();
                        progress = static_cast<float>(std::clamp(elapsed / total, 0.0, 1.0));
                    }
                } else if (cur().open && curDuration() > 0.0) {
                    // Livestreams: the rewind window, live edge on the right.
                    const double start = curTimelineStart();
                    total = std::max(curDuration() - start, 0.001);
                    elapsed = scrubbing_ ? scrubTarget_ : shownPosition();
                    progress = static_cast<float>(std::clamp((elapsed - start) / total, 0.0, 1.0));
                }
                renderer_.setTransportLive(cur().open ? curLive() : 0);
                {
                    // Chapters of the selected screen (handed over when they change).
                    const ChapterList* chapters = nullptr;
                    std::string key;
                    if (cur().open && cur().web) {
                        chapters = &webHosts_[selectedScreen_].chapters();
                        key = "w" + std::to_string(selectedScreen_) + ":" +
                              std::to_string(webHosts_[selectedScreen_].chaptersVersion());
                    }
#ifdef PIXELVR_HAVE_MEDIA
                    else if (cur().open && !clipEngineOpening(cur())) {
                        chapters = &cur().engine.chapters();
                        key = "f" + std::to_string(selectedScreen_) + ":" + cur().path;
                    }
#endif
                    if (key != chapterKey_) {
                        chapterKey_ = key;
                        renderer_.setTransportChapters(chapters ? *chapters : ChapterList{});
                    }
                }
                std::string fLabel = "2D Flat";
                if (settings_.projectionMode() == 0) {
                    fLabel = (settings_.stereoMode() == 0) ? "2D Flat" :
                             (settings_.stereoMode() == 1) ? "3D SBS" :
                             (settings_.stereoMode() == 3) ? "3D FS" : "3D TB";
                } else if (settings_.projectionMode() == 2) {  // the menu's short names
                    if (settings_.lensShape().fisheye) {  // a fisheye circle: F<angle>
                        const std::string f = "F" + std::to_string(settings_.lensShape().hAngleOr180());
                        fLabel = (settings_.stereoMode() == 0) ? f : f + " 3D";
                    } else {
                        fLabel = (settings_.stereoMode() == 1) ? "VR180 3D" :
                                 (settings_.stereoMode() == 2) ? "VR180 TB" : "VR180";
                    }
                } else {
                    fLabel = (settings_.stereoMode() == 2) ? "VR360 3D" :
                             (settings_.stereoMode() == 1) ? "VR360 SBS" : "VR360";
                }

                // The Tracks pill: the audio language and the subtitle state ("ENG \xC2\xB7 Subs GER",
                // "ENG \xC2\xB7 Subs Off"); "Audio 2" when the track names no language (never the codec).
                // Nothing to choose: "Tracks" in the disabled colour (with 2D-to-3D compiled in,
                // every video screen enables it so "Video Format..." is always reachable).
                std::string aLabel = "Tracks";
                bool aEnabled = false;
                bool hasTrackChoices = false;
                if (cur().open && !cur().web && !cur().picture && !cur().openAbandoned) {  // only an engine that is this screen's
                    const auto aStreams = cur().engine.audioStreams();
                    const auto sStreams = cur().engine.subtitleStreams();  // also ones that only explain themselves
                    const int curA = cur().engine.currentAudioStream();
                    const auto upper = [](std::string s) {
                        for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                        return s.size() > 8 ? s.substr(0, 8) : s;
                    };
                    std::string audioPart;
                    for (std::size_t i = 0; i < aStreams.size(); ++i) {
                        const auto& as = aStreams[i];
                        if (as.index != curA) continue;
                        std::string l = as.language;
                        for (char& c : l) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        if (l.empty() || l == "und" || l == "undef" || l == "undefined") {
                            audioPart = "Audio " + std::to_string(i + 1);
                        } else {
                            audioPart = upper(as.language);  // language codes read best in capitals ("ENG")
                        }
                        break;
                    }
                    if (audioPart.empty()) audioPart = "Audio";
                    hasTrackChoices = (aStreams.size() > 1) || cur().engine.videoStreams().size() > 1 || !sStreams.empty();
                    aEnabled = hasTrackChoices;
#ifdef PIXELVR_ENABLE_DEPTH3D
                    if (!cur().engine.audioOnly()) aEnabled = true;
#endif
                    if (!sStreams.empty()) {
                        std::string subPart = "Subs Off";
                        const int curS = cur().engine.subtitleStream();
                        for (const auto& ss : sStreams) {
                            if (ss.index != curS || curS < 0) continue;
                            const std::string sl = subtitleTrackLanguage(ss);
                            subPart = sl.empty() || sl == "und" ? "Subs On" : "Subs " + upper(sl);
                            break;
                        }
                        aLabel = audioPart + " \xC2\xB7 " + subPart;
                    } else if (hasTrackChoices) {
                        aLabel = audioPart.rfind("Audio", 0) == 0 ? audioPart : "Audio: " + audioPart;
                    }
                }

                std::string sLabel = "Reset Horizon";
                if (settings_.projectionMode() == 0) {
                    const VulkanRenderer::ScreenPlacement& selPl = renderer_.screenPlacement(selectedScreen_);
                    const float curv = (selectedScreen_ > 0 || selPl.active) ? selPl.curvature
                                                                            : renderer_.screenCurvature();
                    const int cPct = static_cast<int>(curv * 100.0f + 0.5f);
                    // One pattern for both states: "Curve: Off" / "Curve: 55 %".
                    if (cPct <= 2) {
                        sLabel = "Curve: Off";
                    } else {
                        char cbuf[32];
                        std::snprintf(cbuf, sizeof(cbuf), "Curve: %d %%", cPct);
                        sLabel = cbuf;
                    }
                }
                // What a click on each right-hand pill does (their hover tooltips).
                std::string fTip = "3D Format...", aTip = aEnabled ? "Audio & Subtitles..." : "Only one track",
                            sTip = "Level the view in front of you";
                bool fActive = false;
                bool fDepth3d = false;
#ifdef PIXELVR_ENABLE_DEPTH3D
                if (cur().open && !cur().web && !cur().picture && !cur().openAbandoned && !cur().engine.audioOnly()) {
                    aTip = hasTrackChoices ? "Audio, Subtitles & Video Format..." : "Video Format...";
                }
                if (depth3dDockToggleActive()) {
                    const bool d3dOn = depth3dOwnership_.activeScreen == selectedScreen_;
                    fLabel = d3dOn ? "3D: On" : "3D: Off";
                    fTip = d3dOn ? "Turn 2D-to-3D off (Format is in Tracks)"
                                 : "Turn 2D-to-3D on (Format is in Tracks)";
                    fActive = d3dOn;
                    fDepth3d = true;
                    if (cur().picture) {  // pictures have their own switch; a clip in between uses the videos' one
                        const bool still = depth3dDockMode(selectedScreen_) == Depth3DSlide::Still;
                        const bool on = still ? settings_.depth3dPicturesEnabled() : d3dOn;
                        fLabel = on ? "3D: On" : "3D: Off";
                        fTip = still ? (on ? "Show pictures flat" : "Show pictures in 3D")
                                     : (on ? "Show clips and videos flat" : "Show clips and videos in 3D");
                        fActive = on;
                    }
                }
#endif
                if (settings_.projectionMode() == 0) {
                    const bool wall = groupedScreen(selectedScreen_) && !arrangement_.flat && arrangement_.order.size() > 1;
                    sTip = wall ? "Curve on / off" : "More curve (then flat again)";
                }

                if (cur().picture) {  // picture screens: the slideshow's pace instead of audio and subtitles
                    char ibuf[24];
                    std::snprintf(ibuf, sizeof(ibuf), "Every %d s", settings_.slideshowIntervalSec());
                    if (!fDepth3d) {
                        fLabel = "2D Flat";
                        fTip = "";
                        fActive = false;
                    }
                    aLabel = ibuf;
                    aEnabled = true;
                    aTip = "Slideshow pace (3, 5, 10, 20 s)";
                }
                if (cur().web) {  // browser screens: F11 and the keyboard instead
                    fLabel = "Fullscreen";
                    aLabel = "Keyboard";
                    aEnabled = true;
                    fTip = "Page fullscreen (F11)";
                    aTip = "Type into the page";
                    fActive = false;
                    fDepth3d = false;
                }
                if (bgDock || isMusicScreen(selectedScreen_)) {  // music dock supplies its own Minimize pill
                    const MusicQueue& dq = bgDock ? bgDock->queue : cur().queue;
                    const MusicDockInfo md = describeMusicDock(true, dq.shuffle(), dq.repeat());
                    fLabel = md.shuffleLabel;
                    fTip = "";
                    fActive = false;
                    fDepth3d = false;
                }
                renderer_.setHudLabels(fLabel, aLabel, sLabel, !cur().picture || fDepth3d, aEnabled, fActive, fDepth3d);
                renderer_.setHudTips(fTip, aTip, sTip);
#ifdef PIXELVR_ENABLE_DEPTH3D
                renderer_.setDepth3dTuningPanel(depth3dPanelOpen_ && depth3dDockToggleActive(),
                                                depth3dEffectiveParams(), depth3dTuningDragSlider_);
#endif
                renderer_.setTransport(controlsUp, progress, paused || (cur().picture && cur().open && !cur().show.playing()),
                                       elapsed, total);
                pictureDock(selectedScreen_, true);
                updateFilmstrip(selectedScreen_);  // (the strip above the dock: pictures & Play Folder)
#else
                (void)interacted;
#endif
            } else if (scrubbing_) {
                // A panel opened over a scrub (Menu, Settings, a share login): the scrub is dropped, not
                // committed later with a stale target (and a held slideshow clip goes on).
                scrubbing_ = false;
                pluginScrubbing_ = false;
                scrubClipSlot_ = -1;
            }

#ifdef PIXELVR_HAVE_MEDIA
            // A live scrub whose gesture went away without a commit (a panel opened over it, the screen
            // changed or closed): back to where it began, playing again if it played.
            if (liveScrubSlot_ >= 0 && !scrubbing_) finishLiveScrub(-1.0);
            updateFrameStepDock(nowT);
            if (settings_.showStats()) {
                updateStats();
            }
            // Timeline hover preview: follow the current clip/stereo layout, ask
            // for the hovered time and upload whatever the worker has finished.
            // Plex / Jellyfin streams (webSuspended, http) get it too: without it scrubbing showed
            // nothing until release (user report). The worker opens its own connection.
            {
                // (A slideshow clip with a timeline gets it too: decoded on the preview's own worker.)
                const bool clipTl = cur().picture && clipTimelineEngine(selectedScreen_) != nullptr;
                scrubPreview_.setSource(cur().open && !cur().web && (!cur().picture || clipTl) &&
                                                (!cur().webSuspended || isHttpUrl(cur().path)) && !isRemotePath(cur().path)
                                            ? cur().path
                                            : std::string(),
                                        cur().picture ? 0 : (settings_.stereoMode() == 3 ? 0 : settings_.stereoMode()));  // FS3D: one full view
                const double tlDur = cur().picture ? (clipTl ? curDuration() : 0.0) : cur().engine.duration();
                // During a live scrub the screen itself is the preview: no second decode of the same
                // keyframes for the thumbnail (it is hidden; the time stays), until the release.
                const bool liveDrag = liveScrubSlot_ == selectedScreen_ && !cur().picture && cur().engine.scrubbing();
                renderer_.setScrubPreviewHidden(liveDrag);
                if (cur().open && renderer_.pointerOnTimeline() && tlDur > 0.0 && !liveDrag) {
                    scrubPreview_.request(renderer_.pointerScrub() * tlDur);
                }
            }
            {
                std::vector<uint8_t> pv;
                double pvSec = 0.0;
                if (scrubPreview_.fetch(pv, pvSec)) {
                    renderer_.updateScrubPreview(pv.data(), ScrubPreview::kWidth,
                                                 ScrubPreview::kHeight, pvSec);
                }
            }
            // Keep the resume position fresh so a crash or power-off loses little.
            if (openScreenCount() > 0 && nowT - lastPlaybackRemember_ > std::chrono::seconds(10)) {
                lastPlaybackRemember_ = nowT;
                for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
                    rememberPlaybackPosition(slot);
                }
                playbackMemory_.save();
            }
            // One line for every frame that took too long, with the step that took it: on the headset
            // this is what a "blurry" patch looks like (a picture opening, a big upload, a folder list).
            const double frameWallMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frameWallStart).count();
            if (frameWallMs > 50.0) {
                ++perfSlowFrames_;
                perfWorstFrameMs_ = std::max(perfWorstFrameMs_, frameWallMs);
                PIXELVR_LOG_WARN(
                    "PERF: slow frame %.1f ms (upload %.1f ms in %d, folder list %.1f ms, feed %.1f ms, draw %.1f ms)",
                    frameWallMs, perfFrameUploadMs_, perfFrameUploads_, perfFrameListMs_, frameFeedMs, frameViewMs);
            }
            perfFrameUploadMs_ = 0.0;
            perfFrameUploads_ = 0;
            perfFrameListMs_ = 0.0;
            // Always-on periodic perf log so decode-bound vs render-bound stalls show up in the run log
            // even without the on-screen overlay. Picture screens report it too (nothing else did, so a
            // slideshow that stalled for seconds left only the runtime's own log).
            if (openScreenCount() > 0) {
                const bool pictureCur = cur().picture;
                ++perfFrames_;
                if (perfLastLog_.time_since_epoch().count() == 0) {
                    perfLastLog_ = now;
                    perfLastDecoded_ = pictureCur ? 0 : cur().engine.decodedFrames();
                    renderer_.takeGpuTimes();  // start the GPU averages with the window
                } else {
                    const double since =
                        std::chrono::duration<double>(now - perfLastLog_).count();
                    if (since >= 2.0) {
                        const uint64_t dec = pictureCur ? 0 : cur().engine.decodedFrames();
                        const double decFps =
                            (dec >= perfLastDecoded_)
                                ? static_cast<double>(dec - perfLastDecoded_) / since
                                : 0.0;
                        // Where a frame's time goes (per rendered frame): feeding video
                        // frames (import + resolve), the whole XR frame (incl. the
                        // runtime's wait), waiting for the GPU, and drawing on the CPU.
                        double gpuWaitMs = 0.0, unusedMs = 0.0;
                        renderer_.takePerfTimes(gpuWaitMs, unusedMs);
                        const double n = std::max(1, perfFrames_);
                        long gpuMhz = 0;
                        {
                            std::ifstream cf("/sys/class/devfreq/3d00000.gpu/cur_freq");
                            long hz = 0;
                            if (cf >> hz) gpuMhz = hz / 1000000;
                        }
                        const uint64_t late = pictureCur ? 0 : cur().engine.lateFrames();
                        const uint64_t waits = pictureCur ? 0 : cur().engine.clockWaits();
                        // GPU time per frame from timestamp queries (averaged over
                        // this window) and the eye pass's MSAA / visibility-mask state.
                        const VulkanRenderer::GpuTimes gt = renderer_.takeGpuTimes();
                        char gpuBuf[200];
                        if (gt.frames > 0) {
                            std::snprintf(gpuBuf, sizeof(gpuBuf),
                                          "gpu eye %.2f ms, models %.2f ms, ui %.2f ms, video %.2f ms, total %.2f ms",
                                          gt.eye, gt.models, gt.ui, gt.video, gt.total);
                        } else {
                            std::snprintf(gpuBuf, sizeof(gpuBuf), "gpu n/a");
                        }
                        char msaaBuf[24];
                        if (renderer_.eyeMsaaSamples() <= 1 || gt.msaaPasses == 0) {
                            std::snprintf(msaaBuf, sizeof(msaaBuf), "off");
                        } else if (gt.msaaPasses == gt.eyePasses) {
                            std::snprintf(msaaBuf, sizeof(msaaBuf), "%dx", renderer_.eyeMsaaSamples());
                        } else {
                            std::snprintf(msaaBuf, sizeof(msaaBuf), "mixed");
                        }
                        const char* maskStr = gt.maskPasses == 0                ? "off"
                                              : gt.maskPasses == gt.eyePasses ? "on"
                                                                              : "partial";
                        const double rateFps = pictureCur ? 0.0 : (clipEngineOpening(cur()) ? 0.0 : cur().engine.frameRate());
                        PIXELVR_LOG_INFO(
                            "PERF: render %.1f fps, decode %.1f/%.2f fps | per frame: feed %.1f ms, frame %.1f ms, "
                            "gpu wait %.1f ms, draw %.1f ms | gpu %ld MHz | late %llu, clock waits %llu | eye %dx%d "
                            "| %s | msaa %s, mask %s | picture: upload %.1f ms in %llu loads, list total %.1f ms, "
                            "%llu slow frames, worst %.0f ms",
                            perfFrames_ / since, decFps, rateFps, perfFeedMs_ / n,
                            perfFrameMs_ / n, gpuWaitMs / n, perfViewCpuMs_ / n, gpuMhz,
                            static_cast<unsigned long long>(late - perfLastLate_),
                            static_cast<unsigned long long>(waits - perfLastWaits_),
                            xr_.swapchains().empty() ? 0 : xr_.swapchains()[0].renderWidth,
                            xr_.swapchains().empty() ? 0 : xr_.swapchains()[0].renderHeight, gpuBuf, msaaBuf,
                            maskStr, perfUploads_ > 0 ? perfUploadMs_ / static_cast<double>(perfUploads_) : 0.0,
                            static_cast<unsigned long long>(perfUploads_),
                            perfListMs_, static_cast<unsigned long long>(perfSlowFrames_), perfWorstFrameMs_);
                        perfLastLate_ = late;
                        perfLastWaits_ = waits;
                        perfFeedMs_ = perfFrameMs_ = perfViewCpuMs_ = 0.0;
                        perfUploadMs_ = 0.0;
                        perfUploads_ = 0;
                        perfListMs_ = 0.0;
                        perfSlowFrames_ = 0;
                        perfWorstFrameMs_ = 0.0;
                        perfFrames_ = 0;
                        perfLastDecoded_ = dec;
                        perfLastLog_ = now;
                    }
                }
                // 5-second video smoothness + 2D-to-3D summary (logged both with and
                // without 2D-to-3D so dropped/late frames can be compared directly).
                if (!pictureCur && !cur().web && !cur().engine.audioOnly()) {
                    if (perf5sAt_.time_since_epoch().count() == 0 || perf5sLastSlot_ != selectedScreen_) {
                        perf5sAt_ = now;
                        perf5sLastSlot_ = selectedScreen_;
                        perf5sLastLate_ = cur().engine.lateFrames();
                        perf5sLastWaits_ = cur().engine.clockWaits();
                        perf5sLastDecoded_ = cur().engine.decodedFrames();
                        perf5sPresented_ = 0;
#ifdef PIXELVR_ENABLE_DEPTH3D
                        depth3dPerfCount_ = 0;
                        depth3dPerfDepthMs_ = 0.0;
                        depth3dPerfUploadMs_ = 0.0;
#endif
                    } else {
                        const double since5 = std::chrono::duration<double>(now - perf5sAt_).count();
                        if (since5 >= 5.0) {
                            const uint64_t late = cur().engine.lateFrames();
                            const uint64_t waits = cur().engine.clockWaits();
                            const uint64_t dec = cur().engine.decodedFrames();
                            const uint64_t dLate = (late >= perf5sLastLate_) ? (late - perf5sLastLate_) : late;
                            const uint64_t dWaits = (waits >= perf5sLastWaits_) ? (waits - perf5sLastWaits_) : waits;
                            const uint64_t dDec = (dec >= perf5sLastDecoded_) ? (dec - perf5sLastDecoded_) : dec;
                            const double rateFps = clipEngineOpening(cur()) ? 0.0 : cur().engine.frameRate();
                            const char* modeLabel = "off";
                            std::string tuningTag;
                            double avgDepthMs = 0.0;
                            double avgUploadMs = 0.0;
                            double depthFps = 0.0;
#ifdef PIXELVR_ENABLE_DEPTH3D
                            if (depth3dEffectiveEnabled() && depth3dOwnership_.activeScreen >= 0 &&
                                selectedScreen_ == depth3dOwnership_.activeScreen &&
                                depth3dEligibleForScreen(selectedScreen_)) {
                                if (depth3dWorker_ && depth3dWorker_->modelReady()) {
                                    modeLabel = depth3dWorker_->usingVulkan() ? "on (vulkan)" : "on (cpu)";
                                } else {
                                    modeLabel = "on (loading)";
                                }
                                const Depth3DParams dp = depth3dEffectiveParams();
                                char tbuf[128];
                                std::snprintf(tbuf, sizeof(tbuf),
                                              " [str=%.2f plane=%.2f near=%.2f%% far=%.2f%% smooth=%.2f edge=%.2f]",
                                              static_cast<double>(dp.strength),
                                              static_cast<double>(dp.zeroPlane),
                                              static_cast<double>(dp.maxNearUv * 100.0f),
                                              static_cast<double>(dp.maxFarUv * 100.0f),
                                              static_cast<double>(dp.smoothing),
                                              static_cast<double>(dp.edgeGuard));
                                tuningTag = tbuf;
                                if (depth3dPerfCount_ > 0) {
                                    const double dn = static_cast<double>(depth3dPerfCount_);
                                    avgDepthMs = depth3dPerfDepthMs_ / dn;
                                    avgUploadMs = depth3dPerfUploadMs_ / dn;
                                    depthFps = dn / since5;
                                }
                            }
                            depth3dPerfCount_ = 0;
                            depth3dPerfDepthMs_ = 0.0;
                            depth3dPerfUploadMs_ = 0.0;
#endif
                            PIXELVR_LOG_INFO(
                                "PERF 5s: 2d3d=%s%s | video dropped/late %llu, clock waits %llu, presented %llu "
                                "(%.1f/%.2f fps, decode %.1f fps) | depth %.2f ms, upload %.2f ms, depth_fps %.2f",
                                modeLabel, tuningTag.c_str(),
                                static_cast<unsigned long long>(dLate),
                                static_cast<unsigned long long>(dWaits),
                                static_cast<unsigned long long>(perf5sPresented_),
                                static_cast<double>(perf5sPresented_) / since5, rateFps,
                                static_cast<double>(dDec) / since5,
                                avgDepthMs, avgUploadMs, depthFps);
                            perf5sAt_ = now;
                            perf5sLastLate_ = late;
                            perf5sLastWaits_ = waits;
                            perf5sLastDecoded_ = dec;
                            perf5sPresented_ = 0;
                        }
                    }
                }
            }
#endif
            updateBench(nowT);
            updatePowerLog(nowT);
            renderer_.setStats(settings_.showStats(), statsLines_);
        } else {
            updatePowerLog(std::chrono::steady_clock::now());
            // Idle until the runtime tells us to start rendering.
            std::this_thread::sleep_for(50ms);
        }
    }

    // The frame loop is over: nothing can stall any more. (The shutdown below may wait on a driver or
    // an smbclient, and that must not be reported as a stalled frame loop with a shutdown stack.)
    stallWatchdog_.stop();
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        rememberPlaybackPosition(slot);
    }
    // The picture goes before the rest is cleaned up: that takes a moment (open videos, shares that
    // answer slowly, plugins), and the headset would show the last frame standing still all that time.
#ifdef PIXELVR_HAVE_MEDIA
    // (No sound out of the dark.)
    for (ScreenState& sc : screens_) {
        if (sc.open && !sc.web && !sc.picture) sc.engine.setPaused(true);
        if (sc.open && sc.picture) sc.clip.setPausedAnyThread(true);
        if (sc.opening) {  // (an open that ends now would start to play)
            sc.engine.abortOpen();
            sc.engine.setPaused(true);
        }
    }
    if (backgroundRestoreSlot_ >= 0) {  // the music of the side panel: a slot of its own behind the screens
        ScreenState& bg = screens_[kBackgroundMusicSlot];
        if (bg.opening) bg.engine.abortOpen();
        bg.engine.setPaused(true);
    }
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        if (screens_[slot].open && screens_[slot].web) webHosts_[slot].pauseMedia(true);
    }
#endif
    playbackMemory_.save();
#ifdef PIXELVR_HAVE_FREETYPE
    browser_.beginShutdownDownloads();  // (a SIGTERM comes here without beginClose(): told at once)
#endif
    // (The plugins are not told of this pause: Watch Together would pause everybody in its room because
    // one of them closed the player. They hear "shutdown" in ~App, as ever.)
    if (VrKeyboard::instance().isUserPresent()) xr_.leaveSession();
#ifdef PIXELVR_HAVE_FREETYPE
    // A running download stops now (its partial file goes), before the XR / Vulkan teardown: the
    // player must not live on after quitting, waiting for smbclient (forever for a paused one).
    browser_.shutdownDownloads();
#endif
    if (renderer_.device() != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(renderer_.device());
    }
    watchdogRunning_.store(false);
    if (watchdogThread_.joinable()) {
        watchdogThread_.join();
    }
    stallWatchdog_.stop();
    power_.stop();
    VrKeyboard::instance().shutdown();
    renderModels_.shutdown();  // destroy XR model handles before the session
    PIXELVR_LOG_INFO("Shutting down");
    closeT0_ = std::chrono::steady_clock::now();
    return 0;
}

} // namespace pixelvr
