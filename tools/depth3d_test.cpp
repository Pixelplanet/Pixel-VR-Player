#include "media/depth3d.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <string>
#include <thread>

using namespace pixelvr;

static bool writePpm(const std::string& path, const RgbImage& im) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f << "P6\n" << im.width << ' ' << im.height << "\n255\n";
    f.write(reinterpret_cast<const char*>(im.pixels.data()), static_cast<std::streamsize>(im.pixels.size()));
    return static_cast<bool>(f);
}

int main(int argc, char** argv) {
    const int width = argc > 1 ? std::max(64, std::atoi(argv[1])) : 1920;
    const int height = argc > 2 ? std::max(64, std::atoi(argv[2])) : 1080;
    const std::string outDir = argc > 3 ? argv[3] : "depth3d-output";
    const float strength = argc > 4 ? std::clamp(std::strtof(argv[4], nullptr), 0.0f, 2.0f) : 1.0f;
    std::filesystem::create_directories(outDir);
    Depth3DWorker worker(strength);
    for (int frame = 0; frame < 3; ++frame) {
        RgbImage in{width, height, std::vector<uint8_t>(static_cast<size_t>(width) * height * 3)};
        for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
            const bool object = std::abs(x - (width / 2 + frame * 12)) < width / 8 && std::abs(y - height / 2) < height / 5;
            const uint8_t c = object ? 220 : static_cast<uint8_t>(30 + 180.0 * y / height);
            const size_t p = (static_cast<size_t>(y) * width + x) * 3;
            in.pixels[p] = object ? 230 : c; in.pixels[p + 1] = object ? 80 : c; in.pixels[p + 2] = object ? 40 : c;
        }
        while (!worker.submit(std::move(in))) {
            StereoImage discard; worker.take(discard);
        }
        StereoImage result;
        while (!worker.take(result)) std::this_thread::yield();
        char path[512];
        std::snprintf(path, sizeof(path), "%s/frame_%02d_left.ppm", outDir.c_str(), frame);
        if (!writePpm(path, result.left)) return 2;
        std::snprintf(path, sizeof(path), "%s/frame_%02d_right.ppm", outDir.c_str(), frame);
        if (!writePpm(path, result.right)) return 2;
        RgbImage depth{width, height, std::vector<uint8_t>(result.depth.size() * 3)};
        for (size_t i = 0; i < result.depth.size(); ++i) depth.pixels[i * 3] = depth.pixels[i * 3 + 1] = depth.pixels[i * 3 + 2] = static_cast<uint8_t>(std::clamp(result.depth[i], 0.0f, 1.0f) * 255);
        std::snprintf(path, sizeof(path), "%s/frame_%02d_depth.ppm", outDir.c_str(), frame);
        if (!writePpm(path, depth)) return 2;
        std::printf("PERF depth=%.2f ms warp=%.2f ms depth_fps=%.1f frame=%d\n", result.depthMs, result.warpMs,
                    result.depthMs > 0.0 ? 1000.0 / result.depthMs : 0.0, frame);
    }
    return 0;
}
