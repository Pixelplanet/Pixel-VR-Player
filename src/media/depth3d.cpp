#include "media/depth3d.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace pixelvr {
namespace {
uint8_t luma(const RgbImage& im, int x, int y) {
    const size_t i = (static_cast<size_t>(y) * im.width + x) * 3;
    return static_cast<uint8_t>((77u * im.pixels[i] + 150u * im.pixels[i + 1] + 29u * im.pixels[i + 2]) >> 8);
}

void estimateDepth(const RgbImage& in, std::vector<float>& depth, int& dw, int& dh) {
    dw = std::min(256, in.width);
    dh = std::max(1, static_cast<int>(std::lround(static_cast<double>(in.height) * dw / in.width)));
    depth.resize(static_cast<size_t>(dw) * dh);
    // Low resolution cues combine vertical scene prior, local brightness and
    // edge contrast. Bilateral-like neighborhood smoothing suppresses noise.
    std::vector<float> raw(depth.size());
    for (int y = 0; y < dh; ++y) for (int x = 0; x < dw; ++x) {
        const int sx = std::min(in.width - 1, (x * in.width) / dw);
        const int sy = std::min(in.height - 1, (y * in.height) / dh);
        const float bright = luma(in, sx, sy) / 255.0f;
        const float upper = luma(in, sx, std::max(0, sy - std::max(1, in.height / dh))) / 255.0f;
        const float lower = luma(in, sx, std::min(in.height - 1, sy + std::max(1, in.height / dh))) / 255.0f;
        const float verticalEdge = std::min(1.0f, std::abs(upper - lower) * 2.0f);
        const float horizonPrior = 1.0f - static_cast<float>(y) / std::max(1, dh - 1);
        raw[static_cast<size_t>(y) * dw + x] = std::clamp(0.52f * bright + 0.30f * horizonPrior + 0.18f * verticalEdge, 0.0f, 1.0f);
    }
    for (int y = 0; y < dh; ++y) for (int x = 0; x < dw; ++x) {
        float sum = 0.0f, weight = 0.0f;
        const float center = raw[static_cast<size_t>(y) * dw + x];
        for (int oy = -1; oy <= 1; ++oy) for (int ox = -1; ox <= 1; ++ox) {
            const int xx = std::clamp(x + ox, 0, dw - 1), yy = std::clamp(y + oy, 0, dh - 1);
            const float v = raw[static_cast<size_t>(yy) * dw + xx];
            const float w = (ox == 0 && oy == 0 ? 1.0f : 0.35f) * std::exp(-std::abs(v - center) * 6.0f);
            sum += v * w; weight += w;
        }
        depth[static_cast<size_t>(y) * dw + x] = sum / weight;
    }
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

void warpEye(const RgbImage& in, const std::vector<float>& depth, float sign, float strength, RgbImage& out) {
    const int w = in.width, h = in.height;
    out = {w, h, std::vector<uint8_t>(in.pixels.size(), 0)};
    std::vector<float> z(static_cast<size_t>(w) * h, -1.0f);
    const float maxShift = std::min(w * 0.006f * strength, 12.0f);
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        const size_t p = static_cast<size_t>(y) * w + x;
        const float d = depth[p];
        const int tx = std::clamp(static_cast<int>(std::lround(x + sign * (d - 0.5f) * 2.0f * maxShift)), 0, w - 1);
        const size_t q = static_cast<size_t>(y) * w + tx;
        if (d >= z[q]) {
            z[q] = d;
            std::memcpy(out.pixels.data() + q * 3, in.pixels.data() + p * 3, 3);
        }
    }
    // Fill disocclusion holes from the nearest valid source pixel on the same
    // scanline. This preserves edge detail and avoids long stretched smears.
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
} // namespace

bool makeStereo(const RgbImage& input, float strength, StereoImage& output) {
    if (input.width < 2 || input.height < 2 || input.pixels.size() != static_cast<size_t>(input.width) * input.height * 3) return false;
    strength = std::clamp(strength, 0.0f, 2.0f);
    auto t0 = std::chrono::steady_clock::now();
    std::vector<float> low;
    int dw = 0, dh = 0;
    estimateDepth(input, low, dw, dh);
    output.depth.resize(static_cast<size_t>(input.width) * input.height);
    std::vector<float> filtered = low;
    static thread_local std::vector<float> previous;
    static thread_local int prevW = 0, prevH = 0;
    if (prevW == dw && prevH == dh && previous.size() == low.size()) {
        double delta = 0.0;
        for (size_t i = 0; i < low.size(); ++i) delta += std::abs(low[i] - previous[i]);
        if (delta / low.size() <= 0.22) {
            for (size_t i = 0; i < low.size(); ++i) filtered[i] = low[i] * 0.35f + previous[i] * 0.65f;
        }
    }
    previous = filtered; prevW = dw; prevH = dh;
    for (int y = 0; y < input.height; ++y) for (int x = 0; x < input.width; ++x)
        output.depth[static_cast<size_t>(y) * input.width + x] = guidedDepth(input, filtered, dw, dh, x, y);
    auto t1 = std::chrono::steady_clock::now();
    warpEye(input, output.depth, -1.0f, strength, output.left);
    warpEye(input, output.depth, +1.0f, strength, output.right);
    auto t2 = std::chrono::steady_clock::now();
    output.depthMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    output.warpMs = std::chrono::duration<double, std::milli>(t2 - t1).count();
    return true;
}

Depth3DWorker::Depth3DWorker(float strength) : strength_(std::clamp(strength, 0.0f, 2.0f)), thread_(&Depth3DWorker::run, this) {}
Depth3DWorker::~Depth3DWorker() { stop_.store(true); cv_.notify_one(); if (thread_.joinable()) thread_.join(); }
bool Depth3DWorker::submit(RgbImage frame) {
    std::lock_guard lock(mutex_);
    if (pending_) return false;
    input_ = std::move(frame); pending_ = true; cv_.notify_one(); return true;
}
bool Depth3DWorker::take(StereoImage& result) {
    std::lock_guard lock(mutex_);
    if (!resultReady_) return false;
    result = std::move(result_); resultReady_ = false; return true;
}
uint64_t Depth3DWorker::completed() const { return completed_.load(); }
void Depth3DWorker::run() {
    while (!stop_.load()) {
        RgbImage frame;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return stop_.load() || pending_; });
            if (stop_.load()) break;
            frame = std::move(input_);
            pending_ = false;
        }
        StereoImage out;
        if (makeStereo(frame, strength_, out)) {
            std::lock_guard lock(mutex_); result_ = std::move(out); resultReady_ = true; completed_.fetch_add(1);
        }
    }
}
} // namespace pixelvr
