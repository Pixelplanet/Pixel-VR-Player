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

constexpr int kPictureMaxDimension = 4096;  // a still fits in 4096 x 4096 (the texture's size on the GPU)

PictureDecodeOptions decodeOptionsFor(const std::string& path, int turns) {
    PictureDecodeOptions o;
    o.maxDimension = kPictureMaxDimension;
    o.extraQuarterTurnsCw = turns;
    o.nameHint = pictureDisplayName(path);
    return o;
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
    // The folder's pictures, in the file browser's order (also a network share's), start at this one.
    std::vector<std::string> list = collectFolderMedia(path, FolderMediaKind::Pictures, browser_);
    int at = static_cast<int>(std::find(list.begin(), list.end(), path) - list.begin());
    if (list.empty() || at >= static_cast<int>(list.size())) {
        list = {path};
        at = 0;
    }
    sc.picture = true;
    sc.open = true;
    sc.opening = false;
    sc.path = path;
    sc.projection = 0;
    sc.stereo = 0;
    sc.muted = false;
    sc.picLoaded = false;
    sc.pic.reset();
    sc.picNext.reset();
    sc.picNextJob.reset();
    sc.picNextPath.clear();
    sc.picFirst = true;
    sc.picFrameUp = -1;
    sc.picAspect = 16.0f / 9.0f;
    sc.show.reset();
    sc.show.setFolder(std::move(list), at, false);  // (a slideshow starts only when asked: Play)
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
    // A dark 16:9 placeholder, so the screen exists (with its "Loading..." text) until the picture arrives.
    {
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
        renderer_.updateWebFrame(slot, kPlaceholder.data(), 64, 36);
    }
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
    if (sc.picJob) sc.picJob->cancel.store(true);
    if (sc.picNextJob) sc.picNextJob->cancel.store(true);
    sc.picJob.reset();
    sc.picNextJob.reset();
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
    renderer_.updateWebFrame(slot, p.frames[0].rgba.data(), p.width, p.height);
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
    PIXELVR_LOG_INFO("Picture: showing %s on screen %d (%dx%d%s)",
                     log::shown(VaultManager::forLog(sc.show.currentPath())).c_str(), slot + 1, p.width, p.height,
                     p.animated ? ", animated" : "");
}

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
    if (!sc.picture || sc.show.count() <= 1) return;
    if (sc.show.step(dir) < 0) return;
    xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.02f, 0.0f, 0.4f);
    startPictureLoad(slot);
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
    for (int slot = 0; slot < VulkanRenderer::kMaxVideoSlots; ++slot) {
        ScreenState& sc = screens_[slot];
        if (!sc.picture) continue;
        pictureApplySettings(slot);  // (a change in Settings acts at once)
        // A decode or turn that has finished.
        if (sc.picJob && sc.picJob->finished()) {
            std::shared_ptr<PictureJob> job = std::move(sc.picJob);
            sc.picJob.reset();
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
                renderer_.updateWebFrame(slot, sc.pic->frames[static_cast<std::size_t>(f)].rgba.data(), sc.pic->width,
                                         sc.pic->height);
                sc.picFrameUp = f;
            }
        }
        // Decode the next still ahead, a little into this one's time (never while a network stream plays).
        if (sc.show.playing() && sc.show.count() > 1 && !sc.pic->animated && !sc.picNextJob && !sc.picNext &&
            sc.show.slideElapsedSec() > 0.3 * sc.show.intervalSec()) {
            const int n = sc.show.count();
            const std::string& nextPath = sc.show.items()[static_cast<std::size_t>((sc.show.index() + 1) % n)];
            // (A .gif is not decoded ahead: an animation is not kept as the next picture, so it would be wasted work.)
            const bool likelyGif = nextPath.size() >= 4 && (nextPath.compare(nextPath.size() - 4, 4, ".gif") == 0 ||
                                                            nextPath.compare(nextPath.size() - 4, 4, ".GIF") == 0);
            if (!likelyGif && (!isRemotePath(nextPath) || netplay::openStreams() == 0)) {
                const auto it = pictureTurns_.find(nextPath);
                sc.picNextJob = startPictureDecode(nextPath, decodeOptionsFor(nextPath, it == pictureTurns_.end() ? 0 : it->second));
            }
        }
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
        if (!sc.picLoaded || !sc.pic) {
            d.info = sc.picJob && sc.picJob->isTurn ? "Turning..." : "Loading...";
        } else {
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
    }
    renderer_.setPictureDock(d);
}

}  // namespace pixelvr
