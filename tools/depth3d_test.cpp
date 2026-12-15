#include "media/depth3d.hpp"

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

static bool selfTestReferenceWarp() {
    // Verify orthoscopic stereo sign and comfort caps on a synthetic vertical stripe
    // (left half far d=0.0 -> behind screen, right half near d=1.0 -> slightly in front).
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

    RgbImage left, right;
    depth3dReferenceWarp(src, depth.data(), depth.data(), w, h, 1.0f, kDepth3DDefaultStrength, 0, left);
    depth3dReferenceWarp(src, depth.data(), depth.data(), w, h, 1.0f, kDepth3DDefaultStrength, 1, right);

    const double farL = findCentroid(left, 70, 130);
    const double farR = findCentroid(right, 70, 130);
    const double nearL = findCentroid(left, 270, 330);
    const double nearR = findCentroid(right, 270, 330);

    // Orthoscopic stereo:
    // - Far object (behind screen) has POSITIVE binocular disparity: right > left.
    // - Near object (in front of screen) has NEGATIVE binocular disparity: right < left.
    // - Far disparity magnitude is much larger than near (mostly pushed behind screen).
    const double farDisp = farR - farL;
    const double nearDisp = nearR - nearL;
    if (!(farDisp > 0.5 && nearDisp < -0.1 && std::abs(farDisp) > 3.0 * std::abs(nearDisp))) {
        std::fprintf(stderr, "self-test FAILED (default): farDisp=%.3f nearDisp=%.3f\n", farDisp, nearDisp);
        return false;
    }

    // Check hard disparity cap at max strength (2.0).
    depth3dReferenceWarp(src, depth.data(), depth.data(), w, h, 1.0f, kDepth3DMaxStrength, 0, left);
    depth3dReferenceWarp(src, depth.data(), depth.data(), w, h, 1.0f, kDepth3DMaxStrength, 1, right);
    const double maxFarDisp = findCentroid(right, 70, 130) - findCentroid(left, 70, 130);
    const double maxNearDisp = std::abs(findCentroid(right, 270, 330) - findCentroid(left, 270, 330));
    const double allowedBinocPx = 2.0 * kDepth3DMaxPerEyeUv * w + 0.5;
    const double allowedNearPx = 2.0 * kDepth3DMaxPerEyeUv * kDepth3DMaxNearRatio * w + 0.5;
    if (!(maxFarDisp > 0.5 && maxFarDisp <= allowedBinocPx && maxNearDisp <= allowedNearPx)) {
        std::fprintf(stderr, "self-test FAILED (cap): maxFar=%.3f (<=%.3f) maxNear=%.3f (<=%.3f)\n",
                     maxFarDisp, allowedBinocPx, maxNearDisp, allowedNearPx);
        return false;
    }

    std::printf("SELFTEST stereo_sign=OK far_disp=+%.2fpx near_disp=%.2fpx (strength=%.2f) max_cap=%.2fpx/binoc\n",
                farDisp, nearDisp, kDepth3DDefaultStrength, maxFarDisp);
    return true;
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr,
                     "usage: %s <model.ncnn.param> <input.ppm> <output-dir> [strength 0..2] [--cpu|--gpu] [--rgba] [more-input.ppm ...]\n",
                     argv[0]);
        return 2;
    }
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
