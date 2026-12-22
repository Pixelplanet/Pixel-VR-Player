#include "media/depth3d_still.hpp"

#include "media/depth3d.hpp"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstddef>
#include <utility>

namespace pixelvr {

namespace {

constexpr int kStep = 32;       // the model halves its input five times
constexpr int kMinSide = 160;   // very wide panoramas: keep enough lines to see anything
constexpr int kMaxSide = 896;

size_t count(int w, int h) { return static_cast<size_t>(w) * static_cast<size_t>(h); }

// One box blur along rows, then a transpose; two calls blur both directions and restore the layout.
void boxRowsTransposed(const std::vector<float>& in, int w, int h, int r, std::vector<float>& out) {
    out.resize(in.size());
    const float inv = 1.0f / static_cast<float>(2 * r + 1);
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < h; ++y) {
        const float* row = in.data() + count(w, y);
        double sum = 0.0;
        for (int i = -r; i <= r; ++i) sum += row[std::clamp(i, 0, w - 1)];
        for (int x = 0; x < w; ++x) {
            out[count(h, x) + static_cast<size_t>(y)] = static_cast<float>(sum) * inv;
            sum += row[std::min(w - 1, x + r + 1)] - row[std::max(0, x - r)];
        }
    }
}

// Three box blurs are close enough to a Gaussian here.
void blur(std::vector<float>& a, int w, int h, float sigma) {
    const int r = std::max(1, static_cast<int>(std::lround(0.5f * (std::sqrt(4.0f * sigma * sigma + 1.0f) - 1.0f))));
    std::vector<float> t;
    for (int i = 0; i < 3; ++i) {
        boxRowsTransposed(a, w, h, r, t);
        boxRowsTransposed(t, h, w, r, a);
    }
}

void resizeBilinear(const std::vector<float>& in, int w, int h, int outW, int outH, std::vector<float>& out) {
    out.resize(count(outW, outH));
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < outH; ++y) {
        const float fy = std::clamp((static_cast<float>(y) + 0.5f) * h / outH - 0.5f, 0.0f, static_cast<float>(h - 1));
        const int y0 = static_cast<int>(fy);
        const int y1 = std::min(h - 1, y0 + 1);
        const float ay = fy - y0;
        const float* a = in.data() + count(w, y0);
        const float* b = in.data() + count(w, y1);
        float* dst = out.data() + count(outW, y);
        for (int x = 0; x < outW; ++x) {
            const float fx = std::clamp((static_cast<float>(x) + 0.5f) * w / outW - 0.5f, 0.0f, static_cast<float>(w - 1));
            const int x0 = static_cast<int>(fx);
            const int x1 = std::min(w - 1, x0 + 1);
            const float ax = fx - x0;
            dst[x] = (a[x0] * (1.0f - ax) + a[x1] * ax) * (1.0f - ay) + (b[x0] * (1.0f - ax) + b[x1] * ax) * ay;
        }
    }
}

// Smallest and largest value within `r` pixels, one direction at a time (r is 3, so plain loops win).
void rangeWithin(const std::vector<float>& in, int w, int h, int r, std::vector<float>& lo, std::vector<float>& hi) {
    std::vector<float> l(in.size()), u(in.size());
    lo.resize(in.size());
    hi.resize(in.size());
#ifdef _OPENMP
#pragma omp parallel num_threads(4)
#endif
    {
#ifdef _OPENMP
#pragma omp for schedule(static)
#endif
        for (int y = 0; y < h; ++y) {
            const float* row = in.data() + count(w, y);
            for (int x = 0; x < w; ++x) {
                float a = row[x], b = row[x];
                for (int i = std::max(0, x - r); i <= std::min(w - 1, x + r); ++i) {
                    a = std::min(a, row[i]);
                    b = std::max(b, row[i]);
                }
                l[count(w, y) + x] = a;
                u[count(w, y) + x] = b;
            }
        }
#ifdef _OPENMP
#pragma omp for schedule(static)
#endif
        for (int y = 0; y < h; ++y) {
            float* dl = lo.data() + count(w, y);
            float* du = hi.data() + count(w, y);
            const int y0 = std::max(0, y - r);
            std::copy_n(l.data() + count(w, y0), w, dl);
            std::copy_n(u.data() + count(w, y0), w, du);
            for (int j = y0 + 1; j <= std::min(h - 1, y + r); ++j) {
                const float* sl = l.data() + count(w, j);
                const float* su = u.data() + count(w, j);
                for (int x = 0; x < w; ++x) {
                    dl[x] = std::min(dl[x], sl[x]);
                    du[x] = std::max(du[x], su[x]);
                }
            }
        }
    }
}

} // namespace

Depth3DStillShape depth3dStillShape(int width, int height) {
    Depth3DStillShape s;
    if (width < 2 || height < 2) return s;
    const double scale = std::sqrt(static_cast<double>(kDepth3DWidth) * kDepth3DHeight /
                                   (static_cast<double>(width) * height));
    const auto side = [&](int v) {
        const int n = static_cast<int>(std::lround(std::min(1.0e5, v * scale) / kStep)) * kStep;
        return std::clamp(n, kMinSide, kMaxSide);
    };
    s.lowW = side(width);
    s.lowH = side(height);
    if (std::max(width, height) * 4 >= std::max(s.lowW, s.lowH) * 5) {
        s.highW = s.lowW * 2;
        s.highH = s.lowH * 2;
    }
    return s;
}

void depth3dStillResize(const std::vector<uint8_t>& rgba, int width, int height, int outW, int outH,
                        std::vector<float>& planar) {
    planar.clear();
    if (width < 1 || height < 1 || outW < 1 || outH < 1 || rgba.size() < count(width, height) * 4) return;
    const size_t n = count(outW, outH);
    planar.resize(n * 3);
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < outH; ++y) {
        const int y0 = static_cast<int>(static_cast<int64_t>(y) * height / outH);
        const int y1 = std::max(y0 + 1, static_cast<int>((static_cast<int64_t>(y + 1) * height + outH - 1) / outH));
        for (int x = 0; x < outW; ++x) {
            const int x0 = static_cast<int>(static_cast<int64_t>(x) * width / outW);
            const int x1 = std::max(x0 + 1, static_cast<int>((static_cast<int64_t>(x + 1) * width + outW - 1) / outW));
            uint32_t sum[3] = {0, 0, 0};
            uint32_t samples = 0;
            for (int j = y0; j < std::min(y1, height); ++j) {
                const uint8_t* p = rgba.data() + (count(width, j) + static_cast<size_t>(x0)) * 4;
                for (int i = x0; i < std::min(x1, width); ++i, p += 4) {
                    sum[0] += p[0];
                    sum[1] += p[1];
                    sum[2] += p[2];
                    ++samples;
                }
            }
            const float inv = 1.0f / (255.0f * static_cast<float>(std::max(1u, samples)));
            const size_t at = count(outW, y) + static_cast<size_t>(x);
            for (int c = 0; c < 3; ++c) planar[n * c + at] = static_cast<float>(sum[c]) * inv;
        }
    }
}

bool depth3dStillFuse(const std::vector<float>& low, int lowW, int lowH, const std::vector<float>& high, int highW,
                      int highH, std::vector<float>& out) {
    if (lowW < 1 || lowH < 1 || highW < 1 || highH < 1 || low.size() != count(lowW, lowH) ||
        high.size() != count(highW, highH)) {
        return false;
    }
    std::vector<float> base;
    resizeBilinear(low, lowW, lowH, highW, highH, base);
    const size_t n = high.size();
    // The two passes do not share a scale: fit the detail pass to the base first.
    double ma = 0.0, mb = 0.0;
    for (size_t i = 0; i < n; ++i) {
        ma += base[i];
        mb += high[i];
    }
    ma /= static_cast<double>(n);
    mb /= static_cast<double>(n);
    double cov = 0.0, var = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double b = high[i] - mb;
        cov += (base[i] - ma) * b;
        var += b * b;
    }
    // When the passes disagree about near and far the fit tends to zero or below; detail must never turn inside out.
    const float gain = static_cast<float>(std::clamp(var > 1e-12 ? cov / var : 1.0, 0.3, 3.0));
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
        out[i] = high[i] * gain;
        base[i] -= out[i];
    }
    blur(base, highW, highH, static_cast<float>(std::max(highW, highH)) / 40.0f);
    for (size_t i = 0; i < n; ++i) out[i] += base[i];
    return true;
}

void depth3dStillNormalise(std::vector<float>& depth) {
    if (depth.empty()) return;
    std::vector<float> sorted = depth;
    const size_t loIdx = sorted.size() * 5 / 100;
    const size_t hiIdx = std::min(sorted.size() - 1, sorted.size() * 95 / 100);
    std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(loIdx), sorted.end());
    const float low = sorted[loIdx];
    std::nth_element(sorted.begin() + static_cast<std::ptrdiff_t>(loIdx),
                     sorted.begin() + static_cast<std::ptrdiff_t>(hiIdx), sorted.end());
    const float inv = 1.0f / std::max(1e-4f, sorted[hiIdx] - low);
    for (float& d : depth) d = std::clamp(depth3dDampNear((d - low) * inv), 0.0f, 1.0f);
}

void depth3dStillSnapEdges(const std::vector<float>& planar, int width, int height, std::vector<float>& depth) {
    const size_t n = count(width, height);
    if (width < 8 || height < 8 || depth.size() != n || planar.size() != n * 3) return;
    constexpr int kRamp = 3;          // half width of the ramp an outline has in the map
    constexpr int kLook = 8;          // how far to look for the colours of the two sides
    constexpr float kMinStep = 0.06f; // smaller depth steps are surfaces, not outlines
    constexpr float kNoise = 0.002f;  // colour variance that counts as "no difference"
    std::vector<float> lo, hi;
    rangeWithin(depth, width, height, kRamp, lo, hi);
    const std::vector<float> src = depth;
    const float* rgb[3] = {planar.data(), planar.data() + n, planar.data() + 2 * n};
#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(dynamic, 16)
#endif
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t at = count(width, y) + static_cast<size_t>(x);
            const float step = hi[at] - lo[at];
            if (step <= kMinStep) continue;
            float nearC[3] = {}, farC[3] = {};
            int nearN = 0, farN = 0;
            for (int j = std::max(0, y - kLook); j <= std::min(height - 1, y + kLook); j += 2) {
                for (int i = std::max(0, x - kLook); i <= std::min(width - 1, x + kLook); i += 2) {
                    const size_t p = count(width, j) + static_cast<size_t>(i);
                    const float d = src[p];
                    if (d - lo[at] < 0.25f * step) {
                        for (int c = 0; c < 3; ++c) farC[c] += rgb[c][p];
                        ++farN;
                    } else if (hi[at] - d < 0.25f * step) {
                        for (int c = 0; c < 3; ++c) nearC[c] += rgb[c][p];
                        ++nearN;
                    }
                }
            }
            if (nearN == 0 || farN == 0) continue;
            float toNear = 0.0f, toFar = 0.0f, apart = 0.0f;
            for (int c = 0; c < 3; ++c) {
                const float nc = nearC[c] / nearN, fc = farC[c] / farN, v = rgb[c][at];
                toNear += (v - nc) * (v - nc);
                toFar += (v - fc) * (v - fc);
                apart += (nc - fc) * (nc - fc);
            }
            const float side = 1.0f / (1.0f + std::exp(std::clamp((toNear - toFar) / (0.25f * apart + kNoise), -30.0f, 30.0f)));
            const float trust = apart / (apart + 4.0f * kNoise);
            depth[at] = src[at] * (1.0f - trust) + (lo[at] + step * side) * trust;
        }
    }
}

bool depth3dFlatPictureName(const std::string& name) {
    static constexpr const char* kStereoWords[] = {"sbs", "hsbs", "fsbs", "tb",   "htb", "tab", "htab", "ou",  "hou",  "lr",
                                                   "rl",  "3d",   "mpo",  "jps", "pns", "sidebyside", "overunder", "anaglyph"};
    std::string word;
    for (std::size_t i = 0; i <= name.size(); ++i) {
        const unsigned char c = i < name.size() ? static_cast<unsigned char>(name[i]) : 0;
        if (std::isalnum(c) != 0) {
            word += static_cast<char>(std::tolower(c));
            continue;
        }
        for (const char* w : kStereoWords) {
            if (word == w) return false;
        }
        word.clear();
    }
    return true;
}

Depth3DSlide depth3dStillSlide(bool animated, bool sphere, const std::string& name) {
    return !animated && !sphere && depth3dFlatPictureName(name) ? Depth3DSlide::Still : Depth3DSlide::None;
}

std::shared_ptr<const DepthMap> Depth3DStillCache::find(const std::string& key) {
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].key != key) continue;
        Entry e = std::move(entries_[i]);
        entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
        entries_.push_back(std::move(e));
        return entries_.back().map;
    }
    return nullptr;
}

void Depth3DStillCache::put(const std::string& key, DepthMap map) {
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].key == key) {
            entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    if (entries_.size() >= kCapacity) entries_.erase(entries_.begin());
    entries_.push_back({key, std::make_shared<const DepthMap>(std::move(map))});
}

} // namespace pixelvr
