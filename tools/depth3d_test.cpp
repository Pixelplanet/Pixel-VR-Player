#include "app/app.hpp"
#include "gfx/dock_layout.hpp"
#include "gfx/text_atlas.hpp"
#include "gfx/ui_tokens.hpp"
#include "media/depth3d.hpp"
#include "media/depth3d_still.hpp"
#include "media/depth3d_temporal_state.hpp"
#include "ui/button_labels.hpp"
#include "ui/settings_menu.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <ctime>
#include <unistd.h>
#include <vector>

#ifdef PIXELVR_HAVE_NCNN_DEPTH
#include <mat.h>
#endif

using namespace pixelvr;

static bool ppmToken(std::istream& f, std::string& token) {
    token.clear();
    char ch = 0;
    while (f.get(ch)) {
        if (ch == '#') {
            std::string comment;
            std::getline(f, comment);
            continue;
        }
        if (!std::isspace(static_cast<unsigned char>(ch))) {
            token += ch;
            break;
        }
    }
    while (f.get(ch) && !std::isspace(static_cast<unsigned char>(ch))) token += ch;
    return !token.empty();
}

static bool readPpm(const std::string& path, RgbImage& im) {
    std::ifstream f(path, std::ios::binary);
    std::string token;
    if (!f || !ppmToken(f, token) || token != "P6" || !ppmToken(f, token)) return false;
    im.width = std::atoi(token.c_str());
    if (!ppmToken(f, token)) return false;
    im.height = std::atoi(token.c_str());
    if (!ppmToken(f, token) || token != "255" || im.width < 2 || im.height < 2) return false;
    im.pixels.resize(static_cast<size_t>(im.width) * im.height * 3);
    f.read(reinterpret_cast<char*>(im.pixels.data()), static_cast<std::streamsize>(im.pixels.size()));
    return f.gcount() == static_cast<std::streamsize>(im.pixels.size());
}

static bool writePpm(const std::string& path, const RgbImage& im) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f << "P6\n" << im.width << ' ' << im.height << "\n255\n";
    f.write(reinterpret_cast<const char*>(im.pixels.data()), static_cast<std::streamsize>(im.pixels.size()));
    return static_cast<bool>(f);
}

static Nv12Frame toNv12(const RgbImage& rgb) {
    Nv12Frame frame;
    frame.width = rgb.width & ~1;
    frame.height = rgb.height & ~1;
    frame.colorspace = 1;
    frame.fullRange = false;
    frame.y.resize(static_cast<size_t>(frame.width) * frame.height);
    frame.uv.resize(static_cast<size_t>(frame.width) * frame.height / 2);
    auto ch = [&](int x, int y, int c) {
        return rgb.pixels[(static_cast<size_t>(y) * rgb.width + x) * 3 + c] / 255.0f;
    };
    for (int y = 0; y < frame.height; ++y) {
        for (int x = 0; x < frame.width; ++x) {
            const float r = ch(x, y, 0), g = ch(x, y, 1), b = ch(x, y, 2);
            const float yy = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            frame.y[static_cast<size_t>(y) * frame.width + x] =
                static_cast<uint8_t>(std::lround(16.0f + 219.0f * yy));
        }
    }
    for (int y = 0; y < frame.height; y += 2) {
        for (int x = 0; x < frame.width; x += 2) {
            float cb = 0.0f, cr = 0.0f;
            for (int oy = 0; oy < 2; ++oy) {
                for (int ox = 0; ox < 2; ++ox) {
                    const float r = ch(x + ox, y + oy, 0), g = ch(x + ox, y + oy, 1), b = ch(x + ox, y + oy, 2);
                    const float yy = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                    cb += (b - yy) / (2.0f * (1.0f - 0.0722f)) * 0.25f;
                    cr += (r - yy) / (2.0f * (1.0f - 0.2126f)) * 0.25f;
                }
            }
            const size_t i = static_cast<size_t>(y / 2) * frame.width + x;
            frame.uv[i] = static_cast<uint8_t>(std::clamp(std::lround(128.0f + 224.0f * cb), 0L, 255L));
            frame.uv[i + 1] = static_cast<uint8_t>(std::clamp(std::lround(128.0f + 224.0f * cr), 0L, 255L));
        }
    }
    return frame;
}

static std::vector<uint8_t> toRgba512x288(const RgbImage& rgb) {
    std::vector<uint8_t> out(static_cast<size_t>(kDepth3DWidth) * kDepth3DHeight * 4);
    const float sx = static_cast<float>(rgb.width) / static_cast<float>(kDepth3DWidth);
    const float sy = static_cast<float>(rgb.height) / static_cast<float>(kDepth3DHeight);
    for (int y = 0; y < kDepth3DHeight; ++y) {
        const int srcY = std::clamp(static_cast<int>((y + 0.5f) * sy), 0, rgb.height - 1);
        for (int x = 0; x < kDepth3DWidth; ++x) {
            const int srcX = std::clamp(static_cast<int>((x + 0.5f) * sx), 0, rgb.width - 1);
            const size_t si = (static_cast<size_t>(srcY) * rgb.width + srcX) * 3;
            const size_t di = (static_cast<size_t>(y) * kDepth3DWidth + x) * 4;
            out[di + 0] = rgb.pixels[si + 0];
            out[di + 1] = rgb.pixels[si + 1];
            out[di + 2] = rgb.pixels[si + 2];
            out[di + 3] = 255;
        }
    }
    return out;
}

static bool selfTestDisparityAndFade() {
    // 1. Verify defaults follow comfort feedback vs the earlier prototype
    //    (old: strength=0.50, zeroPlane=0.85, farCap=0.60%, nearCap=0.15%).
    Depth3DParams oldP;
    oldP.strength = 0.50f;
    oldP.zeroPlane = 0.85f;
    oldP.maxFarUv = 0.0060f;
    oldP.maxNearUv = 0.0015f;

    Depth3DParams defP;
    const float oldFar = depth3dEvalDisparityUv(0.0f, oldP);
    const float oldNear = depth3dEvalDisparityUv(1.0f, oldP);
    const float defFar = depth3dEvalDisparityUv(0.0f, defP);
    const float defNear = depth3dEvalDisparityUv(1.0f, defP);
    const float defZero = depth3dEvalDisparityUv(defP.zeroPlane, defP);

    if (!(defFar < 0.0f && defNear > 0.0f && std::fabs(defZero) < 1e-6f)) {
        std::fprintf(stderr, "self-test FAILED (sign): far=%.6f near=%.6f zero=%.6f\n", defFar, defNear, defZero);
        return false;
    }
    if (!(std::fabs(defFar) < std::fabs(oldFar) && defNear > oldNear &&
          (std::fabs(defFar) + defNear) < (std::fabs(oldFar) + oldNear))) {
        std::fprintf(stderr, "self-test FAILED (comfort defaults): old=(%.5f, %.5f) new=(%.5f, %.5f)\n",
                     oldFar, oldNear, defFar, defNear);
        return false;
    }

    // 2. Increasing the displayed percentage brings more of the depth range in front.
    const int plane = static_cast<int>(Depth3DSliderId::ScreenPlane);
    const Depth3DSliderSpec& spec = depth3dSliderSpec(plane);
    float prevNear = -1.0f, prevFarMag = 1e9f;
    int prevFrontPercent = 0;
    for (int step = 0; step < spec.count; ++step) {
        Depth3DParams p = defP;
        depth3dSliderSetValue(p, plane, spec.values[step]);
        p.maxNearUv = 0.01f;
        p.maxFarUv = 0.01f;
        const int frontPercent = std::atoi(depth3dSliderFormatValue(p, plane).c_str());
        const float n = depth3dEvalDisparityUv(1.0f, p);
        const float fMag = std::fabs(depth3dEvalDisparityUv(0.0f, p));
        if (!(frontPercent > prevFrontPercent && n > prevNear && fMag < prevFarMag)) {
            std::fprintf(stderr, "self-test FAILED (screen distance direction at step %d)\n", step);
            return false;
        }
        prevFrontPercent = frontPercent;
        prevNear = n;
        prevFarMag = fMag;
    }

    // 3. Caps clamp at strength=2.0, low-end cap steps clamp even at default strength=0.40,
    //    and strength=0 gives zero disparity.
    Depth3DParams maxP = defP;
    maxP.strength = 2.0f;
    if (std::fabs(depth3dEvalDisparityUv(0.0f, maxP) + maxP.maxFarUv) > 1e-6f ||
        std::fabs(depth3dEvalDisparityUv(1.0f, maxP) - maxP.maxNearUv) > 1e-6f) {
        std::fprintf(stderr, "self-test FAILED (caps at strength=2.0)\n");
        return false;
    }
    Depth3DParams tightP = defP;
    tightP.maxNearUv = 0.0005f;
    tightP.maxFarUv = 0.0010f;
    if (std::fabs(depth3dEvalDisparityUv(1.0f, tightP) - 0.0005f) > 1e-6f ||
        std::fabs(depth3dEvalDisparityUv(0.0f, tightP) + 0.0010f) > 1e-6f) {
        std::fprintf(stderr, "self-test FAILED (low caps binding at default strength)\n");
        return false;
    }
    Depth3DParams zeroP = defP;
    zeroP.strength = 0.0f;
    if (depth3dEvalDisparityUv(0.0f, zeroP) != 0.0f || depth3dEvalDisparityUv(1.0f, zeroP) != 0.0f) {
        std::fprintf(stderr, "self-test FAILED (strength=0)\n");
        return false;
    }

    // 4. Push-constant packing round-trip across slider range (including 0.05% step).
    for (float nearUv : {0.0f, 0.0005f, 0.0010f, 0.0015f, 0.0025f, 0.0050f, 0.0100f}) {
        for (float eg : {0.0f, 0.25f, 0.50f, 0.75f, 1.0f}) {
            const float packed = depth3dPackNearAndGuard(nearUv, eg);
            float uNear = -1.0f, uEg = -1.0f;
            depth3dUnpackNearAndGuard(packed, uNear, uEg);
            if (std::fabs(uNear - nearUv) > 1e-5f || std::fabs(uEg - eg) > 1e-3f) {
                std::fprintf(stderr, "self-test FAILED (pack round-trip): in=(%.5f,%.2f) out=(%.5f,%.3f)\n",
                             nearUv, eg, uNear, uEg);
                return false;
            }
        }
    }

    // 5. Smoothing & edge-guard curves match default values and monotonicity.
    if (std::fabs(depth3dTemporalAlpha(0.50f) - 0.55f) > 1e-5f ||
        !(depth3dTemporalAlpha(0.0f) > depth3dTemporalAlpha(0.5f) &&
          depth3dTemporalAlpha(0.5f) > depth3dTemporalAlpha(1.0f))) {
        std::fprintf(stderr, "self-test FAILED (temporal alpha)\n");
        return false;
    }
    if (std::fabs(depth3dBlendDurationScale(0.50f) - 1.0f) > 1e-5f ||
        !(depth3dBlendDurationScale(0.0f) < depth3dBlendDurationScale(0.5f) &&
          depth3dBlendDurationScale(0.5f) < depth3dBlendDurationScale(1.0f))) {
        std::fprintf(stderr, "self-test FAILED (blend scale)\n");
        return false;
    }
    float cliff = 0.0f, border = 0.0f;
    depth3dEdgeGuardTerms(0.50f, cliff, border);
    if (std::fabs(cliff - 0.15f) > 1e-4f || std::fabs(border - 0.02f) > 1e-4f) {
        std::fprintf(stderr, "self-test FAILED (edge guard default): cliff=%.4f border=%.4f\n", cliff, border);
        return false;
    }

    // 6. Smooth 0.3 s fade in, fade out, mid-fade reversal, and linear cap scaling.
    float fade = 0.0f;
    const float dt90 = 1.0f / 90.0f;
    for (int i = 0; i < 13; ++i) fade = depth3dAdvanceFade(fade, true, dt90);
    if (!(fade > 0.45f && fade < 0.52f)) {
        std::fprintf(stderr, "self-test FAILED (fade halfway): %.4f\n", fade);
        return false;
    }
    // Mid-fade reversal back down.
    const float peak = fade;
    fade = depth3dAdvanceFade(fade, false, dt90);
    if (!(fade < peak && fade > 0.0f)) {
        std::fprintf(stderr, "self-test FAILED (fade reversal): %.4f vs %.4f\n", fade, peak);
        return false;
    }
    for (int i = 0; i < 40; ++i) fade = depth3dAdvanceFade(fade, true, dt90);
    if (std::fabs(fade - 1.0f) > 1e-6f) {
        std::fprintf(stderr, "self-test FAILED (fade full on): %.6f\n", fade);
        return false;
    }
    for (int i = 0; i < 40; ++i) fade = depth3dAdvanceFade(fade, false, dt90);
    if (std::fabs(fade - 0.0f) > 1e-6f) {
        std::fprintf(stderr, "self-test FAILED (fade full off): %.6f\n", fade);
        return false;
    }
    if (depth3dAdvanceFade(0.4f, true, 0.0f) != 0.4f || depth3dAdvanceFade(0.4f, true, -0.1f) != 0.4f) {
        std::fprintf(stderr, "self-test FAILED (fade non-positive dt)\n");
        return false;
    }
    // Even when capped at strength=2.0, fade=0.5 halves the capped disparity linearly.
    const float halfFar = depth3dEvalDisparityUv(0.0f, maxP, 0.5f);
    const float halfNear = depth3dEvalDisparityUv(1.0f, maxP, 0.5f);
    if (std::fabs(halfFar + 0.5f * maxP.maxFarUv) > 1e-6f ||
        std::fabs(halfNear - 0.5f * maxP.maxNearUv) > 1e-6f) {
        std::fprintf(stderr, "self-test FAILED (fade scales caps): far=%.6f near=%.6f\n", halfFar, halfNear);
        return false;
    }

    std::printf("SELFTEST disparity_and_fade=OK def_far=%.3f%%/eye def_near=+%.3f%%/eye\n",
                defFar * 100.0f, defNear * 100.0f);
    return true;
}

#ifdef PIXELVR_HAVE_MEDIA
namespace pixelvr {
struct Depth3DAppTest {
    static bool panelPasses() {
        VulkanRenderer renderer;
        const auto check = [&](bool layerExpected, const char* label) {
            const int layerDraws = renderer.panelPassOwnsUi(true);
            const int eyeDraws = renderer.panelPassOwnsUi(false);
            if (layerDraws == static_cast<int>(layerExpected) && layerDraws + eyeDraws == 1) return true;
            std::fprintf(stderr, "self-test FAILED (dock pass routing: %s, layer %d, per eye %d)\n",
                         label, layerDraws, eyeDraws);
            return false;
        };

        if (!check(false, "no UI layer")) return false;
        renderer.uiLayerReady_ = true;
        if (!check(true, "2D video")) return false;

        constexpr int slot = 1;
        renderer.setVideoDepthConfig(slot, true, Depth3DParams{});
        if (!check(true, "waiting for first depth map")) return false;
        // Simulate an uploaded map on a secondary screen without creating GPU resources.
        auto& video = renderer.videoSlots_[slot];
        video.depthViews[0] = reinterpret_cast<VkImageView>(uintptr_t{1});
        video.depthState.onMapUploaded(true, -1.0f);
        renderer.advanceVideoDepth(slot, kDepth3DFadeSeconds);
        if (!renderer.depth3dActive(slot)) {
            std::fprintf(stderr, "self-test FAILED (dock pass routing: synthetic depth inactive)\n");
            return false;
        }
        if (!check(true, "stereo video with UI layer")) return false;
        renderer.setUiLayerEnabled(false);
        if (!check(false, "stereo video in eye buffers")) return false;
        renderer.setUiLayerEnabled(true);
        renderer.setVideoDepthConfig(slot, false, Depth3DParams{});
        if (!check(true, "depth fading out")) return false;

        std::printf("SELFTEST dock_pass_routing=OK (6 cases)\n");
        return true;
    }

    // A real slideshow over a folder with pictures and clips (the App's own code, no GPU): the videos' 3D stays
    // with the slideshow, pictures have their own switch, and neither touches the other's.
    static bool mixedFolder(const std::filesystem::path& scratch, const std::string& model) {
        using namespace std::chrono_literals;
        namespace fs = std::filesystem;
        int cases = 0;
        const auto check = [&](bool ok, const char* label) {
            ++cases;
            if (!ok) std::fprintf(stderr, "self-test FAILED (mixed folder: %s)\n", label);
            return ok;
        };
        const fs::path dir = scratch / "mixed";
        fs::create_directories(dir);
        bool ok = true;
        const auto bmp = [&](const char* name) {
            constexpr int w = 48, h = 32;
            std::vector<uint8_t> f(54 + w * h * 3, 90);
            const auto le = [&](size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) f[at + i] = static_cast<uint8_t>(v >> (8 * i)); };
            std::fill(f.begin(), f.begin() + 54, uint8_t{0});
            f[0] = 'B'; f[1] = 'M';
            le(2, static_cast<uint32_t>(f.size())); le(10, 54); le(14, 40); le(18, w); le(22, h);
            f[26] = 1; f[28] = 24;
            std::ofstream(dir / name, std::ios::binary).write(reinterpret_cast<const char*>(f.data()), static_cast<std::streamsize>(f.size()));
        };
        const auto clip = [&](const char* name) {
            std::ofstream out(dir / name, std::ios::binary);
            out << "YUV4MPEG2 W64 H36 F25:1 Ip A1:1 C420jpeg\n";
            const std::string pixels(64 * 36 * 3 / 2, static_cast<char>(128));
            for (int i = 0; i < 50; ++i) out << "FRAME\n" << pixels;
        };
        bmp("1 photo.png");
        clip("2 clip.webm");
        bmp("3 photo.png");
        clip("4 clip.webm");
        bmp("5 view_sbs.png");
        clip("6 clip_sbs.webm");
        std::vector<std::string> list;
        for (const auto& e : fs::directory_iterator(dir)) list.push_back(e.path().string());
        std::sort(list.begin(), list.end());

        App app;
        app.depth3dModelParam_ = model;
        app.refreshDepth3dModelStatus(std::chrono::steady_clock::now(), true);
        app.settings_.setDepth3dSessionOverrides(false, -1.0f);
        app.settings_.setDepth3dEnabled(true);
        app.settings_.setDepth3dPicturesEnabled(false);
        auto& owner = app.depth3dOwnership_.activeScreen;
        App::ScreenState& sc = app.screens_[0];
        const auto frame = [&] {
            app.updatePictures(0.01f);
            app.releaseIneligibleDepth3DOwner();
        };
        const auto shown = [&](int index) {  // waits for that slide
            const auto deadline = std::chrono::steady_clock::now() + 8s;
            while (std::chrono::steady_clock::now() < deadline) {
                frame();
                if (sc.show.index() == index && sc.picLoaded) return true;
                std::this_thread::sleep_for(2ms);
            }
            return false;
        };
        app.openPicture(list[0], 0, false, &list);
        if (!check(shown(0) && app.depth3dDockMode(0) == Depth3DSlide::Still && owner == -1 &&
                       !app.depth3dEligibleForScreen(0),
                   "a picture has the pill and never takes the videos' worker")) return false;
        app.toggleDepth3DPictures();
        if (!check(app.settings_.depth3dPicturesEnabled() && app.settings_.depth3dEnabled() && owner == -1,
                   "the picture switch leaves the video one alone")) return false;
        app.toggleDepth3DPictures();
        app.pictureStep(0, 1);
        if (!check(shown(1) && app.depth3dDockMode(0) == Depth3DSlide::Clip && app.depth3dEligibleForScreen(0) && owner == 0,
                   "a clip claims 3D like an opened video")) return false;
        // The clip's frame on show goes to the depth worker once, and again after 3D was switched off and on over it.
        app.resetDepth3DInput(0);
        const auto sent = app.depth3dNextInput(0);
        if (!check(sent && sent->width == 64 && sent->y.size() == 64u * 36u && sent->uv.size() == 32u * 36u && sc.frame.y.empty(),
                   "the clip's frame goes to the worker")) return false;
        sc.depth3dLastSubmittedSerial = sent->serial;
        app.depth3dDropHeldFrame(0);
        if (!check(!app.depth3dNextInput(0) && sc.depth3dHeldFrame == sent, "once, and it is kept while it is on show")) return false;
        app.toggleDepth3D();
        const bool wentOff = owner == -1;
        app.toggleDepth3D();
        if (!check(wentOff && owner == 0 && app.depth3dNextInput(0) == sent,
                   "3D off and on over a held clip sends the same frame again")) return false;
        // The next slide loads: the clip's last frame stays up, in 3D, and the pill still works.
        auto& depth = app.renderer_.videoSlots_[0].depthState;
        const Depth3DParams params = app.depth3dEffectiveParams();
        app.updateDepth3DScreen(0, 0.01f, params);
        depth.onMapUploaded(true, -1.0f);
        app.updateDepth3DScreen(0, kDepth3DFadeSeconds, params);
        sc.show.step(1);
        app.startPictureLoad(0);
        app.releaseIneligibleDepth3DOwner();
        if (!check(!sc.picClip && app.depth3dClipFrameHeld(0) && !app.updateDepth3DScreen(0, 0.01f, params) &&
                       depth.isActive() && depth.fade == 1.0f && owner == 0,
                   "a clip's last frame keeps its depth while the next slide loads")) return false;
        app.toggleDepth3D();
        app.updateDepth3DScreen(0, 0.1f, params);
        if (!check(owner == -1 && !app.settings_.depth3dEnabled() && depth.isActive() && depth.fade < 1.0f,
                   "the pill works over that frame: off eases out")) return false;
        app.toggleDepth3D();
        app.releaseIneligibleDepth3DOwner();
        app.updateDepth3DScreen(0, 0.05f, params);
        if (!check(owner == 0 && app.settings_.depth3dEnabled() && depth.fade > 0.7f && app.depth3dNextInput(0) != nullptr,
                   "and on again")) return false;
        if (!check(shown(2) && app.depth3dDockMode(0) == Depth3DSlide::Still && owner == 0 && app.depth3dEffectiveEnabled() &&
                       !app.updateDepth3DScreen(0, 0.01f, app.depth3dEffectiveParams()),
                   "a picture in between keeps the worker but gets no video depth")) return false;
        app.depth3dDropHeldFrame(0);
        if (!check(!depth.hasDepth() && !sc.depth3dHeldFrame && !app.depth3dClipFrameHeld(0),
                   "the clip's depth and pixels go when the picture is up")) return false;
        if (!check(!app.depth3dOwnership_.onOpen(1, true, true) && owner == 0,
                   "another screen does not take it meanwhile")) return false;
        app.pictureStep(0, 1);
        if (!check(shown(3) && owner == 0 && app.updateDepth3DScreen(0, 0.01f, app.depth3dEffectiveParams()),
                   "the next clip is in 3D again")) return false;
        app.toggleDepth3D();
        if (!check(owner == -1 && !app.settings_.depth3dEnabled() && !app.settings_.depth3dPicturesEnabled(),
                   "off on a clip is the videos' off")) return false;
        app.pictureStep(0, -1);
        if (!check(shown(2), "back to a picture")) return false;
        app.pictureStep(0, 1);
        if (!check(shown(3) && owner == -1, "and stays off for the next clip")) return false;
        app.pictureClipFailed(0, false);  // (its decoder gives up: the slideshow is paused, the last frame stays)
        app.toggleDepth3D();
        app.releaseIneligibleDepth3DOwner();
        if (!check(!sc.picClip && app.depth3dDockMode(0) == Depth3DSlide::Clip && owner == 0 && app.depth3dNextInput(0) != nullptr,
                   "a clip that gave up still switches")) return false;
        app.pictureStep(0, 1);
        if (!check(shown(4) && owner == 0 && app.depth3dDockMode(0) == Depth3DSlide::None,
                   "a side-by-side picture has no pill")) return false;
        app.pictureStep(0, 1);
        if (!check(shown(5) && owner == 0 && app.depth3dDockMode(0) == Depth3DSlide::None && !app.depth3dEligibleForScreen(0),
                   "nor a side-by-side clip")) return false;
        app.closePicture(0);
        sc.open = false;
        app.releaseIneligibleDepth3DOwner();
        if (!check(owner == -1, "closing the slideshow frees the worker")) return false;

        // The model's files are there but damaged: the picture stays flat, the pill goes, Settings says why, and
        // the picture is not remembered as one that cannot be done (the files may be repaired).
        App flat;
        flat.depth3dModelParam_ = model;
        flat.depth3dPreferVulkan_ = false;
        flat.refreshDepth3dModelStatus(std::chrono::steady_clock::now(), true);
        flat.settings_.setDepth3dPicturesEnabled(true);
        flat.openPicture(list[0], 0, false, &list);
        const auto until = [&](const auto& done) {
            const auto deadline = std::chrono::steady_clock::now() + 8s;
            while (!done() && std::chrono::steady_clock::now() < deadline) {
                flat.updatePictures(0.01f);
                flat.updatePictureDepth(0.01f);
                std::this_thread::sleep_for(2ms);
            }
            return done();
        };
        ok = check(until([&] { return flat.depth3dWorker_ != nullptr; }), "the picture asks for its map") &&
             check(until([&] { return flat.pictureDepthJob_ == 0 && !flat.depth3dModelUsable(); }), "a damaged model gives up");
        for (int i = 0; i < 20; ++i) flat.updatePictureDepth(0.01f);
        flat.refreshDepth3dModelStatus(std::chrono::steady_clock::now(), true);
        ok = ok && check(flat.screens_[0].picLoaded && flat.depth3dDockMode(0) == Depth3DSlide::None &&
                             flat.pictureDepthMaps_.size() == 0 && flat.settings_.depth3dPicturesEnabled(),
                         "the picture stays, flat, and may be tried again");
        flat.settings_.open();
        flat.settings_.leaveRail();
        flat.settings_.selectRowWithAction(SettingsMenu::Action::EnterDepth3D);
        ok = ok && check(!flat.settings_.depth3dModelPresent() &&
                             flat.settings_.status().find("install the player again") != std::string::npos,
                         "Settings says what to do");
        // The user's own damaged model: installing again would not help, the folder has to go. Also once it is gone.
        const auto advice = [&] {
            flat.refreshDepth3dModelStatus(std::chrono::steady_clock::now(), true);
            flat.settings_.selectRowWithAction(SettingsMenu::Action::EnterDepth3D);
            const std::string& s = flat.settings_.status();
            return !flat.settings_.depth3dModelPresent() && s.find("Delete that folder") != std::string::npos &&
                   s.find("install the player again") == std::string::npos;
        };
        flat.depth3dUserModelParam_ = model;
        ok = ok && check(advice(), "a damaged model of the user's own: Settings says to delete it");
        fs::rename(model, model + ".off");
        ok = ok && check(advice(), "the same once its files are gone");
        fs::rename(model + ".off", model);
        flat.closePicture(0);
        flat.screens_[0].open = false;
        flat.settings_.setDepth3dPicturesEnabled(false);
        if (!ok) return false;
        std::printf("SELFTEST mixed_folder=OK cases=%d\n", cases);
        return true;
    }

    static bool run(const std::filesystem::path& scratch) {
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        const auto check = [](bool ok, const char* label) {
            if (!ok) std::fprintf(stderr, "self-test FAILED (app depth transitions: %s)\n", label);
            return ok;
        };

        // A flat clip for real asynchronous MediaEngine opens without a hardware
        // decoder. The fake model files satisfy eligibility without running inference.
        const auto clip = scratch / "flat-test.y4m";
        {
            std::ofstream out(clip, std::ios::binary);
            out << "YUV4MPEG2 W64 H36 F25:1 Ip A1:1 C420jpeg\n";
            const std::string pixels(64 * 36 * 3 / 2, static_cast<char>(128));
            for (int i = 0; i < 10; ++i) out << "FRAME\n" << pixels;
            if (!check(static_cast<bool>(out), "could not write test video")) return false;
        }
        const auto model = scratch / "available.ncnn.param";
        { std::ofstream param(model); param << "presence check"; }
        { std::ofstream bin(scratch / "available.ncnn.bin"); bin << "presence check"; }

        App app;
        app.depth3dModelParam_ = model.string();
        // The scratch path contains "3d", which the player can interpret as SBS.
        app.playbackMemory_.setFormat(clip.string(),
                                      static_cast<int>(VulkanRenderer::ProjectionMode::Flat),
                                      static_cast<int>(VulkanRenderer::StereoMode::Mono));
        app.settings_.setDepth3dSessionOverrides(false, -1.0f);
        app.settings_.setDepth3dEnabled(true);
        const Depth3DParams params = app.depth3dEffectiveParams();
        auto& owner = app.depth3dOwnership_.activeScreen;
        const auto finishOpen = [&](int slot) {
            const auto deadline = Clock::now() + 5s;
            while (app.screens_[slot].opening && Clock::now() < deadline) {
                app.pollMediaOpens(Clock::now());
                app.releaseIneligibleDepth3DOwner();
                if (app.screens_[slot].opening) std::this_thread::sleep_for(1ms);
            }
            return !app.screens_[slot].opening;
        };
        const auto advance = [&](float dt) {
            for (int slot = 0; slot < 2; ++slot) app.updateDepth3DScreen(slot, dt, params);
        };

        app.loadMedia(clip.string(), 0);
        if (!check(finishOpen(0) && app.screens_[0].open && owner == 0, "first open claims 3D")) return false;
        app.loadMedia(clip.string(), 1);
        if (!check(finishOpen(1) && app.screens_[1].open && owner == 0, "second open starts in 2D")) return false;

        app.selectScreen(0);
        app.switchTracks(false);
        app.releaseIneligibleDepth3DOwner();
        const auto& screenA = app.screens_[0];
        if (!check(screenA.opening && screenA.openSameFile && owner == 0 &&
                       !app.updateDepth3DScreen(0, 0.01f, params),
                   "track reopen reserves ownership and pauses depth input")) return false;
        if (!check(finishOpen(0) && screenA.open && owner == 0 &&
                       app.updateDepth3DScreen(0, 0.01f, params),
                   "track reopen resumes depth input")) return false;

        // Simulate completed GPU uploads using the exact state the renderer updates.
        auto& slotA = app.renderer_.videoSlots_[0];
        auto& a = slotA.depthState;
        auto& b = app.renderer_.videoSlots_[1].depthState;
        a.onMapUploaded(true, -1.0f);
        advance(kDepth3DFadeSeconds);
        a.onMapUploaded(false, 0.05f);
        advance(0.06f);
        slotA.depthGrabInFlight = true;

        app.selectScreen(1);
        app.toggleDepth3D();
        advance(0.10f);
        if (!check(owner == 1 && a.isActive() && a.fade < 1.0f && !b.isActive() &&
                       !slotA.depthGrabInFlight,
                   "old map fades, old readback is discarded, new slot waits for depth")) return false;
        b.onMapUploaded(true, -1.0f);
        advance(0.05f);
        const float fadingA = a.fade;
        const float fadingB = b.fade;
        const int mapA = a.currIdx;

        app.selectScreen(0);
        app.toggleDepth3D();
        if (!check(a.isActive() && a.fade == fadingA && a.currIdx == mapA,
                   "returning keeps the visible map")) return false;
        advance(0.01f);
        if (!check(owner == 0 && a.fade > fadingA && b.fade < fadingB,
                   "returning reverses the fade before fresh depth")) return false;
        a.onMapUploaded(true, 0.05f);  // first map of the new worker epoch
        if (!check(a.currIdx != mapA && a.blend == 0.0f && a.isActive(),
                   "fresh depth blends from the visible map")) return false;

        advance(kDepth3DFadeSeconds);
        app.selectScreen(1);
        app.toggleDepth3D();
        advance(0.05f);
        if (!check(owner == 1 && !b.hasDepth() && b.nextUploadTargetIndex() == 0,
                   "expired fade waits for a new map")) return false;
        std::printf("SELFTEST app_depth_transitions=OK\n");
        return mixedFolder(scratch, model.string());
    }
};
} // namespace pixelvr
#endif

static bool selfTestSettingsRoundTrip() {
    namespace fs = std::filesystem;
    const fs::path scratch = fs::temp_directory_path() /
                             ("pixelvr-depth3d-settings-" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);

    const char* prevHome = std::getenv("HOME");
    const std::string savedHome = prevHome ? std::string(prevHome) : std::string();
    const bool hadHome = prevHome != nullptr;
    ::setenv("HOME", scratch.c_str(), 1);

    bool ok = true;
    auto restoreHome = [&]() {
        if (hadHome) ::setenv("HOME", savedHome.c_str(), 1);
        else ::unsetenv("HOME");
        fs::remove_all(scratch, ec);
    };

    // Model file presence & stamp change detection (missing -> partial -> present -> replaced -> deleted).
    const fs::path fakeParam = scratch / "model.ncnn.param";
    const fs::path fakeBin = scratch / "model.ncnn.bin";
    if (depth3dModelFilesPresent(fakeParam.string())) ok = false;
    { std::ofstream f(fakeParam); f << "7767517\n"; }
    if (depth3dModelFilesPresent(fakeParam.string())) ok = false;  // missing .bin
    { std::ofstream f(fakeBin); f << "bin"; }
    const Depth3DModelStamp stamp1 = depth3dStatModelFiles(fakeParam.string());
    if (!stamp1.present || !depth3dModelFilesPresent(fakeParam.string())) ok = false;
    { std::ofstream f(fakeBin); f << "repaired-bin-payload"; }
    const Depth3DModelStamp stamp2 = depth3dStatModelFiles(fakeParam.string());
    if (!stamp2.present || stamp2 == stamp1) ok = false;
    fs::remove(fakeBin, ec);
    if (depth3dStatModelFiles(fakeParam.string()).present) ok = false;
    if (!ok) {
        std::fprintf(stderr, "self-test FAILED (model presence/stamp check)\n");
        restoreHome();
        return false;
    }

    // On for a new install; off for a settings file from before the switch (used from here on).
    const bool freshOn = SettingsMenu().depth3dEnabled();
    fs::create_directories(scratch / ".config/pixelvr", ec);
    { std::ofstream f(scratch / ".config/pixelvr/settings.conf"); f << "projection=0\n"; }
    {
        SettingsMenu m;
        // Comfort defaults.
        if (!freshOn || m.depth3dEnabled()) {
            std::fprintf(stderr, "self-test FAILED: depth3d should be on by default, off for an old settings file\n");
            ok = false;
        }
        const Depth3DParams d0 = m.depth3dParams();
        if (std::fabs(d0.strength - kDepth3DDefaultStrength) > 1e-5f ||
            std::fabs(d0.zeroPlane - kDepth3DDefaultZeroPlane) > 1e-5f ||
            std::fabs(d0.maxNearUv - kDepth3DDefaultMaxNearUv) > 1e-6f ||
            std::fabs(d0.maxFarUv - kDepth3DDefaultMaxFarUv) > 1e-6f ||
            std::fabs(d0.smoothing - kDepth3DDefaultSmoothing) > 1e-5f ||
            std::fabs(d0.edgeGuard - kDepth3DDefaultEdgeGuard) > 1e-5f) {
            std::fprintf(stderr, "self-test FAILED: initial Depth3DParams mismatch\n");
            ok = false;
        }

        // The Screens page has EnterDepth3D.
        m.open();
        m.selectRowWithAction(SettingsMenu::Action::EnterDepth3D);
        if (m.activate() != SettingsMenu::Action::EnterDepth3D ||
            m.section() != SettingsMenu::kDepth3DSection) {
            std::fprintf(stderr, "self-test FAILED: could not enter 2D to 3D page\n");
            ok = false;
        }
        if (m.rows().size() > 12 || m.parentSection() != 0 || m.railPos() != 0) {
            std::fprintf(stderr, "self-test FAILED: 2D to 3D page layout invalid (rows=%zu)\n", m.rows().size());
            ok = false;
        }

        // Verify every Choice slider on the page has 2..10 clickable steps, matching options, and a note.
        int sliderCount = 0;
        for (const auto& r : m.rows()) {
            if (r.kind == SettingsMenu::Kind::Choice) {
                ++sliderCount;
                if (r.steps < 2 || r.steps > 10 || static_cast<int>(r.options.size()) != r.steps || r.note.empty()) {
                    std::fprintf(stderr, "self-test FAILED: slider '%s' invalid (steps=%d, opts=%zu)\n",
                                 r.label.c_str(), r.steps, r.options.size());
                    ok = false;
                }
            }
        }
        if (sliderCount != 6) {
            std::fprintf(stderr, "self-test FAILED: expected 6 tuning sliders, got %d\n", sliderCount);
            ok = false;
        }

        // Toggle On + pick non-default steps on every slider via activateSegment.
        m.selectRowWithAction(SettingsMenu::Action::ToggleDepth3D);
        m.activate();
        m.selectRowWithAction(SettingsMenu::Action::CycleDepth3DStrength);
        m.activateSegment(6);  // 1.00
        m.selectRowWithAction(SettingsMenu::Action::CycleDepth3DPlane);
        m.activateSegment(5);  // 50% front -> zeroPlane 0.50
        m.selectRowWithAction(SettingsMenu::Action::CycleDepth3DNearCap);
        m.activateSegment(6);  // 0.50% -> 0.0050 (step 1 is 0.05%)
        m.selectRowWithAction(SettingsMenu::Action::CycleDepth3DFarCap);
        m.activateSegment(1);  // 0.10% -> 0.0010 (binds even at default strength)
        m.selectRowWithAction(SettingsMenu::Action::CycleDepth3DSmoothing);
        m.activateSegment(5);  // Heavy -> 0.80
        m.selectRowWithAction(SettingsMenu::Action::CycleDepth3DEdgeGuard);
        m.activateSegment(4);  // Max -> 1.00

        // Floating button label reports "Reset Default" on a tuning slider row.
        ButtonLabelState bl;
        bl.context = ButtonLabelState::Context::Menus;
        bl.resetDefault = m.onResettableDepth3DRow();
        bl.optionsWork = bl.resetDefault;
        if (!bl.resetDefault || buttonLabelText(InputAction::Options, bl) != "Reset Default") {
            std::fprintf(stderr, "self-test FAILED: Options button label on 2D-to-3D slider\n");
            ok = false;
        }

        // Navigate back lands on Screens -> 2D to 3D row.
        if (!m.navigateBack() || m.section() != 0) {
            std::fprintf(stderr, "self-test FAILED: navigateBack from 2D to 3D\n");
            ok = false;
        }
    }

    // Reload from scratch HOME/settings.conf and verify round-trip.
    if (ok) {
        SettingsMenu reloaded;
        const Depth3DParams p = reloaded.depth3dParams();
        if (!reloaded.depth3dEnabled() ||
            std::fabs(p.strength - 1.00f) > 1e-4f ||
            std::fabs(p.zeroPlane - 0.50f) > 1e-4f ||
            std::fabs(p.maxNearUv - 0.0050f) > 1e-5f ||
            std::fabs(p.maxFarUv - 0.0010f) > 1e-5f ||
            std::fabs(p.smoothing - 0.80f) > 1e-4f ||
            std::fabs(p.edgeGuard - 1.00f) > 1e-4f) {
            std::fprintf(stderr, "self-test FAILED: settings.conf round-trip mismatch\n");
            ok = false;
        }

        // Single-row reset only resets the selected slider.
        reloaded.setSection(SettingsMenu::kDepth3DSection);
        reloaded.selectRowWithAction(SettingsMenu::Action::CycleDepth3DStrength);
        if (!reloaded.resetSelectedDepth3DRow() ||
            std::fabs(reloaded.depth3dParams().strength - kDepth3DDefaultStrength) > 1e-4f ||
            std::fabs(reloaded.depth3dParams().zeroPlane - 0.50f) > 1e-4f) {
            std::fprintf(stderr, "self-test FAILED: single-row reset\n");
            ok = false;
        }

        // Reset all defaults keeps On/Off state and restores all 6 tuning params.
        reloaded.selectRowWithAction(SettingsMenu::Action::ResetDepth3DDefaults);
        reloaded.activate();
        const Depth3DParams r = reloaded.depth3dParams();
        if (!reloaded.depth3dEnabled() ||
            std::fabs(r.strength - kDepth3DDefaultStrength) > 1e-4f ||
            std::fabs(r.zeroPlane - kDepth3DDefaultZeroPlane) > 1e-4f ||
            std::fabs(r.maxNearUv - kDepth3DDefaultMaxNearUv) > 1e-5f ||
            std::fabs(r.maxFarUv - kDepth3DDefaultMaxFarUv) > 1e-5f ||
            std::fabs(r.smoothing - kDepth3DDefaultSmoothing) > 1e-4f ||
            std::fabs(r.edgeGuard - kDepth3DDefaultEdgeGuard) > 1e-4f) {
            std::fprintf(stderr, "self-test FAILED: ResetDepth3DDefaults\n");
            ok = false;
        }

        // Session env overrides (PIXELVR_2D3D=1 and PIXELVR_2D3D_STRENGTH=1.00):
        // - UI rows reflect effective state on both the Screens and the 2D to 3D page.
        // - Unrelated saves do not persist session overrides to settings.conf.
        // - Y-reset on a non-Strength row preserves session Strength override.
        // - Y-reset on Strength clears session Strength override.
        // - Toggling in Settings or via setDepth3dEnabled(false) clears session force-on and flips to Off.
        reloaded.setDepth3dEnabled(false);
        reloaded.setDepth3dSessionOverrides(true, 1.00f);
        reloaded.open();  // Screens (section 0)
        bool foundDisplayRow = false;
        for (const auto& row : reloaded.rows()) {
            if (row.action == SettingsMenu::Action::EnterDepth3D) {
                foundDisplayRow = row.value == "On";
            }
        }
        if (!reloaded.depth3dEnabled() || std::fabs(reloaded.depth3dParams().strength - 1.00f) > 1e-4f ||
            !foundDisplayRow) {
            std::fprintf(stderr, "self-test FAILED: the 2D to 3D row did not reflect env overrides\n");
            ok = false;
        }
        reloaded.selectRowWithAction(SettingsMenu::Action::EnterDepth3D);
        reloaded.activate();  // enter 2D to 3D page
        bool toggleShowsOn = false, strengthShows100 = false;
        for (const auto& row : reloaded.rows()) {
            if (row.action == SettingsMenu::Action::ToggleDepth3D && row.value == "On") toggleShowsOn = true;
            if (row.action == SettingsMenu::Action::CycleDepth3DStrength && row.value == "1.00") strengthShows100 = true;
        }
        if (!toggleShowsOn || !strengthShows100) {
            std::fprintf(stderr, "self-test FAILED: 2D to 3D page did not reflect env overrides\n");
            ok = false;
        }
        // Edit Screen Plane, verify unrelated save does not persist env overrides to disk,
        // then Y-reset Screen Plane and confirm session Strength override (1.00) is preserved!
        reloaded.selectRowWithAction(SettingsMenu::Action::CycleDepth3DPlane);
        reloaded.activateSegment(5);
        {
            SettingsMenu fromDisk;
            if (fromDisk.depth3dEnabled() ||
                std::fabs(fromDisk.depth3dParams().strength - kDepth3DDefaultStrength) > 1e-4f) {
                std::fprintf(stderr, "self-test FAILED: session env overrides leaked into settings.conf\n");
                ok = false;
            }
        }
        if (!reloaded.resetSelectedDepth3DRow() ||
            std::fabs(reloaded.depth3dParams().zeroPlane - kDepth3DDefaultZeroPlane) > 1e-4f ||
            std::fabs(reloaded.depth3dParams().strength - 1.00f) > 1e-4f) {
            std::fprintf(stderr, "self-test FAILED: Y-reset on Plane should preserve env Strength override\n");
            ok = false;
        }
        // Y-reset on Strength clears the session Strength override.
        reloaded.selectRowWithAction(SettingsMenu::Action::CycleDepth3DStrength);
        if (!reloaded.resetSelectedDepth3DRow() ||
            std::fabs(reloaded.depth3dParams().strength - kDepth3DDefaultStrength) > 1e-4f) {
            std::fprintf(stderr, "self-test FAILED: Y-reset on Strength should clear env Strength override\n");
            ok = false;
        }
        // Toggling in Settings while env force-on is active flips cleanly to Off.
        reloaded.selectRowWithAction(SettingsMenu::Action::ToggleDepth3D);
        reloaded.activate();
        if (reloaded.depth3dEnabled()) {
            std::fprintf(stderr, "self-test FAILED: Settings toggle while PIXELVR_2D3D=1 should flip to Off\n");
            ok = false;
        }
        // Dock toggle (setDepth3dEnabled(false)) while env force-on is active also flips cleanly to Off.
        reloaded.setDepth3dSessionOverrides(true, -1.0f);
        if (!reloaded.depth3dEnabled()) ok = false;
        reloaded.setDepth3dEnabled(false);
        if (reloaded.depth3dEnabled()) {
            std::fprintf(stderr, "self-test FAILED: setDepth3dEnabled(false) should clear env force-on\n");
            ok = false;
        }
    }

    // Pictures have a switch of their own: off by default, saved apart from the videos'.
    {
        SettingsMenu m;
        m.setDepth3dEnabled(false);
        if (m.depth3dPicturesEnabled()) ok = false;
        m.open();
        m.setSection(SettingsMenu::kDepth3DSection);
        m.selectRowWithAction(SettingsMenu::Action::ToggleDepth3DPictures);
        m.activate();
        if (!m.depth3dPicturesEnabled() || m.depth3dEnabled()) ok = false;
        SettingsMenu saved;
        if (!saved.depth3dPicturesEnabled() || saved.depth3dEnabled()) ok = false;
        saved.setDepth3dEnabled(true);
        saved.setDepth3dPicturesEnabled(false);
        SettingsMenu again;
        if (again.depth3dPicturesEnabled() || !again.depth3dEnabled()) ok = false;
        if (!ok) std::fprintf(stderr, "self-test FAILED: the picture switch is not separate from the video one\n");
    }

    if (ok) {
        std::printf("SELFTEST settings_roundtrip=OK\n");
#ifdef PIXELVR_HAVE_MEDIA
        ok = Depth3DAppTest::run(scratch);
#endif
    }
    restoreHome();
    return ok;
}

static bool selfTestReferenceWarp() {
    // Verify orthoscopic stereo sign, comfort caps, and fade on a synthetic vertical stripe
    // (left half far d=0.0 -> behind screen, right half near d=1.0 -> in front).
    constexpr int w = 400, h = 64;
    RgbImage src{w, h, std::vector<uint8_t>(static_cast<size_t>(w) * h * 3, 0)};
    auto drawBar = [&](int cx) {
        for (int y = 0; y < h; ++y) {
            for (int x = cx - 2; x <= cx + 2; ++x) {
                const size_t i = (static_cast<size_t>(y) * w + x) * 3;
                src.pixels[i] = src.pixels[i + 1] = src.pixels[i + 2] = 255;
            }
        }
    };
    const int farBarX = 100;
    const int nearBarX = 300;
    drawBar(farBarX);
    drawBar(nearBarX);

    std::vector<uint16_t> depth(static_cast<size_t>(w) * h, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            depth[static_cast<size_t>(y) * w + x] = (x < w / 2) ? 0 : 65535;
        }
    }

    auto findCentroid = [&](const RgbImage& im, int x0, int x1) -> double {
        double sumX = 0.0, sumW = 0.0;
        const int y = h / 2;
        for (int x = x0; x <= x1; ++x) {
            const double val = im.pixels[(static_cast<size_t>(y) * w + x) * 3];
            sumX += x * val;
            sumW += val;
        }
        return sumW > 0.0 ? sumX / sumW : 0.0;
    };

    const Depth3DParams defP;
    RgbImage left, right;
    depth3dReferenceWarp(src, depth.data(), depth.data(), w, h, 1.0f, defP, 1.0f, 0, left);
    depth3dReferenceWarp(src, depth.data(), depth.data(), w, h, 1.0f, defP, 1.0f, 1, right);

    const double farL = findCentroid(left, 70, 130);
    const double farR = findCentroid(right, 70, 130);
    const double nearL = findCentroid(left, 270, 330);
    const double nearR = findCentroid(right, 270, 330);

    // Orthoscopic stereo:
    // - Far object (behind screen) has POSITIVE binocular disparity: right > left.
    // - Near object (in front of screen) has NEGATIVE binocular disparity: right < left.
    const double farDisp = farR - farL;
    const double nearDisp = nearR - nearL;
    if (!(farDisp > 0.5 && nearDisp < -0.2 && std::abs(farDisp) > std::abs(nearDisp))) {
        std::fprintf(stderr, "self-test FAILED (default): farDisp=%.3f nearDisp=%.3f\n", farDisp, nearDisp);
        return false;
    }

    // Fade=0 produces zero disparity (identical to source).
    depth3dReferenceWarp(src, depth.data(), depth.data(), w, h, 1.0f, defP, 0.0f, 0, left);
    depth3dReferenceWarp(src, depth.data(), depth.data(), w, h, 1.0f, defP, 0.0f, 1, right);
    const double zeroDisp = std::abs(findCentroid(right, 70, 130) - findCentroid(left, 70, 130));
    if (zeroDisp > 1e-3) {
        std::fprintf(stderr, "self-test FAILED (fade=0): disp=%.4f\n", zeroDisp);
        return false;
    }

    // Check hard disparity caps at max strength (2.0).
    Depth3DParams maxP = defP;
    maxP.strength = kDepth3DMaxStrength;
    depth3dReferenceWarp(src, depth.data(), depth.data(), w, h, 1.0f, maxP, 1.0f, 0, left);
    depth3dReferenceWarp(src, depth.data(), depth.data(), w, h, 1.0f, maxP, 1.0f, 1, right);
    const double maxFarDisp = findCentroid(right, 70, 130) - findCentroid(left, 70, 130);
    const double maxNearDisp = std::abs(findCentroid(right, 270, 330) - findCentroid(left, 270, 330));
    const double allowedBinocPx = 2.0 * maxP.maxFarUv * w + 0.5;
    const double allowedNearPx = 2.0 * maxP.maxNearUv * w + 0.5;
    if (!(maxFarDisp > 0.5 && maxFarDisp <= allowedBinocPx && maxNearDisp > 0.5 && maxNearDisp <= allowedNearPx)) {
        std::fprintf(stderr, "self-test FAILED (cap): maxFar=%.3f (<=%.3f) maxNear=%.3f (<=%.3f)\n",
                     maxFarDisp, allowedBinocPx, maxNearDisp, allowedNearPx);
        return false;
    }

    std::printf("SELFTEST stereo_sign=OK far_disp=+%.2fpx near_disp=%.2fpx (strength=%.2f) max_cap=%.2fpx/binoc\n",
                farDisp, nearDisp, defP.strength, maxFarDisp);
    return true;
}

namespace glsl_eval {

struct vec2 {
    float x = 0.0f;
    float y = 0.0f;
    vec2() = default;
    vec2(float xx, float yy) : x(xx), y(yy) {}
};

struct vec4 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 0.0f;
};

struct Push {
    vec4 range;
    vec4 extra;
};

static Push pc{};
static const uint16_t* gDepth0 = nullptr;
static const uint16_t* gDepth1 = nullptr;
static int gDepthW = 0;
static int gDepthH = 0;

template <typename A, typename B>
inline float max(A a, B b) {
    return std::max(static_cast<float>(a), static_cast<float>(b));
}
template <typename X, typename A, typename B>
inline float clamp(X x, A a, B b) {
    return std::clamp(static_cast<float>(x), static_cast<float>(a), static_cast<float>(b));
}
template <typename X>
inline float floor(X x) {
    return std::floor(static_cast<float>(x));
}
template <typename A, typename B, typename T>
inline float mix(A a, B b, T t) {
    const float fa = static_cast<float>(a), fb = static_cast<float>(b), ft = static_cast<float>(t);
    return fa * (1.0f - ft) + fb * ft;
}
template <typename E0, typename E1, typename X>
inline float smoothstep(E0 e0, E1 e1, X x) {
    const float fe0 = static_cast<float>(e0), fe1 = static_cast<float>(e1), fx = static_cast<float>(x);
    const float t = std::clamp((fx - fe0) / (fe1 - fe0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline float sampleTex(const uint16_t* depth, float u, float v) {
    const float fx = std::clamp(u, 0.0f, 1.0f) * static_cast<float>(gDepthW - 1);
    const float fy = std::clamp(v, 0.0f, 1.0f) * static_cast<float>(gDepthH - 1);
    const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, gDepthW - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, gDepthH - 1);
    const int x1 = std::min(gDepthW - 1, x0 + 1);
    const int y1 = std::min(gDepthH - 1, y0 + 1);
    const float ax = fx - static_cast<float>(x0);
    const float ay = fy - static_cast<float>(y0);
    const float d00 = depth[static_cast<size_t>(y0) * gDepthW + x0] * (1.0f / 65535.0f);
    const float d10 = depth[static_cast<size_t>(y0) * gDepthW + x1] * (1.0f / 65535.0f);
    const float d01 = depth[static_cast<size_t>(y1) * gDepthW + x0] * (1.0f / 65535.0f);
    const float d11 = depth[static_cast<size_t>(y1) * gDepthW + x1] * (1.0f / 65535.0f);
    return (d00 * (1.0f - ax) + d10 * ax) * (1.0f - ay) +
           (d01 * (1.0f - ax) + d11 * ax) * ay;
}

inline float sampleDepth(vec2 uv) {
    const float d0 = sampleTex(gDepth0, uv.x, uv.y);
    const float d1 = sampleTex(gDepth1, uv.x, uv.y);
    return mix(d0, d1, pc.extra.y);
}

// Compile the exact GLSL comfortShift + applyDepthParallax extracted from shaders/quad.frag
// (verified byte-for-byte identical to shaders/video_quad.frag at build time).
#include "depth3d_shader_parallax.inl"

} // namespace glsl_eval

static bool selfTestRendererSlotState() {
    Depth3DSlotState st;
    const Depth3DParams defP;
    const float dt90 = 1.0f / 90.0f;
    bool dropped = false;

    // 1. Idle state: inactive, no depth, advance() is a no-op (no spurious redraws).
    if (st.hasDepth() || st.isActive() || st.advance(dt90, &dropped) || dropped) {
        std::fprintf(stderr, "self-test FAILED (slot state initial)\n");
        return false;
    }

    // 2. Enabling before first map arrives bumps config dirty, but fade stays at 0.
    if (!st.setConfig(true, defP) || st.setConfig(true, defP)) {
        std::fprintf(stderr, "self-test FAILED (slot state setConfig idempotence)\n");
        return false;
    }
    if (st.advance(dt90, &dropped) || st.fade != 0.0f || st.isActive() || dropped) {
        std::fprintf(stderr, "self-test FAILED (slot state pre-map fade)\n");
        return false;
    }

    // 3. First map upload targets slot 0 with blend=1.0, then fades in over ~0.3 s and settles.
    if (st.nextUploadTargetIndex() != 0) {
        std::fprintf(stderr, "self-test FAILED (slot state first upload idx)\n");
        return false;
    }
    st.onMapUploaded(false, -1.0f);
    if (!st.hasMap || st.currIdx != 0 || std::fabs(st.blend - 1.0f) > 1e-6f) {
        std::fprintf(stderr, "self-test FAILED (slot state first map state)\n");
        return false;
    }
    int dirtySteps = 0;
    for (int i = 0; i < 40; ++i) {
        if (st.advance(dt90, &dropped)) ++dirtySteps;
        if (dropped) {
            std::fprintf(stderr, "self-test FAILED (slot state unexpected drop during fade-in)\n");
            return false;
        }
    }
    if (dirtySteps < 20 || std::fabs(st.fade - 1.0f) > 1e-6f || !st.isActive() ||
        st.advance(dt90, &dropped)) {
        std::fprintf(stderr, "self-test FAILED (slot state fade-in settle: steps=%d fade=%.4f)\n",
                     dirtySteps, st.fade);
        return false;
    }

    // 4. Live parameter update while settled triggers redraw (paused video updates live).
    Depth3DParams liveP = defP;
    liveP.edgeGuard = 1.0f;
    if (!st.setConfig(true, liveP)) {
        std::fprintf(stderr, "self-test FAILED (slot state live param dirty)\n");
        return false;
    }

    // 5. Second map (non-cut) flips ping-pong index 0 -> 1 and cross-fades; scene cut snaps blend to 1.
    if (st.nextUploadTargetIndex() != 1) {
        std::fprintf(stderr, "self-test FAILED (slot state ping-pong target)\n");
        return false;
    }
    st.onMapUploaded(false, 0.050f);
    if (st.currIdx != 1 || st.blend != 0.0f) {
        std::fprintf(stderr, "self-test FAILED (slot state non-cut blend start)\n");
        return false;
    }
    float extra[4]{}, rangeW = 0.0f;
    st.fillPush(true, extra, rangeW);
    if (std::fabs(extra[1] - 0.0f) > 1e-6f) {
        std::fprintf(stderr, "self-test FAILED (slot state extra[1] at blend=0)\n");
        return false;
    }
    for (int i = 0; i < 20; ++i) st.advance(dt90, &dropped);
    if (std::fabs(st.blend - 1.0f) > 1e-6f) {
        std::fprintf(stderr, "self-test FAILED (slot state blend settle)\n");
        return false;
    }
    st.onMapUploaded(true, 0.050f);  // scene cut snaps immediately
    if (st.currIdx != 0 || std::fabs(st.blend - 1.0f) > 1e-6f) {
        std::fprintf(stderr, "self-test FAILED (slot state scene cut snap)\n");
        return false;
    }

    // 6. Fade-out keeps map while fading; mid-fade re-enable reverses smoothly without dropping map.
    st.setConfig(false, liveP);
    for (int i = 0; i < 13; ++i) {
        if (!st.advance(dt90, &dropped) || dropped || !st.hasMap || !st.hasDepth()) {
            std::fprintf(stderr, "self-test FAILED (slot state mid-fade-out dropped prematurely)\n");
            return false;
        }
    }
    const float midFade = st.fade;
    if (!(midFade > 0.45f && midFade < 0.56f)) {
        std::fprintf(stderr, "self-test FAILED (slot state midFade=%.4f)\n", midFade);
        return false;
    }
    st.setConfig(true, liveP);
    if (!st.advance(dt90, &dropped) || dropped || !(st.fade > midFade) || !st.hasMap) {
        std::fprintf(stderr, "self-test FAILED (slot state mid-fade re-enable)\n");
        return false;
    }
    for (int i = 0; i < 30; ++i) st.advance(dt90, &dropped);
    if (std::fabs(st.fade - 1.0f) > 1e-6f || !st.hasMap) {
        std::fprintf(stderr, "self-test FAILED (slot state re-enable full recovery)\n");
        return false;
    }

    // 7. Full fade-out drops map ONLY once fade reaches 0, then becomes quiescent.
    st.setConfig(false, liveP);
    bool sawDrop = false;
    for (int i = 0; i < 40; ++i) {
        st.advance(dt90, &dropped);
        if (dropped) {
            sawDrop = true;
            break;
        }
    }
    if (!sawDrop || st.hasMap || st.hasDepth() || st.fade != 0.0f || st.currIdx != 0 ||
        st.blend != 1.0f || st.advance(dt90, &dropped)) {
        std::fprintf(stderr, "self-test FAILED (slot state post-fade-out drop)\n");
        return false;
    }

    // 8. Strength=0 while enabled fades to 0 but keeps map; clear() resets immediately.
    st.setConfig(true, defP);
    st.onMapUploaded(false, -1.0f);
    for (int i = 0; i < 35; ++i) st.advance(dt90, &dropped);
    Depth3DParams zeroStr = defP;
    zeroStr.strength = 0.0f;
    st.setConfig(true, zeroStr);
    for (int i = 0; i < 35; ++i) st.advance(dt90, &dropped);
    if (st.fade != 0.0f || !st.hasMap || st.isActive() || dropped) {
        std::fprintf(stderr, "self-test FAILED (slot state strength=0 keeps map)\n");
        return false;
    }
    if (!st.clear() || st.hasDepth() || st.clear()) {
        std::fprintf(stderr, "self-test FAILED (slot state clear)\n");
        return false;
    }

    std::printf("SELFTEST renderer_slot_state=OK\n");
    return true;
}

static bool selfTestScreenOwnership() {
    int cases = 0;
    auto check = [&](bool ok, const char* label) {
        ++cases;
        if (!ok) std::fprintf(stderr, "self-test FAILED (screen ownership: %s)\n", label);
        return ok;
    };
    bool ok = true;
    Depth3DScreenOwnership own;
    ok &= check(own.onOpen(0, true, true) && own.activeScreen == 0, "open wanted claims free worker");
    ok &= check(!own.onOpen(1, true, true) && own.activeScreen == 0, "open while occupied starts 2D");
    ok &= check(own.toggle(1, true) == 1, "toggle moves worker");
    ok &= check(own.toggle(1, true) == -1, "toggle active screen off");
    ok &= check(own.onOpen(2, true, true) && own.activeScreen == 2, "open claims freed worker");
    ok &= check(own.releaseIfIneligible(false) && own.activeScreen == -1, "ineligible owner releases worker");
    ok &= check(!own.onOpen(0, false, true) && own.activeScreen == -1, "saved off does not claim");
    ok &= check(!own.onOpen(0, true, false), "ineligible open does not claim");
    ok &= check(Depth3DScreenOwnership::eligible(true, false, false, false, 0, 0, true), "flat mono video eligible");
    ok &= check(!Depth3DScreenOwnership::eligible(true, false, false, false, 0, 0, false), "missing model ineligible");
    ok &= check(!Depth3DScreenOwnership::eligible(true, false, false, false, 1, 0, true), "immersive projection ineligible");
    ok &= check(!Depth3DScreenOwnership::eligible(true, false, false, false, 0, 1, true), "stereo video ineligible");
    ok &= check(!Depth3DScreenOwnership::eligible(true, true, false, false, 0, 0, true), "browser ineligible");
    ok &= check(!Depth3DScreenOwnership::eligible(true, false, true, false, 0, 0, true), "picture ineligible");
    ok &= check(!Depth3DScreenOwnership::eligible(true, false, false, true, 0, 0, true), "music ineligible");
    ok &= check(!Depth3DScreenOwnership::eligible(false, false, false, false, 0, 0, true), "closed screen ineligible");
    ok &= check(depth3dEyeHalf(0, false, false) == 0 && depth3dEyeHalf(1, false, false) == 1 &&
                    depth3dEyeHalf(0, true, false) == 1 && depth3dEyeHalf(1, true, false) == 0,
                "swapping the eyes swaps a file's own views");
    ok &= check(depth3dEyeHalf(0, true, true) == 0 && depth3dEyeHalf(1, true, true) == 1 &&
                    depth3dEyeHalf(0, false, true) == 0 && depth3dEyeHalf(1, false, true) == 1,
                "but never generated views");
    ok &= check(own.onOpen(0, true, true), "open before a track switch");
    ok &= check(!own.releaseIfIneligible(false, true) && own.activeScreen == 0,
                "owner survives frames during a same-file reopen");
    ok &= check(!own.onOpen(1, true, true) && own.activeScreen == 0,
                "other open cannot claim during the owner's reopen");
    ok &= check(!own.releaseIfIneligible(true) && own.activeScreen == 0,
                "successful reopen keeps owner");
    ok &= check(own.releaseIfIneligible(false) && own.activeScreen == -1,
                "failed or ineligible reopen frees worker");
    ok &= check(!own.onOpen(1, true, true, true) && own.activeScreen == -1,
                "non-owner's same-file reopen leaves worker free");
    if (ok) std::printf("SELFTEST screen_ownership=OK cases=%d\n", cases);
    return ok;
}

// The image work of the still path, on made-up depth (the model itself needs its files: --still).
static bool selfTestStills() {
    int cases = 0;
    const auto check = [&](bool ok, const char* label) {
        ++cases;
        if (!ok) std::fprintf(stderr, "self-test FAILED (stills: %s)\n", label);
        return ok;
    };
    bool ok = true;
    for (const auto& [w, h] : {std::pair{1920, 1080}, {1080, 1920}, {2560, 2560}, {2560, 400}, {400, 2560}, {640, 480}, {40, 30}, {7, 900}}) {
        const Depth3DStillShape s = depth3dStillShape(w, h);
        ok &= check(s.lowW >= 32 && s.lowH >= 32 && s.lowW % 32 == 0 && s.lowH % 32 == 0 && s.lowW * s.lowH <= 512 * 288 * 5 / 4,
                    "low pass size");
        ok &= check((s.highW == 0 && s.highH == 0) || (s.highW == 2 * s.lowW && s.highH == 2 * s.lowH), "high pass size");
        ok &= check((w >= h) == (s.lowW >= s.lowH) || w == h, "the picture's own shape");
    }
    ok &= check(depth3dStillShape(1920, 1080).highW > 0 && depth3dStillShape(320, 200).highW == 0, "small pictures: one pass");

    // A near square before a far background; its outline in the depth is soft and one pixel off.
    constexpr int w = 128, h = 96;
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4 * 4, 255);
    const auto inside = [](int x, int y) { return x >= 40 && x < 88 && y >= 24 && y < 72; };
    for (int y = 0; y < h * 2; ++y) {
        for (int x = 0; x < w * 2; ++x) {
            const size_t i = (static_cast<size_t>(y) * w * 2 + x) * 4;
            for (int c = 0; c < 3; ++c) rgba[i + c] = inside(x / 2, y / 2) ? 200 : 40;
        }
    }
    std::vector<float> planar;
    depth3dStillResize(rgba, w * 2, h * 2, w, h, planar);
    const size_t n = static_cast<size_t>(w) * h;
    ok &= check(planar.size() == n * 3 && std::fabs(planar[0] - 40.0f / 255.0f) < 1e-3f &&
                    std::fabs(planar[n + 48 * w + 64] - 200.0f / 255.0f) < 1e-3f,
                "area average");
    depth3dStillResize(rgba, w * 2 + 1, h * 2, w, h, planar);
    ok &= check(planar.empty(), "a wrong buffer is refused");
    depth3dStillResize(rgba, w * 2, h * 2, w, h, planar);
    std::vector<float> depth(n), truth(n);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int dx = std::max(40 - x, x - 87), dy = std::max(24 - y, y - 71);
            depth[static_cast<size_t>(y) * w + x] = 0.2f + 0.6f * std::clamp(0.5f - static_cast<float>(std::max(dx, dy)) / 5.0f, 0.0f, 1.0f);
            truth[static_cast<size_t>(y) * w + x] = inside(x, y) ? 0.8f : 0.2f;
        }
    }
    const auto error = [&](const std::vector<float>& d) {
        double e = 0.0;
        for (size_t i = 0; i < n; ++i) e += std::fabs(d[i] - truth[i]);
        return e / static_cast<double>(n);
    };
    const double before = error(depth);
    std::vector<float> flat(n * 3, 0.5f), untouched = depth;
    depth3dStillSnapEdges(flat, w, h, untouched);
    ok &= check(std::fabs(error(untouched) - before) < before * 0.05, "no colour step: the ramp stays");
    depth3dStillSnapEdges(planar, w, h, depth);
    ok &= check(error(depth) < before * 0.35, "a soft outline moves onto the colour edge");

    // Large shapes from the low pass, detail from the high one, whatever scale the high one came out in.
    std::vector<float> low(static_cast<size_t>(w / 2) * (h / 2)), high(n), fused;
    for (int y = 0; y < h / 2; ++y) for (int x = 0; x < w / 2; ++x) low[static_cast<size_t>(y) * (w / 2) + x] = truth[static_cast<size_t>(y) * 2 * w + x * 2];
    for (size_t i = 0; i < n; ++i) high[i] = truth[i] * 1.7f + 3.0f;
    ok &= check(depth3dStillFuse(low, w / 2, h / 2, high, w, h, fused) && fused.size() == n && error(fused) < 0.06, "fuse");
    ok &= check(!depth3dStillFuse(low, w / 2, h, high, w, h, fused), "fuse refuses a wrong size");
    depth3dStillNormalise(high);
    const auto [mn, mx] = std::minmax_element(high.begin(), high.end());
    ok &= check(*mn >= 0.0f && *mn < 0.05f && *mx > 0.8f && *mx <= 1.0f, "normalised to 0..1");

    for (const char* name : {"IMG_2041.HEIC", "_our_trip.jpg", "stable.png", "PXL_20260703_101010.jpg", "all-right.webp", ""}) {
        ok &= check(depth3dStillSlide(false, false, name) == Depth3DSlide::Still, "flat name");
    }
    for (const char* name : {"view_SBS.jpg", "a-hsbs.png", "x TB.png", "scan_ou.jpg", "cave 3D.jpg", "DSC1.mpo", "z.jps"}) {
        ok &= check(depth3dStillSlide(false, false, name) == Depth3DSlide::None, "stereo name");
    }
    ok &= check(depth3dStillSlide(true, false, "a.gif") == Depth3DSlide::None && depth3dStillSlide(false, true, "a.jpg") == Depth3DSlide::None,
                "animations and 180 / 360 pictures stay as they are");

    Depth3DStillCache cache;
    for (int i = 0; i < 9; ++i) {
        DepthMap m;
        m.serial = static_cast<uint64_t>(i);
        if (i == 8) ok &= check(cache.find("0") != nullptr, "cached");  // (used again: now the newest)
        cache.put(std::to_string(i), std::move(m));
    }
    ok &= check(cache.size() == Depth3DStillCache::kCapacity && cache.find("0") && !cache.find("1") && cache.find("8")->serial == 8,
                "the least recently used map goes");
    cache.clear();
    ok &= check(cache.size() == 0 && !cache.find("0"), "cache cleared");
    if (ok) std::printf("SELFTEST stills=OK cases=%d\n", cases);
    return ok;
}

// --still <model.ncnn.param> <output-dir> <input.ppm ...>: what a picture costs, and its map as raw 16-bit.
static int runStills(int argc, char** argv) {
    std::filesystem::create_directories(argv[3]);
    Depth3DWorker worker(argv[2], false);
    while (!worker.modelReady()) {
        if (!worker.modelError().empty()) {
            std::fprintf(stderr, "depth worker: %s\n", worker.modelError().c_str());
            return 4;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const auto cpuMs = [] { return 1000.0 * static_cast<double>(std::clock()) / CLOCKS_PER_SEC; };
    uint64_t id = 0;
    for (int a = 4; a < argc; ++a) {
        RgbImage rgb;
        if (!readPpm(argv[a], rgb)) return 2;
        auto rgba = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(rgb.width) * rgb.height * 4, 255);
        for (size_t i = 0; i < rgba->size() / 4; ++i) std::copy_n(rgb.pixels.data() + i * 3, 3, rgba->data() + i * 4);
        std::vector<double> ms;
        DepthMap map;
        const double cpu0 = cpuMs();
        constexpr int kRuns = 7;
        for (int run = 0; run < kRuns; ++run) {
            worker.submitStill({rgba, rgb.width, rgb.height, ++id});
            for (int idle = 0; !worker.takeStill(map);) {
                if (!worker.modelError().empty()) return 4;
                if (!worker.stillBusy() && ++idle > 100) {  // (the reason is in the log)
                    std::fprintf(stderr, "no depth map for %dx%d\n", rgb.width, rgb.height);
                    return 5;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (map.serial != id) return 5;
            ms.push_back(map.depthMs);
        }
        const double cpu = (cpuMs() - cpu0) / kRuns;
        std::sort(ms.begin(), ms.end());
        const auto file = std::filesystem::path(argv[3]) / (std::filesystem::path(argv[a]).stem().string() + "_" +
                                                            std::to_string(map.width) + "x" + std::to_string(map.height) + ".u16");
        std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(map.depth16.data()), static_cast<std::streamsize>(map.depth16.size() * 2));
        std::printf("STILL %dx%d -> %dx%d: median %.1f ms (min %.1f, max %.1f), %.0f ms CPU\n", rgb.width, rgb.height, map.width,
                    map.height, ms[kRuns / 2], ms.front(), ms.back(), cpu);
    }
    // A video frame after a still: the net is back in its video shape.
    if (!worker.submitRgba512x288(std::vector<uint8_t>(static_cast<size_t>(kDepth3DWidth) * kDepth3DHeight * 4, 128), 1)) return 3;
    DepthMap video;
    while (!worker.take(video)) {
        if (!worker.modelError().empty()) return 4;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const double idle0 = cpuMs();
    std::this_thread::sleep_for(std::chrono::seconds(3));
    std::printf("STILL then video: %dx%d in %.1f ms; idle worker: %.1f ms CPU in 3 s\n", video.width, video.height, video.depthMs,
                cpuMs() - idle0);
    return video.width == kDepth3DWidth ? 0 : 6;
}

#ifdef PIXELVR_HAVE_NCNN_DEPTH
// docs/HDR_TO_SDR.md: the software 2D-to-3D input runs the conversion curves per model pixel, so
// the depth model sees the picture the screen shows. SDR frames are untouched.
static bool selfTestHdrModelInput() {
    auto grey = [](uint8_t y, bool hdr, float gain) {
        Nv12Frame f;
        f.width = 64;
        f.height = 64;
        f.colorspace = 9;  // BT.2020
        f.fullRange = false;
        f.y.assign(static_cast<size_t>(64) * 64, y);
        f.uv.assign(static_cast<size_t>(64) * 64 / 2, 128);  // neutral chroma
        if (hdr) {
            f.hdr.transfer = HdrInfo::Transfer::Pq;
            f.hdr.bt2020 = true;
            f.hdr.peak = 1000;
            f.hdrGain = gain;
        }
        return f;
    };
    ncnn::Mat in;
    std::vector<float> luma;
    const float plain = (126 - 16) / 219.0f;  // the limited-range luma of Y=126

    // SDR: the model input is the plain picture, unchanged.
    if (!nv12ToModelInput(grey(126, false, 1.0f), in, luma)) {
        std::printf("FAIL hdr model input: the SDR frame was refused\n");
        return false;
    }
    const float sdrR = in.channel(0)[0], sdrG = in.channel(1)[0], sdrB = in.channel(2)[0];
    if (std::fabs(sdrR - plain) > 0.01f || std::fabs(sdrG - plain) > 0.01f || std::fabs(sdrB - plain) > 0.01f) {
        std::printf("FAIL hdr model input: SDR changed (%f %f %f, want %f)\n", sdrR, sdrG, sdrB, plain);
        return false;
    }

    // HDR: the curves run per model pixel.
    const Nv12Frame hdrFrame = grey(126, true, 1.0f);
    if (!nv12ToModelInput(hdrFrame, in, luma)) {
        std::printf("FAIL hdr model input: the HDR frame was refused\n");
        return false;
    }
    float want[3] = {plain, plain, plain};
    hdrToSdrCurves(want, hdrCurvesCached(hdrFrame.hdr, 1.0f), hdrFrame.hdr);
    const float hdrR = in.channel(0)[0], hdrG = in.channel(1)[0], hdrB = in.channel(2)[0];
    if (std::fabs(hdrR - want[0]) > 0.01f || std::fabs(hdrG - want[1]) > 0.01f ||
        std::fabs(hdrB - want[2]) > 0.01f) {
        std::printf("FAIL hdr model input: HDR %f %f %f, want %f %f %f\n", hdrR, hdrG, hdrB,
                    want[0], want[1], want[2]);
        return false;
    }
    if (std::fabs(hdrR - plain) < 0.05f) {
        std::printf("FAIL hdr model input: the conversion did not change the picture (%f)\n", hdrR);
        return false;
    }

    // The brightness gain reaches the model input too.
    if (!nv12ToModelInput(grey(126, true, 1.5f), in, luma)) return false;
    if (in.channel(0)[0] <= hdrR) {
        std::printf("FAIL hdr model input: a brighter gain did not brighten the input\n");
        return false;
    }
    std::printf("PASS hdr model input: curves per model pixel, SDR untouched, gain follows\n");
    return true;
}
#endif

static bool selfTestWorkerResetEpoch() {
    Depth3DTemporalState temporal;
    constexpr uint64_t oldEpoch = 0;
    constexpr uint64_t newEpoch = 1;
    if (!temporal.beginJob(oldEpoch, oldEpoch)) return false;
    temporal.prevDepth = {0.25f};
    temporal.prevLuma = {0.5f};
    temporal.smoothLow = 0.1f;
    temporal.smoothHigh = 0.8f;
    temporal.hasRange = true;
    if (!temporal.beginJob(oldEpoch, oldEpoch) || !temporal.hasRange ||
        temporal.prevDepth.empty() || temporal.prevLuma.empty()) {
        std::fprintf(stderr, "self-test FAILED (worker epoch: same-epoch history lost)\n");
        return false;
    }

    // Reset after dequeue, before the worker validates the old job.
    if (temporal.beginJob(oldEpoch, newEpoch) || !temporal.beginJob(newEpoch, newEpoch) ||
        !temporal.prevDepth.empty() || !temporal.prevLuma.empty() || temporal.hasRange ||
        temporal.smoothLow != 0.0f || temporal.smoothHigh != 1.0f) {
        std::fprintf(stderr, "self-test FAILED (worker epoch: history survived a stale dequeue)\n");
        return false;
    }
    // Reset after an accepted job has already written history during postprocessing.
    temporal.prevDepth = {0.75f};
    temporal.hasRange = true;
    if (!temporal.beginJob(newEpoch + 1, newEpoch + 1) ||
        !temporal.prevDepth.empty() || temporal.hasRange) {
        std::fprintf(stderr, "self-test FAILED (worker epoch: history survived in-flight reset)\n");
        return false;
    }
    std::printf("SELFTEST worker_reset_epoch=OK\n");
    return true;
}

static bool selfTestShaderParity() {
    // Compare the literal GLSL applyDepthParallax() from shaders/quad.frag (verified
    // identical to shaders/video_quad.frag) against depth3dReferenceWarp() across
    // smooth ramps, disocclusion cliffs, horizontal borders, caps, fade, and ping-pong blends.
    constexpr int w = 256, h = 24;
    RgbImage src{w, h, std::vector<uint8_t>(static_cast<size_t>(w) * h * 3, 0)};
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 3;
            src.pixels[i + 0] = static_cast<uint8_t>((x * 255) / (w - 1));
            src.pixels[i + 1] = static_cast<uint8_t>(((x * 7 + y * 13) & 255));
            src.pixels[i + 2] = static_cast<uint8_t>(((x / 4) & 1) ? 230 : 25);
        }
    }

    // Depth map A: smooth ramp on left half, sharp disocclusion cliff (0.10 -> 0.95 -> 0.15) on right half.
    std::vector<uint16_t> depthA(static_cast<size_t>(w) * h, 0);
    std::vector<uint16_t> depthB(static_cast<size_t>(w) * h, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float dA = 0.0f;
            if (x < w / 2) {
                dA = static_cast<float>(x) / static_cast<float>(w / 2 - 1);
            } else if (x < 170) {
                dA = 0.10f;
            } else if (x < 215) {
                dA = 0.95f;
            } else {
                dA = 0.15f;
            }
            const float dB = std::clamp(dA * 0.85f + 0.08f, 0.0f, 1.0f);
            depthA[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>(std::lround(dA * 65535.0f));
            depthB[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>(std::lround(dB * 65535.0f));
        }
    }

    auto warpViaGlsl = [&](const uint16_t* depthPrev, const uint16_t* depthCurr,
                           float blend, int currIdx, const Depth3DParams& params, float fade,
                           int eye, RgbImage& out) {
        Depth3DSlotState st;
        st.enabled = true;
        st.params = depth3dClampParams(params);
        st.fade = std::clamp(fade, 0.0f, 1.0f);
        st.hasMap = true;
        st.currIdx = currIdx;
        st.blend = std::clamp(blend, 0.0f, 1.0f);

        float extra[4]{}, rangeW = 0.0f;
        st.fillPush(true, extra, rangeW);
        glsl_eval::pc.extra = {extra[0], extra[1], extra[2], extra[3]};
        glsl_eval::pc.range = {0.0f, 1.0f, 0.0f, rangeW};
        // Mirror VulkanRenderer's ping-pong binding: currIdx==1 -> depth0=prev, depth1=curr;
        // currIdx==0 -> depth0=curr, depth1=prev.
        glsl_eval::gDepth0 = (currIdx == 1) ? depthPrev : depthCurr;
        glsl_eval::gDepth1 = (currIdx == 1) ? depthCurr : depthPrev;
        glsl_eval::gDepthW = w;
        glsl_eval::gDepthH = h;

        out.width = w;
        out.height = h;
        out.pixels.resize(src.pixels.size());
        const float invW = 1.0f / static_cast<float>(w);
        const float invH = 1.0f / static_cast<float>(h);
        for (int y = 0; y < h; ++y) {
            const float v = (static_cast<float>(y) + 0.5f) * invH;
            for (int x = 0; x < w; ++x) {
                const float u = (static_cast<float>(x) + 0.5f) * invW;
                const glsl_eval::vec2 uvSrc = glsl_eval::applyDepthParallax(glsl_eval::vec2(u, v), static_cast<float>(eye));
                const float fx = std::clamp(uvSrc.x * static_cast<float>(w) - 0.5f, 0.0f, static_cast<float>(w - 1));
                const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, w - 1);
                const int x1 = std::min(w - 1, x0 + 1);
                const float ax = fx - static_cast<float>(x0);
                const size_t p0 = (static_cast<size_t>(y) * w + x0) * 3;
                const size_t p1 = (static_cast<size_t>(y) * w + x1) * 3;
                const size_t dst = (static_cast<size_t>(y) * w + x) * 3;
                for (int c = 0; c < 3; ++c) {
                    const float val = src.pixels[p0 + c] * (1.0f - ax) + src.pixels[p1 + c] * ax;
                    out.pixels[dst + c] = static_cast<uint8_t>(std::lround(std::clamp(val, 0.0f, 255.0f)));
                }
            }
        }
    };

    struct Case {
        const char* name;
        Depth3DParams params;
        float fade;
        float blend;
        int currIdx;
    };
    std::vector<Case> cases;
    {
        Depth3DParams p;
        cases.push_back({"default", p, 1.0f, 1.0f, 0});
    }
    {
        Depth3DParams p;
        p.maxNearUv = 0.0005f;
        p.maxFarUv = 0.0010f;
        cases.push_back({"tight_caps_at_default_strength", p, 1.0f, 1.0f, 0});
    }
    {
        Depth3DParams p;
        p.strength = 2.0f;
        p.zeroPlane = 0.40f;
        p.maxNearUv = 0.0025f;
        p.maxFarUv = 0.0040f;
        p.edgeGuard = 0.0f;
        cases.push_back({"high_strength_guard_off", p, 1.0f, 0.35f, 1});
    }
    {
        Depth3DParams p;
        p.strength = 2.0f;
        p.zeroPlane = 0.40f;
        p.maxNearUv = 0.0025f;
        p.maxFarUv = 0.0040f;
        p.edgeGuard = 1.0f;
        cases.push_back({"high_strength_guard_max", p, 1.0f, 0.35f, 0});
    }
    {
        Depth3DParams p;
        p.strength = 1.3f;
        p.edgeGuard = 0.25f;
        cases.push_back({"mid_fade_pingpong", p, 0.5f, 0.60f, 1});
    }
    {
        Depth3DParams p;
        cases.push_back({"fade_zero", p, 0.0f, 1.0f, 0});
    }

    int maxDiffOverall = 0;
    RgbImage guardOffImg, guardMaxImg;
    for (const Case& tc : cases) {
        for (int eye = 0; eye < 2; ++eye) {
            RgbImage refOut, glslOut;
            depth3dReferenceWarp(src, depthA.data(), depthB.data(), w, h, tc.blend, tc.params, tc.fade, eye, refOut);
            warpViaGlsl(depthA.data(), depthB.data(), tc.blend, tc.currIdx, tc.params, tc.fade, eye, glslOut);
            int maxDiff = 0;
            for (size_t i = 0; i < refOut.pixels.size(); ++i) {
                const int d = std::abs(static_cast<int>(refOut.pixels[i]) - static_cast<int>(glslOut.pixels[i]));
                if (d > maxDiff) maxDiff = d;
            }
            if (maxDiff > maxDiffOverall) maxDiffOverall = maxDiff;
            if (maxDiff > 1) {
                std::fprintf(stderr, "self-test FAILED (shader parity '%s' eye=%d): maxDiff=%d\n",
                             tc.name, eye, maxDiff);
                return false;
            }
            if (eye == 0 && std::string(tc.name) == "high_strength_guard_off") guardOffImg = glslOut;
            if (eye == 0 && std::string(tc.name) == "high_strength_guard_max") guardMaxImg = glslOut;
        }
    }

    // Confirm edgeGuard actually changes output at the cliff/border so parity isn't vacuous.
    int guardDeltaPixels = 0;
    for (size_t i = 0; i < guardOffImg.pixels.size(); i += 3) {
        if (guardOffImg.pixels[i] != guardMaxImg.pixels[i] ||
            guardOffImg.pixels[i + 1] != guardMaxImg.pixels[i + 1] ||
            guardOffImg.pixels[i + 2] != guardMaxImg.pixels[i + 2]) {
            ++guardDeltaPixels;
        }
    }
    if (guardDeltaPixels == 0) {
        std::fprintf(stderr, "self-test FAILED (shader parity: edgeGuard 0 vs 1 produced identical images)\n");
        return false;
    }

    std::printf("SELFTEST shader_parity=OK cases=%zu max_channel_diff=%d guard_delta_px=%d\n",
                cases.size() * 2, maxDiffOverall, guardDeltaPixels);
    return true;
}

static bool selfTestTuningExplanations(float anchorBottomY, float dockHw, float gap) {
    const auto sample = depth3dWrapTuningExplanation("one two three", 7.0f,
        [](const std::string& line) { return static_cast<float>(line.size()); });
    if (sample != std::vector<std::string>{"one two", "three"}) {
        std::fprintf(stderr, "self-test FAILED (3D slider explanation word wrapping)\n");
        return false;
    }

#ifdef PIXELVR_HAVE_FREETYPE
    const FontAtlas medium = buildFontAtlas(PIXELVR_FONT_DIR "/Inter-Medium.ttf", 96);
    const FontAtlas semiBold = buildFontAtlas(PIXELVR_FONT_DIR "/Inter-SemiBold.ttf", 96);
    if (!medium.ok || !semiBold.ok) {
        std::fprintf(stderr, "self-test FAILED (3D settings panel fonts unavailable)\n");
        return false;
    }

    // Cover every Text Size preset and the renderer's upper scale clamp. Captions use
    // SemiBold when available and Medium otherwise, with scale based on Medium's line height.
    for (const FontAtlas* face : {&medium, &semiBold}) {
        for (float textScale : {0.90f, 1.05f, 1.20f, 1.40f, 1.60f, 1.75f}) {
            // The player sizes the panel for the Text Size; check that panel.
            const Depth3DTuningLayout layout = depth3dComputeTuningLayout(
                anchorBottomY, dockHw, gap, depth3dTuningPanelHeight(textScale, uitok::kTextBody, uitok::kTextCaption));
            const float lineHeight = uitok::kTextCaption * textScale;
            const float glyphScale = lineHeight / medium.lineHeight;
            auto measure = [&](const std::string& line) {
                float width = 0.0f;
                for (unsigned char ch : line) width += face->glyphs[ch].advance * glyphScale;
                return width;
            };
            for (int i = 0; i < kDepth3DSliderCount; ++i) {
                const Depth3DSliderSpec& spec = depth3dSliderSpec(i);
                const Depth3DTuningSliderGeom& g = layout.sliders[i];
                const float width = g.textX1 - g.textX0;
                const auto lines = depth3dWrapTuningExplanation(spec.explanation, width, measure);
                std::string joined;
                bool fitsWidth = true;
                for (const std::string& line : lines) {
                    fitsWidth = fitsWidth && !line.empty() && measure(line) <= width;
                    if (!joined.empty()) joined += ' ';
                    joined += line;
                }
                if (!fitsWidth || joined != spec.explanation || lines.size() > 2 ||
                    g.explanationTopY > g.labelY - 0.5f * uitok::kTextBody * textScale ||
                    g.explanationTopY - lines.size() * lineHeight < g.trackY + kDepth3DTuningHoverKnobHalfH) {
                    std::fprintf(stderr, "self-test FAILED (3D slider %d explanation fit at %.0f%%)\n", i,
                                 textScale * 100.0f);
                    return false;
                }
            }
        }
    }
#else
    (void)anchorBottomY; (void)dockHw; (void)gap;
#endif
    return true;
}

static bool selfTestTuningPanel() {
    // 1. Shared slider specs: every slider has 2..10 steps, exact step <-> fraction round-trip,
    //    and default value matches a discrete step whose formatted string matches its label.
    const Depth3DParams defP;
    for (int i = 0; i < kDepth3DSliderCount; ++i) {
        const Depth3DSliderSpec& spec = depth3dSliderSpec(i);
        if (spec.count < 2 || spec.count > 10 || spec.label == nullptr || spec.label[0] == '\0') {
            std::fprintf(stderr, "self-test FAILED (tuning spec %d invalid)\n", i);
            return false;
        }
        const int defStep = depth3dSliderStepForParams(defP, i);
        if (std::fabs(spec.values[defStep] - spec.defaultValue) > 1e-6f) {
            std::fprintf(stderr, "self-test FAILED (tuning spec %d default not on grid)\n", i);
            return false;
        }
        for (int s = 0; s < spec.count; ++s) {
            const float f = depth3dSliderFractionForStep(i, s);
            if (depth3dSliderStepFromFraction(i, f) != s) {
                std::fprintf(stderr, "self-test FAILED (tuning spec %d step %d round-trip)\n", i, s);
                return false;
            }
            Depth3DParams probe = defP;
            depth3dSliderSetValue(probe, i, spec.values[s]);
            if (depth3dSliderFormatValue(probe, i) != spec.names[s]) {
                std::fprintf(stderr, "self-test FAILED (tuning spec %d step %d fmt='%s' vs '%s')\n",
                             i, s, depth3dSliderFormatValue(probe, i).c_str(), spec.names[s]);
                return false;
            }
        }
    }

    // 2. Layout geometry without and with filmstrip: non-overlapping cards, contained inside panel,
    //    readable track widths, and filmstrip stacking clearance.
    constexpr float kDockTop = pixelvr::dock::kBarY + pixelvr::dock::kDockHalfH;
    constexpr float kDockHw = pixelvr::dock::kDockHalfW;  // (the narrow dock: 0.80 since 2026-12-21)
    constexpr float kGap = pixelvr::dock::kStripGapY;
    constexpr float kFilmstripH = pixelvr::dock::kFilmstripCellH;
    constexpr float kStripRoom = kGap + kFilmstripH + kGap;

    const Depth3DTuningLayout layNoStrip = depth3dComputeTuningLayout(kDockTop + kGap, kDockHw, kGap);
    const Depth3DTuningLayout layWithStrip = depth3dComputeTuningLayout(kDockTop + kStripRoom, kDockHw, kGap);

    auto rectsOverlap = [](const Depth3DTuningRect& a, const Depth3DTuningRect& b) {
        return std::fabs(a.cx - b.cx) < (a.hw + b.hw - 1e-4f) &&
               std::fabs(a.cy - b.cy) < (a.hh + b.hh - 1e-4f);
    };
    auto checkLayout = [&](const Depth3DTuningLayout& lay, float minBottomY) -> bool {
        const float pBottom = lay.panel.cy - lay.panel.hh;
        const float pTop = lay.panel.cy + lay.panel.hh;
        const float pLeft = lay.panel.cx - lay.panel.hw;
        const float pRight = lay.panel.cx + lay.panel.hw;
        if (pBottom < minBottomY - 1e-5f || std::fabs(lay.roomY - (kDepth3DTuningPanelH + kGap)) > 1e-4f) {
            return false;
        }
        auto insidePanel = [&](const Depth3DTuningRect& r) {
            return (r.cx - r.hw) >= pLeft - 1e-5f && (r.cx + r.hw) <= pRight + 1e-5f &&
                   (r.cy - r.hh) >= pBottom - 1e-5f && (r.cy + r.hh) <= pTop + 1e-5f;
        };
        if (!insidePanel(lay.resetBtn) || !insidePanel(lay.closeBtn) ||
            rectsOverlap(lay.resetBtn, lay.closeBtn)) return false;
        for (int i = 0; i < kDepth3DSliderCount; ++i) {
            const Depth3DTuningSliderGeom& g = lay.sliders[i];
            if (!insidePanel(g.card) || rectsOverlap(g.card, lay.resetBtn)) return false;
            if (g.textX0 <= g.card.cx - g.card.hw || g.textX1 >= g.card.cx + g.card.hw ||
                g.trackX0 <= g.card.cx - g.card.hw || g.trackX1 >= g.card.cx + g.card.hw ||
                (g.trackX1 - g.trackX0) < 0.30f) {
                return false;
            }
            for (int j = i + 1; j < kDepth3DSliderCount; ++j) {
                if (rectsOverlap(g.card, lay.sliders[j].card)) return false;
            }
        }
        return true;
    };
    if (!checkLayout(layNoStrip, kDockTop + kGap) ||
        !checkLayout(layWithStrip, kDockTop + kGap + kFilmstripH + kGap) ||
        std::fabs((layWithStrip.panel.cy - layNoStrip.panel.cy) - (kFilmstripH + kGap)) > 1e-4f) {
        std::fprintf(stderr, "self-test FAILED (3D settings panel layout geometry)\n");
        return false;
    }
    if (!selfTestTuningExplanations(kDockTop + kGap, kDockHw, kGap)) return false;

    // 3. Pure pill hit zones, panel close policy, panel controls and drag clamping.
    const Depth3DPillHit pillBody = depth3dHitTestPill(0.62f, -0.91f, 0.62f, -0.91f, 0.21f, 0.028f);
    const Depth3DPillHit pillGear = depth3dHitTestPill(0.62f + 0.21f - 0.034f, -0.91f,
                                                       0.62f, -0.91f, 0.21f, 0.028f);
    const Depth3DPillHit pillMiss = depth3dHitTestPill(-0.2f, 0.0f, 0.62f, -0.91f, 0.21f, 0.028f);
    if (!pillBody.body || pillBody.gear || !pillGear.gear || pillGear.body ||
        pillMiss.body || pillMiss.gear ||
        depth3dPanelShouldClose(true, false, true) != true ||
        depth3dPanelShouldClose(true, true, false) != true ||
        depth3dPanelShouldClose(true, true, true, false) != true ||
        depth3dPanelShouldClose(true, true, true) ||
        depth3dPanelShouldClose(false, false, false)) {
        std::fprintf(stderr, "self-test FAILED (3D pill hit zones or panel close rules)\n");
        return false;
    }
    for (int i = 0; i < kDepth3DSliderCount; ++i) {
        const Depth3DSliderSpec& spec = depth3dSliderSpec(i);
        if (spec.label == nullptr || *spec.label == '\0' || spec.explanation == nullptr ||
            *spec.explanation == '\0' || spec.count <= 0 || spec.defaultValue != depth3dSliderGetValue(Depth3DParams{}, i)) {
            std::fprintf(stderr, "self-test FAILED (3D slider copy/default completeness at %d)\n", i);
            return false;
        }
    }

    // 4. Hit testing & continuous drag clamping.
    const Depth3DTuningHit missBelow = depth3dHitTestTuning(layNoStrip, 0.0f, kDockTop - 0.05f);
    const Depth3DTuningHit missAbove = depth3dHitTestTuning(layNoStrip, 0.0f, layNoStrip.panel.cy + layNoStrip.panel.hh + 0.05f);
    if (missBelow.onPanel || missAbove.onPanel) {
        std::fprintf(stderr, "self-test FAILED (3D settings panel miss outside panel)\n");
        return false;
    }
    const Depth3DTuningHit hitReset = depth3dHitTestTuning(layNoStrip, layNoStrip.resetBtn.cx, layNoStrip.resetBtn.cy);
    if (!hitReset.onPanel || !hitReset.onReset || hitReset.slider >= 0) {
        std::fprintf(stderr, "self-test FAILED (3D settings panel reset hit)\n");
        return false;
    }
    const Depth3DTuningHit hitClose = depth3dHitTestTuning(layNoStrip, layNoStrip.closeBtn.cx, layNoStrip.closeBtn.cy);
    if (!hitClose.onPanel || !hitClose.onClose || hitClose.onReset || hitClose.slider >= 0) {
        std::fprintf(stderr, "self-test FAILED (3D panel close hit)\n");
        return false;
    }
    // Panel margin between Reset button and top edge catches laser without triggering Reset or any slider.
    const Depth3DTuningHit hitPlate = depth3dHitTestTuning(layNoStrip, layNoStrip.resetBtn.cx, layNoStrip.badgeY);
    if (!hitPlate.onPanel || hitPlate.onReset || hitPlate.slider >= 0) {
        std::fprintf(stderr, "self-test FAILED (3D settings panel plate catch)\n");
        return false;
    }
    for (int i = 0; i < kDepth3DSliderCount; ++i) {
        const Depth3DSliderSpec& spec = depth3dSliderSpec(i);
        const Depth3DTuningSliderGeom& g = layNoStrip.sliders[i];
        const Depth3DTuningHit hLeft = depth3dHitTestTuning(layNoStrip, g.trackX0, g.trackY);
        const Depth3DTuningHit hRight = depth3dHitTestTuning(layNoStrip, g.trackX1, g.trackY);
        if (!hLeft.onPanel || hLeft.slider != i || hLeft.step != 0 ||
            !hRight.onPanel || hRight.slider != i || hRight.step != spec.count - 1) {
            std::fprintf(stderr, "self-test FAILED (3D settings panel slider %d endpoint hits)\n", i);
            return false;
        }
        // Drag past either end clamps cleanly to 0 / count-1 regardless of vertical position.
        if (depth3dTuningDragStep(layNoStrip, i, g.trackX0 - 0.50f) != 0 ||
            depth3dTuningDragStep(layNoStrip, i, g.trackX1 + 0.50f) != spec.count - 1) {
            std::fprintf(stderr, "self-test FAILED (3D settings panel slider %d drag clamp)\n", i);
            return false;
        }
    }

    // 5. Shared SettingsMenu sync & deferred save during drag (in scratch HOME).
    namespace fs = std::filesystem;
    const fs::path scratch = fs::temp_directory_path() /
                             ("pixelvr-depth3d-tuning-" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);
    const char* prevHome = std::getenv("HOME");
    const std::string savedHome = prevHome ? std::string(prevHome) : std::string();
    const bool hadHome = prevHome != nullptr;
    ::setenv("HOME", scratch.c_str(), 1);
    auto restoreHome = [&]() {
        if (hadHome) ::setenv("HOME", savedHome.c_str(), 1);
        else ::unsetenv("HOME");
        fs::remove_all(scratch, ec);
    };

    bool ok = true;
    fs::create_directories(scratch / ".config/pixelvr", ec);
    { std::ofstream f(scratch / ".config/pixelvr/settings.conf"); f << "projection=0\n"; }
    {
        SettingsMenu m;
        m.setDepth3dEnabled(true);  // persist initial defaults + On state
        m.setDepth3dSessionOverrides(false, 1.00f);  // simulate PIXELVR_2D3D_STRENGTH=1.00
        m.open();
        m.setSection(SettingsMenu::kDepth3DSection);

        // Dragging Screen Plane with saveNow=false updates live params & open Settings rows,
        // preserves session Strength override, and does NOT write to disk yet.
        if (!m.setDepth3dSliderStep(static_cast<int>(Depth3DSliderId::ScreenPlane), 6, /*saveNow=*/false) ||
            std::fabs(m.depth3dParams().zeroPlane - 0.40f) > 1e-4f ||
            std::fabs(m.depth3dParams().strength - 1.00f) > 1e-4f) {
            std::fprintf(stderr, "self-test FAILED (tuning drag live update)\n");
            ok = false;
        }
        bool rowSynced = false;
        for (const auto& r : m.rows()) {
            if (r.action == SettingsMenu::Action::CycleDepth3DPlane && r.stepIdx == 6 && r.value == "60% front" &&
                r.note == "Higher percentages bring more of the picture in front.") {
                rowSynced = true;
            }
        }
        if (!rowSynced) {
            std::fprintf(stderr, "self-test FAILED (Settings screen distance value or guidance)\n");
            ok = false;
        }
        {
            SettingsMenu fromDisk;
            if (std::fabs(fromDisk.depth3dParams().zeroPlane - kDepth3DDefaultZeroPlane) > 1e-4f) {
                std::fprintf(stderr, "self-test FAILED (saveNow=false unexpectedly wrote settings.conf)\n");
                ok = false;
            }
        }

        // Dragging Strength clears session override, then release calls saveConfig().
        if (!m.setDepth3dSliderStep(static_cast<int>(Depth3DSliderId::Strength), 8, /*saveNow=*/false) ||
            std::fabs(m.depth3dParams().strength - 1.60f) > 1e-4f) {
            std::fprintf(stderr, "self-test FAILED (tuning drag strength update)\n");
            ok = false;
        }
        m.saveConfig();
        {
            SettingsMenu reloaded;
            if (!reloaded.depth3dEnabled() ||
                std::fabs(reloaded.depth3dParams().strength - 1.60f) > 1e-4f ||
                std::fabs(reloaded.depth3dParams().zeroPlane - 0.40f) > 1e-4f) {
                std::fprintf(stderr, "self-test FAILED (tuning release save round-trip)\n");
                ok = false;
            }
        }

        // Reset button restores defaults while preserving depth3dEnabled().
        m.resetDepth3DDefaults();
        if (!m.depth3dEnabled() ||
            std::fabs(m.depth3dParams().strength - kDepth3DDefaultStrength) > 1e-4f ||
            std::fabs(m.depth3dParams().zeroPlane - kDepth3DDefaultZeroPlane) > 1e-4f) {
            std::fprintf(stderr, "self-test FAILED (tuning reset)\n");
            ok = false;
        }
    }
    restoreHome();
    if (!ok) return false;

    std::printf("SELFTEST settings_panel=OK sliders=%d panel_h=%.3fm\n",
                kDepth3DSliderCount, layNoStrip.panel.hh * 2.0f);
    return true;
}

// The order of depth3dFindModel: PIXELVR_2D3D_MODEL, the user's folder, depth3d/ next to the binary.
static bool selfTestModelSearch() {
    namespace fs = std::filesystem;
    const fs::path scratch = fs::temp_directory_path() /
                             ("pixelvr-depth3d-search-" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    fs::remove_all(scratch, ec);
    const fs::path home = scratch / "home", exe = scratch / "app";
    const fs::path user = home / ".local/share/pixelvr/depth3d" / kDepth3DModelFile;
    const fs::path shipped = exe / "depth3d" / kDepth3DModelFile;
    const auto bin = [](fs::path p) { return p.replace_extension(".bin"); };
    const auto put = [](const fs::path& p) {
        fs::create_directories(p.parent_path());
        std::ofstream(p) << "x";
    };
    bool ok = true;
    const auto expect = [&](const char* label, const std::string& got, const fs::path& want) {
        if (got == want.string()) return;
        std::fprintf(stderr, "self-test FAILED (model search: %s): %s\n", label, got.c_str());
        ok = false;
    };
    const auto find = [&](const char* env = "") { return depth3dFindModel(env, home.string(), exe.string()); };

    expect("no model anywhere", find(), user);
    put(shipped);
    expect("shipped .param without its .bin", find(), user);
    put(bin(shipped));
    expect("shipped", find(), shipped);
    put(user);
    expect("user .param without its .bin", find(), shipped);
    put(bin(user));
    expect("user over shipped", find(), user);
    expect("variable over both", find("/some/other.param"), "/some/other.param");
    expect("no folder of the binary", depth3dFindModel("", home.string(), ""), user);
    expect("no HOME", depth3dFindModel("", "", exe.string()), shipped);
    fs::remove(user, ec);
    expect("user model gone", find(), shipped);

    // The whole step main() does. (No model is expected next to the test binary, but one may be there.)
    const char* oldHome = std::getenv("HOME");
    const char* oldModel = std::getenv("PIXELVR_2D3D_MODEL");
    const std::string savedHome = oldHome ? oldHome : "", savedModel = oldModel ? oldModel : "";
    const fs::path here = fs::read_symlink("/proc/self/exe", ec).parent_path();
    const bool haveShipped = depth3dModelFilesPresent((here / "depth3d" / kDepth3DModelFile).string());
    ::setenv("HOME", home.c_str(), 1);
    ::setenv("PIXELVR_2D3D_MODEL", "", 1);  // (empty counts as unset, as in the App)
    if (depth3dUseShippedModel() != haveShipped) ok = false;
    ::setenv("PIXELVR_2D3D_MODEL", "/some/other.param", 1);
    if (depth3dUseShippedModel() || std::string(std::getenv("PIXELVR_2D3D_MODEL")) != "/some/other.param") ok = false;
    if (oldHome) ::setenv("HOME", savedHome.c_str(), 1); else ::unsetenv("HOME");
    if (oldModel) ::setenv("PIXELVR_2D3D_MODEL", savedModel.c_str(), 1); else ::unsetenv("PIXELVR_2D3D_MODEL");
    fs::remove_all(scratch, ec);
    if (!ok) {
        std::fprintf(stderr, "self-test FAILED (model search)\n");
        return false;
    }
    std::printf("SELFTEST model_search=OK\n");
    return true;
}

// Waits until the worker has either accepted the model or given up; false when it was given up.
// A picture is waiting from the start, as when one is on show: a worker that gave up must let go of it.
static bool workerAccepts(const std::string& param, std::string& error, bool& pictureOk) {
    Depth3DWorker worker(param, false);
    const auto rgba = std::make_shared<const std::vector<uint8_t>>(static_cast<size_t>(1280) * 720 * 4, uint8_t{90});
    worker.submitStill({rgba, 1280, 720, 1});
    while (!worker.modelReady()) {
        error = worker.modelError();
        if (!error.empty()) {
            worker.submitStill({rgba, 1280, 720, 2});
            DepthMap map;
            pictureOk = !worker.stillBusy() && !worker.takeStill(map) && rgba.use_count() == 1;
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

// Model files that are missing, cut off or garbage: an error, never a crash. With `goodParam` (a real model)
// also damaged copies of that one.
static bool testBrokenModels(const std::string& goodParam) {
    namespace fs = std::filesystem;
    const fs::path scratch = fs::temp_directory_path() /
                             ("pixelvr-depth3d-broken-" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    const fs::path param = scratch / kDepth3DModelFile;
    fs::path bin = param;
    bin.replace_extension(".bin");
    const auto slurp = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    bool ok = true;
    int cases = 0;
    const auto refuse = [&](const char* label, const std::string& p, const std::string& b) {
        std::ofstream(param, std::ios::binary | std::ios::trunc) << p;
        std::ofstream(bin, std::ios::binary | std::ios::trunc) << b;
        std::string error;
        bool pictureOk = true;
        ++cases;
        if (workerAccepts(param.string(), error, pictureOk)) {
            std::fprintf(stderr, "self-test FAILED (broken model accepted: %s)\n", label);
            ok = false;
        }
        if (!pictureOk) {
            std::fprintf(stderr, "self-test FAILED (broken model, the picture still waits: %s)\n", label);
            ok = false;
        }
    };
    std::string error;
    bool pictureOk = true;
    if (workerAccepts((scratch / "missing.param").string(), error, pictureOk) || !pictureOk) ok = false;
    refuse("empty files", "", "");
    refuse("not a model", "<html>404</html>", "x");
    refuse("huge counts", "7767517\n2147483647 2147483647\n", "x");
    refuse("no layers", "7767517\n0 0\n", "");
    refuse("unknown layer", "7767517\n1 1\nNoSuchLayer a 0 1 in0\n", "");
    refuse("wrong shape", "7767517\n2 2\nInput in0 0 1 in0\nPooling p 1 1 in0 out0 0=1 1=2 2=2\n", "");
    refuse("other blob names", "7767517\n2 2\nInput a 0 1 a\nReLU b 1 1 a b\n", "");
    if (!goodParam.empty()) {
        fs::path goodBin = goodParam;
        goodBin.replace_extension(".bin");
        const std::string p = slurp(goodParam), b = slurp(goodBin);
        refuse("weights missing", p, "");
        refuse("weights cut in half", p, b.substr(0, b.size() / 2));
        refuse("weights a few bytes short", p, b.substr(0, b.size() - 16));
        refuse("weights all NaN", p, std::string(b.size(), '\xff'));
        refuse("weights all 0x7e", p, std::string(b.size(), '\x7e'));
        refuse("layers cut in half", p.substr(0, p.size() / 2), b);
    }
    fs::remove_all(scratch, ec);
    if (!ok) return false;
    std::printf("SELFTEST broken_models=OK cases=%d\n", cases + 1);
    return true;
}

int main(int argc, char** argv) {
    if (argc >= 5 && std::string(argv[1]) == "--still") return runStills(argc, argv);
    if (argc == 2 && std::string(argv[1]) == "--self-test") {
        if (!selfTestDisparityAndFade()) return 6;
        if (!selfTestSettingsRoundTrip()) return 6;
        if (!selfTestReferenceWarp()) return 6;
        if (!selfTestRendererSlotState()) return 6;
        if (!selfTestScreenOwnership()) return 6;
        if (!selfTestWorkerResetEpoch()) return 6;
#ifdef PIXELVR_HAVE_NCNN_DEPTH
        if (!selfTestHdrModelInput()) return 6;
#endif
        if (!selfTestModelSearch()) return 6;
        if (!testBrokenModels("")) return 6;
        if (!selfTestStills()) return 6;
        if (!selfTestShaderParity()) return 6;
        if (!selfTestTuningPanel()) return 6;
#ifdef PIXELVR_HAVE_MEDIA
        if (!Depth3DAppTest::panelPasses()) return 6;
#endif
        std::printf("ALL DEPTH3D SELF-TESTS OK\n");
        return 0;
    }
    if (argc == 3 && std::string(argv[1]) == "--broken-model") return testBrokenModels(argv[2]) ? 0 : 6;
    if (argc < 4) {
        std::fprintf(stderr,
                     "usage: %s --self-test\n"
                     "   or: %s --broken-model <model.ncnn.param>   (damaged copies of it must be refused)\n"
                     "   or: %s --still <model.ncnn.param> <output-dir> <input.ppm ...>\n"
                     "   or: %s <model.ncnn.param> <input.ppm> <output-dir> [strength 0..2] [--cpu|--gpu] [--rgba] [more-input.ppm ...]\n",
                     argv[0], argv[0], argv[0], argv[0]);
        return 2;
    }
    if (!selfTestDisparityAndFade()) return 6;
    if (!selfTestSettingsRoundTrip()) return 6;
    if (!selfTestReferenceWarp()) return 6;
    if (!selfTestRendererSlotState()) return 6;
    if (!selfTestScreenOwnership()) return 6;
    if (!selfTestShaderParity()) return 6;
    if (!selfTestTuningPanel()) return 6;

    float strength = kDepth3DDefaultStrength;
    bool preferVulkan = depth3dDefaultPreferVulkan();
    bool useRgba = false;
    std::vector<std::string> inputs{argv[2]};
    for (int i = 4; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--cpu") { preferVulkan = false; continue; }
        if (arg == "--gpu") { preferVulkan = true; continue; }
        if (arg == "--rgba") { useRgba = true; continue; }
        if (i == 4) {
            char* end = nullptr;
            const float parsed = std::strtof(argv[i], &end);
            if (end != argv[i] && *end == '\0') {
                strength = std::clamp(parsed, 0.0f, kDepth3DMaxStrength);
                continue;
            }
        }
        inputs.emplace_back(argv[i]);
    }
    std::filesystem::create_directories(argv[3]);
    Depth3DWorker worker(argv[1], preferVulkan);
    while (!worker.modelReady()) {
        if (!worker.modelError().empty()) {
            std::fprintf(stderr, "depth worker: %s\n", worker.modelError().c_str());
            return 4;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    std::vector<uint16_t> prevDepth;
    int number = 0;
    for (const std::string& inputPath : inputs) {
        RgbImage rgb;
        if (!readPpm(inputPath, rgb)) {
            std::fprintf(stderr, "cannot read P6 PPM: %s\n", inputPath.c_str());
            return 2;
        }
        const uint64_t serial = static_cast<uint64_t>(number + 1);
        bool submitted = false;
        if (useRgba) {
            submitted = worker.submitRgba512x288(toRgba512x288(rgb), serial);
        } else {
            Nv12Frame in = toNv12(rgb);
            in.serial = serial;
            submitted = worker.submitNv12(std::move(in));
        }
        if (!submitted) {
            std::fprintf(stderr, "worker input queue unexpectedly occupied\n");
            return 3;
        }
        DepthMap result;
        while (!worker.take(result)) {
            if (!worker.modelError().empty()) {
                std::fprintf(stderr, "depth worker: %s\n", worker.modelError().c_str());
                return 4;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        const uint16_t* prevPtr = (prevDepth.size() == result.depth16.size() && !result.sceneCut)
                                      ? prevDepth.data()
                                      : result.depth16.data();
        const float blend = (prevDepth.size() == result.depth16.size() && !result.sceneCut) ? 0.5f : 1.0f;
        RgbImage left, right;
        depth3dReferenceWarp(rgb, prevPtr, result.depth16.data(), result.width, result.height, blend, strength, 0, left);
        depth3dReferenceWarp(rgb, prevPtr, result.depth16.data(), result.width, result.height, blend, strength, 1, right);
        prevDepth = result.depth16;

        char name[64];
        std::snprintf(name, sizeof(name), "frame_%02d_left.ppm", number);
        bool ok = writePpm((std::filesystem::path(argv[3]) / name).string(), left);
        std::snprintf(name, sizeof(name), "frame_%02d_right.ppm", number);
        ok = writePpm((std::filesystem::path(argv[3]) / name).string(), right) && ok;
        std::snprintf(name, sizeof(name), "frame_%02d_depth.ppm", number);
        RgbImage depthVis{result.width, result.height,
                          std::vector<uint8_t>(static_cast<size_t>(result.width) * result.height * 3)};
        for (size_t i = 0; i < result.depth16.size(); ++i) {
            const uint8_t g = static_cast<uint8_t>((static_cast<uint32_t>(result.depth16[i]) + 128u) >> 8);
            depthVis.pixels[i * 3] = depthVis.pixels[i * 3 + 1] = depthVis.pixels[i * 3 + 2] = g;
        }
        ok = writePpm((std::filesystem::path(argv[3]) / name).string(), depthVis) && ok;
        std::printf("PERF backend=%s input=%s depth=%.2f ms depth_fps=%.2f scene_cut=%d\n",
                    worker.usingVulkan() ? "vulkan" : "cpu", useRgba ? "rgba512" : "nv12",
                    result.depthMs, result.depthMs > 0.0 ? 1000.0 / result.depthMs : 0.0,
                    result.sceneCut ? 1 : 0);
        if (!ok) return 5;
        ++number;
    }

    // Verify scene-cut detection triggers cleanly on a sudden bright/inverted frame.
    if (number > 0) {
        std::vector<uint8_t> cutRgba(static_cast<size_t>(kDepth3DWidth) * kDepth3DHeight * 4, 245);
        if (!worker.submitRgba512x288(std::move(cutRgba), 999)) {
            std::fprintf(stderr, "scene-cut probe submit failed\n");
            return 3;
        }
        DepthMap cutMap;
        while (!worker.take(cutMap)) {
            if (!worker.modelError().empty()) return 4;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (!cutMap.sceneCut) {
            std::fprintf(stderr, "scene-cut probe FAILED: expected sceneCut=1\n");
            return 7;
        }
        std::printf("SELFTEST scene_cut=OK\n");
    }

    return number > 0 ? 0 : 2;
}
