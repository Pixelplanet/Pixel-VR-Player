#include "media/depth3d.hpp"
#include "media/depth3d_still.hpp"
#include "media/depth3d_temporal_state.hpp"

#include "util/logging.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef PIXELVR_HAVE_NCNN_DEPTH
#include <layer.h>
#include <net.h>
#include <paramdict.h>
#endif

namespace pixelvr {

bool depth3dDefaultPreferVulkan() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return false;
#else
    return true;
#endif
}

std::string depth3dFindModel(const std::string& envPath, const std::string& home, const std::string& exeDir) {
    namespace fs = std::filesystem;
    if (!envPath.empty()) return envPath;
    const std::string user =
        (fs::path(home.empty() ? "." : home) / ".local/share/pixelvr/depth3d" / kDepth3DModelFile).string();
    if (depth3dModelFilesPresent(user) || exeDir.empty()) return user;
    const std::string shipped = (fs::path(exeDir) / "depth3d" / kDepth3DModelFile).string();
    return depth3dModelFilesPresent(shipped) ? shipped : user;
}

bool depth3dUseShippedModel() {
    const char* env = std::getenv("PIXELVR_2D3D_MODEL");
    if (env != nullptr && *env != '\0') return false;
    const char* home = std::getenv("HOME");
    const std::string homeDir = home != nullptr ? home : "";
    std::error_code ec;
    const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) return false;
    const std::string model = depth3dFindModel("", homeDir, exe.parent_path().string());
    if (model == depth3dFindModel("", homeDir, "")) return false;  // the user's folder, the App's own default
    return ::setenv("PIXELVR_2D3D_MODEL", model.c_str(), 1) == 0;
}

namespace {

inline float smoothstepf(float edge0, float edge1, float x) {
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline float sampleDepthBilinear(const uint16_t* depth, int w, int h, float u, float v) {
    const float fx = std::clamp(u, 0.0f, 1.0f) * static_cast<float>(w - 1);
    const float fy = std::clamp(v, 0.0f, 1.0f) * static_cast<float>(h - 1);
    const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, w - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, h - 1);
    const int x1 = std::min(w - 1, x0 + 1);
    const int y1 = std::min(h - 1, y0 + 1);
    const float ax = fx - static_cast<float>(x0);
    const float ay = fy - static_cast<float>(y0);
    const float d00 = depth[static_cast<size_t>(y0) * w + x0] * (1.0f / 65535.0f);
    const float d10 = depth[static_cast<size_t>(y0) * w + x1] * (1.0f / 65535.0f);
    const float d01 = depth[static_cast<size_t>(y1) * w + x0] * (1.0f / 65535.0f);
    const float d11 = depth[static_cast<size_t>(y1) * w + x1] * (1.0f / 65535.0f);
    return (d00 * (1.0f - ax) + d10 * ax) * (1.0f - ay) +
           (d01 * (1.0f - ax) + d11 * ax) * ay;
}

}  // namespace

#ifdef PIXELVR_HAVE_NCNN_DEPTH

// Single-pass direct downscale from NV12 to 512x288 planar RGB float [0, 1]
// plus a 512x288 luma buffer for scene-cut detection. Samples only 147k pixels
// regardless of source resolution (14x fewer than 1080p full-res conversion).
bool nv12ToModelInput(const Nv12Frame& frame, ncnn::Mat& in, std::vector<float>& luma) {
    if (frame.width < 2 || frame.height < 2 || (frame.width & 1) || (frame.height & 1) ||
        frame.y.size() != static_cast<size_t>(frame.width) * frame.height ||
        frame.uv.size() != static_cast<size_t>(frame.width) * frame.height / 2) {
        return false;
    }
    in.create(kDepth3DWidth, kDepth3DHeight, 3);
    luma.resize(static_cast<size_t>(kDepth3DWidth) * kDepth3DHeight);

    float* chR = in.channel(0);
    float* chG = in.channel(1);
    float* chB = in.channel(2);

    float kr = 0.2126f;
    float kb = 0.0722f;
    if (frame.colorspace == 5 || frame.colorspace == 6) {
        kr = 0.299f;
        kb = 0.114f;
    } else if (frame.colorspace == 9) {
        kr = 0.2627f;
        kb = 0.0593f;
    }
    const float kg = 1.0f - kr - kb;
    const float c0 = 2.0f * (1.0f - kr);
    const float c1 = -2.0f * kb * (1.0f - kb) / kg;
    const float c2 = -2.0f * kr * (1.0f - kr) / kg;
    const float c3 = 2.0f * (1.0f - kb);

    const float scaleX = static_cast<float>(frame.width) / static_cast<float>(kDepth3DWidth);
    const float scaleY = static_cast<float>(frame.height) / static_cast<float>(kDepth3DHeight);
    // HDR frames go through the conversion curves per model pixel, so the depth model sees the
    // picture the screen shows (docs/HDR_TO_SDR.md). SDR frames are untouched.
    const bool hdrOn = frame.hdr.active();
    const float* hdrCurves = hdrOn ? hdrCurvesCached(frame.hdr, frame.hdrGain) : nullptr;
    const int srcW = frame.width;
    const int srcH = frame.height;
    const int uvH = srcH / 2;
    const uint8_t* yPlane = frame.y.data();
    const uint8_t* uvPlane = frame.uv.data();
    const bool fullRange = frame.fullRange;

#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int dy = 0; dy < kDepth3DHeight; ++dy) {
        const float fy = (static_cast<float>(dy) + 0.5f) * scaleY - 0.5f;
        const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, srcH - 1);
        const int y1 = std::min(srcH - 1, y0 + 1);
        const float wy = std::clamp(fy - std::floor(fy), 0.0f, 1.0f);
        const int cy = std::clamp(y0 / 2, 0, uvH - 1);
        const uint8_t* rowY0 = yPlane + static_cast<size_t>(y0) * srcW;
        const uint8_t* rowY1 = yPlane + static_cast<size_t>(y1) * srcW;
        const uint8_t* rowUV = uvPlane + static_cast<size_t>(cy) * srcW;

        const size_t dstRow = static_cast<size_t>(dy) * kDepth3DWidth;
        for (int dx = 0; dx < kDepth3DWidth; ++dx) {
            const float fx = (static_cast<float>(dx) + 0.5f) * scaleX - 0.5f;
            const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, srcW - 1);
            const int x1 = std::min(srcW - 1, x0 + 1);
            const float wx = std::clamp(fx - std::floor(fx), 0.0f, 1.0f);

            const float y00 = static_cast<float>(rowY0[x0]);
            const float y10 = static_cast<float>(rowY0[x1]);
            const float y01 = static_cast<float>(rowY1[x0]);
            const float y11 = static_cast<float>(rowY1[x1]);
            const float yVal = (y00 * (1.0f - wx) + y10 * wx) * (1.0f - wy) +
                               (y01 * (1.0f - wx) + y11 * wx) * wy;

            const int cx = x0 & ~1;
            const float cb0 = static_cast<float>(rowUV[cx]);
            const float cr0 = static_cast<float>(rowUV[cx + 1]);

            const float yy = fullRange ? (yVal * (1.0f / 255.0f)) : ((yVal - 16.0f) * (1.0f / 219.0f));
            const float cb = fullRange ? (cb0 * (1.0f / 255.0f) - 0.5f) : ((cb0 - 128.0f) * (1.0f / 224.0f));
            const float cr = fullRange ? (cr0 * (1.0f / 255.0f) - 0.5f) : ((cr0 - 128.0f) * (1.0f / 224.0f));

            float r = std::clamp(yy + c0 * cr, 0.0f, 1.0f);
            float g = std::clamp(yy + c1 * cb + c2 * cr, 0.0f, 1.0f);
            float b = std::clamp(yy + c3 * cb, 0.0f, 1.0f);
            if (hdrOn) {
                float px[3] = {r, g, b};
                hdrToSdrCurves(px, hdrCurves, frame.hdr);
                r = px[0];
                g = px[1];
                b = px[2];
            }

            const size_t idx = dstRow + static_cast<size_t>(dx);
            chR[idx] = r;
            chG[idx] = g;
            chB[idx] = b;
            luma[idx] = std::clamp(yy, 0.0f, 1.0f);
        }
    }
    return true;
}

namespace {

bool rgba512ToModelInput(const std::vector<uint8_t>& rgba, ncnn::Mat& in, std::vector<float>& luma) {
    const size_t pixels = static_cast<size_t>(kDepth3DWidth) * kDepth3DHeight;
    if (rgba.size() != pixels * 4) return false;
    in.create(kDepth3DWidth, kDepth3DHeight, 3);
    luma.resize(pixels);
    float* chR = in.channel(0);
    float* chG = in.channel(1);
    float* chB = in.channel(2);
    const uint8_t* src = rgba.data();
    constexpr float kInv255 = 1.0f / 255.0f;
    for (size_t i = 0; i < pixels; ++i) {
        const float r = src[i * 4 + 0] * kInv255;
        const float g = src[i * 4 + 1] * kInv255;
        const float b = src[i * 4 + 2] * kInv255;
        chR[i] = r;
        chG[i] = g;
        chB[i] = b;
        luma[i] = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    }
    return true;
}

// The exported graph is convolutional except for a few layers with the size of a 512x288 input written into
// them: full-width / full-height average pools and resizes to a fixed size. Giving those layers scaled numbers
// lets the same loaded weights take a picture at its own shape and at a larger size.
struct SizedLayer {
    size_t index = 0;                          // in ncnn::Net::layers(), which keeps the order of the file
    std::vector<std::pair<int, int>> ints;     // the layer's parameters as written
    std::vector<std::pair<int, float>> floats;
    std::vector<int> widthIds;                 // which of them follow the input's width / height
    std::vector<int> heightIds;
};

std::vector<SizedLayer> readSizedLayers(const std::string& paramPath) {
    std::vector<SizedLayer> out;
    std::ifstream file(paramPath);
    std::string line;
    for (int i = 0; i < 2; ++i) std::getline(file, line);  // magic, counts
    for (size_t index = 0; std::getline(file, line); ++index) {
        std::istringstream in(line);
        std::string type, name, token;
        int inputs = 0, outputs = 0;
        if (!(in >> type >> name >> inputs >> outputs)) break;
        const bool pool = type == "Pooling";
        const bool resize = type == "Interp";
        if (!pool && !resize) continue;
        for (int i = 0; i < inputs + outputs; ++i) in >> token;
        SizedLayer layer;
        layer.index = index;
        while (in >> token) {
            const size_t eq = token.find('=');
            if (eq == std::string::npos) continue;
            const int id = std::atoi(token.c_str());
            const std::string value = token.substr(eq + 1);
            if (value.find_first_of(".e") != std::string::npos) {
                layer.floats.emplace_back(id, static_cast<float>(std::atof(value.c_str())));
                continue;
            }
            const int v = std::atoi(value.c_str());
            layer.ints.emplace_back(id, v);
            // Pools of 5 and less are ordinary windows; the others span the whole map.
            if (pool && v > 5 && (id == 1 || id == 2)) layer.widthIds.push_back(id);
            if (pool && v > 5 && (id == 11 || id == 12)) layer.heightIds.push_back(id);
            if (resize && v > 0 && id == 4) layer.widthIds.push_back(id);
            if (resize && v > 0 && id == 3) layer.heightIds.push_back(id);
        }
        if (!layer.widthIds.empty() || !layer.heightIds.empty()) out.push_back(std::move(layer));
    }
    return out;
}

struct ZipDepthRunner {
    ncnn::Net net;
    std::vector<SizedLayer> sizedLayers;
    int shapeW = kDepth3DWidth;
    int shapeH = kDepth3DHeight;
    std::string loadedParam;
    bool loadedPreferVulkan = false;
    bool loaded = false;
    bool usingVulkan = false;

    bool ensureLoaded(const std::string& paramPath, bool preferVulkan, std::string& error) {
        if (loaded && loadedParam == paramPath && loadedPreferVulkan == preferVulkan) return true;
        net.clear();
        loaded = false;
        usingVulkan = false;

        net.opt.num_threads = 4;
        net.opt.use_fp16_storage = true;
        net.opt.use_fp16_arithmetic = true;
        net.opt.use_vulkan_compute = false;
#if NCNN_VULKAN
        const int gpuCount = preferVulkan ? ncnn::get_gpu_count() : 0;
        if (gpuCount > 0) {
            net.opt.use_vulkan_compute = true;
            usingVulkan = true;
            PIXELVR_LOG_INFO("2D3D: ncnn Vulkan compute enabled (%d device(s))", gpuCount);
        } else {
            PIXELVR_LOG_INFO("2D3D: using ncnn CPU inference (%s)",
                             preferVulkan ? "no Vulkan compute device" : "CPU selected");
        }
#else
        PIXELVR_LOG_INFO("2D3D: using ncnn CPU inference (built without Vulkan)");
#endif
        if (net.load_param(paramPath.c_str()) != 0) {
            error = "cannot load ncnn param";
            return false;
        }
        std::filesystem::path binPath(paramPath);
        binPath.replace_extension(".bin");
        if (net.load_model(binPath.c_str()) != 0) {
            error = "cannot load ncnn weights";
            net.clear();
            return false;
        }
        loadedParam = paramPath;
        loadedPreferVulkan = preferVulkan;
        loaded = true;
        sizedLayers = readSizedLayers(paramPath);
        shapeW = kDepth3DWidth;
        shapeH = kDepth3DHeight;
        return true;
    }

    // Other sizes than 512x288 work on the CPU only (Vulkan pipelines are built for one shape).
    bool anyShape() const { return !usingVulkan && !sizedLayers.empty(); }

    bool setShape(int w, int h) {
        if (w == shapeW && h == shapeH) return true;
        if (!anyShape() || w % 32 != 0 || h % 32 != 0) return false;
        const std::vector<ncnn::Layer*>& layers = net.layers();
        shapeW = shapeH = 0;  // (until all layers have it: a half-done change must not pass for either size)
        for (const SizedLayer& s : sizedLayers) {
            if (s.index >= layers.size()) return false;
            ncnn::ParamDict pd;
            for (const auto& [id, value] : s.floats) pd.set(id, value);
            for (const auto& [id, value] : s.ints) {
                int v = value;
                if (std::find(s.widthIds.begin(), s.widthIds.end(), id) != s.widthIds.end()) {
                    v = value * w / kDepth3DWidth;
                } else if (std::find(s.heightIds.begin(), s.heightIds.end(), id) != s.heightIds.end()) {
                    v = value * h / kDepth3DHeight;
                }
                pd.set(id, v);
            }
            if (layers[s.index]->load_param(pd) != 0) return false;
        }
        shapeW = w;
        shapeH = h;
        return true;
    }

    bool inferRaw(const ncnn::Mat& in, std::vector<float>& rawOut, double& depthMs, std::string& error) {
        const auto t0 = std::chrono::steady_clock::now();
        if (!setShape(in.w, in.h)) {
            error = "unsupported depth input size";
            return false;
        }
        ncnn::Extractor ex = net.create_extractor();
        if (ex.input("in0", in) != 0) {
            error = "ncnn input blob in0 not found";
            return false;
        }
        ncnn::Mat out;
        if (ex.extract("out0", out) != 0 || out.empty()) {
            error = "ncnn output blob out0 not found";
            return false;
        }
        const auto t1 = std::chrono::steady_clock::now();
        depthMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const size_t pixels = static_cast<size_t>(in.w) * in.h;
        if (out.w != in.w || out.h != in.h || out.total() < pixels) {
            error = "unexpected ZipDepth output tensor shape";
            return false;
        }
        rawOut.resize(pixels);
        const float* values = out.channel(0);
        std::copy(values, values + pixels, rawOut.begin());
        // Damaged weights: the percentile sort in postprocessDepth must never see a NaN.
        if (!std::all_of(rawOut.begin(), rawOut.end(), [](float v) { return std::isfinite(v); })) {
            error = "the depth model returned invalid values";
            return false;
        }
        return true;
    }
};

void postprocessDepth(const std::vector<float>& raw, const std::vector<float>& curLuma,
                      float depthAlpha, Depth3DTemporalState& state, std::vector<uint16_t>& out16,
                      bool& sceneCut) {
    const size_t n = raw.size();
    std::vector<float> sorted = raw;
    const size_t loIdx = n * 5 / 100;
    const size_t hiIdx = n * 95 / 100;
    std::nth_element(sorted.begin(), sorted.begin() + loIdx, sorted.end());
    const float pLow = sorted[loIdx];
    std::nth_element(sorted.begin() + loIdx, sorted.begin() + hiIdx, sorted.end());
    const float pHigh = sorted[hiIdx];
    const float instantRange = std::max(1e-4f, pHigh - pLow);

    // Check for scene cuts using both input luma MAD and per-frame normalized depth MAD
    // so sudden cuts snap cleanly instead of smearing.
    sceneCut = state.prevDepth.size() != n;
    if (!sceneCut) {
        double lumaDiff = 0.0;
        if (state.prevLuma.size() == n && curLuma.size() == n) {
            for (size_t i = 0; i < n; ++i) {
                lumaDiff += std::abs(curLuma[i] - state.prevLuma[i]);
            }
            if (lumaDiff / static_cast<double>(n) > 0.18) {
                sceneCut = true;
            }
        }
        if (!sceneCut) {
            double depthDiff = 0.0;
            for (size_t i = 0; i < n; ++i) {
                const float instantNorm = depth3dDampNear((raw[i] - pLow) / instantRange);
                depthDiff += std::abs(instantNorm - state.prevDepth[i]);
            }
            if (depthDiff / static_cast<double>(n) > 0.22) {
                sceneCut = true;
            }
        }
    }

    // Smooth percentile bounds over time so the depth range does not pump when
    // foreground objects enter or leave the frame; snap immediately on cuts.
    if (sceneCut || !state.hasRange) {
        state.smoothLow = pLow;
        state.smoothHigh = pHigh;
        state.hasRange = true;
    } else {
        constexpr float kRangeAlpha = 0.15f;
        state.smoothLow = state.smoothLow * (1.0f - kRangeAlpha) + pLow * kRangeAlpha;
        state.smoothHigh = state.smoothHigh * (1.0f - kRangeAlpha) + pHigh * kRangeAlpha;
    }
    const float range = std::max(1e-4f, state.smoothHigh - state.smoothLow);

    std::vector<float> curDepth(n);
    for (size_t i = 0; i < n; ++i) {
        curDepth[i] = depth3dDampNear((raw[i] - state.smoothLow) / range);
    }

    // IIR temporal stabilization between non-cut frames (controlled live by
    // the Depth Smoothing slider); the renderer also cross-fades between depth textures.
    if (!sceneCut && state.prevDepth.size() == n && depthAlpha < 0.999f) {
        const float a = std::clamp(depthAlpha, 0.10f, 1.0f);
        for (size_t i = 0; i < n; ++i) {
            curDepth[i] = curDepth[i] * a + state.prevDepth[i] * (1.0f - a);
        }
    }

    state.prevDepth = curDepth;
    state.prevLuma = curLuma;

    out16.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const float d = std::clamp(curDepth[i], 0.0f, 1.0f);
        out16[i] = static_cast<uint16_t>(std::lround(d * 65535.0f));
    }
}

// A still picture between two steps of the worker (see depth3d_still.hpp for what the steps do).
struct StillWork {
    Depth3DStillInput input;
    uint64_t epoch = 0;
    Depth3DStillShape shape;
    int step = 0;
    double ms = 0.0;
    std::vector<float> low, high, planar;

    static bool infer(ZipDepthRunner& runner, const std::vector<float>& rgb, int w, int h, std::vector<float>& out,
                      std::string& error) {
        const size_t n = static_cast<size_t>(w) * h;
        if (rgb.size() != n * 3) {
            error = "invalid picture";
            return false;
        }
        ncnn::Mat in(w, h, 3);
        for (int c = 0; c < 3; ++c) std::copy_n(rgb.data() + n * c, n, static_cast<float*>(in.channel(c)));
        double inferMs = 0.0;
        return runner.inferRaw(in, out, inferMs, error);
    }

    // Runs one step; `done` = `map` is ready. False = give up on this picture.
    bool advance(ZipDepthRunner& runner, bool& done, DepthMap& map, std::string& error) {
        const auto t0 = std::chrono::steady_clock::now();
        done = false;
        bool ok = true;
        if (step == 0) {
            shape = depth3dStillShape(input.width, input.height);
            if (!runner.anyShape()) shape = {kDepth3DWidth, kDepth3DHeight, 0, 0};
            if (!input.rgba) return false;
            depth3dStillResize(*input.rgba, input.width, input.height, shape.lowW, shape.lowH, planar);
            ok = infer(runner, planar, shape.lowW, shape.lowH, low, error);
            if (ok && shape.highW > 0) {
                depth3dStillResize(*input.rgba, input.width, input.height, shape.highW, shape.highH, planar);
            }
            input.rgba.reset();  // the picture itself is not needed any more
            step = shape.highW > 0 ? 1 : 2;
        } else if (step == 1) {
            ok = infer(runner, planar, shape.highW, shape.highH, high, error);
            step = 2;
        } else {
            std::vector<float> depth;
            if (shape.highW > 0) {
                ok = depth3dStillFuse(low, shape.lowW, shape.lowH, high, shape.highW, shape.highH, depth);
            } else {
                depth = std::move(low);
            }
            map.width = shape.highW > 0 ? shape.highW : shape.lowW;
            map.height = shape.highW > 0 ? shape.highH : shape.lowH;
            depth3dStillNormalise(depth);
            depth3dStillSnapEdges(planar, map.width, map.height, depth);
            map.depth16.resize(depth.size());
            for (size_t i = 0; i < depth.size(); ++i) {
                map.depth16[i] = static_cast<uint16_t>(std::lround(std::clamp(depth[i], 0.0f, 1.0f) * 65535.0f));
            }
            map.serial = input.id;
            map.sceneCut = true;
            done = true;
        }
        ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        map.depthMs = ms;
        return ok;
    }
};

#endif // PIXELVR_HAVE_NCNN_DEPTH

} // namespace

void depth3dReferenceWarp(const RgbImage& src, const uint16_t* depthPrev, const uint16_t* depthCurr,
                          int depthW, int depthH, float blend, const Depth3DParams& params, float fade,
                          int eye, RgbImage& out) {
    const int w = src.width;
    const int h = src.height;
    out.width = w;
    out.height = h;
    out.pixels.resize(static_cast<size_t>(w) * h * 3);

    const Depth3DParams clamped = depth3dClampParams(params);
    const float f = std::clamp(fade, 0.0f, 1.0f);
    const float baseRange = kDepth3DRangePerStrength * clamped.strength * f;
    const float dZero = clamped.zeroPlane;
    const float maxFarCap = clamped.maxFarUv * f;
    float maxNearCap = clamped.maxNearUv * f;
    float edgeGuard = clamped.edgeGuard;
    // Mirror the exact push-constant packing path used by quad.frag / video_quad.frag.
    depth3dUnpackNearAndGuard(depth3dPackNearAndGuard(maxNearCap, edgeGuard), maxNearCap, edgeGuard);
    float cliffThresh = 0.15f;
    float borderFade = 0.02f;
    depth3dEdgeGuardTerms(edgeGuard, cliffThresh, borderFade);

    const float eyeSign = (eye == 0) ? -1.0f : 1.0f;
    const float b = std::clamp(blend, 0.0f, 1.0f);

    auto sampleDepth = [&](float u, float v) -> float {
        const float d0 = sampleDepthBilinear(depthPrev, depthW, depthH, u, v);
        if (depthCurr == nullptr || depthCurr == depthPrev || b <= 0.0f) return d0;
        const float d1 = sampleDepthBilinear(depthCurr, depthW, depthH, u, v);
        return d0 * (1.0f - b) + d1 * b;
    };

    const float invW = 1.0f / static_cast<float>(std::max(1, w));
    const float invH = 1.0f / static_cast<float>(std::max(1, h));

#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(static)
#endif
    for (int y = 0; y < h; ++y) {
        const float v = (static_cast<float>(y) + 0.5f) * invH;
        for (int x = 0; x < w; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) * invW;
            const float edgeFade = smoothstepf(0.0f, borderFade, u) * smoothstepf(0.0f, borderFade, 1.0f - u);
            const float effRange = baseRange * edgeFade;
            const float effFarCap = maxFarCap * edgeFade;
            const float effNearCap = maxNearCap * edgeFade;

            float uSrc = u;
            if (effRange > 1e-6f) {
                // 6-step occlusion-aware parallax search from near (t=1) to far (t=0)
                // matching quad.frag / video_quad.frag.
                constexpr int kSteps = 5;
                float tPrev = 1.0f;
                float uPrev = std::clamp(u + eyeSign * depth3dComfortShift(1.0f, effRange, dZero, effFarCap, effNearCap), 0.0f, 1.0f);
                float dPrev = sampleDepth(uPrev, v);
                float hitT = dPrev;
                bool hit = (dPrev >= 1.0f);
                if (hit) {
                    uSrc = uPrev;
                } else {
                    for (int i = 1; i <= kSteps; ++i) {
                        const float t = 1.0f - static_cast<float>(i) * (1.0f / static_cast<float>(kSteps));
                        const float uCand = std::clamp(u + eyeSign * depth3dComfortShift(t, effRange, dZero, effFarCap, effNearCap), 0.0f, 1.0f);
                        const float dCand = sampleDepth(uCand, v);
                        if (dPrev >= t && dCand < t) {
                            hitT = dPrev;
                            uSrc = std::clamp(u + eyeSign * depth3dComfortShift(hitT, effRange, dZero, effFarCap, effNearCap), 0.0f, 1.0f);
                            hit = true;
                            break;
                        }
                        if (dCand >= t) {
                            if (dCand <= tPrev + cliffThresh) {
                                const float denom = std::max(1e-5f, (tPrev - dPrev) + (dCand - t));
                                const float frac = std::clamp((tPrev - dPrev) / denom, 0.0f, 1.0f);
                                hitT = tPrev + (t - tPrev) * frac;
                                uSrc = std::clamp(u + eyeSign * depth3dComfortShift(hitT, effRange, dZero, effFarCap, effNearCap), 0.0f, 1.0f);
                            } else {
                                // Disocclusion cliff: stay on the background side instead of smearing foreground.
                                uSrc = uPrev;
                            }
                            hit = true;
                            break;
                        }
                        tPrev = t;
                        uPrev = uCand;
                        dPrev = dCand;
                    }
                    if (!hit) {
                        uSrc = uPrev;
                    }
                }
            }

            // Bilinear sample source RGB at (uSrc, v)
            const float fx = std::clamp(uSrc * static_cast<float>(w) - 0.5f, 0.0f, static_cast<float>(w - 1));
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
}

Depth3DWorker::Depth3DWorker(std::string modelParam, bool preferVulkan)
    : modelParam_(std::move(modelParam)),
      preferVulkan_(preferVulkan),
      thread_(&Depth3DWorker::run, this) {}

Depth3DWorker::~Depth3DWorker() {
    stop_.store(true);
    cv_.notify_one();
    if (thread_.joinable()) thread_.join();
}

bool Depth3DWorker::canAccept() const {
    if (!modelReady_.load(std::memory_order_acquire)) return false;
    if (busy_.load(std::memory_order_acquire)) return false;
    std::unique_lock lock(mutex_, std::try_to_lock);
    return lock.owns_lock() && !pending_;
}

bool Depth3DWorker::submitRgba512x288(std::vector<uint8_t> rgba, uint64_t serial) {
    if (rgba.size() != static_cast<size_t>(kDepth3DWidth) * kDepth3DHeight * 4) return false;
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock() || pending_) return false;
    input_.kind = InputJob::Kind::Rgba512;
    input_.rgba = std::move(rgba);
    input_.nv12.reset();
    input_.serial = serial;
    input_.resetEpoch = resetEpoch_.load(std::memory_order_acquire);
    pending_ = true;
    cv_.notify_one();
    return true;
}

bool Depth3DWorker::submitNv12(std::shared_ptr<const Nv12Frame> frame) {
    if (!frame) return false;
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock() || pending_) return false;
    input_.kind = InputJob::Kind::Nv12;
    input_.rgba.clear();
    input_.serial = frame->serial;
    input_.resetEpoch = resetEpoch_.load(std::memory_order_acquire);
    input_.nv12 = std::move(frame);
    pending_ = true;
    cv_.notify_one();
    return true;
}

bool Depth3DWorker::take(DepthMap& result) {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock() || !resultReady_) return false;
    if (resultEpoch_ != resetEpoch_.load(std::memory_order_acquire)) {
        resultReady_ = false;
        return false;
    }
    result = std::move(result_);
    resultReady_ = false;
    if (resultEpoch_ != resetEpoch_.load(std::memory_order_acquire)) return false;
    return true;
}

void Depth3DWorker::reset() {
    resetEpoch_.fetch_add(1, std::memory_order_acq_rel);
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (lock.owns_lock()) {
        pending_ = false;
        input_ = InputJob{};
        resultReady_ = false;
    }
}

void Depth3DWorker::submitStill(Depth3DStillInput input) {
    {
        std::lock_guard lock(mutex_);  // (held for moves only, never during inference)
        if (stillsRefused_) return;
        stillInput_ = std::move(input);
        stillPending_ = true;
    }
    cv_.notify_one();
}

bool Depth3DWorker::takeStill(DepthMap& result) {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock() || stillResults_.empty()) return false;
    result = std::move(stillResults_.front());
    stillResults_.erase(stillResults_.begin());
    return true;
}

void Depth3DWorker::dropStills() {
    std::lock_guard lock(mutex_);
    ++stillEpoch_;
    stillInput_ = {};
    stillPending_ = false;
    stillResults_.clear();
}

bool Depth3DWorker::stillBusy() const {
    std::lock_guard lock(mutex_);
    return stillPending_ || stillActive_;
}

void Depth3DWorker::setTemporalSmoothing(float smoothing) {
    smoothing_.store(std::clamp(smoothing, 0.0f, 1.0f), std::memory_order_relaxed);
}

uint64_t Depth3DWorker::completed() const { return completed_.load(std::memory_order_relaxed); }
bool Depth3DWorker::modelReady() const { return modelReady_.load(std::memory_order_acquire); }
bool Depth3DWorker::usingVulkan() const { return usingVulkan_.load(std::memory_order_acquire); }

std::string Depth3DWorker::modelError() const {
    std::lock_guard lock(mutex_);
    return modelError_;
}

void Depth3DWorker::setModelError(std::string error) {
    std::lock_guard lock(mutex_);
    modelError_ = std::move(error);
}

// The thread ends after this: a picture that waits would keep its pixels in memory for nothing.
void Depth3DWorker::failLoad(const std::string& error) {
    std::lock_guard lock(mutex_);
    modelError_ = error;
    stillsRefused_ = true;
    stillInput_ = {};
    stillPending_ = false;
}

void Depth3DWorker::run() {
#ifndef PIXELVR_HAVE_NCNN_DEPTH
    failLoad("ncnn support was not built");
    return;
#else
    ZipDepthRunner runner;
    std::string warmError;
    double warmMs = 0.0;
    // A damaged model file must only make the feature unavailable. ncnn checks most of it, but sizes read
    // from the file can still throw (bad_alloc, length_error), and nothing above this thread catches.
    try {
        if (!runner.ensureLoaded(modelParam_, preferVulkan_, warmError)) {
            failLoad(warmError);
            PIXELVR_LOG_WARN("2D3D: model load failed: %s", warmError.c_str());
            return;
        }
        usingVulkan_.store(runner.usingVulkan, std::memory_order_release);

        ncnn::Mat warmIn(kDepth3DWidth, kDepth3DHeight, 3);
        warmIn.fill(0.5f);
        std::vector<float> warmRaw;
        if (!runner.inferRaw(warmIn, warmRaw, warmMs, warmError)) {
            failLoad(warmError);
            PIXELVR_LOG_WARN("2D3D: model warm-up failed: %s", warmError.c_str());
            return;
        }
    } catch (const std::exception& e) {
        failLoad(std::string("cannot use the ncnn model: ") + e.what());
        PIXELVR_LOG_WARN("2D3D: model load failed: %s", e.what());
        return;
    }
    modelReady_.store(true, std::memory_order_release);
    PIXELVR_LOG_INFO("2D3D: ZipDepth ready (%s, warm-up %.1f ms)",
                     runner.usingVulkan ? "vulkan" : "cpu", warmMs);

    Depth3DTemporalState temporal;
    ncnn::Mat modelIn;
    std::vector<float> curLuma;
    std::vector<float> rawDepth;
    std::unique_ptr<StillWork> still;

    while (!stop_.load()) {
        InputJob job;
        bool stillStep = false;
        {
            std::unique_lock lock(mutex_);
            if (still && still->epoch != stillEpoch_) still.reset();
            stillActive_ = still != nullptr;
            cv_.wait(lock, [&] { return stop_.load() || pending_ || still || stillPending_; });
            if (stop_.load()) break;
            if (pending_) {
                job = std::move(input_);
                input_ = InputJob{};
                pending_ = false;
                busy_.store(true, std::memory_order_release);
            } else {
                if (!still) {
                    still = std::make_unique<StillWork>();
                    still->input = std::move(stillInput_);
                    still->epoch = stillEpoch_;
                    stillInput_ = {};
                    stillPending_ = false;
                    stillActive_ = true;
                }
                stillStep = true;
            }
        }

        if (stillStep) {
            bool done = false;
            DepthMap map;
            std::string stillError;
            bool ok = false;
            try {  // (four times the memory of a video frame, sizes from the model file: as at the load above)
                ok = still->advance(runner, done, map, stillError);
            } catch (const std::exception& e) {
                stillError = e.what();
            }
            if (!ok && !stillError.empty()) PIXELVR_LOG_WARN("2D3D: picture: %s", stillError.c_str());
            if (!ok || done) {
                std::lock_guard lock(mutex_);
                if (ok && still->epoch == stillEpoch_) stillResults_.push_back(std::move(map));
                still.reset();
                stillActive_ = false;
            }
            continue;
        }

        const uint64_t epoch = job.resetEpoch;
        if (!temporal.beginJob(epoch, resetEpoch_.load(std::memory_order_acquire))) {
            busy_.store(false, std::memory_order_release);
            continue;
        }

        const auto t0 = std::chrono::steady_clock::now();
        bool inputOk = false;
        if (job.kind == InputJob::Kind::Rgba512) {
            inputOk = rgba512ToModelInput(job.rgba, modelIn, curLuma);
        } else if (job.kind == InputJob::Kind::Nv12) {
            inputOk = job.nv12 && nv12ToModelInput(*job.nv12, modelIn, curLuma);
        }

        std::string error;
        double inferMs = 0.0;
        if (!inputOk) {
            error = "invalid depth input frame";
        } else if (!runner.inferRaw(modelIn, rawDepth, inferMs, error)) {
            // error already set
        }

        if (!error.empty()) {
            busy_.store(false, std::memory_order_release);
            if (modelError().empty()) {
                setModelError(error);
                PIXELVR_LOG_WARN("2D3D: %s", error.c_str());
            }
            continue;
        }

        DepthMap out;
        out.width = kDepth3DWidth;
        out.height = kDepth3DHeight;
        out.serial = job.serial;
        const float depthAlpha = depth3dTemporalAlpha(smoothing_.load(std::memory_order_relaxed));
        postprocessDepth(rawDepth, curLuma, depthAlpha, temporal, out.depth16, out.sceneCut);
        const auto t1 = std::chrono::steady_clock::now();
        out.depthMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

        // If reset() happened while inferring, drop this stale depth map.
        if (resetEpoch_.load(std::memory_order_acquire) != epoch) {
            busy_.store(false, std::memory_order_release);
            continue;
        }

        {
            std::lock_guard lock(mutex_);
            result_ = std::move(out);
            resultEpoch_ = epoch;
            resultReady_ = true;
            modelError_.clear();
            busy_.store(false, std::memory_order_release);
        }
        completed_.fetch_add(1, std::memory_order_relaxed);
    }
#endif
}

} // namespace pixelvr
