#include "media/depth3d.hpp"

#include "util/logging.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <numeric>

#ifdef PIXELVR_HAVE_NCNN_DEPTH
#include <net.h>
#endif

namespace pixelvr {
namespace {
constexpr int kModelWidth = 512;
constexpr int kModelHeight = 288;

RgbImage nv12ToRgb(const Nv12Frame& frame) {
    RgbImage rgb{frame.width, frame.height,
                 std::vector<uint8_t>(static_cast<size_t>(frame.width) * frame.height * 3)};
    const bool bt709 = frame.colorspace == 1;
    const float kr = bt709 ? 0.2126f : 0.299f;
    const float kb = bt709 ? 0.0722f : 0.114f;
    const float kg = 1.0f - kr - kb;
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < frame.height; ++y) {
        for (int x = 0; x < frame.width; ++x) {
            const float yy0 = frame.y[static_cast<size_t>(y) * frame.width + x];
            const size_t ci = static_cast<size_t>(y / 2) * frame.width + (x & ~1);
            const float cb0 = frame.uv[ci], cr0 = frame.uv[ci + 1];
            const float yy = frame.fullRange ? yy0 / 255.0f : (yy0 - 16.0f) / 219.0f;
            const float cb = frame.fullRange ? cb0 / 255.0f - 0.5f : (cb0 - 128.0f) / 224.0f;
            const float cr = frame.fullRange ? cr0 / 255.0f - 0.5f : (cr0 - 128.0f) / 224.0f;
            const float r = yy + 2.0f * (1.0f - kr) * cr;
            const float b = yy + 2.0f * (1.0f - kb) * cb;
            const float g = yy - (2.0f * kb * (1.0f - kb) / kg) * cb
                              - (2.0f * kr * (1.0f - kr) / kg) * cr;
            const size_t i = (static_cast<size_t>(y) * frame.width + x) * 3;
            rgb.pixels[i] = static_cast<uint8_t>(std::lround(std::clamp(r, 0.0f, 1.0f) * 255.0f));
            rgb.pixels[i + 1] = static_cast<uint8_t>(std::lround(std::clamp(g, 0.0f, 1.0f) * 255.0f));
            rgb.pixels[i + 2] = static_cast<uint8_t>(std::lround(std::clamp(b, 0.0f, 1.0f) * 255.0f));
        }
    }
    return rgb;
}

RgbImage resizeRgb(const RgbImage& src, int width, int height) {
    RgbImage dst{width, height, std::vector<uint8_t>(static_cast<size_t>(width) * height * 3)};
    const float scaleX = static_cast<float>(src.width) / width;
    const float scaleY = static_cast<float>(src.height) / height;
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
        const float fx = (x + 0.5f) * scaleX - 0.5f;
        const float fy = (y + 0.5f) * scaleY - 0.5f;
        const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, src.width - 1);
        const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, src.height - 1);
        const int x1 = std::min(src.width - 1, x0 + 1), y1 = std::min(src.height - 1, y0 + 1);
        const float ax = std::clamp(fx - std::floor(fx), 0.0f, 1.0f);
        const float ay = std::clamp(fy - std::floor(fy), 0.0f, 1.0f);
        const size_t d = (static_cast<size_t>(y) * width + x) * 3;
        for (int c = 0; c < 3; ++c) {
            const float a = src.pixels[(static_cast<size_t>(y0) * src.width + x0) * 3 + c];
            const float b = src.pixels[(static_cast<size_t>(y0) * src.width + x1) * 3 + c];
            const float c0 = src.pixels[(static_cast<size_t>(y1) * src.width + x0) * 3 + c];
            const float d0 = src.pixels[(static_cast<size_t>(y1) * src.width + x1) * 3 + c];
            dst.pixels[d + c] = static_cast<uint8_t>(std::lround(
                (a * (1.0f - ax) + b * ax) * (1.0f - ay) + (c0 * (1.0f - ax) + d0 * ax) * ay));
        }
    }
    return dst;
}

bool inferZipDepth(const RgbImage& input, const std::string& paramPath,
                   bool preferVulkan, std::vector<float>& depth, double& depthMs, std::string& error) {
#ifdef PIXELVR_HAVE_NCNN_DEPTH
    static thread_local ncnn::Net net;
    static thread_local std::string loadedParam;
    static thread_local bool loadedPreferVulkan = false;
    if (loadedParam != paramPath || loadedPreferVulkan != preferVulkan) {
        net.clear();
        net.opt.num_threads = 4;
        net.opt.use_fp16_storage = true;
        net.opt.use_fp16_arithmetic = true;
        net.opt.use_vulkan_compute = false;
#if NCNN_VULKAN
        const int gpuCount = preferVulkan ? ncnn::get_gpu_count() : 0;
        if (gpuCount > 0) {
            net.opt.use_vulkan_compute = true;
            PIXELVR_LOG_INFO("2D3D: ncnn Vulkan compute enabled (%d device(s))", gpuCount);
        } else {
            PIXELVR_LOG_INFO("2D3D: %s; using CPU inference",
                preferVulkan ? "no ncnn Vulkan device" : "CPU selected by test harness");
        }
#else
        PIXELVR_LOG_INFO("2D3D: ncnn built without Vulkan; using CPU inference");
#endif
        if (net.load_param(paramPath.c_str()) != 0) {
            error = "cannot load ncnn param: " + paramPath;
            return false;
        }
        std::filesystem::path binPath(paramPath);
        binPath.replace_extension(".bin");
        if (net.load_model(binPath.c_str()) != 0) {
            error = "cannot load ncnn weights: " + binPath.string();
            net.clear();
            return false;
        }
        loadedParam = paramPath;
        loadedPreferVulkan = preferVulkan;
    }
    RgbImage modelInput = resizeRgb(input, kModelWidth, kModelHeight);
    ncnn::Mat in(kModelWidth, kModelHeight, 3);
    for (int c = 0; c < 3; ++c) {
        ncnn::Mat channel = in.channel(c);
        for (int y = 0; y < kModelHeight; ++y) {
            float* row = channel.row(y);
            for (int x = 0; x < kModelWidth; ++x)
                row[x] = modelInput.pixels[(static_cast<size_t>(y) * kModelWidth + x) * 3 + c] / 255.0f;
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    ncnn::Extractor ex = net.create_extractor();
    if (ex.input("in0", in) != 0) { error = "ncnn input blob in0 not found"; return false; }
    ncnn::Mat out;
    if (ex.extract("out0", out) != 0 || out.empty()) { error = "ncnn output blob out0 not found"; return false; }
    const auto t1 = std::chrono::steady_clock::now();
    depthMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (out.w != kModelWidth || out.h != kModelHeight || out.total() < static_cast<size_t>(kModelWidth) * kModelHeight) {
        error = "unexpected ZipDepth output tensor shape";
        return false;
    }
    depth.resize(static_cast<size_t>(kModelWidth) * kModelHeight);
    const float* values = out.channel(0);
    std::copy(values, values + depth.size(), depth.begin());
    // ZipDepth produces relative inverse depth. Stretch robust 5th/95th
    // percentiles to the conservative 0..1 warp interval.
    std::vector<float> sorted = depth;
    const size_t lo = sorted.size() * 5 / 100, hi = sorted.size() * 95 / 100;
    std::nth_element(sorted.begin(), sorted.begin() + lo, sorted.end());
    const float near = sorted[lo];
    std::nth_element(sorted.begin() + lo, sorted.begin() + hi, sorted.end());
    const float far = sorted[hi];
    const float range = std::max(1e-6f, far - near);
    for (float& v : depth) v = std::clamp((v - near) / range, 0.0f, 1.0f);
    return true;
#else
    (void)input; (void)paramPath; (void)preferVulkan; (void)depth; (void)depthMs;
    error = "depth3d compiled without ncnn";
    return false;
#endif
}

uint8_t luma(const RgbImage& im, int x, int y) {
    const size_t i = (static_cast<size_t>(y) * im.width + x) * 3;
    return static_cast<uint8_t>((77u * im.pixels[i] + 150u * im.pixels[i + 1] + 29u * im.pixels[i + 2]) >> 8);
}

float guidedDepth(const RgbImage& im, const std::vector<float>& low, int dw, int dh, int x, int y) {
    const float gx = (static_cast<float>(x) * (dw - 1)) / std::max(1, im.width - 1);
    const float gy = (static_cast<float>(y) * (dh - 1)) / std::max(1, im.height - 1);
    const int ix = static_cast<int>(gx), iy = static_cast<int>(gy);
    const float fx = gx - ix, fy = gy - iy;
    const float centerLum = luma(im, x, y) / 255.0f;
    float sum = 0.0f, ws = 0.0f;
    for (int oy = 0; oy <= 1; ++oy) for (int ox = 0; ox <= 1; ++ox) {
        const int xx = std::min(dw - 1, ix + ox), yy = std::min(dh - 1, iy + oy);
        const float v = low[static_cast<size_t>(yy) * dw + xx];
        const float spatial = (ox ? fx : 1 - fx) * (oy ? fy : 1 - fy);
        const int sx = std::clamp(static_cast<int>(std::lround(static_cast<float>(xx) * (im.width - 1) / std::max(1, dw - 1))), 0, im.width - 1);
        const int sy = std::clamp(static_cast<int>(std::lround(static_cast<float>(yy) * (im.height - 1) / std::max(1, dh - 1))), 0, im.height - 1);
        const float guide = luma(im, sx, sy) / 255.0f;
        const float w = spatial * std::exp(-std::abs(guide - centerLum) * 18.0f);
        sum += v * w; ws += w;
    }
    return ws > 1e-6f ? sum / ws : low[static_cast<size_t>(iy) * dw + ix];
}

void warpEye(const RgbImage& in, const std::vector<float>& depth, int depthW, int depthH,
             float sign, float strength, RgbImage& out) {
    const int w = in.width, h = in.height;
    out = {w, h, std::vector<uint8_t>(in.pixels.size(), 0)};
    std::vector<float> z(static_cast<size_t>(w) * h, -1.0f);
    // At strength 1, each eye shifts at most 0.3% of width (0.6% total
    // separation); the midpoint of the depth range stays at the screen plane.
    const float maxShift = w * 0.003f * strength;
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        const size_t p = static_cast<size_t>(y) * w + x;
        const int dx = std::min(depthW - 1, x * depthW / w);
        const int dy = std::min(depthH - 1, y * depthH / h);
        const float d = depth[static_cast<size_t>(dy) * depthW + dx];
        const int tx = std::clamp(static_cast<int>(std::lround(x + sign * (d - 0.5f) * 2.0f * maxShift)), 0, w - 1);
        const size_t q = static_cast<size_t>(y) * w + tx;
        if (d >= z[q]) {
            z[q] = d;
            std::memcpy(out.pixels.data() + q * 3, in.pixels.data() + p * 3, 3);
        }
    }
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < h; ++y) {
        const size_t row = static_cast<size_t>(y) * w;
        int last = -1;
        for (int x = 0; x < w; ++x) {
            if (z[row + x] >= 0.0f) { last = x; continue; }
            int next = x + 1;
            while (next < w && z[row + next] < 0.0f) ++next;
            const int pick = last < 0 ? next : (next >= w || x - last <= next - x ? last : next);
            if (pick < w) std::memcpy(out.pixels.data() + (row + x) * 3, out.pixels.data() + (row + pick) * 3, 3);
        }
    }
}

void rgbToSbsNv12(const RgbImage& left, const RgbImage& right, int colorspace, bool fullRange,
                  StereoImage& out) {
    const int w = left.width, h = left.height, sw = w * 2;
    const float kr = colorspace == 1 ? 0.2126f : 0.299f;
    const float kb = colorspace == 1 ? 0.0722f : 0.114f;
    out.width = sw; out.height = h;
    out.y.resize(static_cast<size_t>(sw) * h);
    out.uv.resize(static_cast<size_t>(sw) * ((h + 1) / 2));
    auto sample = [&](const RgbImage& im, int x, int y, int c) {
        return im.pixels[(static_cast<size_t>(std::min(y, h - 1)) * w + std::min(x, w - 1)) * 3 + c] / 255.0f;
    };
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < h; ++y) for (int eye = 0; eye < 2; ++eye) {
        const RgbImage& im = eye == 0 ? left : right;
        for (int x = 0; x < w; ++x) {
            const float r = sample(im, x, y, 0), g = sample(im, x, y, 1), b = sample(im, x, y, 2);
            const float yy = kr * r + (1.0f - kr - kb) * g + kb * b;
            const size_t dx = static_cast<size_t>(y) * sw + eye * w + x;
            out.y[dx] = static_cast<uint8_t>(std::lround(std::clamp(fullRange ? yy * 255.0f : 16.0f + yy * 219.0f, 0.0f, 255.0f)));
        }
    }
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < h; y += 2) for (int eye = 0; eye < 2; ++eye) {
        const RgbImage& im = eye == 0 ? left : right;
        for (int x = 0; x < w; x += 2) {
            float rr = 0, gg = 0, bb = 0;
            for (int oy = 0; oy < 2; ++oy) for (int ox = 0; ox < 2; ++ox) {
                rr += sample(im, x + ox, y + oy, 0) * 0.25f;
                gg += sample(im, x + ox, y + oy, 1) * 0.25f;
                bb += sample(im, x + ox, y + oy, 2) * 0.25f;
            }
            const float cb = (bb - (kr * rr + (1.0f - kr - kb) * gg + kb * bb)) / (2.0f * (1.0f - kb));
            const float cr = (rr - (kr * rr + (1.0f - kr - kb) * gg + kb * bb)) / (2.0f * (1.0f - kr));
            const float scale = fullRange ? 255.0f : 224.0f;
            const float offset = fullRange ? 127.5f : 128.0f;
            const size_t di = static_cast<size_t>(y / 2) * sw + eye * w + x;
            out.uv[di] = static_cast<uint8_t>(std::lround(std::clamp(offset + cb * scale, 0.0f, 255.0f)));
            out.uv[di + 1] = static_cast<uint8_t>(std::lround(std::clamp(offset + cr * scale, 0.0f, 255.0f)));
        }
    }
}

bool processFrame(const Nv12Frame& frame, const std::string& modelParam, float strength,
                  bool preferVulkan,
                  std::vector<float>& previous, std::chrono::steady_clock::time_point& lastInference,
                  StereoImage& output, std::string& error) {
    if (frame.width < 2 || frame.height < 2 || (frame.width & 1) || (frame.height & 1)
        || frame.y.size() != static_cast<size_t>(frame.width) * frame.height
        || frame.uv.size() != static_cast<size_t>(frame.width) * frame.height / 2) {
        error = "invalid NV12 frame dimensions or planes";
        return false;
    }
    const auto depth0 = std::chrono::steady_clock::now();
    const RgbImage rgb = nv12ToRgb(frame);
    std::vector<float> low;
    double inferenceMs = 0.0;
    const auto now = std::chrono::steady_clock::now();
    const bool runDepth = previous.empty() || now - lastInference >= std::chrono::milliseconds(50);
    if (runDepth) {
        if (!inferZipDepth(rgb, modelParam, preferVulkan, low, inferenceMs, error)) return false;
        if (previous.size() == low.size()) {
            double delta = 0.0;
            for (size_t i = 0; i < low.size(); ++i) delta += std::abs(low[i] - previous[i]);
            if (delta / low.size() <= 0.22) {
                for (size_t i = 0; i < low.size(); ++i) low[i] = low[i] * 0.35f + previous[i] * 0.65f;
            }
        }
        previous = low;
        lastInference = now;
    } else {
        low = previous;
    }
    const int depthW = (frame.width + 1) / 2;
    const int depthH = (frame.height + 1) / 2;
    std::vector<float> guided(static_cast<size_t>(depthW) * depthH);
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < depthH; ++y) for (int x = 0; x < depthW; ++x) {
        const int sx = std::min(frame.width - 1, x * 2), sy = std::min(frame.height - 1, y * 2);
        guided[static_cast<size_t>(y) * depthW + x] = guidedDepth(rgb, low, kModelWidth, kModelHeight, sx, sy);
    }
    const auto depth1 = std::chrono::steady_clock::now();
    const auto warp0 = std::chrono::steady_clock::now();
    RgbImage left, right;
    warpEye(rgb, guided, depthW, depthH, -1.0f, strength, left);
    warpEye(rgb, guided, depthW, depthH, +1.0f, strength, right);
    rgbToSbsNv12(left, right, frame.colorspace, frame.fullRange, output);
    const auto warp1 = std::chrono::steady_clock::now();
    output.serial = frame.serial;
    output.colorspace = frame.colorspace;
    output.fullRange = frame.fullRange;
    output.depthUpdated = runDepth;
    output.depthGray.resize(static_cast<size_t>(frame.width) * frame.height);
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < frame.height; ++y) for (int x = 0; x < frame.width; ++x) {
        const int dx = std::min(depthW - 1, x * depthW / frame.width);
        const int dy = std::min(depthH - 1, y * depthH / frame.height);
        const float d = guided[static_cast<size_t>(dy) * depthW + dx];
        output.depthGray[static_cast<size_t>(y) * frame.width + x] =
            static_cast<uint8_t>(std::lround(std::clamp(d, 0.0f, 1.0f) * 255.0f));
    }
    output.depthMs = std::chrono::duration<double, std::milli>(depth1 - depth0).count();
    output.warpMs = std::chrono::duration<double, std::milli>(warp1 - warp0).count();
    return true;
}
} // namespace

Depth3DWorker::Depth3DWorker(std::string modelParam, float strength, bool preferVulkan)
    : modelParam_(std::move(modelParam)), strength_(std::clamp(strength, 0.0f, 2.0f)), preferVulkan_(preferVulkan),
      thread_(&Depth3DWorker::run, this) {}

Depth3DWorker::~Depth3DWorker() {
    stop_.store(true);
    cv_.notify_one();
    if (thread_.joinable()) thread_.join();
}

bool Depth3DWorker::submit(Nv12Frame frame) {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    if (pending_) return false;
    input_ = std::move(frame);
    pending_ = true;
    cv_.notify_one();
    return true;
}

bool Depth3DWorker::take(StereoImage& result) {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    if (!resultReady_) return false;
    result = std::move(result_);
    resultReady_ = false;
    return true;
}

uint64_t Depth3DWorker::completed() const { return completed_.load(); }
bool Depth3DWorker::modelReady() const { return modelReady_.load(); }

std::string Depth3DWorker::modelError() const {
    std::lock_guard lock(mutex_);
    return modelError_;
}

void Depth3DWorker::setModelError(std::string error) {
    std::lock_guard lock(mutex_);
    modelError_ = std::move(error);
}

void Depth3DWorker::run() {
#ifndef PIXELVR_HAVE_NCNN_DEPTH
    setModelError("ncnn support was not built");
    return;
#else
    std::vector<float> previous;
    auto lastInference = std::chrono::steady_clock::time_point{};
    RgbImage warmup{kModelWidth, kModelHeight,
                    std::vector<uint8_t>(static_cast<size_t>(kModelWidth) * kModelHeight * 3, 128)};
    std::vector<float> warmDepth;
    double warmMs = 0.0;
    std::string warmError;
    if (!inferZipDepth(warmup, modelParam_, preferVulkan_, warmDepth, warmMs, warmError)) {
        setModelError(warmError);
        PIXELVR_LOG_WARN("2D3D: model warm-up failed: %s", warmError.c_str());
        return;
    }
    modelReady_.store(true);
    PIXELVR_LOG_INFO("2D3D: ZipDepth ready (warm-up %.1f ms)", warmMs);
    while (!stop_.load()) {
        Nv12Frame frame;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return stop_.load() || pending_; });
            if (stop_.load()) break;
            frame = std::move(input_);
            pending_ = false;
        }
        StereoImage out;
        std::string error;
        if (!processFrame(frame, modelParam_, strength_, preferVulkan_, previous, lastInference, out, error)) {
            if (!error.empty() && modelError().empty()) {
                setModelError(error);
                PIXELVR_LOG_WARN("2D3D: %s", error.c_str());
            }
            continue;
        }
        {
            std::lock_guard lock(mutex_);
            result_ = std::move(out);
            resultReady_ = true;
            modelError_.clear();
        }
        completed_.fetch_add(1);
    }
#endif
}
} // namespace pixelvr
