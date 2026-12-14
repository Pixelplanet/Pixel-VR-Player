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

using namespace pixelvr;

static bool ppmToken(std::istream& f, std::string& token) {
    token.clear();
    char ch = 0;
    while (f.get(ch)) {
        if (ch == '#') { std::string comment; std::getline(f, comment); continue; }
        if (!std::isspace(static_cast<unsigned char>(ch))) { token += ch; break; }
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
    auto ch = [&](int x, int y, int c) { return rgb.pixels[(static_cast<size_t>(y) * rgb.width + x) * 3 + c] / 255.0f; };
    for (int y = 0; y < frame.height; ++y) for (int x = 0; x < frame.width; ++x) {
        const float r = ch(x, y, 0), g = ch(x, y, 1), b = ch(x, y, 2);
        const float yy = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        frame.y[static_cast<size_t>(y) * frame.width + x] = static_cast<uint8_t>(std::lround(16 + 219 * yy));
    }
    for (int y = 0; y < frame.height; y += 2) for (int x = 0; x < frame.width; x += 2) {
        float cb = 0, cr = 0;
        for (int oy = 0; oy < 2; ++oy) for (int ox = 0; ox < 2; ++ox) {
            const float r = ch(x + ox, y + oy, 0), g = ch(x + ox, y + oy, 1), b = ch(x + ox, y + oy, 2);
            const float yy = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            cb += (b - yy) / (2 * (1 - 0.0722f)) * 0.25f;
            cr += (r - yy) / (2 * (1 - 0.2126f)) * 0.25f;
        }
        const size_t i = static_cast<size_t>(y / 2) * frame.width + x;
        frame.uv[i] = static_cast<uint8_t>(std::clamp(std::lround(128 + 224 * cb), 0L, 255L));
        frame.uv[i + 1] = static_cast<uint8_t>(std::clamp(std::lround(128 + 224 * cr), 0L, 255L));
    }
    return frame;
}

static RgbImage fromNv12(const StereoImage& frame, int eye) {
    const int w = frame.width / 2, h = frame.height;
    RgbImage out{w, h, std::vector<uint8_t>(static_cast<size_t>(w) * h * 3)};
    const bool bt709 = frame.colorspace == 1;
    const float kr = bt709 ? 0.2126f : 0.299f, kb = bt709 ? 0.0722f : 0.114f, kg = 1 - kr - kb;
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        const size_t i = static_cast<size_t>(y) * frame.width + eye * w + x;
        const size_t c = static_cast<size_t>(y / 2) * frame.width + eye * w + (x & ~1);
        const float yy = (frame.y[i] - (frame.fullRange ? 0 : 16)) / (frame.fullRange ? 255.0f : 219.0f);
        const float cb = (frame.uv[c] - 128) / (frame.fullRange ? 255.0f : 224.0f);
        const float cr = (frame.uv[c + 1] - 128) / (frame.fullRange ? 255.0f : 224.0f);
        const float r = yy + 2 * (1 - kr) * cr;
        const float b = yy + 2 * (1 - kb) * cb;
        const float g = yy - 2 * kb * (1 - kb) / kg * cb - 2 * kr * (1 - kr) / kg * cr;
        const size_t o = (static_cast<size_t>(y) * w + x) * 3;
        out.pixels[o] = static_cast<uint8_t>(std::lround(std::clamp(r, 0.0f, 1.0f) * 255));
        out.pixels[o + 1] = static_cast<uint8_t>(std::lround(std::clamp(g, 0.0f, 1.0f) * 255));
        out.pixels[o + 2] = static_cast<uint8_t>(std::lround(std::clamp(b, 0.0f, 1.0f) * 255));
    }
    return out;
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s <model.ncnn.param> <input.ppm> <output-dir> [strength 0..2] [--cpu] [more-input.ppm ...]\n", argv[0]);
        return 2;
    }
    float strength = 1.0f;
    bool preferVulkan = true;
    std::vector<std::string> inputs{argv[2]};
    for (int i = 4; i < argc; ++i) {
        if (std::string(argv[i]) == "--cpu") { preferVulkan = false; continue; }
        if (i == 4) {
            char* end = nullptr;
            const float parsed = std::strtof(argv[i], &end);
            if (end != argv[i] && *end == '\0') { strength = std::clamp(parsed, 0.0f, 2.0f); continue; }
        }
        inputs.emplace_back(argv[i]);
    }
    std::filesystem::create_directories(argv[3]);
    Depth3DWorker worker(argv[1], strength, preferVulkan);
    int number = 0;
    for (const std::string& inputPath : inputs) {
        RgbImage rgb;
        if (!readPpm(inputPath, rgb)) { std::fprintf(stderr, "cannot read P6 PPM: %s\n", inputPath.c_str()); return 2; }
        Nv12Frame in = toNv12(rgb);
        in.serial = static_cast<uint64_t>(number + 1);
        if (!worker.submit(std::move(in))) {
            // The one-slot input queue is occupied by a newer frame. The test
            // waits for the current result before submitting the next sample.
            std::fprintf(stderr, "worker input queue unexpectedly occupied\n");
            return 3;
        }
        StereoImage result;
        while (!worker.take(result)) {
            if (!worker.modelError().empty()) {
                std::fprintf(stderr, "depth worker: %s\n", worker.modelError().c_str());
                return 4;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        char name[64];
        std::snprintf(name, sizeof(name), "frame_%02d_left.ppm", number);
        bool ok = writePpm((std::filesystem::path(argv[3]) / name).string(), fromNv12(result, 0));
        std::snprintf(name, sizeof(name), "frame_%02d_right.ppm", number);
        ok = writePpm((std::filesystem::path(argv[3]) / name).string(), fromNv12(result, 1)) && ok;
        std::snprintf(name, sizeof(name), "frame_%02d_depth.ppm", number);
        RgbImage depth{rgb.width & ~1, rgb.height & ~1,
                       std::vector<uint8_t>(static_cast<size_t>(rgb.width & ~1) * (rgb.height & ~1) * 3)};
        for (size_t i = 0; i < result.depthGray.size(); ++i)
            depth.pixels[i * 3] = depth.pixels[i * 3 + 1] = depth.pixels[i * 3 + 2] = result.depthGray[i];
        ok = writePpm((std::filesystem::path(argv[3]) / name).string(), depth) && ok;
        std::printf("PERF depth=%.2f ms warp=%.2f ms depth_fps=%.2f%s\n", result.depthMs, result.warpMs,
                    result.depthUpdated && result.depthMs + result.warpMs > 0.0
                        ? 1000.0 / (result.depthMs + result.warpMs) : 0.0,
                    result.depthUpdated ? "" : " (reused depth)");
        if (!ok) return 5;
        ++number;
    }
    return number > 0 ? 0 : 2;
}
