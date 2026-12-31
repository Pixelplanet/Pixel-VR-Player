// Picture screens (PV1, docs/PICTURE_VIEWER.md): a picture is a screen like any other. It rides on the web
// screen's texture path in the renderer (an RGBA image uploaded when it changes) and has its own state in
// ScreenState (slideshow, decoded picture, jobs). This file is everything App does for them.

#include "app/app.hpp"
#include "app/folder_media.hpp"
#include "app/folder_prefs.hpp"
#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "media/frame_step.hpp"
#include "net/remote_fs.hpp"
#include "util/logging.hpp"
#include "util/media_files.hpp"
#include "util/vr_names.hpp"

#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <thread>
#include <utility>

namespace pixelvr {

namespace {

// The name shown for a picture: the file's own name, decrypted inside the vault.
std::string pictureDisplayName(const std::string& path) {
    if (vaultcrypto::hasExtension(path)) {
        const std::string n = vaultcrypto::storedName(path);
        return n.empty() ? std::string("Picture") : n;
    }
    const std::size_t s = path.find_last_of('/');
    return s == std::string::npos ? path : path.substr(s + 1);
}

// A flat picture screen shows about 2000 px across (1.8 m tall, ~2-3 m away, headset ~25 px/deg), so
// 2560 keeps a margin for a big / close screen at a fraction of a 4096 decode's work, memory and upload.
// (An eventual 180 / 360 sphere view, docs section 8.2, will need its own, larger limit.)
constexpr int kPictureMaxDimension = 2560;

// `orientation`: what the player remembers for the file (1..8), 0 = it is shown as the file says.
PictureDecodeOptions decodeOptionsFor(const std::string& path, int orientation) {
    PictureDecodeOptions o;
    o.maxDimension = kPictureMaxDimension;
    o.orientationOverride = orientation;
    o.nameHint = pictureDisplayName(path);
    return o;
}

// A .webm in the slideshow: played through the video engine like a video, timed like an animated GIF.
bool isSlideshowClip(const std::string& path) {
    return isWebClipFile(pictureDisplayName(path));
}

// The dark 16:9 card a picture screen starts with, so it exists (with its "Loading..." text) until the
// picture (or the clip's first frame) arrives.
void uploadPicturePlaceholder(VulkanRenderer& renderer, int slot) {
    static const std::vector<uint8_t> kPlaceholder = [] {
        std::vector<uint8_t> v(64 * 36 * 4);
        for (std::size_t i = 0; i < v.size(); i += 4) {
            v[i] = 14;
            v[i + 1] = 16;
            v[i + 2] = 22;
            v[i + 3] = 255;
        }
        return v;
    }();
    renderer.updateWebFrame(slot, kPlaceholder.data(), 64, 36);
}

}  // namespace

void App::pictureApplySettings(int slot) {
    screens_[slot].show.setSettings(settings_.slideshowIntervalSec(), settings_.slideshowGifLoop());
}

void App::openPicture(const std::string& path, int slot, bool startPlaying,
                      const std::vector<std::string>* presetList) {
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) slot = multiScreenEnabled() ? selectedScreen_ : 0;
    if (!multiScreenEnabled()) slot = 0;
    yieldMusicScreen(slot);  // (music there plays on in the side panel)
    ScreenState& sc = screens_[slot];
    // Whatever was on this screen (a video, a web page, another picture) goes; its place in the layout stays.
    if (sc.picture) {
        closePicture(slot);  // (a turn waiting for its write is written now)
    } else if (slotActive(slot)) {
        clearSlotKeepLayout(slot);
    }
    // The folder's pictures (and .webm clips, which play like animated GIFs), in the file browser's order
    // (also a network share's), start at this one.
    // The browser's own listing (which a share's folder already is) costs nothing and is used now.
    // A local folder the browser is not showing needs a disk scan: that runs on a worker, and the
    // picture opens at once as its own single-item list (the list fills in when the scan returns).
    const std::size_t slash = path.find_last_of('/');
    const std::string parent = slash == std::string::npos ? std::string() : (slash == 0 ? "/" : path.substr(0, slash));
    std::string browserLoc = browser_.currentLocation();
    while (browserLoc.size() > 1 && browserLoc.back() == '/') browserLoc.pop_back();
    const bool asyncList = path[0] == '/' && !VaultManager::isPrivatePath(path) && browserLoc != parent;
    std::vector<std::string> list;
    const bool preset =
        presetList != nullptr && std::find(presetList->begin(), presetList->end(), path) != presetList->end();
    if (preset) {
        list = *presetList;  // (Play Folder on the folder itself: its listing was read on a worker)
    } else if (asyncList) {
        list = {path};  // (the scan is started below, after the screen is set up)
    } else {
        const auto listT0 = std::chrono::steady_clock::now();
        list = collectFolderMedia(path, FolderMediaKind::PicturesAndClips, browser_);
        const double listMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - listT0).count();
        perfFrameListMs_ += listMs;
        perfListMs_ += listMs;
        if (listMs > 20.0) {
            PIXELVR_LOG_INFO("PERF: folder list %.1f ms (%d items, frame thread)", listMs,
                             static_cast<int>(list.size()));
        }
    }
    int at = static_cast<int>(std::find(list.begin(), list.end(), path) - list.begin());
    if (list.empty() || at >= static_cast<int>(list.size())) {
        list = {path};
        at = 0;
    }
    sc.picture = true;
    sc.open = true;
    sc.opening = false;
    sc.path = path;
    sc.videoPlaylist = false;  // a picture opens on this screen: its folder playlist ends (folder_media.hpp)
    sc.projection = 0;
    sc.stereo = 0;
    sc.swapEyes = false;
    sc.muted = false;  // (a slideshow clip is muteable like a video's audio; it is silent while paused)
    sc.picLoaded = false;
    sc.pic.reset();
    sc.picNext.reset();
    sc.picNextJob.reset();
    sc.picNextPath.clear();
    sc.picFirst = true;
    sc.picFrameUp = -1;
    sc.picAspect = 16.0f / 9.0f;
#ifdef PIXELVR_ENABLE_DEPTH3D
    sc.picDepth = Depth3DSlide::None;
    sc.picDepthClipShown = false;
    sc.picDepthNew = false;
    sc.picDepthKey.clear();
#endif
#ifdef PIXELVR_HAVE_MEDIA
    sc.picClip = false;
    sc.picClipReady = false;
    sc.picClipEofSeen = false;
    sc.picClipUserPaused = false;
    sc.picClipHeld = false;
    sc.picClipLookHeld = false;
    sc.picClipDuration = 0.0;
    // (A clip open still inside its engine, and picClipPendingPath, are left alone: it is reaped in
    // updatePictures and a slide waiting for it starts there.)
#endif
    sc.picSteps = {};
    sc.picListJob.reset();  // (a listing for a picture opened before this one: not wanted any more)
    filmstripSlot_ = -1;    // (a new folder: the strip's window starts again, centred)
    sc.show.reset();
    // (Opening one picture starts paused so nothing moves unasked; "Play Folder" was asked for, so
    // its slideshow runs.)
    sc.show.setFolder(std::move(list), at, startPlaying);
    if (asyncList && !preset) {
        auto job = std::make_shared<ScreenState::PictureListJob>();
        sc.picListJob = job;
        sc.picListPath = path;
        // The order of the folder the picture is in (its own choice, else Name A-Z) — not whatever
        // folder the browser happens to show meanwhile.
        const FolderPrefs::Pref pref = FolderPrefs::instance().prefFor(folderParentOf(path));
        const int sortMode = pref.sort;
        const bool sortRev = pref.rev;
        std::thread([job, path, sortMode, sortRev] {
            job->list = collectFolderMedia(path, FolderMediaKind::PicturesAndClips, sortMode, sortRev);
            job->done.store(true, std::memory_order_release);
        }).detach();
    }
    pictureApplySettings(slot);
    if (slot == 0) {
        applyScreenSize(false);  // (for its shape)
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
    renderer_.setPictureSlot(slot, true);
    uploadPicturePlaceholder(renderer_, slot);
    joinArrangement(slot);
    // What a normal load does to the UI: the hub closes, the screen is selected, the controls show.
    hudDismissed_ = false;
    lastControllerActivity_ = std::chrono::steady_clock::now();
    if (textEntry_.active) cancelKeyboard();
    actionMenu_.visible = false;
    smbModal_.active = false;
    smbModal_.editingField = SmbModalState::Field::None;
#ifdef PIXELVR_HAVE_FREETYPE
    browser_.setOpen(false);
#endif
    downloadsWindow_ = false;
    selectScreen(slot);
    PIXELVR_LOG_INFO("Picture: opening %s on screen %d (%d in its folder)", log::shown(VaultManager::forLog(path)).c_str(),
                     slot + 1, sc.show.count());
    startPictureLoad(slot);
}

void App::closePicture(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture) return;
    if (!sc.path.empty()) orientation_.flush(sc.path);  // (a turn waiting for its 2 s is written now)
    if (sc.picJob) sc.picJob->cancel.store(true);
    if (sc.picNextJob) sc.picNextJob->cancel.store(true);
    sc.picJob.reset();
    sc.picNextJob.reset();
    sc.picListJob.reset();
#ifdef PIXELVR_HAVE_MEDIA
    stopPictureClip(slot, false);  // (an open still in a network call finishes on its own, then closes)
    // A frame can be held from a failed / abandoned clip whose flags are already clear: no stale video
    // frame may outlive the picture screen.
    renderer_.releaseVideoFrame(slot);
    renderer_.clearVideo(slot);
#endif
    sc.pic.reset();
    sc.picNext.reset();
    sc.picNextPath.clear();
    sc.picLoaded = false;
    sc.picFrameUp = -1;
    sc.picName.clear();  // (no vault file name stays in memory)
    sc.picLoadingName.clear();
#ifdef PIXELVR_ENABLE_DEPTH3D
    sc.picDepth = Depth3DSlide::None;
    sc.picDepthClipShown = false;
    sc.picDepthKey.clear();
#endif
    sc.picSteps = {};
    sc.show.reset();
    sc.picture = false;
    renderer_.setPictureSlot(slot, false);  // frees the texture
    renderer_.setScreenNav(slot, false);
    if (slot == selectedScreen_) renderer_.setPictureDock({});
}

void App::startPictureLoad(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture || sc.show.empty()) return;
    if (sc.picJob) sc.picJob->cancel.store(true);
    sc.picJob.reset();
    const std::string path = sc.show.currentPath();
    if (!sc.path.empty() && sc.path != path) orientation_.flush(sc.path);  // (the slide changes: its turn is written now)
    sc.path = path;
    sc.picLoaded = false;
    sc.picLoadingName = pictureDisplayName(path);
    sc.picShownAt = std::chrono::steady_clock::now();  // (the "shown after" PERF line counts from here)
#ifdef PIXELVR_HAVE_MEDIA
    if (isSlideshowClip(path)) {
        // A .webm clip: the screen temporarily shows video while it plays (docs/PICTURE_VIEWER.md 6.4).
        if (sc.picNextJob) sc.picNextJob->cancel.store(true);
        sc.picNextJob.reset();
        sc.picNext.reset();
        sc.picNextPath.clear();
        startPictureClip(slot, path);
        return;
    }
    // A still replaces a clip: the clip stops, but its last frame stays up until the picture is decoded.
    stopPictureClip(slot, true);
#endif
    // Decoded ahead already (a running slideshow): shown at once.
    if (sc.picNext && sc.picNextPath == path) {
        sc.pic = std::move(sc.picNext);
        sc.picNext.reset();
        sc.picNextPath.clear();
        sc.picFileExif = fileOwnExif(path, sc.pic->exifOrientation);
        pictureShowLoaded(slot);
        return;
    }
    if (sc.picNextJob) sc.picNextJob->cancel.store(true);
    sc.picNextJob.reset();
    sc.picNext.reset();
    sc.picNextPath.clear();
    sc.picJob = startPictureDecode(path, decodeOptionsFor(path, pictureRememberedOrientation(path)));
    sc.picShownAt = std::chrono::steady_clock::now();
}

void App::uploadPictureFrame(int slot, const uint8_t* rgba, int width, int height) {
    const auto t0 = std::chrono::steady_clock::now();
    renderer_.updateWebFrame(slot, rgba, width, height);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    perfFrameUploadMs_ += ms;
    perfUploadMs_ += ms;
    ++perfFrameUploads_;
    ++perfUploads_;
}

void App::pictureShowLoaded(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.pic || sc.pic->frames.empty()) return;
    const DecodedPicture& p = *sc.pic;
    const auto uploadT0 = std::chrono::steady_clock::now();
    uploadPictureFrame(slot, p.frames[0].rgba.data(), p.width, p.height);
    renderer_.noteSlide(slot);
    const double uploadMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - uploadT0).count();
    const double shownMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sc.picShownAt).count();
#ifdef PIXELVR_HAVE_MEDIA
    renderer_.clearVideo(slot);  // (a clip's held last frame now lies behind the picture)
#endif
    sc.picFrameUp = 0;
    sc.picLoaded = true;
    sc.picFirst = false;
    sc.picName = pictureDisplayName(sc.show.currentPath());
#ifdef PIXELVR_ENABLE_DEPTH3D
    sc.picDepth = depth3dStillSlide(p.animated, p.projectionHint != PictureProjectionHint::Flat, sc.picName);
    sc.picDepthKey = pictureDepthKey(sc.show.currentPath(), p);
    sc.picDepthNew = true;
#endif
    std::vector<int> delays;
    if (p.animated) {
        for (const PictureFrame& f : p.frames) delays.push_back(f.durationMs);
    }
    sc.show.onSlideLoaded(std::move(delays));
    renderer_.setScreenTitle(slot, std::string(), 0.0f);
    // The screen takes the picture's shape: a layout that holds it (Arrange, snapped edges) is worked out again.
    const float aspect = static_cast<float>(p.width) / static_cast<float>(std::max(1, p.height));
    if (std::fabs(aspect - sc.picAspect) > 0.002f) {
        sc.picAspect = aspect;
        fitScreenToPicture(slot);
    }
    if (p.framesTruncated) renderer_.setScreenTitle(slot, "Long GIF: the first part is shown", 3.0f);
    if (p.projectionHint != PictureProjectionHint::Flat) {
        // (The immersive view of 180 / 360 pictures is the next step: docs/PICTURE_VIEWER.md section 8.)
        renderer_.setScreenTitle(slot, p.projectionHint == PictureProjectionHint::Equirect360 ? "360 picture, shown flat"
                                                                                              : "180 picture, shown flat",
                                 4.0f);
    }
    PIXELVR_LOG_INFO("Picture: showing %s on screen %d (%dx%d%s)",
                     log::shown(VaultManager::forLog(sc.show.currentPath())).c_str(), slot + 1, p.width, p.height,
                     p.animated ? ", animated" : "");
    // Opening to showing is what the owner feels as "blurry until the picture appears": say the total
    // and what the frame thread spent of it on the upload (the rest is the background decode / network).
    if (shownMs > 50.0) {
        PIXELVR_LOG_INFO("PERF: picture shown after %.0f ms (frame-thread upload %.1f ms, %dx%d)",
                         shownMs, uploadMs, p.width, p.height);
    }
}

#ifdef PIXELVR_HAVE_MEDIA
bool App::clipEngineOpening(const ScreenState& sc) const {
    // A clip's own open, or a video open this screen abandoned (a picture replaced a video that was still
    // opening): both own an engine's fields on their thread until pollMediaOpens / reapPictureClipOpen
    // joins them, so the frame thread must not read sc.engine there. (sc.opening is a deferred video load
    // for the same screen, whose open thread will own the engine.)
    return sc.picture && (sc.clip.busy() || sc.openAbandoned || sc.opening);
}

MediaEngine* App::clipTimelineEngine(int slot) {
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) return nullptr;
    ScreenState& sc = screens_[slot];
    // Only a clip that is open and showing frames (never while its session opens or is abandoned: then
    // its worker owns the engine). Read again every frame: a retired engine is freed by the reaper.
    if (!sc.picture || !sc.open || !sc.picClip || !sc.picClipReady || sc.clip.busy()) return nullptr;
    MediaEngine* e = sc.clip.engine();
    return (e != nullptr && e->duration() > 0.0) ? e : nullptr;  // (no length: no timeline, the old dock)
}

// ---- .webm clips in the slideshow (the video path, docs/PICTURE_VIEWER.md 6.4) ---------------------
// Each clip plays on its own MediaEngine (software decode: clip_engine.hpp; the clip's own audio through
// the screen's volume / mute) while the picture dock and the slideshow logic stay in charge of stepping
// and the timing. The frame thread only talks to that engine through ClipEngineSession (clip_engine.hpp):
// open() runs on a worker, close() on the reaper, so a step, an end of clip or a close never waits for
// the decoder. Only one open at a time: a network open cannot be interrupted, so a step while one runs
// makes the wanted slide wait for it (picClipPendingPath).

void App::startPictureClip(int slot, const std::string& path) {
    ScreenState& sc = screens_[slot];
    // A clip already on show: its engine goes to the reaper now (nothing here waits for its close).
    stopPictureClip(slot, true);
    if (sc.clip.busy() || sc.openAbandoned) {
        // An earlier open is still inside an engine (e.g. an SMB connect), or an abandoned video open
        // still owns this screen's video engine: this slide waits for it.
        sc.clip.stop();
        sc.picClipPendingPath = path;
        return;
    }
    sc.picClip = true;
    ++sc.picClipSerial;
    sc.picClipSeekPending = 0;  // (a timeline drag on the previous clip never seeks this one)
    sc.picClipUserPaused = false;  // (a new clip plays, like a GIF, also in a paused slideshow)
    sc.picClipHeld = false;
    sc.picClipLookHeld = false;
    if (slot == selectedScreen_) renderer_.clearScrubPreview();
    sc.picClipReady = false;
    sc.picClipEofSeen = false;
    sc.picClipDuration = 0.0;
    sc.picClipPendingPath.clear();
    sc.picShownAt = std::chrono::steady_clock::now();  // (the loading dots count from here)
    sc.clip.startOpen(path);  // (a fresh engine; open() on a worker thread)
    // Silent until its first frame is on the screen (also while a slow open runs), and before the open
    // thread can have produced any sound.
    if (MediaEngine* opening = sc.clip.pending()) {
        opening->setMuted(true);
        opening->setVolume(sc.volume);
    }
}

void App::stopPictureClip(int slot, bool keepLastFrame) {
    ScreenState& sc = screens_[slot];
    sc.picClipPendingPath.clear();
    if (!sc.picClip && !sc.clip.busy()) return;
    ++sc.picClipSerial;
    if (slot == selectedScreen_) renderer_.clearScrubPreview();
    // The renderer's dma-buf references go before the engine is retired: the close runs on the reaper and
    // must not find frames the GPU still samples. A frame the renderer did not take (a failed import)
    // still holds a reference into the clip's decoder: it goes too, so the decoder's last release is the
    // reaper's close and never a later frame on this thread.
    renderer_.releaseVideoFrame(slot, keepLastFrame);
    if (sc.drmFrame.fd >= 0) ::close(sc.drmFrame.fd);
    sc.drmFrame = {};
    sc.clip.stop();  // close() on the reaper thread; an open still running is reaped when it returns
    if (!keepLastFrame) renderer_.clearVideo(slot);
    sc.picClip = false;
    sc.picClipReady = false;
    sc.picClipEofSeen = false;
    sc.picClipDuration = 0.0;
}

bool App::startPendingPictureClip(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture || sc.picClipPendingPath.empty() || sc.show.currentPath() != sc.picClipPendingPath) {
        sc.picClipPendingPath.clear();  // (the slideshow moved on: that slide never starts)
        return false;
    }
    const std::string next = sc.picClipPendingPath;
    sc.picClipPendingPath.clear();
    startPictureClip(slot, next);
    return true;
}

bool App::reapPictureClipOpen(int slot, bool* openOk) {
    ScreenState& sc = screens_[slot];
    if (!sc.clip.busy()) {
        if (openOk) *openOk = true;
        return true;
    }
    if (!sc.clip.opening()) {  // (an abandoned open: its thread still owns the engine)
        if (openOk) *openOk = false;
        return false;
    }
    bool ok = false;
    if (!sc.clip.pollOpen(ok)) return false;  // (still opening: joins only once open() has returned)
    if (!ok) renderer_.releaseVideoFrame(slot, true);  // the last frame (if any) stays until the next slide
    if (openOk) *openOk = ok;
    return true;
}

void App::pictureClipOpened(int slot) {
    ScreenState& sc = screens_[slot];
    MediaEngine* eng = sc.clip.engine();
    if (!sc.picture || !isSlideshowClip(sc.path) || eng == nullptr) {  // the screen moved on meanwhile
        stopPictureClip(slot, true);
        return;
    }
    if (eng->audioOnly()) {  // a sound-only .webm: nothing to show, so it is not a picture
        PIXELVR_LOG_WARN("Picture: clip on screen %d has no video (audio only)", slot + 1);
        stopPictureClip(slot, true);
        sc.picLoaded = sc.pic != nullptr;
        const SlideshowController::FailAction act = sc.show.onSlideLoadFailed(false);
        if (act.skipToNext) {
            renderer_.setScreenTitle(slot, "Skipped a clip without a picture", 3.0f, true);
            startPictureLoad(slot);
            return;
        }
        renderer_.setScreenTitle(slot, "Cannot open clip: no picture in it", 8.0f, true);
        return;
    }
    eng->setVolume(sc.volume);  // the screen's own volume / mute, as a video's audio
    eng->setMuted(true);        // (silent until its first frame is on the screen)
    eng->setPaused(false);      // it plays like a GIF, also while the slideshow is paused (until Pause is pressed on it)
    renderer_.setPixelAspect(slot, eng->pixelAspect());
    sc.picClipDuration = eng->duration();
    sc.show.onClipLoaded(sc.picClipDuration);
    sc.picName = pictureDisplayName(sc.path);
    sc.pic.reset();
    sc.picNext.reset();
    sc.picNextPath.clear();
    PIXELVR_LOG_INFO("Picture: clip %s on screen %d (%dx%d, %.1f s)",
                     log::shown(VaultManager::forLog(sc.path)).c_str(), slot + 1, eng->width(), eng->height(),
                     sc.picClipDuration);
    const double openedMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sc.picShownAt).count();
    if (openedMs > 50.0) {
        PIXELVR_LOG_INFO("PERF: clip opened after %.0f ms (background engine open)", openedMs);
    }
}

void App::pictureClipFailed(int slot, bool network) {
    ScreenState& sc = screens_[slot];
    MediaEngine* eng = sc.clip.lastEngine();
    const std::string why = eng != nullptr ? eng->lastError() : std::string();
    const bool hadFrame = sc.picClipReady;  // (a clip that failed after its first frame keeps that frame)
    stopPictureClip(slot, true);  // (an engine that decoded nothing still goes; a held frame stays)
    sc.picClip = false;
    sc.picClipReady = false;
    sc.picClipDuration = 0.0;
    // A network failure pauses the slideshow (as for a picture) instead of failing through the whole
    // share; an unreadable clip (a decoder that gave up) is skipped by a running slideshow.
    PIXELVR_LOG_WARN("Picture: clip on screen %d: %s", slot + 1, log::shown(why).c_str());
    if (!sc.pic && !hadFrame) {  // (a still that was on show stays)
        uploadPicturePlaceholder(renderer_, slot);
#ifdef PIXELVR_ENABLE_DEPTH3D
        sc.picDepth = Depth3DSlide::None;
#endif
    }
    sc.picLoaded = sc.pic != nullptr || hadFrame;
    const SlideshowController::FailAction act = sc.show.onSlideLoadFailed(network);
    if (act.skipToNext) {
        renderer_.setScreenTitle(slot, "Skipped an unreadable clip", 3.0f, true);
        startPictureLoad(slot);
        return;
    }
    std::string msg = network ? "Network error loading clip" : "Cannot open clip";
    if (act.pausedAllFailed) msg = "Cannot open any picture of this folder";
    else if (network && sc.show.count() > 1) msg += " (slideshow paused)";
    renderer_.setScreenTitle(slot, msg, 8.0f, true);
}
#endif  // PIXELVR_HAVE_MEDIA

void App::pictureFailed(int slot, const PictureJob& job) {
    ScreenState& sc = screens_[slot];
    const DecodedPicture& r = job.result;
    if (r.errorKind == PictureErrorKind::Cancelled) return;
    const bool net = r.errorKind == PictureErrorKind::Network || r.errorKind == PictureErrorKind::LoginRequired;
    std::string msg = r.errorKind == PictureErrorKind::Network ? "Network error loading picture"
                      : r.error.empty()                          ? "Cannot open picture"
                                                                 : r.error;
    PIXELVR_LOG_WARN("Picture: screen %d: %s", slot + 1, log::shown(r.error).c_str());
    const SlideshowController::FailAction act = sc.show.onSlideLoadFailed(net);
    sc.picLoaded = sc.pic != nullptr;  // what was on show stays on show
    if (act.skipToNext) {
        renderer_.setScreenTitle(slot, "Skipped an unreadable picture", 3.0f, true);
        startPictureLoad(slot);
        return;
    }
    if (act.pausedAllFailed) msg = "Cannot open any picture of this folder";
    else if (net && sc.show.count() > 1) msg += " (slideshow paused)";
    renderer_.setScreenTitle(slot, msg, 8.0f, true);
}

void App::pictureStep(int slot, int dir) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture || sc.show.count() <= 1 || dir == 0) return;
    // Queued, not dropped: the screen's arrows, the dock, the bumpers and the sticks may all be hit
    // while a picture is still loading; updatePictures applies the presses together and loads once.
    sc.picSteps.push(dir);
}

// Applies queued Previous / Next presses (their sum) in one go: pressing forward three times goes
// three items ahead, however quickly the presses came in.
void App::pumpPictureSteps(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture || sc.picSteps.empty()) return;
    const int delta = sc.picSteps.take();
    if (delta == 0 || sc.show.count() <= 1) return;
    if (sc.show.step(delta) < 0) return;
    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
    startPictureLoad(slot);
}

void App::pictureToggleSlideshow(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture) return;
    sc.show.togglePlaying();
    // Pause on a clip pauses the clip too (Play goes on). A clip that comes up while the slideshow is
    // paused still plays like a GIF; only this press holds it.
    sc.picClipUserPaused = sc.picClip && !sc.show.playing();
    char buf[48];
    if (sc.show.playing()) std::snprintf(buf, sizeof(buf), "Slideshow: every %d s", sc.show.intervalSec());
    else std::snprintf(buf, sizeof(buf), "Slideshow paused");
    renderer_.setScreenTitle(slot, buf, 3.0f);
    // Also in the dock's info groove (a persistent state, not just a 3 s title): the Play/Pause button
    // shows the same (Play icon while paused), so the state is always visible while the dock is.
    renderer_.setDockHint(sc.show.playing() ? "Slideshow playing" : "Slideshow paused", 2.0f);
}

bool App::pictureListedStamp(const std::string& path, long long& size, long long& mtime) const {
    if (!isRemotePath(path)) return false;
#ifdef PIXELVR_HAVE_FREETYPE
    for (const Browser::Entry& e : browser_.entries()) {
        if (e.path == path) {
            size = e.size;
            mtime = e.mtime;
            return true;
        }
    }
#endif
    const auto key = folderPlayThumbKeys_.find(path);
    if (key == folderPlayThumbKeys_.end()) return false;
    size = key->second.first;
    mtime = key->second.second;
    return true;
}

int App::pictureRememberedOrientation(const std::string& path) {
    long long size = -1, mtime = -1;
    pictureListedStamp(path, size, mtime);  // (a local file's entry is checked by the workers that stat it)
    return orientation_.target(path, size, mtime);
}

void App::pictureOrientationChanged(const std::string& path) {
    long long size = -1, mtime = -1;
    pictureListedStamp(path, size, mtime);
    filmstripAspects_.erase(path);
    renderer_.dropFilmstripThumbnail(path);  // (the strip asks for and uploads the new one)
#ifdef PIXELVR_HAVE_FREETYPE
    thumbnailCache_.invalidate(path, size, mtime);
#endif
}

void App::pictureTurn(int slot, int quarterTurnsCw) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture || !sc.picLoaded || !sc.pic || sc.picJob) return;  // (one change at a time)
    const std::string path = sc.show.currentPath();
    // The orientation to show the stored pixels in, absolute: what the picture is shown as now, turned on.
    // (The player's memory and the file's own tag both say this, so a decode that races a write of it
    // shows the same picture before and after.)
    const int target = composeExifWithQuarterTurnsCw(sc.pic->finalOrientation, quarterTurnsCw);
    long long size = sc.pic->fileSize, mtime = sc.pic->fileMtime;
    long long listedSize = -1, listedMtime = -1;
    if (pictureListedStamp(path, listedSize, listedMtime)) {
        size = listedSize;
        mtime = listedMtime;
    }
    orientation_.turned(path, target, sc.picFileExif, size, mtime);
    // The thumbnails (filmstrip, card, folder mosaic) follow at once, and after a restart.
    pictureOrientationChanged(path);
    // A decoded successor was turned without this: it is decoded again when needed.
    sc.picNext.reset();
    sc.picNextPath.clear();
    if (sc.picNextJob) sc.picNextJob->cancel.store(true);
    sc.picNextJob.reset();
    sc.picLoaded = false;  // (no timers, no frame uploads while the pixels move)
    std::shared_ptr<DecodedPicture> p = std::move(sc.pic);
    sc.picJob = startPictureTurn(std::move(p), quarterTurnsCw);
    sc.picShownAt = std::chrono::steady_clock::now();
}

void App::pictureForgetPrivate() {
    orientation_.vaultLocked();  // no vault picture's turn stays in the memory
#ifdef PIXELVR_ENABLE_DEPTH3D
    forgetPictureDepth();        // nor any picture's depth map
#endif
    for (auto it = writtenExif_.begin(); it != writtenExif_.end();) {  // (none should be: belt and braces)
        it = VaultManager::isPrivatePath(it->first) ? writtenExif_.erase(it) : std::next(it);
    }
}

int App::fileOwnExif(const std::string& path, int decoded) const {
    const auto it = writtenExif_.find(path);
    return it != writtenExif_.end() ? it->second : decoded;
}

void App::pictureOrientationUpdate() {
    orientation_.tick();
    PictureOrientationService::Event ev;
    while (orientation_.poll(ev)) {
        if (ev.kind == PictureOrientationService::EventKind::ReadOnly) {
            showNotice("Saved in the player: the file is read-only");
        }
        if (ev.kind == PictureOrientationService::EventKind::Written) {
            // The file carries the turn now (the player's own entry is gone): what a screen shows of it is
            // the file's own orientation from here on; a successor decoded ahead is decoded again.
            for (int s = 0; s < VulkanRenderer::kMaxVideoSlots; ++s) {
                ScreenState& sc = screens_[s];
                if (sc.picture && sc.pic && sc.show.currentPath() == ev.path) sc.picFileExif = ev.target;
                if (sc.picNextPath == ev.path) {
                    sc.picNext.reset();
                    sc.picNextPath.clear();
                }
            }
            // (A decode still running read the file before the write: it takes this, not the old tag.)
            if (!VaultManager::isPrivatePath(ev.path)) {
                if (writtenExif_.size() > 4096) writtenExif_.clear();
                writtenExif_[ev.path] = ev.target;
            }
        }
        if (ev.kind == PictureOrientationService::EventKind::Written ||
            ev.kind == PictureOrientationService::EventKind::Dropped) {
            pictureOrientationChanged(ev.path);
        }
    }
}

void App::pictureCycleInterval() {
    settings_.setSlideshowIntervalSec(SlideshowController::cycleIntervalSec(settings_.slideshowIntervalSec()));
    for (int s = 0; s < VulkanRenderer::kMaxVideoSlots; ++s) {
        if (screens_[s].picture) pictureApplySettings(s);
    }
    char buf[48];
    std::snprintf(buf, sizeof(buf), "Slideshow: every %d s", settings_.slideshowIntervalSec());
    renderer_.setScreenTitle(selectedScreen_, buf, 2.0f);
}

void App::pictureToggleLoop() {
    settings_.setSlideshowGifLoop(!settings_.slideshowGifLoop());
    for (int s = 0; s < VulkanRenderer::kMaxVideoSlots; ++s) {
        if (screens_[s].picture) pictureApplySettings(s);
    }
    renderer_.setScreenTitle(selectedScreen_,
                             settings_.slideshowGifLoop() ? "Clips & GIFs: loop" : "Clips & GIFs: play once", 2.0f);
}

void App::updatePictures(float dt) {
#ifdef PIXELVR_HAVE_MEDIA
    // A clip open that was cancelled (a step or a close while the engine was in a network call) is
    // joined here once it returns, on every slot: a screen closed meanwhile still lets its engine go.
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        ScreenState& sc = screens_[slot];
        // (An abandoned video open on the same engine is joined by pollMediaOpens first: the engine is
        // still its thread's until then. This screen's slide then starts on the next frame.)
        if (!sc.clip.abandoned() || sc.openAbandoned || !reapPictureClipOpen(slot, nullptr)) continue;
        startPendingPictureClip(slot);
    }
#endif
    // While the headset is off (pause-on-removal) a picture's slideshow timer stands still, and when the
    // user is back (or the frame loop ran again after a long gap) the picture on screen gets a whole
    // interval again. (A clip holds with its engine, below.)
    // (Looking around holds them too, where they are.)
    const bool away = picturesHeld();
    const uint32_t returns = absenceReturnSerial_.load(std::memory_order_acquire);
    const bool backAgain = returns != absenceReturnSeen_ || frameGapResume_;
    absenceReturnSeen_ = returns;
    frameGapResume_ = false;
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        ScreenState& sc = screens_[slot];
        if (!sc.picture) continue;
        pictureApplySettings(slot);  // (a change in Settings acts at once)
        if (backAgain && !sc.picClip) sc.show.restartSlideTimer();
        // A local folder's listing read on a worker has arrived: the picture was showing alone until
        // now; add the rest of the folder around it without touching the picture on the screen.
        if (sc.picListJob && sc.picListJob->finished()) {
            std::shared_ptr<ScreenState::PictureListJob> lj = std::move(sc.picListJob);
            sc.picListJob.reset();
            if (sc.picture && sc.show.count() <= 1 && sc.show.currentPath() == sc.picListPath &&
                lj->list.size() > 1) {
                const std::string cur = sc.show.currentPath();
                const auto found = std::find(lj->list.begin(), lj->list.end(), cur);
                if (found != lj->list.end()) {
                    const bool wasPlaying = sc.show.playing();
                    sc.show.setFolder(std::move(lj->list), static_cast<int>(found - lj->list.begin()), wasPlaying);
                    // The list's arrival must not stop a GIF / clip that is already animating.
                    if (sc.pic) {
                        std::vector<int> delays;
                        if (sc.pic->animated) {
                            for (const PictureFrame& f : sc.pic->frames) delays.push_back(f.durationMs);
                        }
                        sc.show.onSlideLoaded(std::move(delays));
                    }
#ifdef PIXELVR_HAVE_MEDIA
                    else if (sc.picClip) {
                        sc.show.onClipLoaded(sc.picClipDuration);
                    }
#endif
                    PIXELVR_LOG_INFO("Picture: folder list ready on screen %d (%d items)", slot + 1, sc.show.count());
                }
            }
        }
        pumpPictureSteps(slot);      // (presses during a load were queued, not dropped)
#ifdef PIXELVR_HAVE_MEDIA
        // A clip's open() finishing.
        if (sc.clip.opening()) {
            bool ok = false;
            if (!reapPictureClipOpen(slot, &ok)) {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - sc.picShownAt).count();
                if (ms > 500) {
                    renderer_.setScreenTitle(slot, "Loading " + sc.picLoadingName +
                                                       std::string(static_cast<std::size_t>((ms / 400) % 4), '.'),
                                             2.0f);
                }
                continue;
            }
            if (ok) {
                pictureClipOpened(slot);
            } else if (sc.picClip) {
                // (A clip that was stepped away from / closed while its open ran is reaped as "no"; that
                // is not a failure of the slide now on show, so only a clip still wanted reports one.)
                pictureClipFailed(slot, isRemotePath(sc.path));
            }
            if (!sc.picture) continue;
        }
        if (sc.picClip) {
            // .webm clip: play it on the clip's own engine; the slideshow's own timing stays in the
            // controller. (Nothing here opens, closes or joins an engine: see clip_engine.hpp.)
            MediaEngine* eng = sc.clip.engine();
            if (eng == nullptr) continue;  // (its engine is on its way to the reaper)
            if (sc.picClipLookHeld && !away) {  // looking around is over: as it was before
                sc.picClipLookHeld = false;
                eng->setPaused(sc.picClipUserPaused);
                sc.picClipHeld = sc.picClipUserPaused;
            }
            const auto hold = [&] {
                eng->setMuted(true);
                if (eng->paused()) return;
                eng->setPaused(true);
                sc.picClipLookHeld = sc.picClipLookHeld || look_.holding();
            };
            auto pumpFrame = [&]() -> bool {
                if (eng->needsFrameRelease()) {
                    renderer_.releaseVideoFrame(slot, true);  // seeking: keep the picture up
                    eng->confirmFrameRelease();
                }
                if (eng->drmActive()) {
                    if (eng->latestDrmFrame(sc.drmFrame)) {
                        renderer_.updateVideoDmabuf(sc.drmFrame, slot);
                        return true;
                    }
                } else if (eng->latestFrame(sc.frame)) {
                    renderer_.updateVideoTexture(sc.frame.width, sc.frame.height, sc.frame.y.data(), sc.frame.uv.data(),
                                                 sc.frame.colorspace, sc.frame.fullRange, slot, sc.frame.hdr);
                    // (For a report of a green corner: the decoder's, or something after it.)
                    const bool empty = nv12CornerEmpty(sc.frame);
                    if (!sc.picClipReady || (empty && sc.picClipEmptySerial != sc.picClipSerial)) {
                        PIXELVR_LOG_INFO("Slide clip on screen %d: %s frame %dx%d, bottom right %s", slot + 1,
                                         sc.picClipReady ? "later" : "first", sc.frame.width, sc.frame.height,
                                         empty ? "EMPTY (shows green)" : "decoded");
                        if (empty) sc.picClipEmptySerial = sc.picClipSerial;
                    }
                    return true;
                }
                return false;
            };
            if (!sc.picClipReady) {
                // The clip's first frame: from now on the screen shows video (the still underneath goes).
                const bool got = pumpFrame();
                if (!got) {
                    if (eng->decoderFailed() || eng->eof()) {  // no picture will come (nothing decoded)
                        pictureClipFailed(slot, isRemotePath(sc.path));
                        continue;
                    }
                    if (away) {
                        hold();
                        continue;  // (the first frame comes when the headset is worn again)
                    }
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - sc.picShownAt).count();
                    if (ms > 500) {
                        renderer_.setScreenTitle(slot, "Loading " + sc.picLoadingName +
                                                           std::string(static_cast<std::size_t>((ms / 400) % 4), '.'),
                                                 2.0f);
                    }
                    continue;
                }
                renderer_.releasePictureTexture(slot);
                renderer_.noteSlide(slot);
                sc.picClipReady = true;
                sc.picLoaded = true;
                sc.picFrameUp = -1;
                sc.pic.reset();
                sc.picName = pictureDisplayName(sc.path);
#ifdef PIXELVR_ENABLE_DEPTH3D
                // For 2D to 3D the clip opens like a video: it takes the worker when that is on and free, and
                // starts without the last clip's depth.
                sc.picDepthKey.clear();
                sc.picDepth = !vrNameIsImmersive(sc.picName) && depth3dFlatPictureName(sc.picName) &&
                                      eng->width() < eng->height() * 29 / 10
                                  ? Depth3DSlide::Clip
                                  : Depth3DSlide::None;
                sc.picDepthClipShown = true;
                sc.depth3dWasSeekPending = false;
                renderer_.clearVideoDepth(slot);
                depth3dOwnership_.onOpen(slot, depth3dEffectiveEnabled(), depth3dEligibleForScreen(slot));
                if (depth3dOwnership_.activeScreen == slot) resetDepth3DInput(slot);
#endif
                // Like an animated GIF, the clip plays also while the slideshow is paused (silent then);
                // Pause pressed on it holds it (below). Its audio follows the screen's mute / volume.
                eng->setMuted(sc.muted || !sc.show.playing() || away);
                renderer_.setScreenTitle(slot, std::string(), 0.0f);
                const int cw = eng->width(), ch = eng->height();
                const float aspect = ch > 0 ? eng->pixelAspect() * static_cast<float>(cw) / static_cast<float>(ch)
                                            : sc.picAspect;
                if (std::fabs(aspect - sc.picAspect) > 0.002f) {
                    sc.picAspect = aspect;
                    fitScreenToPicture(slot);
                }
            } else {
                pumpFrame();
                // A decoder that gives up mid-clip never sets eof (it waits for a seek): without this
                // the last frame would stay up and the slideshow would never move on. A corrupt file
                // is not a network error, so a running slideshow skips it instead of pausing the share.
                if (!eng->eof() && eng->decoderFailed()) {
                    pictureClipFailed(slot, false);
                    continue;
                }
            }
            // The headset is off (pause-on-removal): the clip holds with the slideshow until it is back.
            if (away) {
                hold();
                sc.picClipHeld = false;  // (the return un-pauses the engine: a user pause is applied again)
                continue;
            }
            // Pause pressed on the clip holds it (its frame stays up; Play goes on from there). Only a
            // change is applied, so another pause of the engine (a 360 video taking over) is left alone.
            if (sc.picClipUserPaused != sc.picClipHeld) {
                eng->setPaused(sc.picClipUserPaused);
                sc.picClipHeld = sc.picClipUserPaused;
            }
            if (sc.picClipUserPaused) continue;  // (no end, no advance while it is held)
            // The user holds this clip's timeline: no end and no interval advance until the drag is let
            // go (its one seek then decides where the clip goes on).
            if (scrubbing_ && slot == selectedScreen_ && scrubClipSlot_ == slot &&
                scrubClipSerial_ == sc.picClipSerial) {
                continue;
            }
            // Its end: "play once, then next" while the slideshow runs (a single clip loops).
            bool eof = eng->eof();
            if (sc.picClipSeekPending > 0) {
                // A timeline seek in flight: an end the decode thread reported before taking it is not
                // the clip's end (the seek lands 0.25 s before it, so a real end comes later).
                --sc.picClipSeekPending;
                eof = false;
            }
            if (eof && !sc.picClipEofSeen) {
                sc.picClipEofSeen = true;
                const SlideshowController::ClipEndAction end = sc.show.onClipEnded();
                if (end.advanceSlide) {
                    startPictureLoad(slot);
                    continue;
                }
                if (end.restart) eng->seek(0.0);  // (eof clears once the seek is applied)
            } else if (!eof) {
                sc.picClipEofSeen = false;
            }
            const SlideshowController::TickResult r = sc.show.tick(dt, true);
            if (r.advanceSlide) {
                startPictureLoad(slot);
                continue;
            }
            continue;
        }
#endif
        // A decode or turn that has finished.
        if (sc.picJob && sc.picJob->finished()) {
            std::shared_ptr<PictureJob> job = std::move(sc.picJob);
            sc.picJob.reset();
            if (job->ok && !job->result.frames.empty()) {
                sc.pic = std::make_shared<DecodedPicture>(std::move(job->result));
                if (!job->isTurn) sc.picFileExif = fileOwnExif(sc.show.currentPath(), sc.pic->exifOrientation);  // (a turn leaves the file's own as it was)
                pictureShowLoaded(slot);
            } else if (job->isTurn) {
                startPictureLoad(slot);  // (the turn lost the picture: load it again, turned)
            } else {
                pictureFailed(slot, *job);
            }
        } else if (sc.picJob) {
            // A slow load (a big photo, a share): say so, with moving dots like a video does.
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - sc.picShownAt).count();
            if (ms > 500 && !sc.picJob->isTurn) {
                renderer_.setScreenTitle(slot, "Loading " + sc.picLoadingName +
                                                   std::string(static_cast<std::size_t>((ms / 400) % 4), '.'),
                                         2.0f);
            }
        }
        // A network video started meanwhile: a remote prefetch gives way to it.
        if (sc.picNextJob && !sc.picNextJob->finished() && isRemotePath(sc.picNextJob->path) &&
            netplay::openStreams() != 0) {
            sc.picNextJob->cancel.store(true);
            sc.picNextJob.reset();
        }
        // The picture decoded ahead.
        if (sc.picNextJob && sc.picNextJob->finished()) {
            std::shared_ptr<PictureJob> job = std::move(sc.picNextJob);
            sc.picNextJob.reset();
            if (job->ok && !job->result.frames.empty() && !job->result.animated) {
                sc.picNext = std::make_shared<DecodedPicture>(std::move(job->result));
                sc.picNextPath = job->path;
            }
        }
        if (!sc.picLoaded || !sc.pic) continue;
        // Slideshow and GIF timing (standing still while the headset is off).
        const SlideshowController::TickResult r = sc.show.tick(away ? 0.0f : dt, true);
        if (r.advanceSlide) {
            startPictureLoad(slot);
            continue;
        }
        if (r.frameChanged && sc.pic->animated) {
            const int f = std::clamp(sc.show.frameIndex(), 0, static_cast<int>(sc.pic->frames.size()) - 1);
            if (f != sc.picFrameUp) {
                uploadPictureFrame(slot, sc.pic->frames[static_cast<std::size_t>(f)].rgba.data(), sc.pic->width,
                                   sc.pic->height);
                sc.picFrameUp = f;
            }
        }
        // Decode the next still ahead, a little into this one's time (never while a network stream plays).
        if (sc.show.playing() && sc.show.count() > 1 && !sc.pic->animated && !sc.picNextJob && !sc.picNext &&
            sc.show.slideElapsedSec() > 0.3 * sc.show.intervalSec()) {
            const int n = sc.show.count();
            const std::string& nextPath = sc.show.items()[static_cast<std::size_t>((sc.show.index() + 1) % n)];
            // (.gif and .webm are not decoded ahead: an animation is not kept as the next picture, and a
            // clip is a video stream of its own, so that would be wasted work / a network stream too early.)
            const bool likelyAnimation = isGifFile(pictureDisplayName(nextPath)) || isSlideshowClip(nextPath);
            if (!likelyAnimation && (!isRemotePath(nextPath) || netplay::openStreams() == 0)) {
                sc.picNextJob = startPictureDecode(nextPath, decodeOptionsFor(nextPath, pictureRememberedOrientation(nextPath)));
            }
        }
    }
}

#ifdef PIXELVR_ENABLE_DEPTH3D
// ---- 2D to 3D for still pictures (docs/2D_TO_3D_PROTOTYPE.md, "Pictures") -------------------------------

std::string App::pictureDepthKey(const std::string& path, const DecodedPicture& p) {
    return path + "|" + std::to_string(p.finalOrientation) + "|" + std::to_string(p.width) + "x" + std::to_string(p.height) +
           "|" + std::to_string(p.fileSize) + "|" + std::to_string(p.fileMtime);
}

void App::forgetPictureDepth() {
    pictureDepthMaps_.clear();
    pictureDepthJob_ = 0;
    pictureDepthJobKey_.clear();
#ifdef PIXELVR_HAVE_MEDIA
    if (depth3dWorker_) depth3dWorker_->dropStills();
#endif
}

void App::updatePictureDepth(float dt) {
#ifdef PIXELVR_HAVE_MEDIA
    // The worker was dropped (its model files changed) or could not load the model: the picture is not marked as
    // one that cannot be done, it gets its map once there is a usable model.
    if (!depth3dWorker_ || (!depth3dWorker_->modelReady() && !depth3dWorker_->modelError().empty())) pictureDepthJob_ = 0;
    if (pictureDepthJob_ != 0) {
        const bool idle = !depth3dWorker_->stillBusy();
        DepthMap map;
        if (depth3dWorker_->takeStill(map)) {
            if (map.serial == pictureDepthJob_) {
                PIXELVR_LOG_INFO("2D3D: picture depth %dx%d in %.0f ms", map.width, map.height, map.depthMs);
                pictureDepthMaps_.put(pictureDepthJobKey_, std::move(map));
                pictureDepthJob_ = 0;
            }
        } else if (idle && ++pictureDepthIdleFrames_ > 10) {  // no map will come: this picture stays flat
            pictureDepthMaps_.put(pictureDepthJobKey_, DepthMap{});
            pictureDepthJob_ = 0;
        }
    }
    bool anyPicture = false;
    const bool wanted = settings_.depth3dPicturesEnabled() && depth3dModelUsable();
    const Depth3DParams params = depth3dEffectiveParams();
    std::shared_ptr<DecodedPicture> todo;  // the next map to make: a picture on show before one that comes
    std::string todoKey;
    bool todoShown = false;
    const auto want = [&](const std::shared_ptr<DecodedPicture>& pic, const std::string& key, bool shown) {
        if (todo && (todoShown || !shown)) return;
        todo = pic;
        todoKey = key;
        todoShown = shown;
    };
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        ScreenState& sc = screens_[slot];
        if (!sc.open || !sc.picture) continue;
        anyPicture = true;
        const bool on = wanted && sc.picDepth == Depth3DSlide::Still;
        renderer_.setPictureDepthConfig(slot, on, params);
        renderer_.advancePictureDepth(slot, dt);
        const bool atOnce = std::exchange(sc.picDepthNew, false);
        if (!on) continue;
        if (sc.pic && sc.picFrameUp == 0 && !sc.picDepthKey.empty() && !renderer_.pictureDepthShown(slot)) {
            const std::shared_ptr<const DepthMap> map = pictureDepthMaps_.find(sc.picDepthKey);
            if (!map) {
                want(sc.pic, sc.picDepthKey, true);
            } else if (!map->depth16.empty() &&
                       !renderer_.updatePictureDepth(slot, map->width, map->height, map->depth16.data(), atOnce)) {
                pictureDepthMaps_.put(sc.picDepthKey, DepthMap{});  // (the GPU refused it: not again every frame)
            }
        }
        // The slideshow's next picture is decoded already: its map is made now, so it comes up in 3D.
        if (sc.picNext && depth3dStillSlide(sc.picNext->animated, sc.picNext->projectionHint != PictureProjectionHint::Flat,
                                            pictureDisplayName(sc.picNextPath)) == Depth3DSlide::Still) {
            const std::string key = pictureDepthKey(sc.picNextPath, *sc.picNext);
            if (!pictureDepthMaps_.find(key)) want(sc.picNext, key, false);
        }
    }
    if (!anyPicture) {
        if (pictureDepthMaps_.size() != 0 || pictureDepthJob_ != 0) forgetPictureDepth();
        return;
    }
    if (!todo || pictureDepthJob_ != 0 || !ensureDepth3DWorker()) return;
    Depth3DStillInput input;
    input.rgba = std::shared_ptr<const std::vector<uint8_t>>(todo, &todo->frames[0].rgba);
    input.width = todo->width;
    input.height = todo->height;
    input.id = ++pictureDepthJobs_;
    pictureDepthJob_ = input.id;
    pictureDepthJobKey_ = todoKey;
    pictureDepthIdleFrames_ = 0;
    depth3dWorker_->submitStill(std::move(input));
#else
    (void)dt;
#endif
}
#endif  // PIXELVR_ENABLE_DEPTH3D

// ---- The thumbnail filmstrip (docs/PICTURE_VIEWER.md section 10) --------------------------------------
// The window model is headless (app/filmstrip.hpp); here it is filled from the slideshow's or the video
// playlist's list, the visible thumbnails are asked of the ThumbnailCache (local, vault and network under
// its usual rules) and uploaded, and a press is turned into "show that item".

void App::updateFilmstrip(int slot) {
    using VR = VulkanRenderer;
    ScreenState& sc = screens_[slot];
    VR::Filmstrip f;
    // (One item is no row to choose from: a folder holding a single movie, a picture opened alone.)
    const bool pic = sc.picture && sc.open && sc.show.count() > 1;
    // (While the next video of the playlist opens too: the strip stays where it is, as the dock does.)
    const bool vids = !sc.picture && (sc.open || sc.opening) && sc.videoPlaylist && sc.folderVideos.size() > 1;
    if (!pic && !vids) {
        if (filmstripSlot_ != -1 || filmstrip_.count() != 0) {
            filmstrip_.reset(0, VR::kFilmstripStripW, VR::kFilmstripGap, VR::kFilmstripCellW);
            filmstripAspects_.clear();
            filmstripSlot_ = -1;
        }
        renderer_.setFilmstrip(f);
        return;
    }
    const std::vector<std::string>& items = pic ? sc.show.items() : sc.folderVideos;
    int current = -1;
    if (pic) {
        current = sc.show.index();
    } else {
        // (A step that waits for its turn is the current one already.)
        const auto it = std::find(items.begin(), items.end(), sc.stepPath.empty() ? sc.path : sc.stepPath);
        if (it != items.end()) current = static_cast<int>(it - items.begin());
    }
    if (current < 0) {
        renderer_.setFilmstrip(f);
        return;
    }
    const int n = static_cast<int>(items.size());
    if (slot != filmstripSlot_ || n != filmstrip_.count()) {
        // A new folder: every item a 16:9 cell until its thumbnail's shape is known; following.
        filmstrip_.reset(n, VR::kFilmstripStripW, VR::kFilmstripGap, VR::kFilmstripCellW);
        filmstripAspects_.clear();
        filmstripSlot_ = slot;
        filmstripTickAt_ = {};
        filmstripPressed_ = false;
        filmstripMoved_ = false;
    }
    const auto now = std::chrono::steady_clock::now();
    const float dt = filmstripTickAt_.time_since_epoch().count() == 0
                         ? 1.0f
                         : std::chrono::duration<float>(now - filmstripTickAt_).count();
    filmstripTickAt_ = now;

    // The items in view and next to it (their thumbnails load before they slide in).
    constexpr float kPrefetch = 0.30f;  // panel metres beyond each edge
    auto shapeOf = [&](int i, float& hw, float& hh) {
        const std::string& key = items[static_cast<std::size_t>(i)];
        float aspect = 0.0f;
        if (const auto known = filmstripAspects_.find(key); known != filmstripAspects_.end()) {
            aspect = known->second;
        } else {
            aspect = renderer_.filmstripThumbAspect(key);
            if (aspect > 0.0f) filmstripAspects_[key] = aspect;
        }
        VR::filmstripCellHalfSize(aspect, hw, hh);
    };
    {
        // Each item as wide as its picture (the row keeps the centre steady when one changes).
        int first = 0, last = -1;
        filmstrip_.range(kPrefetch, first, last);
        for (int i = first; i <= last; ++i) {
            float hw = 0.0f, hh = 0.0f;
            shapeOf(i, hw, hh);
            filmstrip_.setWidth(i, 2.0f * hw);
        }
    }
    filmstrip_.setCurrent(current);
    // A strip that was not shown for a moment (the dock hidden, the hub open) is simply where it belongs.
    filmstrip_.tick(dt, filmstripPressed_ && filmstripMoved_, 0.07f, dt > 0.2f ? 0.0f : 3.0f);
    {
        // (Again where the strip is now: after a jump, the items in view get their widths this frame.)
        int first = 0, last = -1;
        filmstrip_.range(kPrefetch, first, last);
        for (int i = first; i <= last; ++i) {
            float hw = 0.0f, hh = 0.0f;
            shapeOf(i, hw, hh);
            filmstrip_.setWidth(i, 2.0f * hw);
        }
    }

    f.active = true;
    f.count = n;
    f.current = current;
    f.halfW = filmstrip_.halfWidth();
    f.showReturn = filmstrip_.awayFromCurrent();
    int first = 0, last = -1;
    filmstrip_.range(kPrefetch, first, last);
    if (last - first + 1 > VR::kFilmstripMaxItems) {
        // (Only with very narrow pictures: keep the ones nearest the centre.)
        int centre = filmstrip_.itemAtX(0.0f);
        if (centre < 0) centre = (first + last) / 2;
        first = std::max(first, centre - VR::kFilmstripMaxItems / 2);
        last = std::min(last, first + VR::kFilmstripMaxItems - 1);
    }
    for (int idx = first; idx <= last; ++idx) {
        const std::string& path = items[static_cast<std::size_t>(idx)];
        VR::FilmstripItem it;
        it.current = idx == current;
        it.clip = pic ? isSlideshowClip(path) : true;
        it.key = path;
        it.index = idx;
        it.x = filmstrip_.itemX(idx);
        shapeOf(idx, it.hw, it.hh);
        f.items.push_back(it);
    }
    // Asks for an item's thumbnail; false: it cannot be asked for now, and there is none yet.
    const auto ask = [&](const std::string& path, bool inView) {
        bool have = true;
        if (isRemotePath(path)) {
            // A share's thumbnail is keyed by size + date from the listing (an extra network read is
            // never started without them); the cache serializes it with its other network work.
            const Browser::Entry* entry = nullptr;
            for (const Browser::Entry& e : browser_.entries()) {
                if (e.path == path) {
                    entry = &e;
                    break;
                }
            }
            if (entry != nullptr) {
                thumbnailCache_.requestRemote(path, entry->size, entry->mtime, inView);
            } else if (const auto key = folderPlayThumbKeys_.find(path); key != folderPlayThumbKeys_.end()) {
                // A folder played from its own card inside a share: the browser lists the parent, so
                // the listing from Play Folder is the size / date this item's thumbnail is keyed by.
                thumbnailCache_.requestRemote(path, key->second.first, key->second.second, inView);
            } else {
                // No listing data: never start an unkeyed network read, but keep a thumbnail this cell
                // already has (e.g. the browser was closed meanwhile).
                have = renderer_.filmstripThumbnailReady(path);
            }
        } else {
            thumbnailCache_.request(path, inView);  // local or vault
        }
        return have;
    };
    // Nearest the strip's centre first: what is in view before what is about to come in.
    std::vector<int> order(f.items.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = static_cast<int>(i);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        return std::fabs(f.items[static_cast<std::size_t>(a)].x) < std::fabs(f.items[static_cast<std::size_t>(b)].x);
    });
    // (Each one asked for goes to the front of the queue, so the nearest is asked for last.)
    for (auto oi = order.rbegin(); oi != order.rend(); ++oi) {
        VR::FilmstripItem& it = f.items[static_cast<std::size_t>(*oi)];
        it.hasThumb = ask(it.key, true);
    }
    // Then, behind everything in view, the ones a scroll brings in next.
    if (now >= filmstripAheadAt_ && !f.items.empty()) {
        filmstripAheadAt_ = now + std::chrono::seconds(1);
        constexpr int kAhead = 16;
        for (int i = 1; i <= kAhead; ++i) {
            if (last + i < n) ask(items[static_cast<std::size_t>(last + i)], false);
            if (first - i >= 0) ask(items[static_cast<std::size_t>(first - i)], false);
        }
    }
    // The items first, then the uploads: the renderer keeps the textures of the items handed over and
    // reuses another one's, and a texture belongs to its item (a slide or a drag re-uploads nothing).
    renderer_.setFilmstrip(f);
    int uploads = 0;  // (a few new thumbnails a frame at most: the strip never stalls the view)
    for (const int oi : order) {
        if (uploads >= 2) break;
        const VR::FilmstripItem& it = f.items[static_cast<std::size_t>(oi)];
        if (!it.hasThumb || renderer_.filmstripThumbnailReady(it.key)) continue;
        std::vector<uint8_t> rgba;
        if (thumbnailCache_.get(it.key, rgba)) {
            renderer_.updateFilmstripThumbnail(it.key, rgba.data(), ThumbnailCache::kWidth, ThumbnailCache::kHeight);
            ++uploads;
        }
    }
}

void App::filmstripSelect(int slot, int item) {
    if (slot != filmstripSlot_) return;  // (the strip on show belongs to another screen)
    ScreenState& sc = screens_[slot];
    if (item < 0 || item >= filmstrip_.count()) return;
    if (sc.picture) {
        if (item == sc.show.index()) return;
        if (!sc.show.jumpTo(item)) return;
        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
        startPictureLoad(slot);
        return;
    }
#ifdef PIXELVR_HAVE_MEDIA
    if (item >= static_cast<int>(sc.folderVideos.size())) return;
    const std::string target = sc.folderVideos[static_cast<std::size_t>(item)];
    if (target == sc.path) {
        sc.stepPath.clear();  // (back to the one playing: a step still waiting is called off)
        return;
    }
    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
    PIXELVR_LOG_INFO("Filmstrip: jump on screen %d", slot + 1);
    playPlaylistItem(slot, target);
#else
    (void)slot;
#endif
}

// The strip stays where the user puts it (also when the slideshow moves on); the round button at its
// right end brings the current item back to the centre and follows it again.
void App::filmstripInput(int slot, XrInputState& in) {
    if (!renderer_.filmstripActive()) {
        filmstripStickDir_ = 0;
        filmstripPressed_ = false;
        filmstripMoved_ = false;
        return;
    }
    if (!renderer_.pointerOnFilmstrip()) {
        if (!in.selectHeld) {
            filmstripPressed_ = false;  // (a drag let go off the strip: it stays where it was put)
            filmstripMoved_ = false;
        }
        filmstripStickDir_ = 0;
        return;
    }
    // The stick slides the strip while the laser rests on it (the same stick still steps the pictures
    // anywhere else: the documented Prev / Next control).
    const int dir = std::fabs(in.thumbstickX) > 0.6f ? (in.thumbstickX > 0.0f ? 1 : -1) : 0;
    if (dir != 0 && filmstripStickDir_ == 0) {
        filmstrip_.nudge(static_cast<float>(dir) * 2.0f * VulkanRenderer::kFilmstripPitch);
        in.thumbstickX = 0.0f;  // (no grab / zoom at the same time)
    }
    if (dir != 0) in.thumbstickX = 0.0f;
    filmstripStickDir_ = dir;

    const float x = renderer_.filmstripPointerX();
    if (in.select && !filmstripPressed_) {
        filmstripPressed_ = true;
        filmstripMoved_ = false;
        filmstripPressX_ = x;
        filmstripLastX_ = x;
        in.select = false;  // (the strip took the press: no screen drag / dock click under it)
        in.togglePlay = false;
    }
    if (filmstripPressed_ && in.selectHeld) {
        if (!filmstripMoved_ && std::fabs(x - filmstripPressX_) > 0.035f && !renderer_.filmstripReturnHover()) {
            // Grabbed: the strip follows the hand from here (including the way it moved to get here).
            filmstripMoved_ = true;
            filmstrip_.dragBy(x - filmstripPressX_);
        } else if (filmstripMoved_) {
            filmstrip_.dragBy(x - filmstripLastX_);
        }
        filmstripLastX_ = x;
    }
    if (filmstripPressed_ && !in.selectHeld) {
        if (!filmstripMoved_) {
            if (renderer_.filmstripReturnHover()) {
                filmstrip_.returnToCurrent();
                xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
            } else {
                filmstripSelect(slot, renderer_.filmstripHoverItem());
            }
        }
        filmstripPressed_ = false;
        filmstripMoved_ = false;
    }
}

// The browser's rows of `folder`, copied for a worker. Only rows that are in that folder (a Bookmarks or
// search view lists several), without the navigation rows; a folder row's name has no trailing '/'.
bool App::browsedFolderRows(const std::string& folder, std::vector<FolderMediaEntry>& rows) const {
    return copyBrowsedFolderRows(browser_.currentLocation(), folder, browser_.entries(), rows);
}

// The file browser's "Play Folder" (docs/PICTURE_VIEWER.md): pictures, GIFs and .webm clips play in the
// folder's picture slideshow; a flat video becomes a playlist of the folder's videos that advances at
// each end. A 180 / 360 video is not offered it (it plays alone), so it is refused here too.
// A folder with subfolders may hold "movie folders" (one movie each, that count as their movie): they
// are looked into on a worker, so the playlist has their movies too.
void App::playFolder(const std::string& path) {
    switch (folderPlayKind(pictureDisplayName(path))) {
        case FolderPlayKind::Pictures:
            startFolderPictures(path, {});
            return;
        case FolderPlayKind::Videos:
            // (A 180 / 360 video too: the playlist switches to immersive and back as it steps.)
#ifdef PIXELVR_HAVE_MEDIA
            {
                PlayFolderRequest req;
                if (browsedFolderRows(folderParentOf(path), req.rows)) {
                    int dirs = 0;
                    for (const FolderMediaEntry& r : req.rows) dirs += (r.dir && !r.name.empty() && r.name[0] != '.') ? 1 : 0;
                    if (dirs > 0) {  // (a folder without subfolders needs no listing: the rows are the list)
                        req.haveRows = true;
                        req.file = path;
                        // The order of the folder the file is in (its own choice, else Name A-Z).
                        const FolderPrefs::Pref pref = FolderPrefs::instance().prefFor(folderParentOf(path));
                        req.sortMode = pref.sort;
                        req.sortRev = pref.rev;
                        const bool remote = isRemotePath(path);
                        const int cap = remote ? kPlayFolderShareDirs : kPlayFolderLocalDirs;
                        startFolderPlayJob(req, path,
                                           remote ? "Looking in " + std::to_string(std::min(dirs, cap)) + " folders on the share..."
                                                  : "Looking in " + std::to_string(std::min(dirs, cap)) + " folders...");
                        return;
                    }
                }
            }
#endif
            pendingPlayFolderPath_ = path;
            playFromBrowser(path);  // (a running screen picker carries the pending path to the chosen screen)
            return;
        case FolderPlayKind::Audio: {
            std::vector<std::string> tracks = collectFolderMedia(path, FolderMediaKind::Audio, browser_);
            if (std::find(tracks.begin(), tracks.end(), path) == tracks.end()) tracks = {path};
            startFolderMusic(tracks, path);
            return;
        }
        case FolderPlayKind::None:
            return;
    }
}

// ---- Play Folder on a FOLDER card (docs/PICTURE_VIEWER.md 10.1) -----------------------------------
// The folder's own listing is read on a worker (a share's is a network round trip, a vault folder's
// names are decrypted there), then the first playable item of its group starts: pictures & clips as the
// slideshow, flat videos as the playlist. A folder with both asks which one (the question's rows are
// "Play Pictures & Clips" / "Play Videos"). Nothing is listed on the frame thread.
// "Movie folders" (a folder holding exactly one video count as that movie, folder_media.hpp) join the
// playlist: the movie of each subfolder of a folder card, and a movie-folder card plays the playlist of
// the folder it lies in, from its movie. The same worker serves Play Folder on a video file.

void App::playFolderCard(const std::string& dir, FolderPlayJob::Purpose purpose, int queueSlot) {
    if (dir.empty()) return;
    PlayFolderRequest req;
    req.dir = dir;
    // The order of the folder Play Folder starts from, all the way down (its own choice, else
    // Name A-Z); a movie folder card additionally plays its parent folder's listing in that
    // folder's order.
    {
        const FolderPrefs::Pref pref = FolderPrefs::instance().prefFor(dir);
        req.sortMode = pref.sort;
        req.sortRev = pref.rev;
        const FolderPrefs::Pref parent = FolderPrefs::instance().prefFor(folderParentOf(dir));
        req.rowSortMode = parent.sort;
        req.rowSortRev = parent.rev;
    }
    // The folder the card lies in, as the browser shows it: a movie folder plays that listing's playlist
    // in exactly this order (else the worker lists the parent and sorts it the same way).
    {
        std::vector<FolderMediaEntry> rows;
        std::string chosen = dir;
        while (chosen.size() > 1 && chosen.back() == '/') chosen.pop_back();
        if (browsedFolderRows(folderParentOf(dir), rows)) {
            for (const FolderMediaEntry& r : rows) {
                std::string rp = r.path;
                while (rp.size() > 1 && rp.back() == '/') rp.pop_back();
                if (r.dir && rp == chosen) req.haveRows = true;
            }
            if (req.haveRows) req.rows = std::move(rows);
        }
    }
    // (No name in the notice: the folder may be one of the vault's. Nor a folder count: whether this folder
    // is a movie folder, and so how many are looked into, is only known once it is listed.)
    const std::string notice = isRemotePath(dir) ? "Looking in the folder on the share..." : "Looking in the folder...";
    startFolderPlayJob(req, dir, notice, purpose, queueSlot);
}

void App::startFolderPlayJob(const PlayFolderRequest& request, const std::string& anchor, const std::string& notice,
                             FolderPlayJob::Purpose purpose, int queueSlot) {
    if (anchor.empty()) return;
    if (folderPlayJob_) folderPlayJob_->cancelled.store(true);
    auto job = std::make_shared<FolderPlayJob>();
    job->dir = anchor;
    job->purpose = purpose;
    job->queueSlot = queueSlot;
    folderPlayJob_ = job;
    PlayFolderRequest req = request;
    req.limits.maxDirs = isRemotePath(anchor) ? kPlayFolderShareDirs : kPlayFolderLocalDirs;
    req.limits.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kPlayFolderSeconds);
    showNotice(notice, false, false, 6.0);
    std::thread([job, req] {
        // A private folder (vault, vault share) is only read while the vault is unlocked: locking ends
        // the listing (and performVaultLock drops the job).
        const bool priv = VaultManager::isPrivatePath(job->dir);
        const std::function<bool()> cancelled = [&job, priv] {
            return job->cancelled.load(std::memory_order_acquire) ||
                   (priv && !VaultManager::instance().isUnlocked());
        };
#ifdef PIXELVR_HAVE_MEDIA
        // One object for all the folders of this job: an SMB share is connected once, not per folder.
        RemoteFolderLister remoteLister;
        const FolderLister lister = makeFolderLister(remoteLister, cancelled,
                                                        req.limits.deadline + std::chrono::seconds(kPlayFolderGraceSeconds));
#else
        // (Without media support there is no network listing; the disk and the vault still list.)
        const FolderLister lister = [cancelled](const std::string& d, std::vector<FolderMediaEntry>& out, std::string& err) {
            out.clear();
            if (isRemotePath(d)) {
                err = "no media support";
                return false;
            }
            if (VaultManager::isPrivatePath(d) && !VaultManager::instance().isUnlocked()) {
                err = "locked";
                return false;
            }
            return scanLocalFolderMedia(d, out, err, true, cancelled);
        };
#endif
        PlayFolderPlan plan = planPlayFolder(req, lister, cancelled);
        if (job->cancelled.load(std::memory_order_acquire)) return;
        job->plan = std::move(plan);
        job->done.store(true, std::memory_order_release);
    }).detach();
}

// Play Folder's pictures & clips: with something already on a screen (multi-screen), ask where like a
// video does ("Play on which screen?"); the slideshow then starts playing on the chosen screen.
void App::startFolderPictures(const std::string& first, const std::vector<std::string>& list) {
    if (first.empty()) return;
    // (Asked only where the question can stay: the browser shown, no Downloads / Settings over it. A
    // listing that came back after the browser closed plays where a single picture would.)
    bool canAsk = !downloadsWindow_ && !settings_.isOpen();
#ifdef PIXELVR_HAVE_FREETYPE
    canAsk = canAsk && browser_.isOpen();
#endif
    if (canAsk && multiScreenEnabled() && openScreenCount() > 0 && !(screens_[0].open && screens_[0].projection != 0)) {
        pendingPlayFolderPath_.clear();
        pendingPlayFolderList_.clear();
        pendingPictureFolder_ = true;
        pendingPicturePath_ = first;
        pendingPictureList_ = list;
        openPlayTargetMenu(first);
        return;
    }
    openPicture(first, -1, /*startPlaying=*/true, list.empty() ? nullptr : &list);  // (closes the browser)
}

void App::startFolderVideos(const std::vector<std::string>& videos, const std::string& start) {
    const std::string first = !start.empty() ? start : (videos.empty() ? std::string() : videos.front());
    if (first.empty()) return;
    pendingPlayFolderPath_ = first;
    // (A start the list does not hold plays with the list the browser makes for it.)
    if (std::find(videos.begin(), videos.end(), first) != videos.end()) pendingPlayFolderList_ = videos;
    else pendingPlayFolderList_.clear();
    playFromBrowser(first);  // (the screen picker, the VR question, and the playlist flag come with it)
}

void App::startFolderMusic(const std::vector<std::string>& tracks, const std::string& start) {
    const std::string first = !start.empty() ? start : (tracks.empty() ? std::string() : tracks.front());
    if (first.empty()) return;
    pendingPlayFolderPath_ = first;
    if (std::find(tracks.begin(), tracks.end(), first) != tracks.end()) pendingPlayFolderList_ = tracks;
    else pendingPlayFolderList_.clear();
    playFromBrowser(first);
}

void App::pollFolderPlay() {
    if (!folderPlayJob_ || !folderPlayJob_->finished()) return;
    std::shared_ptr<FolderPlayJob> job = std::move(folderPlayJob_);
    folderPlayJob_.reset();
    if (job->cancelled.load(std::memory_order_acquire)) return;
    const bool privateDir = VaultManager::isPrivatePath(job->dir);
    if (privateDir && !VaultManager::instance().isUnlocked()) return;  // (locked while it was listed)
    const PlayFolderPlan& plan = job->plan;
    if (plan.cancelled) return;
    if (!plan.ok) {
        PIXELVR_LOG_WARN("Play Folder: the folder could not be listed");
        showNotice("Cannot open this folder", true);
        return;
    }
    if (job->purpose != FolderPlayJob::Purpose::Play) {
        const std::vector<std::string>& tracks = plan.groups.audio;
        if (tracks.empty()) {
            showNotice("No music tracks in this folder", true);
            return;
        }
        if (job->purpose == FolderPlayJob::Purpose::AddToPlaylist) {
            openPlaylistPicker(tracks);
        } else if ((job->queueSlot >= 0 && job->queueSlot < VulkanRenderer::kMaxVideoSlots &&
                    isMusicScreen(job->queueSlot)) ||
                   (job->queueSlot == kBackgroundMusicSlot && backgroundRestoreSlot_ >= 0 &&
                    !screens_[kBackgroundMusicSlot].queue.empty())) {
            // (A music screen's queue, or the side panel's: that one refuses the vault's tracks.)
            addTracksToMusicQueue(job->queueSlot, tracks, job->purpose == FolderPlayJob::Purpose::PlayNext, true);
        } else {
            showNotice("The music queue closed before the folder finished scanning", true);
        }
        return;
    }
    // The slideshow's filmstrip starts its network thumbnails only with the size and date from a
    // listing. For a folder played from its own card the browser is showing the parent, and the movies
    // of movie folders are in folders it does not list at all, so keep the listing keys of everything the
    // job found (a local folder needs none: the cache stats those itself).
    folderPlayThumbKeys_.clear();
    if (isRemotePath(job->dir)) {
        for (const FolderMediaEntry& e : plan.keys) {
            folderPlayThumbKeys_.emplace(e.path, std::make_pair(e.size, e.mtime));
        }
    }
    const FolderPlayChoice choice = folderPlayChoice(plan.groups, !plan.start.empty());
    // (Counts only: no folder or file names.)
    PIXELVR_LOG_INFO("Play Folder: the folder has %d pictures & clips, %d videos (%d VR), %d music (%d movie folders, %d folders looked into, %d left out)",
                     static_cast<int>(plan.groups.pictures.size()), static_cast<int>(plan.groups.videos.size()),
                     plan.groups.vrCount(), static_cast<int>(plan.groups.audio.size()),
                     plan.movieFolders, plan.dirsLooked, plan.dirsSkipped);
    switch (choice) {
        case FolderPlayChoice::Nothing:
            showNotice("Nothing to play in this folder", true);
            return;
        case FolderPlayChoice::Videos:  // videos only: the playlist, from its start (a movie folder's movie)
            startFolderVideos(plan.groups.videos, plan.start);
            return;
        case FolderPlayChoice::Pictures: {  // pictures / clips only: the slideshow, playing
            startFolderPictures(plan.groups.pictures.front(), plan.groups.pictures);
            return;
        }
        case FolderPlayChoice::Audio:
            startFolderMusic(plan.groups.audio);
            return;
        case FolderPlayChoice::AskBoth:
            break;
    }
    // Pictures, videos, and/or music, or flat and VR videos: ask. (The rows name the groups; the folder
    // itself is the subtitle.)
    folderPlayDir_ = job->dir;
    actionMenu_.options = folderPlayRows(job->plan.groups);
    folderPlayPictures_ = std::move(job->plan.groups.pictures);
    folderPlayVideos_ = std::move(job->plan.groups.videos);
    folderPlayVideoVr_ = std::move(job->plan.groups.videoVr);
    folderPlayAudio_ = std::move(job->plan.groups.audio);
    actionMenu_.visible = true;
    actionMenu_.page = menupage::FolderPlay;
    actionMenu_.title = "Play Folder";
    actionMenu_.subtitle = privateDir ? std::string() : std::filesystem::path(job->dir).filename().string();
    actionMenu_.selectedOption = 0;
    menuStack_.clear();
}

void App::pictureDock(int slot, bool selected) {
    if (!selected) return;
    const ScreenState& sc = screens_[slot];
    VulkanRenderer::PictureDock d;
    d.active = sc.picture;
    if (sc.picture) {
        d.name = sc.picLoaded || sc.pic ? sc.picName : sc.picLoadingName;
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%d / %d", std::max(0, sc.show.index()) + 1, sc.show.count());
        d.counter = buf;
        if (!sc.picLoaded) {
            d.info = sc.picJob && sc.picJob->isTurn ? "Turning..." : "Loading...";
#ifdef PIXELVR_HAVE_MEDIA
        } else if (sc.picClip) {
            // A .webm clip: the picture dock stays, with the clip's details (no track picker); a clip with
            // a known length shows the video timeline in the dock's groove instead (scrub it like a video).
            d.timeline = clipTimelineEngine(slot) != nullptr;
            const MediaEngine* eng = sc.clip.engine();
            std::snprintf(buf, sizeof(buf), "%d x %d", eng != nullptr ? eng->width() : 0,
                          eng != nullptr ? eng->height() : 0);
            d.info = buf;
            if (sc.picClipDuration > 0.0) {
                std::snprintf(buf, sizeof(buf), "  \xC2\xB7  CLIP %.1f s", sc.picClipDuration);
                d.info += buf;
            }
#endif
        } else if (sc.pic) {
            const DecodedPicture& p = *sc.pic;
            std::snprintf(buf, sizeof(buf), "%d x %d", p.sourceWidth, p.sourceHeight);
            d.info = buf;
            if (p.animated) {
                std::snprintf(buf, sizeof(buf), "  \xC2\xB7  GIF %d frames", static_cast<int>(p.frames.size()));
                d.info += buf;
            }
            for (int t = 1; t < 4; ++t) {  // (the turn the user gave it: the shown orientation seen from the file's)
                if (composeExifWithQuarterTurnsCw(sc.picFileExif, t) == p.finalOrientation) {
                    std::snprintf(buf, sizeof(buf), "  \xC2\xB7  %d\xC2\xB0", t * 90);
                    d.info += buf;
                    break;
                }
            }
            if (p.projectionHint == PictureProjectionHint::Equirect360) d.info += "  \xC2\xB7  360";
            else if (p.projectionHint == PictureProjectionHint::Equirect180) d.info += "  \xC2\xB7  180";
        }
        // The slideshow state stays visible in the info groove, not only in the 3 s title after a press.
        if (sc.show.count() > 1 && !sc.show.playing() && !d.info.empty()) {
            d.info = "PAUSED  \xC2\xB7  " + d.info;
        }
    }
    renderer_.setPictureDock(d);
}

}  // namespace pixelvr
