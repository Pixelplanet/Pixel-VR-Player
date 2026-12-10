// Picture screens (PV1, docs/PICTURE_VIEWER.md): a picture is a screen like any other. It rides on the web
// screen's texture path in the renderer (an RGBA image uploaded when it changes) and has its own state in
// ScreenState (slideshow, decoded picture, jobs). This file is everything App does for them.

#include "app/app.hpp"
#include "app/folder_media.hpp"
#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "net/remote_fs.hpp"
#include "util/logging.hpp"
#include "util/media_files.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>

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

// A flat picture screen shows ~2000 px across (3.2 m at 1.4 m distance, about 24 px/deg), so a still is
// decoded to fit 2048 x 2048 instead of always 4096 and then downscaled on the GPU: a 4096 x 3037 photo
// decodes at 2048 x 1518 (1/4 the pixels, half the JPEG DCT work with FFmpeg's lowres path) and its
// upload is 12 MB instead of 50. A 360 / 180 photo (by its explicit file-name word) keeps 4096, since it
// is meant to fill the view.
constexpr int kPictureMaxDimension = 2048;
constexpr int kPictureMaxDimensionVr = 4096;
// Pictures of the same camera land on the same decoded size; the renderer then reuses the texture image.
constexpr int kPictureSizeQuantum = 8;

PictureDecodeOptions decodeOptionsFor(const std::string& path, int turns) {
    PictureDecodeOptions o;
    const std::string name = pictureDisplayName(path);
    o.maxDimension = pictureProjectionFromName(name, 0, 0) == PictureProjectionHint::Flat ? kPictureMaxDimension
                                                                                        : kPictureMaxDimensionVr;
    o.sizeQuantum = kPictureSizeQuantum;
    o.extraQuarterTurnsCw = turns;
    o.nameHint = name;
    return o;
}

// A .webm in the slideshow: played through the video engine like a video, timed like an animated GIF.
bool isSlideshowClip(const std::string& path) {
    return isWebClipFile(pictureDisplayName(path));
}

// The dark 16:9 card a picture screen starts with, so it exists (with its "Loading..." text) until the
// picture (or the clip's first frame) arrives.
void uploadPicturePlaceholder(VulkanRenderer& renderer, int slot) {
    static const std::shared_ptr<const std::vector<uint8_t>> kPlaceholder = [] {
        auto v = std::make_shared<std::vector<uint8_t>>(64 * 36 * 4);
        for (std::size_t i = 0; i < v->size(); i += 4) {
            (*v)[i] = 14;
            (*v)[i + 1] = 16;
            (*v)[i + 2] = 22;
            (*v)[i + 3] = 255;
        }
        return std::shared_ptr<const std::vector<uint8_t>>(std::move(v));
    }();
    renderer.requestPictureFrame(slot, kPlaceholder, kPlaceholder->data(), kPlaceholder->size(), 64, 36);
}

}  // namespace

void App::pictureApplySettings(int slot) {
    screens_[slot].show.setSettings(settings_.slideshowIntervalSec(), settings_.slideshowGifLoop());
}

void App::openPicture(const std::string& path, int slot) {
    if (slot < 0 || slot >= VulkanRenderer::kMaxVideoSlots) slot = multiScreenEnabled() ? selectedScreen_ : 0;
    if (!multiScreenEnabled()) slot = 0;
    ScreenState& sc = screens_[slot];
    // Whatever was on this screen (a video, a web page, another picture) goes; its place in the layout stays.
    if (sc.picture) {
        closePicture(slot);
    } else if (sc.open || sc.opening) {
        clearSlotKeepLayout(slot);
    }
    // The folder's pictures (and .webm clips, which play like animated GIFs), in the file browser's order
    // (also a network share's), start at this one. The listing runs on a worker thread: a folder of
    // hundreds of files on a share must never be scanned on the frame thread. The screen starts with
    // just this picture and gets the folder (the arrows, the counter) when the list arrives.
    if (sc.picListJob) sc.picListJob.reset();
    ++sc.picListSerial;
    sc.picListJob = startFolderMediaScan(path, FolderMediaKind::PicturesAndClips, browser_.sortMode(),
                                         browser_.sortReversed(), browser_.entries(), browser_.currentLocation());
    sc.picStepPending = 0;
    sc.picLoadWanted = false;
    sc.picture = true;
    sc.open = true;
    sc.opening = false;
    sc.path = path;
    sc.projection = 0;
    sc.stereo = 0;
    sc.muted = false;  // (a slideshow clip is muteable like a video's audio; it is silent while paused)
    sc.picLoaded = false;
    sc.pic.reset();
    sc.picNext.reset();
    sc.picNextJob.reset();
    sc.picNextPath.clear();
    sc.picFirst = true;
    sc.picFrameUp = -1;
    sc.picAspect = 16.0f / 9.0f;
#ifdef PIXELVR_HAVE_MEDIA
    sc.picClip = false;
    sc.picClipOpening = false;
    sc.picClipReady = false;
    sc.picClipEofSeen = false;
    sc.picClipDuration = 0.0;
    // (picClipAbandoned / picClipPendingPath are left alone: an open still inside the engine is reaped
    // in updatePictures and a slide waiting for it starts there.)
#endif
    sc.show.reset();
    sc.show.setFolder({path}, 0, false);  // (a slideshow starts only when asked: Play)
    pictureApplySettings(slot);
    if (slot == 0) {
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
    PIXELVR_LOG_INFO("Picture: opening %s on screen %d (the folder is listed on a worker)", 
                     log::shown(VaultManager::forLog(path)).c_str(), slot + 1);
    startPictureLoad(slot);
}

void App::closePicture(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture) return;
    if (sc.picJob) sc.picJob->cancel.store(true);
    if (sc.picNextJob) sc.picNextJob->cancel.store(true);
    sc.picJob.reset();
    sc.picNextJob.reset();
    sc.picListJob.reset();  // (a listing still running finishes on its own and is dropped)
    ++sc.picListSerial;
    sc.picStepPending = 0;
    sc.picLoadWanted = false;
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
    sc.path = path;
    sc.picLoaded = false;
    sc.picLoadingName = pictureDisplayName(path);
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
    const auto turnIt = pictureTurns_.find(path);
    const int turns = turnIt == pictureTurns_.end() ? 0 : turnIt->second;
    // Decoded ahead already (a running slideshow): shown at once.
    if (sc.picNext && sc.picNextPath == path) {
        sc.pic = std::move(sc.picNext);
        sc.picNext.reset();
        sc.picNextPath.clear();
        pictureShowLoaded(slot);
        return;
    }
    if (sc.picNextJob) sc.picNextJob->cancel.store(true);
    sc.picNextJob.reset();
    sc.picNext.reset();
    sc.picNextPath.clear();
    sc.picJob = startPictureDecode(path, decodeOptionsFor(path, turns));
    sc.picShownAt = std::chrono::steady_clock::now();
}

void App::pictureShowLoaded(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.pic || sc.pic->frames.empty()) return;
    const DecodedPicture& p = *sc.pic;
    // Handed over: the upload runs over the next frames without blocking this one; the previous picture
    // (or the dark card) stays up until the new texture is ready.
    renderer_.requestPictureFrame(slot, sc.pic, p.frames[0].rgba.data(), p.frames[0].rgba.size(), p.width, p.height);
#ifdef PIXELVR_HAVE_MEDIA
    renderer_.clearVideo(slot);  // (a clip's held last frame now lies behind the picture)
#endif
    sc.picFrameUp = 0;
    sc.picLoaded = true;
    sc.picFirst = false;
    sc.picName = pictureDisplayName(sc.show.currentPath());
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
        if (arrangementActive_ && inArrangement(slot)) applyArrangement(arrangement_);
    }
    if (p.framesTruncated) renderer_.setScreenTitle(slot, "Long GIF: the first part is shown", 3.0f);
    if (p.projectionHint != PictureProjectionHint::Flat) {
        // (The immersive view of 180 / 360 pictures is the next step: docs/PICTURE_VIEWER.md section 8.)
        renderer_.setScreenTitle(slot, p.projectionHint == PictureProjectionHint::Equirect360 ? "360 picture, shown flat"
                                                                                              : "180 picture, shown flat",
                                 4.0f);
    }
    const double tookMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sc.picShownAt).count();
    ++picDecodeCount_;
    picDecodeLastMs_ = tookMs;
    PIXELVR_LOG_INFO("Picture: showing %s on screen %d (%dx%d%s, %.0f ms)",
                     log::shown(VaultManager::forLog(sc.show.currentPath())).c_str(), slot + 1, p.width, p.height,
                     p.animated ? ", animated" : "", tookMs);
}

#ifdef PIXELVR_HAVE_MEDIA
bool App::clipEngineOpening(const ScreenState& sc) const {
    return sc.picture && (sc.picClipOpening || sc.picClipAbandoned);
}

// ---- .webm clips in the slideshow (the video path, docs/PICTURE_VIEWER.md 6.4) ---------------------
// The clip plays on this screen's MediaEngine (hardware decode on the headset, the clip's own audio through
// the screen's volume / mute) while the picture dock and the slideshow logic stay in charge of stepping and
// the timing. Only one open at a time: a network open cannot be interrupted, so a step while one runs makes
// the wanted slide wait for it (picClipPendingPath) instead of opening a second engine.

void App::startPictureClip(int slot, const std::string& path) {
    ScreenState& sc = screens_[slot];
    if (sc.picClipOpening || sc.picClipAbandoned || sc.openAbandoned) {
        // An earlier open is still inside the engine (e.g. an SMB connect): this slide waits for it.
        if (sc.picClipOpening || sc.openAbandoned) sc.engine.abortOpen();
        sc.picClipAbandoned = true;
        sc.picClipPendingPath = path;
        return;
    }
    if (sc.picClip) stopPictureClip(slot, true);  // this screen played another clip: it goes at once
    sc.picClip = true;
    sc.picClipOpening = true;
    sc.picClipReady = false;
    sc.picClipEofSeen = false;
    sc.picClipDuration = 0.0;
    sc.picClipPendingPath.clear();
    sc.picShownAt = std::chrono::steady_clock::now();  // (the loading dots count from here)
    sc.engine.resetAbort();
    sc.engine.setMuted(true);  // silent until its first frame is on the screen (also while a slow open runs)
    sc.picClipOpenOk.store(false, std::memory_order_relaxed);
    sc.picClipThreadDone.store(false, std::memory_order_release);
    sc.picClipThread = std::thread([&sc, path] {
        const bool ok = sc.engine.open(path);
        sc.picClipOpenOk.store(ok, std::memory_order_release);
        sc.picClipThreadDone.store(true, std::memory_order_release);
    });
}

void App::stopPictureClip(int slot, bool keepLastFrame) {
    ScreenState& sc = screens_[slot];
    sc.picClipPendingPath.clear();
    if (!sc.picClip && !sc.picClipOpening && !sc.picClipAbandoned) return;
    if (sc.picClipThread.joinable()) {
        sc.engine.abortOpen();
        if (sc.picClipThreadDone.load(std::memory_order_acquire)) {
            sc.picClipThread.join();
            sc.engine.close();
            renderer_.releaseVideoFrame(slot, keepLastFrame);
        } else {
            sc.picClipAbandoned = true;  // joined in updatePictures once the open returns
        }
    } else if (sc.picClip) {
        sc.engine.close();
        renderer_.releaseVideoFrame(slot, keepLastFrame);
    }
    if (!keepLastFrame) renderer_.clearVideo(slot);
    sc.picClip = false;
    sc.picClipOpening = false;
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
    if (!sc.picClipOpening && !sc.picClipAbandoned) {
        if (openOk) *openOk = true;
        return true;
    }
    if (sc.openAbandoned) return false;  // (that open's thread still owns the engine)
    if (!sc.picClipThreadDone.load(std::memory_order_acquire)) return false;
    if (sc.picClipThread.joinable()) sc.picClipThread.join();
    const bool ok = sc.picClipOpenOk.load(std::memory_order_acquire);
    const bool abandoned = sc.picClipAbandoned;
    sc.picClipOpening = false;
    sc.picClipAbandoned = false;
    if (abandoned || !sc.picture) {
        sc.engine.close();
        renderer_.releaseVideoFrame(slot, true);  // the last frame (if any) stays until the next slide
    }
    if (openOk) *openOk = ok && !abandoned;
    return true;
}

void App::pictureClipOpened(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture || !isSlideshowClip(sc.path)) {  // the screen moved on meanwhile
        stopPictureClip(slot, true);
        return;
    }
    if (sc.engine.audioOnly()) {  // a sound-only .webm: nothing to show, so it is not a picture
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
    sc.engine.setVolume(sc.volume);  // the screen's own volume / mute, as a video's audio
    sc.engine.setMuted(true);        // (silent until its first frame is on the screen)
    sc.engine.setPaused(false);      // it plays like a GIF, also while the slideshow is paused
    renderer_.setPixelAspect(slot, sc.engine.pixelAspect());
    sc.picClipDuration = sc.engine.duration();
    sc.show.onClipLoaded(sc.picClipDuration);
    sc.picName = pictureDisplayName(sc.path);
    sc.pic.reset();
    sc.picNext.reset();
    sc.picNextPath.clear();
    PIXELVR_LOG_INFO("Picture: clip %s on screen %d (%dx%d, %.1f s)",
                     log::shown(VaultManager::forLog(sc.path)).c_str(), slot + 1, sc.engine.width(), sc.engine.height(),
                     sc.picClipDuration);
}

void App::pictureClipFailed(int slot, bool network) {
    ScreenState& sc = screens_[slot];
    const std::string why = sc.engine.lastError();
    const bool hadFrame = sc.picClipReady;  // (a clip that failed after its first frame keeps that frame)
    stopPictureClip(slot, true);  // (an engine that decoded nothing still goes; a held frame stays)
    sc.picClip = false;
    sc.picClipReady = false;
    sc.picClipDuration = 0.0;
    // A network failure pauses the slideshow (as for a picture) instead of failing through the whole
    // share; an unreadable clip (a decoder that gave up) is skipped by a running slideshow.
    PIXELVR_LOG_WARN("Picture: clip on screen %d: %s", slot + 1, log::shown(why).c_str());
    if (!sc.pic && !hadFrame) uploadPicturePlaceholder(renderer_, slot);  // (a still that was on show stays)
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

// Every press counts: the folder index moves at once (the dock's "4 / 48" says so, even while a decode
// runs), and the decode for the final position starts once the presses settle. A press that arrives
// while a picture is still being decoded cancels that stale read (a network read aborts cleanly) instead
// of queueing behind it. Before the folder has finished listing, presses are kept and replayed.
void App::pictureStep(int slot, int dir) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture || dir == 0) return;
    if (sc.show.count() <= 1) {
        sc.picStepPending += dir;  // (the worker is still listing; pictureFolderListed replays it)
        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.35f);  // (the press was felt)
        return;
    }
    applyPictureStep(slot, dir);
}

void App::applyPictureStep(int slot, int delta) {
    ScreenState& sc = screens_[slot];
    if (delta == 0 || sc.show.count() <= 1) return;
    if (sc.show.step(delta) < 0) return;
    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
    // The picture that was wanted is no longer it: stop its read and its lookahead, keep what is on
    // screen. (The decode for the new index starts in updatePictures after a short settle, so holding
    // the stick / tapping three times costs one decode, not one per press.)
    const bool wasBusy = sc.picJob != nullptr;  // (a decode in flight: the settle lets a burst coalesce)
    if (sc.picJob) {  // (also a decode that just finished for the index we left: its result is stale)
        sc.picJob->cancel.store(true);
        sc.picJob.reset();
    }
    if (sc.picNextJob) sc.picNextJob->cancel.store(true);
    sc.picNextJob.reset();
    sc.picNext.reset();
    sc.picNextPath.clear();
    sc.picLoaded = false;  // (timers hold while the new picture is not on screen)
    sc.picLoadWanted = true;
    // A lone press starts at once; only a press that interrupts a decode waits for the burst to settle.
    sc.picStepAt = wasBusy ? std::chrono::steady_clock::now()
                           : std::chrono::steady_clock::now() - std::chrono::milliseconds(200);
}

void App::pictureFolderListed(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture || !sc.picListJob || !sc.picListJob->finished()) return;
    std::shared_ptr<FolderMediaJob> job = std::move(sc.picListJob);
    sc.picListJob.reset();
    picListLastMs_ = job->elapsedMs;
    std::vector<std::string> list = std::move(job->paths);
    const std::string here = sc.show.currentPath().empty() ? sc.path : sc.show.currentPath();
    const int at = static_cast<int>(std::find(list.begin(), list.end(), here) - list.begin());
    if (list.empty() || at >= static_cast<int>(list.size())) {
        sc.picStepPending = 0;  // (only this picture: there is nowhere to step)
        return;
    }
    sc.show.relist(std::move(list), at);
    PIXELVR_LOG_INFO("Picture: screen %d is in a folder of %d", slot + 1, sc.show.count());
    if (sc.picStepPending != 0) {
        const int d = sc.picStepPending;
        sc.picStepPending = 0;
        applyPictureStep(slot, d);
    }
}

void App::pictureToggleSlideshow(int slot) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture) return;
    sc.show.togglePlaying();
    char buf[48];
    if (sc.show.playing()) std::snprintf(buf, sizeof(buf), "Slideshow: every %d s", sc.show.intervalSec());
    else std::snprintf(buf, sizeof(buf), "Slideshow paused");
    renderer_.setScreenTitle(slot, buf, 2.0f);
}

void App::pictureTurn(int slot, int quarterTurnsCw) {
    ScreenState& sc = screens_[slot];
    if (!sc.picture || !sc.picLoaded || !sc.pic || sc.picJob) return;  // (one change at a time)
    const std::string path = sc.show.currentPath();
    const int now = (((pictureTurns_.count(path) ? pictureTurns_[path] : 0) + quarterTurnsCw) % 4 + 4) % 4;
    if (now == 0) pictureTurns_.erase(path);
    else pictureTurns_[path] = now;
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
    for (auto it = pictureTurns_.begin(); it != pictureTurns_.end();) {
        if (VaultManager::isPrivatePath(it->first)) it = pictureTurns_.erase(it);
        else ++it;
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

void App::updatePictures(float dt) {
#ifdef PIXELVR_HAVE_MEDIA
    // A clip open that was cancelled (a step or a close while the engine was in a network call) is
    // joined here once it returns, on every slot: a screen closed meanwhile still lets its engine go.
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        ScreenState& sc = screens_[slot];
        // (An abandoned video open on the same engine is joined by pollMediaOpens first: the engine is
        // still its thread's until then. This screen's slide then starts on the next frame.)
        if (!sc.picClipAbandoned || sc.openAbandoned || !reapPictureClipOpen(slot, nullptr)) continue;
        startPendingPictureClip(slot);
    }
#endif
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        ScreenState& sc = screens_[slot];
        if (!sc.picture) continue;
        pictureFolderListed(slot);   // (the worker's listing arrived: the folder, arrows, queued steps)
        if (!sc.picture) continue;
        pictureApplySettings(slot);  // (a change in Settings acts at once)
#ifdef PIXELVR_HAVE_MEDIA
        // A clip's open() finishing.
        if (sc.picClipOpening) {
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
            if (ok) pictureClipOpened(slot);
            else pictureClipFailed(slot, isRemotePath(sc.path));
            if (!sc.picture) continue;
        }
        if (sc.picClip) {
            // .webm clip: play it on the video engine; the slideshow's own timing stays in the controller.
            auto pumpFrame = [&]() -> bool {
                if (sc.engine.needsFrameRelease()) {
                    renderer_.releaseVideoFrame(slot, true);  // seeking: keep the picture up
                    sc.engine.confirmFrameRelease();
                }
                if (sc.engine.drmActive()) {
                    if (sc.engine.latestDrmFrame(sc.drmFrame)) {
                        renderer_.updateVideoDmabuf(sc.drmFrame, slot);
                        return true;
                    }
                } else if (sc.engine.latestFrame(sc.frame)) {
                    renderer_.updateVideoTexture(sc.frame.width, sc.frame.height, sc.frame.y.data(), sc.frame.uv.data(),
                                                 sc.frame.colorspace, sc.frame.fullRange, slot);
                    return true;
                }
                return false;
            };
            if (!sc.picClipReady) {
                // The clip's first frame: from now on the screen shows video (the still underneath goes).
                const bool got = pumpFrame();
                if (!got) {
                    if (sc.engine.decoderFailed() || sc.engine.eof()) {  // no picture will come (nothing decoded)
                        pictureClipFailed(slot, isRemotePath(sc.path));
                        continue;
                    }
                    if (playbackPausedForAbsence_.load(std::memory_order_relaxed)) {
                        sc.engine.setMuted(true);
                        if (!sc.engine.paused()) sc.engine.setPaused(true);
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
                sc.picClipReady = true;
                sc.picLoaded = true;
                sc.picFrameUp = -1;
                sc.pic.reset();
                sc.picName = pictureDisplayName(sc.path);
                // Like an animated GIF, the clip keeps playing while the slideshow is paused; it is only
                // silent then (a paused picture screen plays no sound). Its audio follows the screen's
                // mute / volume from now on.
                sc.engine.setMuted(sc.muted || !sc.show.playing() ||
                                   playbackPausedForAbsence_.load(std::memory_order_relaxed));
                renderer_.setScreenTitle(slot, std::string(), 0.0f);
                const int cw = sc.engine.width(), ch = sc.engine.height();
                const float aspect = ch > 0 ? sc.engine.pixelAspect() * static_cast<float>(cw) / static_cast<float>(ch)
                                            : sc.picAspect;
                if (std::fabs(aspect - sc.picAspect) > 0.002f) {
                    sc.picAspect = aspect;
                    if (arrangementActive_ && inArrangement(slot)) applyArrangement(arrangement_);
                }
            } else {
                pumpFrame();
                // A decoder that gives up mid-clip never sets eof (it waits for a seek): without this
                // the last frame would stay up and the slideshow would never move on. A corrupt file
                // is not a network error, so a running slideshow skips it instead of pausing the share.
                if (!sc.engine.eof() && sc.engine.decoderFailed()) {
                    pictureClipFailed(slot, false);
                    continue;
                }
            }
            // The headset is off (pause-on-removal): the clip holds with the slideshow until it is back.
            if (playbackPausedForAbsence_.load(std::memory_order_relaxed)) {
                sc.engine.setMuted(true);
                if (!sc.engine.paused()) sc.engine.setPaused(true);
                continue;
            }
            // Its end: an animated-GIF-like "play once, then next" when the slideshow runs, else a loop
            // (exactly what a GIF does: a paused slideshow keeps it animating but never advances). The
            // clip is never held paused; only its sound is off while the slideshow is paused.
            const bool eof = sc.engine.eof();
            if (eof && !sc.picClipEofSeen) {
                sc.picClipEofSeen = true;
                const SlideshowController::ClipEndAction end = sc.show.onClipEnded();
                if (end.advanceSlide) {
                    startPictureLoad(slot);
                    continue;
                }
                if (end.restart) sc.engine.seek(0.0);  // (eof clears once the seek is applied)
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
            if (!job->isTurn && job->path != sc.show.currentPath()) {
                // A decode of a slide the folder has already left (a step raced its finish): never show
                // it under the new counter; the new slide is loaded (at once if the presses settled).
                sc.picLoadWanted = true;
                continue;
            }
            if (job->ok && !job->result.frames.empty()) {
                sc.pic = std::make_shared<DecodedPicture>(std::move(job->result));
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
        // A step (or a folder that just listed) wants the current slide decoded: start after a short
        // settle so a burst of presses costs one decode. A prefetched picture is shown at once.
        if (sc.picLoadWanted && !sc.picJob) {
            const auto settle = std::chrono::steady_clock::now() - sc.picStepAt;
            if (settle >= std::chrono::milliseconds(120)) {
                sc.picLoadWanted = false;
                startPictureLoad(slot);
                continue;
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
        // Slideshow and GIF timing.
        const SlideshowController::TickResult r = sc.show.tick(dt, true);
        if (r.advanceSlide) {
            startPictureLoad(slot);
            continue;
        }
        if (r.frameChanged && sc.pic->animated) {
            const int f = std::clamp(sc.show.frameIndex(), 0, static_cast<int>(sc.pic->frames.size()) - 1);
            if (f != sc.picFrameUp) {
                const PictureFrame& fr = sc.pic->frames[static_cast<std::size_t>(f)];
                renderer_.requestPictureFrame(slot, sc.pic, fr.rgba.data(), fr.rgba.size(), sc.pic->width,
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
                const auto it = pictureTurns_.find(nextPath);
                sc.picNextJob = startPictureDecode(nextPath, decodeOptionsFor(nextPath, it == pictureTurns_.end() ? 0 : it->second));
            }
        }
    }
}

// The filmstrip under the dock (docs/PICTURE_VIEWER.md): the current item's place in the folder, the
// window of seven (only those are drawn), and their thumbnails from ThumbnailCache. Local and vault
// thumbnails are asked for with high priority (they are visible); a network file goes through
// requestRemote, so the cache's one-at-a-time rule, its pause while a network video plays, and the
// visible-first ordering all still hold. A folder may hold 600+ photos: only the window is touched.
void App::updateFilmstrip(int slot) {
    ScreenState& sc = screens_[slot];
    const std::vector<std::string>* items = nullptr;
    int current = -1;
    if (sc.picture) {
        items = &sc.show.items();
        current = sc.show.index();
    } else if (sc.videoPlaylist && sc.open && !sc.web) {
        items = &sc.folderVideos;
        const auto it = std::find(items->begin(), items->end(), sc.path);
        if (it != items->end()) current = static_cast<int>(it - items->begin());
    }
    VulkanRenderer::Filmstrip f;
    if (items == nullptr || current < 0 || items->size() < 2) {
        renderer_.setFilmstrip(std::move(f));  // (no filmstrip: one item is not a folder to jump in)
        return;
    }
    const int n = static_cast<int>(items->size());
    if (sc.strip.count() != n) sc.strip.setItems(n, current);
    else if (sc.strip.current() != current) sc.strip.setCurrent(current);  // (a step re-centres the strip)

    f.active = true;
    f.count = n;
    f.first = sc.strip.first();
    f.visible = sc.strip.visible();
    f.current = current;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%d / %d", current + 1, n);
    f.counter = buf;
    f.paths.resize(static_cast<std::size_t>(f.visible));
    int uploaded = 0;  // at most two new thumbnails per frame: a fast slide never holds the frame
    for (int i = 0; i < f.visible; ++i) {
        const int idx = sc.strip.itemAt(i);
        if (idx < 0) continue;
        const std::string& path = (*items)[static_cast<std::size_t>(idx)];
        f.paths[static_cast<std::size_t>(i)] = path;
#ifdef PIXELVR_HAVE_FREETYPE
        if (isRemotePath(path)) thumbnailCache_.requestRemote(path, 0, 0, true);
        else thumbnailCache_.request(path, true);
        if (renderer_.stripThumbReady(i, path)) continue;  // (always asked for: a reel is cheap to keep current)
        if (uploaded >= 2) {
            f.paths[static_cast<std::size_t>(i)].clear();  // (its well shows until the next frames)
            continue;
        }
        std::vector<uint8_t> rgba;
        if (thumbnailCache_.get(path, rgba)) {
            ++uploaded;
            renderer_.updateStripThumbnail(i, path, rgba.data(), ThumbnailCache::kWidth, ThumbnailCache::kHeight);
        }
#endif
    }
    renderer_.setFilmstrip(std::move(f));
}

// A thumbnail click (trigger / A): that item on the screen. A picture is loaded like a step (the strip's
// counter and highlight move at once); a playlist video opens on the same screen, the playlist intact.
void App::selectFilmstripItem(int slot, int item) {
    ScreenState& sc = screens_[slot];
    if (item < 0) return;
    if (sc.picture) {
        if (item == sc.show.index() || !sc.show.jumpTo(item)) return;
        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
        const bool wasBusy = sc.picJob != nullptr;
        if (sc.picJob) {  // (a stale decode, finished or not: this jump leaves that slide)
            sc.picJob->cancel.store(true);
            sc.picJob.reset();
        }
        if (sc.picNextJob) sc.picNextJob->cancel.store(true);
        sc.picNextJob.reset();
        sc.picNext.reset();
        sc.picNextPath.clear();
        sc.picLoaded = false;
        sc.picLoadWanted = true;
        sc.picStepAt = wasBusy ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::now() - std::chrono::milliseconds(200);
        return;
    }
    if (sc.videoPlaylist && item < static_cast<int>(sc.folderVideos.size())) {
        const std::string target = sc.folderVideos[static_cast<std::size_t>(item)];
        if (target == sc.path) return;
        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
        loadMedia(target, slot, false, true);
    }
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
            // A .webm clip: the picture dock stays, with the clip's details (no track picker, no timeline).
            std::snprintf(buf, sizeof(buf), "%d x %d", sc.engine.width(), sc.engine.height());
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
            const auto it = pictureTurns_.find(sc.show.currentPath());
            if (it != pictureTurns_.end() && it->second != 0) {
                std::snprintf(buf, sizeof(buf), "  \xC2\xB7  %d\xC2\xB0", it->second * 90);
                d.info += buf;
            }
            if (p.projectionHint == PictureProjectionHint::Equirect360) d.info += "  \xC2\xB7  360";
            else if (p.projectionHint == PictureProjectionHint::Equirect180) d.info += "  \xC2\xB7  180";
        }
        // The slideshow's pause is a state, not a moment: say so in the dock while it lasts (the centre
        // Play/Pause button's icon says it too; A / the controller play-pause toggles it).
        if (sc.picLoaded && !sc.show.playing()) d.info = "Slideshow paused";
    }
    renderer_.setPictureDock(d);
}

}  // namespace pixelvr
