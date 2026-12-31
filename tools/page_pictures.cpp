// The pictures of the GitHub page (docs/screenshots/), drawn by the player's own renderer: the scenes the page
// talks about, with made-up films, photos, records and file names (tools/page_content.py draws them). Needs a
// Vulkan device (mesa's software one will do), no headset and no OpenXR runtime.
// Development tool, never released. tools/page_pictures.sh runs all of it.
//
//   page_pictures <art folder> <out folder> [picture ...]     writes <picture>.ppm, 1600 wide
//
// The rig is the one of music_shimmer_test.cpp: the real VulkanRenderer behind a stand-in XrContext, its layers
// put together as the headset's compositor does it. The states (labels, rows, texts) are set as app.cpp sets
// them for a fresh install: default accent, text size, menu distance, frosted glass, screen glow.

#define main music_shimmer_main  // (never called; under this name it may not end without a return)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type"
#include "music_shimmer_test.cpp"
#pragma GCC diagnostic pop
#undef main

#include <random>

#include "media/deinterlace.hpp"

extern "C" {
#include <libavutil/frame.h>
}

namespace {
using VR = VulkanRenderer;

std::string g_art, g_out;

struct Pic {
    int w = 0, h = 0;
    std::vector<uint8_t> px;  // rgba
};

Pic load(const std::string& name) {
    Pic p;
    FILE* fp = std::fopen((g_art + "/" + name + ".ppm").c_str(), "rb");
    int most = 0;
    std::vector<uint8_t> rgb;
    if (fp && std::fscanf(fp, "P6 %d %d %d", &p.w, &p.h, &most) == 3 && std::fgetc(fp) != EOF) {
        rgb.resize(static_cast<std::size_t>(p.w) * p.h * 3);
        if (std::fread(rgb.data(), 1, rgb.size(), fp) != rgb.size()) rgb.clear();
    }
    if (fp) std::fclose(fp);
    if (rgb.empty()) {
        std::printf("FAIL  %s/%s.ppm is missing (tools/page_content.py draws it)\n", g_art.c_str(), name.c_str());
        quitNow(1);
    }
    p.px.assign(rgb.size() / 3 * 4, 255);
    for (std::size_t i = 0; i < rgb.size() / 3; ++i) std::copy_n(&rgb[i * 3], 3, &p.px[i * 4]);
    return p;
}

// The middle of a picture in the shape w : h, scaled down (each new pixel is the mean of what it covers).
Pic fitted(const Pic& p, int w, int h) {
    const double s = std::min(static_cast<double>(p.w) / w, static_cast<double>(p.h) / h);
    const double x0 = (p.w - s * w) / 2, y0 = (p.h - s * h) / 2;
    Pic out;
    out.w = w, out.h = h;
    out.px.assign(static_cast<std::size_t>(w) * h * 4, 255);
    for (int j = 0; j < h; ++j) {
        const int ya = static_cast<int>(y0 + j * s), yb = std::clamp(static_cast<int>(y0 + (j + 1) * s), ya + 1, p.h);
        for (int i = 0; i < w; ++i) {
            const int xa = static_cast<int>(x0 + i * s), xb = std::clamp(static_cast<int>(x0 + (i + 1) * s), xa + 1, p.w);
            long sum[3] = {0, 0, 0};
            for (int y = ya; y < yb; ++y) {
                for (int x = xa; x < xb; ++x) {
                    for (int k = 0; k < 3; ++k) sum[k] += p.px[(static_cast<std::size_t>(y) * p.w + x) * 4 + k];
                }
            }
            const long n = static_cast<long>(yb - ya) * (xb - xa);
            for (int k = 0; k < 3; ++k) out.px[(static_cast<std::size_t>(j) * w + i) * 4 + k] = static_cast<uint8_t>((sum[k] + n / 2) / n);
        }
    }
    return out;
}

// A film's picture on a screen, as the software decoder hands it over (NV12, BT.709, limited range).
void film(VR& r, int slot, const Pic& p) {
    const int w = p.w & ~1, h = p.h & ~1;
    std::vector<uint8_t> y(static_cast<std::size_t>(w) * h), uv(static_cast<std::size_t>(w) * h / 2);
    const auto at = [&](int i, int j, int k) { return static_cast<float>(p.px[(static_cast<std::size_t>(j) * p.w + i) * 4 + k]) / 255.0f; };
    for (int j = 0; j < h; ++j) {
        for (int i = 0; i < w; ++i) {
            y[static_cast<std::size_t>(j) * w + i] = static_cast<uint8_t>(16.5f + 219.0f * (0.2126f * at(i, j, 0) + 0.7152f * at(i, j, 1) + 0.0722f * at(i, j, 2)));
        }
    }
    for (int j = 0; j < h; j += 2) {
        for (int i = 0; i < w; i += 2) {
            float c[3] = {0, 0, 0};
            for (int q = 0; q < 4; ++q) {
                for (int k = 0; k < 3; ++k) c[k] += 0.25f * at(i + q % 2, j + q / 2, k);
            }
            const float l = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
            uint8_t* o = &uv[static_cast<std::size_t>(j / 2) * w + i];
            o[0] = static_cast<uint8_t>(std::clamp(128.5f + 224.0f * (c[2] - l) / 1.8556f, 16.0f, 240.0f));
            o[1] = static_cast<uint8_t>(std::clamp(128.5f + 224.0f * (c[0] - l) / 1.5748f, 16.0f, 240.0f));
        }
    }
    r.updateVideoTexture(w, h, y.data(), uv.data(), 1, false, slot);
}

uint8_t toByte(float l, float dither) {
    l = std::clamp(l, 0.0f, 1.0f);
    const float s = l <= 0.0031308f ? 12.92f * l : 1.055f * std::pow(l, 1 / 2.4f) - 0.055f;
    return static_cast<uint8_t>(std::clamp(255.0f * s + 0.5f + dither, 0.0f, 255.0f));
}

void write(const std::string& name, int w, int h, const std::vector<uint8_t>& rgb) {
    FILE* fp = std::fopen((g_out + "/" + name + ".ppm").c_str(), "wb");
    if (!fp) {
        check(false, name + ": cannot write");
        return;
    }
    std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
    std::fwrite(rgb.data(), 1, rgb.size(), fp);
    std::fclose(fp);
    std::printf("      %s.ppm\n", name.c_str());
}

void settle(Rig& rig, int frames = 45) {
    for (int i = 0; i < frames; ++i) {
        rig.frame(0.0f, 0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// What the wearer sees, looking straight ahead: the part of the view from x0 to x1 and down from y1 (as tangents; so
// lines that are upright stay upright wherever the part is). 16 looks per pixel. `room` is what the cameras show (its
// picture covers -1.30 .. 1.30 and -0.95 .. 0.78): it is seen where the eye picture lets it through.
void view(Rig& rig, const std::string& name, int w, int h, float x0, float x1, float y1, const Pic* room = nullptr) {
    settle(rig);
    rig.readBack();
    const float span = std::tan(kEyeHalfFovDeg * kPi / 180.0f), step = (x1 - x0) / w;
    std::vector<uint8_t> px(static_cast<std::size_t>(w) * h * 3);
    parallel(h, [&](int j) {
        std::minstd_rand rnd(static_cast<unsigned>(j) + 1);
        for (int i = 0; i < w; ++i) {
            float sum[3] = {0, 0, 0};
            for (int s = 0; s < 16; ++s) {
                const float tx = x0 + (i + (s % 4 + 0.5f) / 4) * step, ty = y1 - (j + (s / 4 + 0.5f) / 4) * step;
                float c[4], out[3], through;
                rig.eye.sample((tx / span * 0.5f + 0.5f) * rig.eye.w, (0.5f - ty / span * 0.5f) * rig.eye.h, c);
                std::copy_n(c, 3, out);
                through = 1.0f - c[3];
                for (const CompositionLayer& cl : rig.layers) {
                    if (cl.eye == XR_EYE_VISIBILITY_RIGHT) continue;
                    const auto it = rig.cache.find(reinterpret_cast<uint64_t>(cl.swapchain));
                    if (it == rig.cache.end() || !it->second.second || !sampleLayer(cl, *it->second.second, {}, {tx, ty, -1.0f}, c)) continue;
                    const float keep = cl.blend ? 1.0f - c[3] : 0.0f;
                    for (int k = 0; k < 3; ++k) out[k] = c[k] + out[k] * keep;
                    through *= keep;
                }
                if (room && through > 0.0f) {
                    const float u = (tx + 1.30f) / 2.60f * room->w, v = (0.78f - ty) / 1.73f * room->h;
                    const int a = std::clamp(static_cast<int>(u), 0, room->w - 1), b = std::clamp(static_cast<int>(v), 0, room->h - 1);
                    for (int k = 0; k < 3; ++k) out[k] += through * srgbToLinear(room->px[(static_cast<std::size_t>(b) * room->w + a) * 4 + k]);
                }
                for (int k = 0; k < 3; ++k) sum[k] += out[k] / 16;
            }
            for (int k = 0; k < 3; ++k) {
                const float d = (static_cast<float>(rnd() % 1000) - static_cast<float>(rnd() % 1000)) / 1000.0f;  // (no steps in the glow)
                px[(static_cast<std::size_t>(j) * w + i) * 3 + k] = toByte(sum[k], d);
            }
        }
    });
    write(name, w, h, px);
}

// Everything off, as after the start.
void clean(Rig& rig) {
    VR& r = rig.r;
    r.setMusicView(0, {});
    r.setMusicView(VR::kMusicPanelViewSlot, {});
    r.setMiniPlayer({});
    r.setMusicPanel({});
    r.setPictureDock({});
    r.setFilmstrip({});
    r.setActionMenu({});
    r.setTransport(false, 0.0f, false);
    r.setTransportChapters({});
    r.setControlBar(false);
    r.setLoopPill(false, false);
    r.setMultiScreen(false, 0);
    r.setScreenControls(false, 1, false, false, false);
    r.setBrowserItems(false, "", {}, 0, "");
    r.setSettings(false, "", {}, 0, "");
    r.setDownloads(false, "", {}, "", {}, {});
    r.setActiveDownloadCount(0);
    r.setDownloadsBadge(false, false, false);
    for (int s = 0; s < VR::kMaxVideoSlots; ++s) {
        r.setPictureSlot(s, false);
        r.setScreenProgress(s, -1.0f);
        r.setScreenPlacement(s, {});
        r.clearVideo(s);
    }
    r.setMainScreenScale(1.0f);
    r.setScreenDistance(3.0f);
    r.setScreenCurvature(0.5f);  // (Cinema, the default)
    MusicAppTest::hubPage(r, -1);
    MusicAppTest::hover(r, -1);
    settle(rig, 30);
}

// The control panel with its row for the screens (Multiple Screens is on by default).
void controlPanel(VR& r) {
    r.setControlBar(true);
    r.setMultiScreen(true, 0);
    r.setScreenControls(true, 1, false, false, false);
    r.setVolumeDisplay(0.8f, false);
}

// The control panel of a playing film.
void filmDock(VR& r, float at, double length, const std::string& tracks, const std::string& curve) {
    controlPanel(r);
    r.setTransport(true, at, false, at * length, length);
    r.setHudLabels("2D Flat", tracks, curve, true, true);
    r.setLoopPill(true, false);
}

ChapterList chapters(double length) {
    ChapterList c;
    for (const double f : {0.0, 0.09, 0.21, 0.33, 0.47, 0.58, 0.72, 0.86}) c.push_back({f * length, "Chapter " + std::to_string(c.size() + 1)});
    return c;
}

// ---- The pictures ----
void cinema(Rig& rig) {
    film(rig.r, 0, load("skyward"));
    filmDock(rig.r, 0.36f, 6732.0, "ENG \xC2\xB7 Subs Off", "Curve: 50 %");
    rig.r.setTransportChapters(chapters(6732.0));
    view(rig, "cinema", 1600, 1060, -0.86f, 0.86f, 0.40f);
}

void screens(Rig& rig) {
    VR& r = rig.r;
    // The standard for three screens, "Two below, one above", as App::computeArrangement places it: edge to edge on a
    // curved wall 3 m around the viewer.
    const char* const art[] = {"headland", "planet", "city"};
    constexpr float kDist = 3.0f, kScale = 1.25f / 1.8f, kHalfArc = 0.5f * 3.2f * kScale;
    for (int s = 0; s < 3; ++s) {
        film(r, s, load(art[s]));
        const float a = s == 2 ? 0.0f : (s == 0 ? -1.0f : 1.0f) * kHalfArc / kDist;
        VR::ScreenPlacement p;
        p.active = true;
        p.center[0] = kDist * std::sin(a), p.center[1] = s == 2 ? 0.625f : -0.625f, p.center[2] = -kDist * std::cos(a);
        p.yaw = -a;
        p.scale = kScale;
        p.curvature = 2.0f * kHalfArc / (1.75f * kDist);
        r.setScreenPlacement(s, p);
    }
    filmDock(r, 0.62f, 5520.0, "ENG \xC2\xB7 Subs Off", "Curve: 42 %");
    view(rig, "screens", 1600, 1060, -1.04f, 1.04f, 0.58f);
}

VR::BrowserItem fileItem(const std::string& name, const std::string& tag, const std::string& size, const std::string& length,
                         const std::string& shape, int fps) {
    VR::BrowserItem it;
    it.name = name;
    it.path = "/home/viewer/Videos/" + name;
    it.isVideo = true;
    it.tag = tag;
    it.sizeTag = size;
    it.durationTag = length;
    it.detail = shape + " \xB7 " + std::to_string(fps) + " FPS";
    it.resolutionTag = shape + " " + std::to_string(fps) + "fps";
    return it;
}

void files(Rig& rig) {
    VR& r = rig.r;
    film(r, 0, load("city"));
    const std::vector<VR::BrowserItem> items = {
        fileItem("Above the Cloudline.mkv", "4K", "14.20 GB", "1:52:12", "3840x2160", 24),
        fileItem("Balloon Morning.mp4", "4K", "2.31 GB", "12:48", "3840x2160", 60),
        fileItem("City of Glass.mkv", "1080p", "6.85 GB", "1:38:05", "1920x1080", 24),
        fileItem("Northern Lights VR180.mp4", "VR180 8K", "9.74 GB", "24:16", "8192x4096", 60),
        fileItem("The Last Lighthouse.mkv", "4K", "11.47 GB", "1:29:33", "3840x2160", 24),
        fileItem("Third Moon.mkv", "4K", "18.63 GB", "2:07:41", "3840x2160", 24)};
    const char* const art[] = {"alps", "balloons", "city", "aurora", "headland", "planet"};
    r.setMusicTab(true);
    r.setBrowserViewMode(VR::BrowserViewMode::BigCards);
    r.setBrowserSort(0, false);
    r.setBrowserQuickFilter(1);  // (the place Videos)
    r.setBrowserCrumbs({"Home", "Videos"});
    r.setBrowserCanCreateFolder(true);
    r.setBrowserReadout("1-6 of 6");
    r.setBrowserHints({{"A", "Play"}, {"B", "Up"}, {"Y", "Options"}, {"Bumpers", "Tab"}});
    for (int k = 0; k < 2; ++k) {
        r.setBrowserItems(true, "Videos", items, 0, "");
        for (int i = 0; i < 6; ++i) {
            const Pic t = fitted(load(art[i]), 384, 216);
            r.updateCardThumbnail(i, items[static_cast<std::size_t>(i)].path, t.px.data(), t.w, t.h, 1);
        }
        settle(rig, 6);
    }
    view(rig, "files", 1600, 1060, -0.56f, 0.56f, 0.37f);
}

void vrFormat(Rig& rig) {
    VR& r = rig.r;
    // A recording of a 190 degree fisheye lens, all around the viewer. (Only the middle of its circle is drawn: nothing
    // else is in this picture.)
    const Pic middle = load("aurora190");
    Pic circle;
    circle.w = circle.h = 5120;
    circle.px.assign(static_cast<std::size_t>(circle.w) * circle.h * 4, 0);
    for (int j = 0; j < middle.h; ++j) {
        const std::size_t to = (static_cast<std::size_t>(j + (circle.h - middle.h) / 2) * circle.w + (circle.w - middle.w) / 2) * 4;
        std::copy_n(&middle.px[static_cast<std::size_t>(j) * middle.w * 4], middle.w * 4, &circle.px[to]);
    }
    film(r, 0, circle);
    LensShape lens;
    lens.fisheye = true, lens.hAngle = 190;
    r.setLensShape(lens);
    r.setProjectionMode(VR::ProjectionMode::Equirect180);
    VR::ActionMenuData d;
    d.visible = true;
    d.page = menupage::Format;
    d.title = "3D / VR Format";
    d.subtitle = "Northern Lights F190.mp4";
    d.options = {"2D|Flat, standard video", "3D SBS|Side-by-side 3D", "3D TB|Top-bottom 3D (over-under)", "3D FS|Frame-sequential 3D (FS3D)",
                 "VR180|180\xC2\xB0 2D (mono)", "VR180 3D|180\xC2\xB0 side-by-side 3D", "VR360|360\xC2\xB0 2D (mono)",
                 "VR360 3D|360\xC2\xB0 top-bottom 3D", "VR360 SBS|360\xC2\xB0 side-by-side 3D", "Fisheye: 190\xC2\xB0",
                 "Swap Left and Right Eye: Off", "Close"};
    d.selectedOption = 9;
    r.setActionMenu(d);
    view(rig, "vr-format", 1600, 1020, -0.45f, 0.45f, 0.271f);
    r.setProjectionMode(VR::ProjectionMode::Flat);
    r.setLensShape({});
}

// The screen's own layer as the renderer resolved it: sRGB bytes.
Pic screenPicture(Rig& rig) {
    rig.readBack();
    Pic out;
    for (const CompositionLayer& cl : rig.layers) {
        if (cl.screenSlot != 0 || cl.eye == XR_EYE_VISIBILITY_RIGHT) continue;
        const Image& img = *rig.cache[reinterpret_cast<uint64_t>(cl.swapchain)].second;
        out.w = cl.imageRect.extent.width, out.h = cl.imageRect.extent.height;
        out.px.assign(static_cast<std::size_t>(out.w) * out.h * 4, 255);
        for (int j = 0; j < out.h; ++j) {
            for (int i = 0; i < out.w; ++i) {
                const float* s = &img.px[(static_cast<std::size_t>(j + cl.imageRect.offset.y) * img.w + i + cl.imageRect.offset.x) * 4];
                for (int k = 0; k < 3; ++k) out.px[(static_cast<std::size_t>(j) * out.w + i) * 4 + k] = toByte(s[k], 0.0f);
            }
        }
        break;
    }
    std::printf("      the screen's picture: %d x %d\n", out.w, out.h);
    return out;
}

// One HDR10 picture (its light computed, up to 1000 cd/m2; PQ, BT.2020, 10 bit), through the player's hardware path:
// the same part of it twice, left as it looks without the conversion, right with Fix HDR Colors.
void hdr(Rig& rig) {
    VR& r = rig.r;
    constexpr int W = 1920, H = 1080;
    std::vector<float> light(static_cast<std::size_t>(W) * H * 3);
    FILE* fp = std::fopen((g_art + "/headland.rgbf").c_str(), "rb");
    const bool read = fp && std::fread(light.data(), sizeof(float), light.size(), fp) == light.size();
    if (fp) std::fclose(fp);
    if (!read) {
        check(false, "hdr: headland.rgbf is missing");
        return;
    }
    const auto pq = [](float nits) {
        const float x = std::pow(std::clamp(nits / 10000.0f, 0.0f, 1.0f), 0.1593017578125f);
        return std::pow((0.8359375f + 18.8515625f * x) / (1.0f + 18.6875f * x), 78.84375f);
    };
    std::vector<float> ycc(light.size());
    parallel(H, [&](int j) {
        for (int i = 0; i < W; ++i) {
            const std::size_t o = (static_cast<std::size_t>(j) * W + i) * 3;
            float c[3];
            for (int k = 0; k < 3; ++k) {  // the scene's light in cd/m2, rolled off towards 1000
                const float n = 150.0f * std::max(light[o + k], 0.0f);
                c[k] = n < 500.0f ? n : 500.0f + 500.0f * (1.0f - std::exp(-(n - 500.0f) / 500.0f));
            }
            const float e[3] = {pq(0.6274f * c[0] + 0.3293f * c[1] + 0.0433f * c[2]), pq(0.0691f * c[0] + 0.9195f * c[1] + 0.0114f * c[2]),
                                pq(0.0164f * c[0] + 0.0880f * c[1] + 0.8956f * c[2])};
            ycc[o] = 0.2627f * e[0] + 0.6780f * e[1] + 0.0593f * e[2];
            ycc[o + 1] = (e[2] - ycc[o]) / 1.8814f;
            ycc[o + 2] = (e[0] - ycc[o]) / 1.4746f;
        }
    });
    const auto word = [](float v) { return static_cast<uint16_t>(static_cast<int>(std::clamp(v, 4.0f, 1019.0f) + 0.5f) << 6); };
    std::vector<uint16_t> y(static_cast<std::size_t>(W) * H), uv(static_cast<std::size_t>(W) * H / 2);
    for (std::size_t i = 0; i < y.size(); ++i) y[i] = word(64.0f + 876.0f * ycc[i * 3]);
    for (int j = 0; j < H; j += 2) {
        for (int i = 0; i < W; i += 2) {
            for (int k = 0; k < 2; ++k) {
                float s = 0;
                for (int q = 0; q < 4; ++q) s += 0.25f * ycc[(static_cast<std::size_t>(j + q / 2) * W + i + q % 2) * 3 + 1 + k];
                uv[static_cast<std::size_t>(j / 2) * W + i + k] = word(512.0f + 896.0f * s);
            }
        }
    }
    r.setScreenCurvature(0.0f);
    r.setMainScreenScale(2.0f);  // (large: its layer then has every pixel of the film)
    Pic half[2];
    for (int on = 0; on < 2; ++on) {
        r.setHdrConversion(on == 1, 1.0f);
        const bool ok = r.updateVideoP010Test(W, H, y.data(), uv.data(), 9, false, 0, HdrInfo{HdrInfo::Transfer::Pq, true, 1000});
        check(ok, "hdr: the device takes 10-bit pictures");
        if (!ok) return;
        settle(rig, 6);
        const Pic all = screenPicture(rig);
        if (all.w < W || all.h < H) {
            check(false, "hdr: the screen's picture has every pixel");
            return;
        }
        Pic part;
        part.w = 1330, part.h = 890;
        for (int j = 0; j < part.h; ++j) {
            const auto row = all.px.begin() + (static_cast<std::ptrdiff_t>(j + 6) * all.w + 270) * 4;
            part.px.insert(part.px.end(), row, row + part.w * 4);
        }
        half[on] = fitted(part, 797, 533);
    }
    std::vector<uint8_t> px(1600u * 533u * 3u, 255);
    for (int j = 0; j < 533; ++j) {
        for (int i = 0; i < 797; ++i) {
            for (int on = 0; on < 2; ++on) {
                std::copy_n(&half[on].px[(static_cast<std::size_t>(j) * 797 + i) * 4], 3, &px[(static_cast<std::size_t>(j) * 1600 + i + on * 803) * 3]);
            }
        }
    }
    write("hdr", 1600, 533, px);
}

// A 1080i recording: the player's deinterlacer gets it picture by picture, as from the decoder. The same detail of one
// picture twice, enlarged: left as it came, right as the player shows it.
void interlaced(Rig&) {
    constexpr int W = 1920, H = 1080, kPictures = 6;
    const auto frame = [&] {
        AVFrame* f = av_frame_alloc();
        f->format = AV_PIX_FMT_YUV420P, f->width = W, f->height = H;
        av_frame_get_buffer(f, 0);
        return f;
    };
    const auto rgbAt = [](const AVFrame* f, float x, float y, float out[3]) {  // (smooth between the pixels)
        const auto plane = [&](int p, float px, float py, int pw, int ph) {
            px = std::clamp(px - 0.5f, 0.0f, pw - 1.001f), py = std::clamp(py - 0.5f, 0.0f, ph - 1.001f);
            const int a = static_cast<int>(px), b = static_cast<int>(py);
            const float fx = px - a, fy = py - b;
            const uint8_t* s = f->data[p] + b * f->linesize[p] + a;
            const uint8_t* t = s + f->linesize[p];
            return (s[0] * (1 - fx) + s[1] * fx) * (1 - fy) + (t[0] * (1 - fx) + t[1] * fx) * fy;
        };
        const float l = (plane(0, x, y, W, H) - 16) / 219, u = (plane(1, x / 2, y / 2, W / 2, H / 2) - 128) / 224,
                    v = (plane(2, x / 2, y / 2, W / 2, H / 2) - 128) / 224;
        out[0] = l + 1.5748f * v, out[1] = l - 0.1873f * u - 0.4681f * v, out[2] = l + 1.8556f * u;
    };
    FILE* fp = std::fopen((g_art + "/regatta.yuv").c_str(), "rb");
    AVFrame* work = frame();
    Deinterlacer d;
    std::vector<AVFrame*> in;
    const AVFrame* out = nullptr;
    for (int n = 0; n < kPictures && fp; ++n) {
        AVFrame* f = frame();
        bool ok = true;
        for (int p = 0; p < 3; ++p) {
            for (int j = 0; j < (p ? H / 2 : H); ++j) {
                const std::size_t row = p ? W / 2 : W;
                ok = ok && std::fread(f->data[p] + j * f->linesize[p], 1, row, fp) == row;
            }
        }
        f->flags |= AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST;
        in.push_back(f);
        if (!ok) break;
        out = d.process(f, work);
    }
    if (fp) std::fclose(fp);
    check(out == work && d.stats().deinterlaced > 0, "interlaced: the player found the comb lines and removed them");
    if (out != work) return;
    constexpr int kW = 1600, kH = 760, kHalf = 798;
    constexpr float kZoom = 2.0f, kX = 870.0f, kY = 300.0f;
    std::vector<uint8_t> px(static_cast<std::size_t>(kW) * kH * 3, 255);
    for (int j = 0; j < kH; ++j) {
        for (int i = 0; i < kW; ++i) {
            if (i >= kHalf && i < kW - kHalf) continue;
            const bool right = i >= kHalf;
            float c[3];
            rgbAt(right ? out : in.back(), kX + (right ? i - (kW - kHalf) : i) / kZoom, kY + j / kZoom, c);
            for (int k = 0; k < 3; ++k) px[(static_cast<std::size_t>(j) * kW + i) * 3 + k] = static_cast<uint8_t>(std::clamp(c[k] * 255.0f + 0.5f, 0.0f, 255.0f));
        }
    }
    write("interlaced", kW, kH, px);
    for (AVFrame* f : in) av_frame_free(&f);
    av_frame_free(&work);
}

// The Downloads page: a folder on its way, opened with its arrow, and what came before. (Rows and texts as
// app.cpp builds them.)
void downloads(Rig& rig) {
    VR& r = rig.r;
    film(r, 0, load("planet"));
    constexpr long long kMb = 1048576;
    struct One { const char* rel; long long mb; int state, pct; };
    const One in[] = {{"01 Arrival at the Harbour.mp4", 412, Browser::kFileDone, 100}, {"02 Up to the Lighthouse.mp4", 638, Browser::kFileActive, 70},
                      {"03 The Long Beach.mp4", 547, Browser::kFilePaused, 22},          {"04 Balloons at Sunrise.mp4", 804, Browser::kFileWaiting, 0},
                      {"05 Last Evening.mp4", 366, Browser::kFileWaiting, 0}};
    const auto sizeText = [](long long b) {
        char t[32];
        b >= 1024 * kMb ? std::snprintf(t, sizeof(t), "%.2f GB", b / 1073741824.0) : std::snprintf(t, sizeof(t), "%.1f MB", b / 1048576.0);
        return std::string(t);
    };
    Browser::DownloadJob job;
    job.name = "Summer by the Sea";
    job.isDir = true;
    for (const One& o : in) {
        Browser::DownloadFile f;
        f.rel = f.name = o.rel;
        f.size = o.mb * kMb, f.state = o.state, f.bytes = f.size * o.pct / 100;
        job.total += f.size;
        if (f.state == Browser::kFileDone || f.state == Browser::kFileActive) job.bytes += f.bytes;
        job.files.push_back(f);
    }
    std::vector<VR::DownloadItem> items;
    std::vector<std::string> rows;
    char t[160];
    const int pct = static_cast<int>(job.bytes * 100 / job.total);
    VR::DownloadItem di;
    di.label = job.name;
    di.job = di.state = di.jobState = 0;
    di.progress = static_cast<float>(static_cast<double>(job.bytes) / static_cast<double>(job.total));
    std::snprintf(t, sizeof(t), "Downloading \xB7 %.1f / %.1f MB (%d%%) \xB7 42.6 MB/s", job.bytes / 1048576.0, job.total / 1048576.0, pct);
    di.detail = t;
    di.expandable = di.expanded = true;
    items.push_back(di);
    for (std::size_t i = 0; i < job.files.size(); ++i) {
        const Browser::DownloadFile& f = job.files[i];
        VR::DownloadItem fi;
        fi.label = dlmodel::fileDisplayName(f);
        fi.state = fi.jobState = fi.job = 0;
        fi.file = static_cast<int>(i);
        fi.fileState = f.state;
        fi.progress = dlmodel::fileProgress(f);
        fi.fileButtons = true;
        const std::string st = dlmodel::fileStateText(f, f.bytes);
        fi.detail = sizeText(f.size) + (st.empty() ? "" : " \xB7 " + st);
        items.push_back(fi);
    }
    VR::DownloadItem done;
    done.label = "Balloon Morning.mp4";
    done.job = 1;
    done.state = done.jobState = 1;
    done.progress = 1.0f;
    done.detail = "Completed \xB7 2.31 GB \xB7 Stored in ~/Downloads";
    items.push_back(done);
    for (const VR::DownloadItem& i : items) rows.push_back(i.label + "  " + i.detail);
    const int secs = static_cast<int>((job.total - job.bytes) / (42.6 * 1048576.0));
    std::snprintf(t, sizeof(t), "%s  %d%%  %.0f/%.0f MB  42.6 MB/s  ETA %d:%02d", job.name.c_str(), pct, job.bytes / 1048576.0, job.total / 1048576.0,
                  secs / 60, secs % 60);
    r.setMusicTab(true);
    r.setActiveDownloadCount(1);
    r.setDownloadsBadge(true, false, false);
    MusicAppTest::hubPage(r, 3);
    r.setDownloads(true, "Downloads", rows, t, {"Pause All", "Stop Active", "Clear Completed"}, items);
    view(rig, "downloads", 1600, 1060, -0.56f, 0.56f, 0.37f);
}

struct Song { const char *title, *artist, *length; int cover; };
const Song kSongs[] = {{"Harbour Bells", "The Late Ferry", "4:02", 5}, {"Windows Down", "Velvet Tram", "3:47", 1}, {"Glass Rivers", "Fjordlight", "4:36", 0},
                       {"Paper Suns", "Paper Comets", "3:18", 2},      {"Slow Tide", "Lumen Choir", "5:21", 4},    {"Last Train Home", "Velvet Tram", "4:09", 1},
                       {"Three Rooms", "Marble & Oak", "3:54", 3},     {"Small Hours", "The Late Ferry", "4:44", 5}, {"Northbound", "Fjordlight", "3:32", 0},
                       {"Afterglow", "Paper Comets", "4:15", 2},       {"Moonpool", "Lumen Choir", "6:03", 4},     {"Green Room", "Marble & Oak", "3:26", 3}};

// Music while a slideshow is open: the strip under the control panel and the side panel with the queue.
void musicPicture(Rig& rig) {
    VR& r = rig.r;
    const Pic photo = load("aurora");
    r.setPictureSlot(0, true);
    r.updateWebFrame(0, photo.px.data(), photo.w, photo.h);
    controlPanel(r);
    r.setTransport(true, 0.0f, false);
    VR::PictureDock pd;
    pd.active = true;
    pd.name = "Northern Lights.jpg", pd.counter = "8 / 48", pd.info = "4032 x 2688";
    r.setPictureDock(pd);
    r.setHudLabels("2D Flat", "Every 10 s", "Curve: 50 %", false, true);
    r.setLoopPill(true, false);
    r.setMainScreenScale(0.95f);
    constexpr int kNow = 2;
    const double at = 108.0, length = 276.0;
    VR::MiniPlayer mini;
    mini.active = mini.showTransport = mini.panelOpen = true;
    mini.title = kSongs[kNow].title, mini.artist = kSongs[kNow].artist, mini.cover = "small";
    mini.elapsed = at, mini.duration = length;
    VR::MusicView v;
    v.active = true;
    v.title = kSongs[kNow].title, v.artist = kSongs[kNow].artist, v.album = "Glass Rivers";
    v.formatLine = "FLAC \xC2\xB7 24-bit / 96 kHz \xC2\xB7 Stereo";
    v.queueInfo = "Track 3 of 12  \xC2\xB7  51:47";
    v.count = 12, v.current = kNow, v.nextIndex = kNow + 1;
    for (const Song& s : kSongs) v.rows.push_back({s.title, s.artist, s.length, v.rows.size() == kNow, "cover" + std::to_string(s.cover)});
    v.nowTimes = "1:48 / 4:36";
    v.tab = 1;
    v.elapsed = at, v.duration = length;
    v.hasUpNext = true, v.upNext = v.rows[kNow + 1];
    v.coverKey = "big";
    v.volume = 0.7f;
    VR::MusicPanel p;
    p.open = p.visible = true;
    p.tab = 1;
    p.elapsed = at, p.duration = length;
    p.volume = 0.7f;
    p.cover = "small";
    r.setMiniPlayer(mini);
    r.setMusicView(VR::kMusicPanelViewSlot, v);
    r.setMusicPanel(p);
    const Pic big = fitted(load("cover0"), 1000, 1000);
    std::vector<uint8_t> card;
    composeAudioCard(big.px, 1000, 1000, 384, 216, card);
    for (int k = 0; k < 2; ++k) {
        r.updateMiniPlayerCover("small", card.data(), 384, 216, 1);
        r.updateMusicCover(VR::kMusicPanelViewSlot, "big", big.px.data(), 1000, 1000, 1);
        for (int i = 0; i < 6; ++i) r.updateMusicRowCover("cover" + std::to_string(i), fitted(load("cover" + std::to_string(i)), 160, 160).px.data(), 160, 160);
        settle(rig, 6);
    }
    view(rig, "music", 1600, 1240, -0.56f, 0.98f, 0.345f);
}

void pictures(Rig& rig) {
    VR& r = rig.r;
    const char* const art[] = {"skyward", "balloons", "forest", "dunes", "coast", "alps", "headland", "aurora", "city"};
    const char* const names[] = {"Airship", "Balloons", "Morning Mist", "The Big Dune", "Island from the Air", "Lake at Noon", "Lighthouse", "Northern Lights", "City at Night"};
    constexpr int kNow = 4;
    const Pic photo = load("coast");
    r.setPictureSlot(0, true);
    r.updateWebFrame(0, photo.px.data(), photo.w, photo.h);
    r.setMainScreenScale(0.78f);
    controlPanel(r);
    r.setTransport(true, 0.0f, false);
    VR::PictureDock pd;
    pd.active = true;
    pd.name = std::string(names[kNow]) + ".jpg", pd.counter = "12 / 48", pd.info = "5472 x 3648";
    r.setPictureDock(pd);
    r.setHudLabels("2D Flat", "Every 10 s", "Curve: 50 %", false, true);
    r.setLoopPill(true, false);
    r.setScreenProgress(0, 0.45f);
    std::vector<Pic> thumbs;
    VR::Filmstrip f;
    f.active = true;
    f.count = 48, f.current = 11, f.halfW = 0.5f * VR::kFilmstripStripW;
    for (int i = 0; i < 9; ++i) {
        const Pic p = load(art[i]);
        thumbs.push_back(fitted(p, 384, 384 * p.h / p.w));
        VR::FilmstripItem it;
        it.hasThumb = true;
        it.current = i == kNow;
        it.key = std::string("/photos/") + names[i] + ".jpg";
        it.index = 11 - kNow + i;
        VR::filmstripCellHalfSize(static_cast<float>(p.w) / static_cast<float>(p.h), it.hw, it.hh);
        f.items.push_back(it);
    }
    for (int i = kNow + 1; i < 9; ++i) f.items[i].x = f.items[i - 1].x + f.items[i - 1].hw + VR::kFilmstripGap + f.items[i].hw;
    for (int i = kNow - 1; i >= 0; --i) f.items[i].x = f.items[i + 1].x - f.items[i + 1].hw - VR::kFilmstripGap - f.items[i].hw;
    for (int k = 0; k < 2; ++k) {
        r.setFilmstrip(f);
        for (int i = 0; i < 9; ++i) r.updateFilmstripThumbnail(f.items[i].key, thumbs[i].px.data(), thumbs[i].w, thumbs[i].h);
        settle(rig, 6);
    }
    view(rig, "pictures", 1600, 1100, -0.76f, 0.76f, 0.33f);
}

void room(Rig& rig) {
    VR& r = rig.r;
    film(r, 0, load("planet"));
    r.setMainScreenScale(0.80f);
    passthrough::Blend blend;
    passthrough::Input in;
    in.on = in.offered = true;
    const passthrough::Output o = blend.update(in, 1.0f);
    r.setRoomColor(o.clear);
    r.setLookAround(o.look, o.scene);
    const Pic cameras = load("room");
    view(rig, "room", 1600, 1000, -0.95f, 0.95f, 0.52f, &cameras);
    in.on = false;
    const float midnight[4] = {0.020f, 0.020f, 0.050f, 1.0f};
    r.setRoomColor(midnight);
}

void settingsPicture(Rig& rig, const std::string& name, int section, bool plugins) {
    namespace fs = std::filesystem;
    VR& r = rig.r;
    film(r, 0, load(plugins ? "aurora" : "city"));
    const std::string home = g_out + "/home";
    fs::remove_all(home);
    fs::create_directories(home + "/.config/pixelvr");
    setenv("HOME", home.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (home + "/.config").c_str(), 1);
    if (plugins) {  // the two plugins of this repository, as installed
        for (const char* p : {"watch-together", "funscript"}) {
            fs::create_directories(PluginHost::pluginsDir() + "/" + p);
            std::error_code ec;
            fs::copy_file(std::string("plugins/") + p + "/plugin.json", PluginHost::pluginsDir() + "/" + p + "/plugin.json", ec);
            check(!ec, std::string("plugins/") + p + "/plugin.json is there (run from the repository's folder)");
        }
    }
    PluginHost host;
    host.rescan();
    for (PluginHost::Plugin& p : host.plugins()) {
        p.enabled = true;
        p.status = p.name == "Watch Together" ? "Watching together. With Robin, Sam" : "Script: Northern Lights.funscript (1284 points)  |  Intiface: 1 device";
    }
    PluginRepo repo;  // (as if it is loading all the time: it never goes to the network)
    repo.busy_ = true;
    SettingsMenu m;
    m.setPluginHost(&host);
    m.setPluginRepo(&repo);
    m.setTextMeasure([&](int role, float ts, const std::string& s) { return r.settingsTextWidth(role, ts, s); });
    m.setPassthroughOffered(true, false);
    m.open();
    m.leaveRail();
    m.openRailSection(section);
    std::vector<VR::SettingsRowVis> rows;
    for (const SettingsMenu::Row& w : m.rows()) {
        VR::SettingsRowVis v;
        v.label = w.label, v.value = w.value, v.kind = static_cast<int>(w.kind), v.steps = w.steps, v.stepIdx = w.stepIdx;
        v.enabled = w.enabled, v.options = w.options, v.group = w.group;
        if (w.picker) {
            v.kind = static_cast<int>(SettingsMenu::Kind::Action);
            v.steps = v.stepIdx = 0;
            v.options.clear();
        }
        if (!w.enabled) v.reason = w.reason;
        rows.push_back(v);
    }
    r.setMusicTab(true);
    MusicAppTest::hubPage(r, 2);
    r.setUiAppearance(m.uiTextScale(), m.uiTextRgb(), m.uiAccentRgb(), m.uiDistance());
    r.setSettingsSection(m.section());
    r.setSettingsCompact(m.compactPage());
    r.setSettingsFocus(m.railPos(), m.railFocusPos(), m.pickerFocus());
    r.setColorPicker(m.colorPickerTarget(), m.pickerHue(), m.pickerSat(), m.pickerVal(), m.pickerAdjusted(), m.pickerGrab());
    r.setSettingsCrumbTargets(m.crumbTargets());
    r.setSettings(true, m.title(), rows, m.selected(), m.status());
    view(rig, name, 1600, 1060, -0.56f, 0.56f, 0.37f);
}
}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--pvr-browser") return 0;  // (see music_shimmer_test.cpp)
    if (argc < 3) {
        std::printf("page_pictures <art folder> <out folder> [picture ...]\n");
        return 2;
    }
    g_art = argv[1], g_out = argv[2];
    std::filesystem::create_directories(g_out);
    setenv("PIXELVR_P010_TEST", "1", 1);  // (hdr.jpg: a 10-bit picture as from the hardware decoder)
    static Rig rig;
    if (!rig.init()) {
        std::printf("SKIP  no usable Vulkan device\n");
        return 77;
    }
    VR& r = rig.r;
    const float origin[3] = {0, 0, 0}, ahead[3] = {0, 0, -1}, midnight[4] = {0.020f, 0.020f, 0.050f, 1.0f};
    r.recenterScreen(origin, ahead);
    r.setDrawModels(false);
    r.setPowerSavingRender(false);
    r.setRoomColor(midnight);
    r.setAmbilightIntensity(0.55f);
    r.setAmbilightReach(0.34f);
    r.setAmbilightAllScreens(true);
    r.setPanelStyle(1);
    r.setUiOpacity(0.60f);
    r.setPanelCurve(0.45f);
    r.setUiAppearance(1.20f, 0xFFFFFF, 0xF5475C, 1.9f);
    const std::pair<const char*, std::function<void()>> all[] = {
        {"cinema", [&] { cinema(rig); }},       {"screens", [&] { screens(rig); }},     {"files", [&] { files(rig); }},
        {"vr-format", [&] { vrFormat(rig); }},  {"hdr", [&] { hdr(rig); }},             {"interlaced", [&] { interlaced(rig); }},
        {"downloads", [&] { downloads(rig); }}, {"music", [&] { musicPicture(rig); }},         {"pictures", [&] { pictures(rig); }},
        {"room", [&] { room(rig); }},           {"settings", [&] { settingsPicture(rig, "settings", 2, false); }},
        {"plugins", [&] { settingsPicture(rig, "plugins", 6, true); }}};
    for (const auto& [name, draw] : all) {
        bool wanted = argc == 3;
        for (int i = 3; i < argc; ++i) wanted = wanted || std::string(argv[i]) == name;
        if (!wanted) continue;
        std::printf("%s\n", name);
        clean(rig);
        draw();
    }
    rig.r.waitIdle();
    std::printf("%d of %d checks failed\n", g_failures, g_checks);
    std::fflush(stdout);
    quitNow(g_failures ? 1 : 0);
}
