#include "media/depth3d.hpp"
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
#include <unistd.h>
#include <vector>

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

    // 2. Screen plane slider: lower zeroPlane (= more % front) => more pop-out, less background.
    float prevNear = -1.0f, prevFarMag = 1e9f;
    for (float zp : {0.90f, 0.85f, 0.75f, 0.65f, 0.55f, 0.50f, 0.40f, 0.30f}) {
        Depth3DParams p = defP;
        p.zeroPlane = zp;
        p.maxNearUv = 0.01f;
        p.maxFarUv = 0.01f;
        const float n = depth3dEvalDisparityUv(1.0f, p);
        const float fMag = std::fabs(depth3dEvalDisparityUv(0.0f, p));
        if (!(n > prevNear && fMag < prevFarMag)) {
            std::fprintf(stderr, "self-test FAILED (screen plane monotonic at zp=%.2f)\n", zp);
            return false;
        }
        prevNear = n;
        prevFarMag = fMag;
    }

    // 3. Caps clamp at strength=2.0, and strength=0 gives zero disparity.
    Depth3DParams maxP = defP;
    maxP.strength = 2.0f;
    if (std::fabs(depth3dEvalDisparityUv(0.0f, maxP) + maxP.maxFarUv) > 1e-6f ||
        std::fabs(depth3dEvalDisparityUv(1.0f, maxP) - maxP.maxNearUv) > 1e-6f) {
        std::fprintf(stderr, "self-test FAILED (caps at strength=2.0)\n");
        return false;
    }
    Depth3DParams zeroP = defP;
    zeroP.strength = 0.0f;
    if (depth3dEvalDisparityUv(0.0f, zeroP) != 0.0f || depth3dEvalDisparityUv(1.0f, zeroP) != 0.0f) {
        std::fprintf(stderr, "self-test FAILED (strength=0)\n");
        return false;
    }

    // 4. Push-constant packing round-trip across slider range.
    for (float nearUv : {0.0f, 0.0010f, 0.0015f, 0.0025f, 0.0050f, 0.0100f}) {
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

    // Model file presence helper check.
    const fs::path fakeParam = scratch / "model.ncnn.param";
    const fs::path fakeBin = scratch / "model.ncnn.bin";
    if (depth3dModelFilesPresent(fakeParam.string())) ok = false;
    { std::ofstream f(fakeParam); f << "7767517\n"; }
    if (depth3dModelFilesPresent(fakeParam.string())) ok = false;  // missing .bin
    { std::ofstream f(fakeBin); f << "bin"; }
    if (!depth3dModelFilesPresent(fakeParam.string())) ok = false;
    if (!ok) {
        std::fprintf(stderr, "self-test FAILED (model presence check)\n");
        restoreHome();
        return false;
    }

    {
        SettingsMenu m;
        // Default Off + comfort defaults.
        if (m.depth3dEnabled()) {
            std::fprintf(stderr, "self-test FAILED: depth3d default should be Off\n");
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

        // Display & Cinema page <= 12 rows and has EnterDepth3D.
        m.open();
        if (m.rows().size() > 12) {
            std::fprintf(stderr, "self-test FAILED: Display & Cinema exceeds 12 rows (%zu)\n", m.rows().size());
            ok = false;
        }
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
        m.activateSegment(5);  // 0.50% -> 0.0050
        m.selectRowWithAction(SettingsMenu::Action::CycleDepth3DFarCap);
        m.activateSegment(1);  // 0.25% -> 0.0025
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

        // Navigate back lands on Display & Cinema -> 2D to 3D row.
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
            std::fabs(p.maxFarUv - 0.0025f) > 1e-5f ||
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
    }

    restoreHome();
    if (ok) std::printf("SELFTEST settings_roundtrip=OK\n");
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

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--self-test") {
        if (!selfTestDisparityAndFade()) return 6;
        if (!selfTestSettingsRoundTrip()) return 6;
        if (!selfTestReferenceWarp()) return 6;
        std::printf("ALL DEPTH3D SELF-TESTS OK\n");
        return 0;
    }
    if (argc < 4) {
        std::fprintf(stderr,
                     "usage: %s --self-test\n"
                     "   or: %s <model.ncnn.param> <input.ppm> <output-dir> [strength 0..2] [--cpu|--gpu] [--rgba] [more-input.ppm ...]\n",
                     argv[0], argv[0]);
        return 2;
    }
    if (!selfTestDisparityAndFade()) return 6;
    if (!selfTestSettingsRoundTrip()) return 6;
    if (!selfTestReferenceWarp()) return 6;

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
