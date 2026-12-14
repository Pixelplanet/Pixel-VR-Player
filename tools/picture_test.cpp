// Picture viewer test (headless): decoding of every format, EXIF / HEIF orientation (all 8), GIF timing,
// size limits, 180 / 360 detection, the slideshow timing logic, the folder list (order, sort modes, reversed,
// skipping non-pictures), the picture thumbnails (local and vault) and the vault read path.
// Development tool, never released.
//
//   picture_test <scratch dir under /tmp or ~>
//
// Test pictures are generated here: PPM written by this tool, converted with the `ffmpeg` CLI (JPEG, PNG,
// WebP, a big JPEG) and `heif-enc` (HEIC, AVIF, tile grids); GIFs and EXIF / XMP blocks are written by
// hand. A format whose tool is missing is reported as SKIP.

#include "app/clip_engine.hpp"
#include "app/filmstrip.hpp"
#include "app/folder_media.hpp"
#include "app/picture_job.hpp"
#include "app/slideshow.hpp"
#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "media/media_engine.hpp"
#include "media/picture_decoder.hpp"
#include "ui/thumbnail_cache.hpp"
#include "util/media_files.hpp"
#include "util/stall_watchdog.hpp"
#include "util/vr_names.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;
using namespace pixelvr;

static int failures = 0, checks = 0, skips = 0;
static void check(bool ok, const std::string& what) {
    ++checks;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}
static void skip(const std::string& what) {
    ++skips;
    std::printf("SKIP  %s\n", what.c_str());
}

static std::string g_dir;
static bool haveTool(const char* name) {
    return std::system((std::string("command -v ") + name + " >/dev/null 2>&1").c_str()) == 0;
}
static bool run(const std::string& cmd) { return std::system((cmd + " >/dev/null 2>&1").c_str()) == 0; }

static std::vector<uint8_t> readAll(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
static void writeAll(const std::string& p, const std::vector<uint8_t>& d) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(d.data()), static_cast<std::streamsize>(d.size()));
}

// ---- test image: four colour quadrants (TL red, TR green, BL blue, BR yellow) --------------------------
static const uint8_t kCol[4][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}};
static const char kName[4] = {'R', 'G', 'B', 'Y'};

static void writePpm(const std::string& path, int w, int h) {
    std::ofstream f(path, std::ios::binary);
    f << "P6\n" << w << " " << h << "\n255\n";
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int q = (y >= h / 2 ? 2 : 0) + (x >= w / 2 ? 1 : 0);
            f.write(reinterpret_cast<const char*>(kCol[q]), 3);
        }
    }
}

static char classify(const uint8_t* px) {
    int best = 0, bd = 1 << 30;
    for (int i = 0; i < 4; ++i) {
        const int d = (px[0] - kCol[i][0]) * (px[0] - kCol[i][0]) + (px[1] - kCol[i][1]) * (px[1] - kCol[i][1]) +
                      (px[2] - kCol[i][2]) * (px[2] - kCol[i][2]);
        if (d < bd) {
            bd = d;
            best = i;
        }
    }
    return bd < 120 * 120 * 3 ? kName[best] : '?';
}
// "TL TR BL BR" as letters.
static std::string quadrants(const PictureFrame& f, int w, int h) {
    std::string s;
    const int xs[2] = {w / 4, 3 * w / 4}, ys[2] = {h / 4, 3 * h / 4};
    for (int yi = 0; yi < 2; ++yi)
        for (int xi = 0; xi < 2; ++xi) s += classify(&f.rgba[(static_cast<std::size_t>(ys[yi]) * w + xs[xi]) * 4]);
    return s;
}

// What the four quadrants look like after EXIF orientation o (derived from the EXIF table, not from the code).
static const char* kUpright[9] = {"", "RGBY", "GRYB", "YBGR", "BYRG", "RBGY", "BRYG", "YGBR", "GYRB"};

// ---- hand-made metadata ------------------------------------------------------------------------------
static std::vector<uint8_t> exifTiff(int orientation, bool little) {
    std::vector<uint8_t> t;
    auto p16 = [&](int v) {
        if (little) { t.push_back(v & 255); t.push_back(v >> 8); } else { t.push_back(v >> 8); t.push_back(v & 255); }
    };
    auto p32 = [&](uint32_t v) {
        if (little) for (int i = 0; i < 4; ++i) t.push_back((v >> (8 * i)) & 255);
        else for (int i = 3; i >= 0; --i) t.push_back((v >> (8 * i)) & 255);
    };
    t.push_back(little ? 'I' : 'M');
    t.push_back(little ? 'I' : 'M');
    p16(42);
    p32(8);
    p16(1);          // one entry
    p16(0x0112);     // Orientation
    p16(3);          // SHORT
    p32(1);
    p16(orientation);
    p16(0);
    p32(0);          // no next IFD
    return t;
}

static std::vector<uint8_t> jpegWithApp1(const std::vector<uint8_t>& jpg, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out(jpg.begin(), jpg.begin() + 2);
    const std::size_t len = payload.size() + 2;
    out.push_back(0xFF);
    out.push_back(0xE1);
    out.push_back(static_cast<uint8_t>(len >> 8));
    out.push_back(static_cast<uint8_t>(len & 255));
    out.insert(out.end(), payload.begin(), payload.end());
    out.insert(out.end(), jpg.begin() + 2, jpg.end());
    return out;
}
static std::vector<uint8_t> jpegWithExif(const std::vector<uint8_t>& jpg, int o, bool little = true) {
    std::vector<uint8_t> p = {'E', 'x', 'i', 'f', 0, 0};
    const auto t = exifTiff(o, little);
    p.insert(p.end(), t.begin(), t.end());
    return jpegWithApp1(jpg, p);
}
static std::vector<uint8_t> jpegWithXmp(const std::vector<uint8_t>& jpg, const std::string& xml) {
    const std::string ns = "http://ns.adobe.com/xap/1.0/";
    std::vector<uint8_t> p(ns.begin(), ns.end());
    p.push_back(0);
    p.insert(p.end(), xml.begin(), xml.end());
    return jpegWithApp1(jpg, p);
}

static uint32_t crc32(const uint8_t* d, std::size_t n) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < n; ++i) c = table[(c ^ d[i]) & 255] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static std::vector<uint8_t> pngWithExif(const std::vector<uint8_t>& png, int o) {
    std::vector<uint8_t> out(png.begin(), png.begin() + 8 + 25);  // signature + IHDR (13 + 12)
    const auto t = exifTiff(o, false);
    std::vector<uint8_t> chunk = {'e', 'X', 'I', 'f'};
    chunk.insert(chunk.end(), t.begin(), t.end());
    const uint32_t len = static_cast<uint32_t>(t.size());
    for (int i = 3; i >= 0; --i) out.push_back((len >> (8 * i)) & 255);
    out.insert(out.end(), chunk.begin(), chunk.end());
    const uint32_t crc = crc32(chunk.data(), chunk.size());
    for (int i = 3; i >= 0; --i) out.push_back((crc >> (8 * i)) & 255);
    out.insert(out.end(), png.begin() + 8 + 25, png.end());
    return out;
}

// ---- a GIF writer (literal LZW with a clear code every 250 pixels): frames of one colour each ------------
static std::vector<uint8_t> makeGif(int w, int h, const std::vector<int>& delaysCs, const std::vector<uint8_t>& colours) {
    std::vector<uint8_t> g;
    auto s = [&](const char* t) { for (; *t; ++t) g.push_back(static_cast<uint8_t>(*t)); };
    auto w16 = [&](int v) { g.push_back(v & 255); g.push_back((v >> 8) & 255); };
    s("GIF89a");
    w16(w);
    w16(h);
    g.push_back(0xF7);  // global palette, 256 entries
    g.push_back(0);
    g.push_back(0);
    for (int i = 0; i < 256; ++i) {  // palette: index i -> grey-ish unique colour
        g.push_back(static_cast<uint8_t>(i));
        g.push_back(static_cast<uint8_t>(255 - i));
        g.push_back(static_cast<uint8_t>((i * 7) & 255));
    }
    s("!\xFF\x0BNETSCAPE2.0");
    g.push_back(3);
    g.push_back(1);
    w16(0);
    g.push_back(0);
    for (std::size_t f = 0; f < delaysCs.size(); ++f) {
        g.push_back(0x21);
        g.push_back(0xF9);
        g.push_back(4);
        g.push_back(0x04);  // disposal: leave
        w16(delaysCs[f]);
        g.push_back(0);
        g.push_back(0);
        g.push_back(0x2C);
        w16(0);
        w16(0);
        w16(w);
        w16(h);
        g.push_back(0);  // no local palette
        g.push_back(8);  // LZW minimum code size
        // LZW data: clear (256), then 9-bit literals, a clear every 250 pixels, end (257)
        std::vector<uint8_t> bits;
        uint32_t acc = 0;
        int nb = 0;
        auto put = [&](int code) {
            acc |= static_cast<uint32_t>(code) << nb;
            nb += 9;
            while (nb >= 8) {
                bits.push_back(acc & 255);
                acc >>= 8;
                nb -= 8;
            }
        };
        put(256);
        const uint8_t c = colours[f % colours.size()];
        for (int i = 0; i < w * h; ++i) {
            put(c);
            if ((i + 1) % 250 == 0) put(256);
        }
        put(257);
        if (nb > 0) bits.push_back(acc & 255);
        for (std::size_t o = 0; o < bits.size(); o += 255) {
            const std::size_t n = std::min<std::size_t>(255, bits.size() - o);
            g.push_back(static_cast<uint8_t>(n));
            g.insert(g.end(), bits.begin() + static_cast<long>(o), bits.begin() + static_cast<long>(o + n));
        }
        g.push_back(0);
    }
    g.push_back(0x3B);
    return g;
}

// ---- decoding helper ---------------------------------------------------------------------------------
static bool decodeFile(const std::string& p, DecodedPicture& d, PictureDecodeOptions o = {}) { return decodePicture(p, o, d); }

// ===========================================================================================================
static void testOrientationMath() {
    std::printf("== orientation math\n");
    // 3 x 2 image with distinct pixels; every orientation's pixel map checked against the EXIF table.
    const int W = 3, H = 2;
    std::vector<uint8_t> src(W * H * 4);
    for (int i = 0; i < W * H; ++i) {
        src[i * 4] = static_cast<uint8_t>(i + 1);
        src[i * 4 + 3] = 255;
    }
    // expected sequences (pixel values row by row) from the EXIF orientation table, written out by hand
    const std::vector<std::vector<int>> want = {
        {},
        {1, 2, 3, 4, 5, 6},        // 1
        {3, 2, 1, 6, 5, 4},        // 2 mirror horizontal
        {6, 5, 4, 3, 2, 1},        // 3 rotate 180
        {4, 5, 6, 1, 2, 3},        // 4 mirror vertical
        {1, 4, 2, 5, 3, 6},        // 5 transpose (2 wide, 3 high)
        {4, 1, 5, 2, 6, 3},        // 6 rotate 90 cw
        {6, 3, 5, 2, 4, 1},        // 7 transverse
        {3, 6, 2, 5, 1, 4},        // 8 rotate 90 ccw
    };
    for (int o = 1; o <= 8; ++o) {
        std::vector<uint8_t> dst;
        int dw = 0, dh = 0;
        applyExifOrientationRgba(src.data(), W, H, o, dst, dw, dh);
        std::vector<int> got;
        for (std::size_t i = 0; i < dst.size() / 4; ++i) got.push_back(dst[i * 4]);
        check(got == want[static_cast<std::size_t>(o)] && dw == (o >= 5 ? H : W) && dh == (o >= 5 ? W : H),
              "applyExifOrientationRgba orientation " + std::to_string(o));
    }
    // composition: every orientation followed by 0..3 clockwise quarter turns equals applying both to pixels
    bool allOk = true;
    for (int o = 1; o <= 8; ++o) {
        for (int t = 0; t < 4; ++t) {
            std::vector<uint8_t> a, b, c;
            int aw, ah, bw, bh, cw, ch;
            applyExifOrientationRgba(src.data(), W, H, o, a, aw, ah);
            for (int k = 0; k < t; ++k) {
                applyExifOrientationRgba(a.data(), aw, ah, 6, b, bw, bh);
                a = b;
                aw = bw;
                ah = bh;
            }
            applyExifOrientationRgba(src.data(), W, H, composeExifWithQuarterTurnsCw(o, t), c, cw, ch);
            if (a != c || aw != cw || ah != ch) allOk = false;
        }
    }
    check(allOk, "composeExifWithQuarterTurnsCw: all 8 x 4 combinations match applying the steps one by one");
    check(composeExifWithQuarterTurnsCw(1, 4) == 1 && composeExifWithQuarterTurnsCw(1, -1) == 8 &&
              composeExifWithQuarterTurnsCw(6, 3) == 1 && composeExifWithQuarterTurnsCw(1, 1) == 6,
          "quarter turns wrap (4 = none, -1 = 8, 6 + 3 = upright)");
    // rotate a decoded picture in place (user step, no re-decode)
    DecodedPicture p;
    p.width = W;
    p.height = H;
    p.sourceWidth = W;
    p.sourceHeight = H;
    PictureFrame f;
    f.rgba = src;
    p.frames.push_back(f);
    rotateDecodedQuarterTurnsCw(p, 1);
    std::vector<int> got;
    for (std::size_t i = 0; i < p.frames[0].rgba.size() / 4; ++i) got.push_back(p.frames[0].rgba[i * 4]);
    check(p.width == H && p.height == W && got == want[6], "rotateDecodedQuarterTurnsCw(1) turns the picture 90 degrees clockwise");
}

static void testHeaderParser() {
    std::printf("== header parser\n");
    std::vector<uint8_t> fakeJpg = {0xFF, 0xD8, 0xFF, 0xDA, 0, 2, 0, 0, 0, 0, 0xFF, 0xD9};
    bool ok = true;
    for (int o = 1; o <= 8; ++o) {
        for (bool le : {true, false}) {
            const auto j = jpegWithExif(fakeJpg, o, le);
            const PictureHeaderInfo h = parsePictureHeader(j.data(), j.size());
            if (!h.hasOrientation || h.exifOrientation != o) ok = false;
        }
    }
    check(ok, "JPEG APP1 EXIF orientation 1..8, little and big endian");
    check(!parsePictureHeader(fakeJpg.data(), fakeJpg.size()).hasOrientation, "JPEG without EXIF: no orientation");
    // truncated / hostile input must not crash or read out of bounds
    auto j = jpegWithExif(fakeJpg, 6);
    bool safe = true;
    for (std::size_t n = 0; n < j.size(); ++n) {
        std::vector<uint8_t> cut(j.begin(), j.begin() + static_cast<long>(n));
        (void)parsePictureHeader(cut.data(), cut.size());
    }
    std::vector<uint8_t> junk(4096);
    for (std::size_t i = 0; i < junk.size(); ++i) junk[i] = static_cast<uint8_t>((i * 131 + 7) ^ (i >> 3));
    junk[0] = 0xFF;
    junk[1] = 0xD8;
    (void)parsePictureHeader(junk.data(), junk.size());
    check(safe, "truncated JPEG headers and junk parse without crashing");
    // WebP: RIFF + EXIF chunk (little endian, with the Exif prefix) and an ANIM chunk
    {
        std::vector<uint8_t> w = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P'};
        std::vector<uint8_t> ex = {'E', 'x', 'i', 'f', 0, 0};
        const auto t = exifTiff(3, true);
        ex.insert(ex.end(), t.begin(), t.end());
        const char id[4] = {'E', 'X', 'I', 'F'};
        w.insert(w.end(), id, id + 4);
        const uint32_t n = static_cast<uint32_t>(ex.size());
        for (int i = 0; i < 4; ++i) w.push_back((n >> (8 * i)) & 255);
        w.insert(w.end(), ex.begin(), ex.end());
        if (n & 1) w.push_back(0);
        const PictureHeaderInfo h = parsePictureHeader(w.data(), w.size());
        check(h.hasOrientation && h.exifOrientation == 3 && !h.webpAnimated, "WebP EXIF chunk orientation");
        const char an[4] = {'A', 'N', 'I', 'M'};
        w.insert(w.end(), an, an + 4);
        for (int i = 0; i < 4; ++i) w.push_back(i == 0 ? 6 : 0);
        for (int i = 0; i < 6; ++i) w.push_back(0);
        check(parsePictureHeader(w.data(), w.size()).webpAnimated, "WebP ANIM chunk detected (animated WebP)");
    }
    // XMP GPano
    {
        const std::string x360 = "<x:xmpmeta xmlns:GPano='http://ns.google.com/photos/1.0/panorama/'><rdf:Description "
                                 "GPano:ProjectionType=\"equirectangular\" GPano:FullPanoWidthPixels=\"6000\" "
                                 "GPano:CroppedAreaImageWidthPixels=\"6000\"/></x:xmpmeta>";
        const std::string x180 = "<x:xmpmeta><rdf:Description><GPano:ProjectionType>equirectangular</GPano:ProjectionType>"
                                 "<GPano:FullPanoWidthPixels>8000</GPano:FullPanoWidthPixels>"
                                 "<GPano:CroppedAreaImageWidthPixels>4000</GPano:CroppedAreaImageWidthPixels></rdf:Description></x:xmpmeta>";
        const std::string flat = "<x:xmpmeta><rdf:Description xmp:CreatorTool=\"cam\"/></x:xmpmeta>";
        auto a = jpegWithXmp(fakeJpg, x360), b = jpegWithXmp(fakeJpg, x180), c = jpegWithXmp(fakeJpg, flat);
        check(parsePictureHeader(a.data(), a.size()).projectionHint == PictureProjectionHint::Equirect360, "GPano full width = 360");
        check(parsePictureHeader(b.data(), b.size()).projectionHint == PictureProjectionHint::Equirect180, "GPano cropped half = 180 (element form)");
        check(!parsePictureHeader(c.data(), c.size()).hasProjection, "XMP without GPano = flat");
    }
}

static void testNameRules() {
    std::printf("== 360 / 180 file name rules\n");
    using P = PictureProjectionHint;
    check(pictureProjectionFromName("IMG_3600.JPG", 6000, 3000) == P::Flat, "IMG_3600.JPG (2:1) stays flat");
    check(pictureProjectionFromName("IMG_0360.JPG", 4000, 3000) == P::Flat, "IMG_0360.JPG (4:3) stays flat");
    check(pictureProjectionFromName("beach_360.jpg", 6000, 3000) == P::Equirect360, "beach_360.jpg at 2:1 = 360");
    check(pictureProjectionFromName("beach_360.jpg", 4000, 3000) == P::Flat, "beach_360.jpg at 4:3 stays flat");
    check(pictureProjectionFromName("trip_vr360.png") == P::Equirect360, "vr360 word without size = 360");
    check(pictureProjectionFromName("photosphere-01.jpg") == P::Equirect360, "photosphere = 360");
    check(pictureProjectionFromName("lake_VR180.jpg") == P::Equirect180, "VR180 = 180");
    check(pictureProjectionFromName("lake_180.jpg", 3000, 3000) == P::Equirect180, "_180 at 1:1 = 180");
    check(pictureProjectionFromName("lake_180.jpg", 4000, 3000) == P::Flat, "_180 at 4:3 stays flat");
    check(pictureProjectionFromName("holiday 1800.jpg", 4000, 2000) == P::Flat, "1800 is not 180");
    check(pictureProjectionFromName("Tour.jpg", 4000, 2000) == P::Flat, "plain names stay flat");
}

static void testFormats() {
    std::printf("== formats\n");
    const std::string d = g_dir + "/fmt";
    fs::create_directories(d);
    writePpm(d + "/q.ppm", 64, 48);
    const bool ff = haveTool("ffmpeg");
    struct Fmt { const char* ext; const char* cmd; };
    const Fmt fmts[] = {
        {"jpg", "ffmpeg -y -v error -i q.ppm -q:v 2 q.jpg"},
        {"png", "ffmpeg -y -v error -i q.ppm q.png"},
        {"webp", "ffmpeg -y -v error -i q.ppm -lossless 1 q.webp"},
        {"gif", "ffmpeg -y -v error -i q.ppm q.gif"},
    };
    for (const Fmt& f : fmts) {
        if (!ff) { skip(std::string("format ") + f.ext + " (no ffmpeg CLI)"); continue; }
        run("cd " + d + " && " + f.cmd);
        DecodedPicture p;
        const bool ok = decodeFile(d + "/q." + f.ext, p);
        const std::string q = ok ? quadrants(p.frames[0], p.width, p.height) : "";
        check(ok && p.width == 64 && p.height == 48 && !p.animated && q == "RGBY",
              std::string(f.ext) + ": decodes 64x48, quadrants RGBY (got " + (ok ? q : p.error) + ")");
    }
    // HEIC / AVIF
    if (haveTool("heif-enc") && ff) {
        writePpm(d + "/h.ppm", 320, 240);
        run("cd " + d + " && ffmpeg -y -v error -i h.ppm q2.png && heif-enc q2.png -o q.heic && heif-enc -A q2.png -o q.avif");
        for (const char* ext : {"heic", "avif"}) {
            DecodedPicture p;
            const bool ok = decodeFile(d + "/q." + ext, p);
            const std::string q = ok ? quadrants(p.frames[0], p.width, p.height) : "";
            check(ok && p.width == 320 && p.height == 240 && q == "RGBY", std::string(ext) + ": decodes 320x240, quadrants RGBY (got " + (ok ? q : p.error) + ")");
        }
        // a grid of tiles (what phones write): 1500 x 1000 in 512 tiles
        run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=1500x1000 -frames:v 1 g.png && heif-enc --cut-tiles 512 g.png -o grid.heic");
        DecodedPicture p;
        const bool ok = decodeFile(d + "/grid.heic", p);
        check(ok && p.width == 1500 && p.height == 1000, "HEIC tile grid 1500x1000 (6 tiles) decodes to the full size");
        // compare with the source png decoded by the same code: the tiles must line up (mean error small)
        DecodedPicture ref;
        const bool okRef = decodeFile(d + "/g.png", ref);
        if (ok && okRef && ref.width == p.width) {
            double err = 0;
            for (std::size_t i = 0; i < p.frames[0].rgba.size(); i += 4 * 7) {
                for (int c = 0; c < 3; ++c) err += std::abs(p.frames[0].rgba[i + c] - ref.frames[0].rgba[i + c]);
            }
            err /= (static_cast<double>(p.frames[0].rgba.size()) / 28.0 * 3.0);
            check(err < 12.0, "HEIC tile grid matches the source picture (mean abs error " + std::to_string(err) + " < 12)");
        }
        // the same grid scaled down: must not allocate the full size
        PictureDecodeOptions o;
        o.maxDimension = 500;
        DecodedPicture small;
        const bool okSmall = decodeFile(d + "/grid.heic", small, o);
        check(okSmall && small.width == 500 && small.height == 333, "HEIC tile grid scaled to fit 500: " + std::to_string(small.width) + "x" + std::to_string(small.height));
    } else {
        skip("HEIC / AVIF (needs heif-enc and the ffmpeg CLI)");
    }
    // animated WebP is refused with a clear error
    if (ff) {
        run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc=size=64x48:rate=5 -frames:v 4 -c:v libwebp_anim anim.webp");
        DecodedPicture p;
        const bool ok = decodeFile(d + "/anim.webp", p);
        check(!ok && p.errorKind == PictureErrorKind::Unsupported, "animated WebP: refused as unsupported (\"" + p.error + "\")");
    }
    // broken files
    {
        auto jpg = readAll(d + "/q.jpg");
        std::vector<std::vector<uint8_t>> bad;
        bad.push_back({});
        bad.push_back({0xFF, 0xD8});
        bad.push_back(std::vector<uint8_t>(jpg.begin(), jpg.begin() + static_cast<long>(jpg.size() / 3)));
        bad.push_back(std::vector<uint8_t>(5000, 0x41));
        bool allFail = true, noCrash = true;
        for (std::size_t i = 0; i < bad.size(); ++i) {
            writeAll(d + "/bad" + std::to_string(i) + ".jpg", bad[i]);
            DecodedPicture p;
            const bool ok = decodeFile(d + "/bad" + std::to_string(i) + ".jpg", p);
            if (i != 2 && ok) allFail = false;  // (a cut-off JPEG may give a partial picture)
            (void)noCrash;
        }
        check(allFail, "empty / 2-byte / junk files fail cleanly (a cut-off JPEG does not crash)");
        DecodedPicture p;
        check(!decodeFile(d + "/does-not-exist.jpg", p) && !p.error.empty(), "missing file: failed with a message");
        check(p.error.find("does-not-exist") == std::string::npos, "the error text carries no file name");
    }
}

static void testOrientationFiles() {
    std::printf("== orientation of decoded files (all 8)\n");
    const std::string d = g_dir + "/orient";
    fs::create_directories(d);
    writePpm(d + "/q.ppm", 320, 240);
    if (!haveTool("ffmpeg")) { skip("orientation files (no ffmpeg CLI)"); return; }
    run("cd " + d + " && ffmpeg -y -v error -i q.ppm -q:v 1 base.jpg && ffmpeg -y -v error -i q.ppm base.png");
    const auto jpg = readAll(d + "/base.jpg");
    const auto png = readAll(d + "/base.png");
    const bool heif = haveTool("heif-enc");
    for (int o = 1; o <= 8; ++o) {
        writeAll(d + "/o" + std::to_string(o) + ".jpg", jpegWithExif(jpg, o, o % 2 == 0));
        writeAll(d + "/o" + std::to_string(o) + ".png", pngWithExif(png, o));
        for (const char* ext : {"jpg", "png"}) {
            DecodedPicture p;
            const std::string f = d + "/o" + std::to_string(o) + "." + ext;
            const bool ok = decodeFile(f, p);
            const bool swap = o >= 5;
            const std::string q = ok ? quadrants(p.frames[0], p.width, p.height) : "";
            check(ok && p.exifOrientation == o && p.width == (swap ? 240 : 320) && p.height == (swap ? 320 : 240) &&
                      q == kUpright[o],
                  std::string(ext) + " EXIF " + std::to_string(o) + ": " + std::to_string(p.width) + "x" +
                      std::to_string(p.height) + " " + q + " (want " + kUpright[o] + ")");
        }
        if (heif) {
            // heif-enc turns an EXIF orientation of a JPEG into irot / imir
            run("cd " + d + " && heif-enc o" + std::to_string(o) + ".jpg -o o" + std::to_string(o) + ".heic");
            DecodedPicture p;
            const bool ok = decodeFile(d + "/o" + std::to_string(o) + ".heic", p);
            const std::string q = ok ? quadrants(p.frames[0], p.width, p.height) : "";
            const bool swap = o >= 5;
            check(ok && p.width == (swap ? 240 : 320) && p.height == (swap ? 320 : 240) && q == kUpright[o],
                  "HEIC (irot / imir) for EXIF " + std::to_string(o) + ": " + q + " (want " + kUpright[o] + ")");
        }
    }
    if (!heif) skip("HEIC irot / imir orientation (no heif-enc)");
    // the user's own turns on top
    PictureDecodeOptions o;
    bool ok = true;
    for (int t = 0; t < 4; ++t) {
        o.extraQuarterTurnsCw = t;
        DecodedPicture p;
        const bool good = decodeFile(d + "/o6.jpg", p, o);
        const int e = composeExifWithQuarterTurnsCw(6, t);
        const bool swap = e >= 5;
        if (!good || p.width != (swap ? 240 : 320) || quadrants(p.frames[0], p.width, p.height) != kUpright[e]) ok = false;
    }
    check(ok, "EXIF 6 plus 0..3 user quarter turns gives the composed orientation");
}

static void testGif() {
    std::printf("== GIF timing and limits\n");
    const std::string d = g_dir + "/gif";
    fs::create_directories(d);
    // delays in centiseconds: 5, 20, 1 (-> 100 ms), 0 (-> 100 ms), 250
    writeAll(d + "/a.gif", makeGif(16, 12, {5, 20, 1, 0, 250}, {10, 60, 110, 160, 210}));
    DecodedPicture p;
    PictureDecodeOptions o;
    const bool ok = decodeFile(d + "/a.gif", p, o);
    check(ok && p.animated && p.frames.size() == 5 && p.width == 16 && p.height == 12, "animated GIF: 5 frames 16x12");
    if (ok && p.frames.size() == 5) {
        const int want[5] = {50, 200, 100, 100, 2500};
        std::string got;
        bool same = true;
        for (int i = 0; i < 5; ++i) {
            got += std::to_string(p.frames[i].durationMs) + " ";
            if (p.frames[i].durationMs != want[i]) same = false;
        }
        check(same, "GIF frame delays 5/20/1/0/250 cs -> 50/200/100/100/2500 ms (got " + got + ")");
        bool distinct = p.frames[0].rgba != p.frames[1].rgba && p.frames[1].rgba != p.frames[2].rgba;
        check(distinct, "GIF frames differ from each other");
    }
    // first frame only (thumbnail)
    PictureDecodeOptions t;
    t.firstFrameOnly = true;
    DecodedPicture p1;
    check(decodeFile(d + "/a.gif", p1, t) && p1.frames.size() == 1 && !p1.animated, "firstFrameOnly: one frame");
    // a long GIF is cut at the frame limit
    writeAll(d + "/long.gif", makeGif(8, 8, std::vector<int>(300, 3), {20, 40}));
    DecodedPicture pl;
    const bool okLong = decodeFile(d + "/long.gif", pl, o);
    check(okLong && pl.frames.size() == 240 && pl.framesTruncated,
          "300-frame GIF: cut at 240 frames, flagged (got " + std::to_string(pl.frames.size()) + " " + pl.error + ")");
    // big canvas: per-side cap and the memory budget over all frames
    writeAll(d + "/big.gif", makeGif(3000, 2000, std::vector<int>(30, 5), {20, 80}));
    DecodedPicture pb;
    const bool okb = decodeFile(d + "/big.gif", pb, o);
    std::size_t bytes = 0;
    for (const auto& f : pb.frames) bytes += f.rgba.size();
    check(okb && std::max(pb.width, pb.height) <= 2048 && bytes <= (128u << 20) + 1,
          "3000x2000 GIF x 30 frames: " + std::to_string(pb.width) + "x" + std::to_string(pb.height) + ", " +
              std::to_string(bytes >> 20) + " MiB <= 128 MiB");
    // the same canvas as a single frame is a still: 4096 cap, not the GIF cap
    writeAll(d + "/still.gif", makeGif(3000, 2000, {5}, {20}));
    DecodedPicture ps;
    check(decodeFile(d + "/still.gif", ps, o) && !ps.animated && ps.width == 3000 && ps.height == 2000,
          "single-frame GIF is a still (kept at 3000x2000)");
}

static void testSizeLimits() {
    std::printf("== size limits\n");
    const std::string d = g_dir + "/size";
    fs::create_directories(d);
    if (!haveTool("ffmpeg")) { skip("size limits (no ffmpeg CLI)"); return; }
    run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=8000x6000 -frames:v 1 -q:v 8 big.jpg");
    run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=3000x1000 -frames:v 1 wide.png");
    run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=1000x3000 -frames:v 1 tall.png");
    run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=200x100 -frames:v 1 small.png");
    PictureDecodeOptions o;
    DecodedPicture p;
    auto t0 = std::chrono::steady_clock::now();
    bool ok = decodeFile(d + "/big.jpg", p, o);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    check(ok && p.width == 4096 && p.height == 3072 && p.sourceWidth == 8000 && p.sourceHeight == 6000,
          "8000x6000 JPEG fits in 4096: " + std::to_string(p.width) + "x" + std::to_string(p.height) + " in " +
              std::to_string(static_cast<int>(ms)) + " ms");
    o.maxDimension = 1000;
    ok = decodeFile(d + "/tall.png", p, o);
    check(ok && p.width == 333 && p.height == 1000, "1000x3000 with limit 1000: 333x1000 (aspect kept)");
    ok = decodeFile(d + "/wide.png", p, o);
    check(ok && p.width == 1000 && p.height == 333, "3000x1000 with limit 1000: 1000x333");
    ok = decodeFile(d + "/small.png", p, o);
    check(ok && p.width == 200 && p.height == 100, "200x100 is never enlarged");
    // thumbnail: exact card size, cover crop
    PictureDecodeOptions th;
    th.firstFrameOnly = true;
    th.thumbWidth = 384;
    th.thumbHeight = 216;
    ok = decodeFile(d + "/tall.png", p, th);
    check(ok && p.width == 384 && p.height == 216 && p.frames[0].rgba.size() == 384u * 216 * 4, "thumbnail of a portrait picture: exactly 384x216");
    ok = decodeFile(d + "/wide.png", p, th);
    check(ok && p.width == 384 && p.height == 216, "thumbnail of a wide picture: exactly 384x216");
    ok = decodeFile(d + "/small.png", p, th);
    check(ok && p.width == 384 && p.height == 216, "thumbnail of a tiny picture: exactly 384x216");
    fitWithin(100, 50, 4096, p.width, p.height);
    check(p.width == 100 && p.height == 50, "fitWithin keeps small sizes");
    // cancel: a set flag stops the load
    std::atomic<bool> cancel{true};
    PictureDecodeOptions oc;
    oc.cancel = &cancel;
    DecodedPicture pc;
    check(!decodeFile(d + "/big.jpg", pc, oc) && pc.errorKind == PictureErrorKind::Cancelled, "a cancelled load returns Cancelled");
}

static void testProjectionOfFiles() {
    std::printf("== 360 / 180 detection from files\n");
    const std::string d = g_dir + "/proj";
    fs::create_directories(d);
    if (!haveTool("ffmpeg")) { skip("projection files (no ffmpeg CLI)"); return; }
    run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=400x200 -frames:v 1 -q:v 3 base.jpg");
    const auto jpg = readAll(d + "/base.jpg");
    const std::string x360 = "<x:xmpmeta><rdf:Description GPano:ProjectionType=\"equirectangular\" GPano:FullPanoWidthPixels=\"400\" GPano:CroppedAreaImageWidthPixels=\"400\"/></x:xmpmeta>";
    writeAll(d + "/pano.jpg", jpegWithXmp(jpg, x360));
    writeAll(d + "/IMG_3600.jpg", jpg);
    writeAll(d + "/room_360.jpg", jpg);
    DecodedPicture p;
    check(decodeFile(d + "/pano.jpg", p) && p.projectionHint == PictureProjectionHint::Equirect360, "GPano JPEG decodes with hint 360");
    check(decodeFile(d + "/IMG_3600.jpg", p) && p.projectionHint == PictureProjectionHint::Flat, "IMG_3600.jpg (2:1) is flat");
    check(decodeFile(d + "/room_360.jpg", p) && p.projectionHint == PictureProjectionHint::Equirect360, "room_360.jpg (2:1) is 360 by its name");
}

// ===========================================================================================================
static void testSlideshow() {
    std::printf("== slideshow controller\n");
    SlideshowController s;
    s.setSettings(5, false);
    s.setFolder({"a", "b", "c"}, 0, false);
    s.onSlideLoaded({});
    check(!s.playing() && s.index() == 0 && s.count() == 3, "starts paused on the opened picture");
    auto r = s.tick(100.0, true);
    check(!r.advanceSlide, "paused: a still never advances (even after a long time)");
    s.setPlaying(true);
    bool adv = false;
    for (int i = 0; i < 49; ++i) adv |= s.tick(0.1, true).advanceSlide;
    check(!adv, "playing: no advance before the interval (4.9 s of 5)");
    r = s.tick(0.2, true);
    check(r.advanceSlide && r.nextIndex == 1 && s.index() == 1, "playing: advances to the next picture after 5 s");
    s.onSlideLoaded({});
    // not loaded yet: the timer waits
    for (int i = 0; i < 100; ++i) adv |= s.tick(0.1, false).advanceSlide;
    check(s.index() == 1 && s.slideElapsedSec() < 0.01, "while the next picture loads the interval does not run");
    s.setSettings(10, false);
    for (int i = 0; i < 99; ++i) s.tick(0.1, true);
    check(s.index() == 1, "interval 10 s: still on the picture at 9.9 s");
    s.tick(0.2, true);
    check(s.index() == 2, "interval 10 s: advances at 10 s");
    s.onSlideLoaded({});
    for (int i = 0; i < 101; ++i) s.tick(0.1, true);
    check(s.index() == 0, "wraps around from the last picture to the first");
    // manual stepping
    s.onSlideLoaded({});
    check(s.step(-1) == 2 && s.index() == 2 && s.step(1) == 0, "step back from the first wraps to the last; forward wraps again");
    check(s.slideElapsedSec() == 0.0, "stepping restarts the interval");
    // GIF play once then next
    s.setSettings(5, false);
    s.setFolder({"a", "g.gif", "c"}, 1, true);
    s.onSlideLoaded({100, 100, 100, 100});  // 0.4 s long
    bool changed = false;
    SlideshowController::TickResult tr;
    double t = 0;
    for (; t < 3.0 && !tr.advanceSlide; t += 0.05) {
        tr = s.tick(0.05, true);
        changed |= tr.frameChanged;
    }
    check(changed && tr.advanceSlide && t < 0.7 && s.index() == 2, "GIF, play once: all frames shown, then next after ~0.4 s (not 5 s)");
    // GIF loop: runs for the interval
    s.setSettings(5, true);
    s.setFolder({"a", "g.gif", "c"}, 1, true);
    s.onSlideLoaded({100, 100, 100, 100});
    int wraps = 0;
    tr = {};
    for (t = 0; t < 5.2 && !tr.advanceSlide; t += 0.05) {
        tr = s.tick(0.05, true);
        if (tr.frameChanged && s.frameIndex() == 0) ++wraps;
    }
    check(tr.advanceSlide && t > 4.9 && wraps >= 10, "GIF, loop: loops (" + std::to_string(wraps) + " times) and advances after the 5 s interval");
    // GIF paused: loops forever
    s.setFolder({"a", "g.gif", "c"}, 1, false);
    s.onSlideLoaded({100, 100});
    adv = false;
    for (int i = 0; i < 400; ++i) adv |= s.tick(0.05, true).advanceSlide;
    check(!adv && s.index() == 1, "GIF, slideshow paused: loops, never advances (20 s)");
    // one picture only
    s.setFolder({"only"}, 0, true);
    s.onSlideLoaded({});
    adv = false;
    for (int i = 0; i < 1000; ++i) adv |= s.tick(0.1, true).advanceSlide;
    check(!adv && s.step(1) == -1, "single picture: never advances, step is a no-op");
    // failures
    s.setFolder({"a", "b", "c"}, 0, true);
    auto fa = s.onSlideLoadFailed(false);
    check(fa.skipToNext && fa.nextIndex == 1, "unreadable picture in a running slideshow: skip to the next");
    s.onSlideLoadFailed(false);
    fa = s.onSlideLoadFailed(false);
    check(fa.pausedAllFailed && !s.playing(), "every picture failing: slideshow pauses");
    s.setFolder({"a", "b", "c"}, 0, true);
    fa = s.onSlideLoadFailed(true);
    check(!fa.skipToNext && !s.playing(), "network error: slideshow pauses, no skipping");
    check(SlideshowController::cycleIntervalSec(3) == 5 && SlideshowController::cycleIntervalSec(20) == 3 &&
              SlideshowController::normalizeIntervalSec(7) == 5,
          "interval cycle 3 -> 5 -> 10 -> 20 -> 3, odd values fall back to 5");
}

// ===========================================================================================================
// .webm slideshow: the video path decides (the files are opened as ordinary videos) and the timing is the
// GIF logic's (play once -> next, loop -> the interval, stepping and wrapping across all three kinds).
// The progress bar under a picture shows timedProgress(): 0..1 towards the next timed switch, -1 when
// none is coming (paused, one item, a clip, a Play Once GIF).
static void testSlideshowProgress() {
    std::printf("== slideshow progress bar\n");
    auto near = [](double a, double b) { return std::fabs(a - b) < 0.03; };
    SlideshowController s;
    s.setSettings(5, false);
    s.setFolder({"a", "b", "c"}, 0, false);
    s.onSlideLoaded({});
    check(s.timedProgress() < 0.0, "progress: none while paused");
    s.setPlaying(true);
    for (int i = 0; i < 25; ++i) s.tick(0.1, true);
    check(near(s.timedProgress(), 0.5), "progress: half way at 2.5 s of 5 (" + std::to_string(s.timedProgress()) + ")");
    s.setPlaying(true);
    check(near(s.timedProgress(), 0.5), "progress: Play while already playing changes nothing");
    s.tick(0.0, true);
    check(near(s.timedProgress(), 0.5), "progress: stands still with no time passing (headset off)");
    s.tick(0.1, false);
    check(near(s.timedProgress(), 0.5), "progress: stands still while the picture is not on screen");
    s.restartSlideTimer();
    check(s.timedProgress() == 0.0, "progress: a whole interval again when the user is back");
    for (int i = 0; i < 25; ++i) s.tick(0.1, true);
    s.setSettings(3, false);
    s.tick(0.01, true);
    check(s.timedProgress() <= 1.0, "progress: never past 1 after a shorter interval is chosen mid-picture");
    for (int i = 0; i < 60 && s.index() == 0; ++i) s.tick(0.1, true);
    check(s.index() == 1 && s.timedProgress() == 0.0, "progress: 0 after the switch, before the next picture is loaded");
    s.onSlideLoaded({});
    check(s.timedProgress() == 0.0, "progress: 0 on the new picture");
    for (int i = 0; i < 10; ++i) s.tick(0.1, true);
    s.step(1);
    check(s.timedProgress() == 0.0, "progress: 0 after a manual step");
    s.onSlideLoaded({});
    s.setPlaying(false);
    s.setPlaying(true);
    check(s.timedProgress() == 0.0, "progress: Play after a pause starts at 0");
    // GIFs: Play Once moves on at its own end (no bar); Loop and a one-frame GIF run on the interval.
    s.setSettings(5, false);
    s.setFolder({"a", "g.gif", "c"}, 1, true);
    s.onSlideLoaded({100, 100, 100});
    check(s.timedProgress() < 0.0, "progress: none for a Play Once GIF");
    s.onSlideLoaded({100});
    check(s.timedProgress() == 0.0, "progress: a one-frame GIF counts as a still");
    s.setSettings(5, true);
    s.onSlideLoaded({100, 100, 100});
    for (int i = 0; i < 10; ++i) s.tick(0.1, true);
    check(near(s.timedProgress(), 0.2), "progress: a looping GIF runs on the interval");
    // A clip moves on at its end; one picture alone never moves.
    s.setFolder({"a", "c.webm", "b"}, 1, true);
    s.onClipLoaded(4.0);
    check(s.timedProgress() < 0.0, "progress: none for a clip");
    SlideshowController one;
    one.setSettings(5, false);
    one.setFolder({"a"}, 0, true);
    one.onSlideLoaded({});
    check(one.timedProgress() < 0.0, "progress: none for a single picture");
}

static void testSlideshowClips() {
    std::printf("== slideshow: .webm clips\n");
    SlideshowController s;
    const auto tickTo = [&](double seconds) {
        for (double t = 0.0; t + 1e-9 < seconds; t += 0.1) s.tick(0.1, true);
    };
    s.setSettings(5, false);
    s.setFolder({"a.jpg", "b.gif", "c.webm", "d.jpg"}, 2, false);
    s.onClipLoaded(1.0);
    check(s.isClip() && s.clipDurationSec() == 1.0 && s.count() == 4 && s.index() == 2,
          "a clip slide: loaded as a clip (1.0 s), in the folder at i / N = 3 / 4");
    bool adv = false;
    for (int i = 0; i < 100; ++i) adv |= s.tick(0.1, true).advanceSlide;
    check(!adv && s.index() == 2, "clip with the slideshow paused: no advance (it loops, silently, like a GIF; 10 s)");
    s.setPlaying(true);
    tickTo(1.0);
    SlideshowController::ClipEndAction e = s.onClipEnded();
    check(e.advanceSlide && !e.restart && s.index() == 3,
          "clip, play once: at its end the slideshow moves on (1 s, not the 5 s interval)");

    // Play once wraps around the folder, like a GIF's last frame does.
    s.onClipLoaded(1.0);
    e = s.onClipEnded();
    check(e.advanceSlide && s.index() == 0, "clip, play once: the last slide wraps to the first");

    // A known-length clip is never cut by the interval while it plays: only its end (or a step) moves on.
    s.setFolder({"a.jpg", "b.webm", "c.jpg"}, 1, true);
    s.onClipLoaded(10.0);
    adv = false;
    for (int i = 0; i < 100; ++i) adv |= s.tick(0.1, true).advanceSlide;  // 10 s of "playing"
    check(!adv && s.index() == 1, "a running clip of known length: the timer alone never advances (its end does)");
    s.setSettings(5, true);  // and not in Loop mode either
    s.setFolder({"a.jpg", "b.webm", "c.jpg"}, 1, true);
    s.onClipLoaded(10.0);
    adv = false;
    for (int i = 0; i < 100; ++i) adv |= s.tick(0.1, true).advanceSlide;
    check(!adv && s.index() == 1, "Loop: the clip is not cut mid-play when the interval passes (the end decides)");
    s.setSettings(5, false);

    // Loop: a short clip plays again until the interval has passed (and it has played once).
    s.setSettings(5, true);
    s.setFolder({"a.jpg", "b.webm", "c.jpg"}, 1, true);
    s.onClipLoaded(1.0);
    e = {};
    int plays = 0;
    double endedAt = -1.0, sinceEnd = 0.0;
    for (double t = 0.0; t < 8.0 && !e.advanceSlide; t += 0.1) {
        s.tick(0.1, true);
        sinceEnd += 0.1;
        if (sinceEnd >= 1.0 - 1e-9) {
            sinceEnd = 0.0;
            ++plays;
            endedAt = t + 0.1;
            e = s.onClipEnded();
        }
    }
    check(e.advanceSlide && s.index() == 2 && plays == 5 && endedAt > 4.9,
          "clip, loop, 1 s clip / 5 s interval: loops 5 times and moves on once the interval has passed (5 s)");

    // Loop with a clip longer than the interval: it still plays through once (no mid-clip cut).
    s.setFolder({"a.jpg", "b.webm", "c.jpg"}, 1, true);
    s.onClipLoaded(7.0);
    e = {};
    plays = 0;
    sinceEnd = 0.0;
    endedAt = -1.0;
    for (double t = 0.0; t < 10.0 && !e.advanceSlide; t += 0.1) {
        s.tick(0.1, true);
        sinceEnd += 0.1;
        if (sinceEnd >= 7.0 - 1e-9) {
            sinceEnd = 0.0;
            ++plays;
            endedAt = t + 0.1;
            e = s.onClipEnded();
        }
    }
    check(e.advanceSlide && plays == 1 && endedAt > 6.9,
          "clip, loop, 7 s clip / 5 s interval: it plays through once first, then moves on (7 s)");

    // Loop with a long interval: several full plays before the interval is up.
    s.setSettings(20, true);
    s.setFolder({"a.jpg", "b.webm", "c.jpg"}, 1, true);
    s.onClipLoaded(3.0);
    e = {};
    plays = 0;
    sinceEnd = 0.0;
    endedAt = -1.0;
    for (double t = 0.0; t < 25.0 && !e.advanceSlide; t += 0.1) {
        s.tick(0.1, true);
        sinceEnd += 0.1;
        if (sinceEnd >= 3.0 - 1e-9) {
            sinceEnd = 0.0;
            ++plays;
            endedAt = t + 0.1;
            e = s.onClipEnded();
        }
    }
    check(e.advanceSlide && plays == 7 && endedAt > 20.5 && s.index() == 2,
          "clip, loop, 3 s clip / 20 s interval: loops 7 times, then moves on at 21 s");

    // Paused: its end never moves the slideshow on (the clip keeps looping, silently, like a GIF).
    s.setSettings(5, true);
    s.setFolder({"a.jpg", "b.webm", "c.jpg"}, 1, false);
    s.onClipLoaded(1.0);
    e = s.onClipEnded();
    check(!e.advanceSlide && e.restart && s.index() == 1, "clip, slideshow paused: its end never moves on");

    // One item only: it loops (there is nowhere to go).
    s.setFolder({"only.webm"}, 0, true);
    s.onClipLoaded(2.0);
    e = s.onClipEnded();
    check(!e.advanceSlide && e.restart && s.index() == 0, "a single clip in the folder: it loops, never advances");
    adv = false;
    for (int i = 0; i < 100; ++i) adv |= s.tick(0.1, true).advanceSlide;
    check(!adv, "a single clip, playing: no advance either");

    // An unknown length (a stream without a duration): the interval alone ends it, like a still.
    s.setSettings(5, false);
    s.setFolder({"a.jpg", "b.webm", "c.jpg"}, 1, true);
    s.onClipLoaded(0.0);
    adv = false;
    double at = 0.0;
    for (double t = 0.0; t < 6.0 && !adv; t += 0.1) {
        adv = s.tick(0.1, true).advanceSlide;
        at = t + 0.1;
    }
    check(adv && at > 4.9 && s.index() == 2, "clip of unknown length: the interval alone moves the slideshow on (5 s)");

    // An unknown length whose end the engine does report: Play Once moves on at that end (before the
    // interval); Loop restarts it and the interval still decides.
    s.setSettings(5, false);
    s.setFolder({"a.jpg", "b.webm", "c.jpg"}, 1, true);
    s.onClipLoaded(0.0);
    e = s.onClipEnded();
    check(e.advanceSlide && s.index() == 2, "clip of unknown length, Play Once: an early end moves the slideshow on too");
    s.setSettings(5, true);
    s.setFolder({"a.jpg", "b.webm", "c.jpg"}, 1, true);
    s.onClipLoaded(0.0);
    e = s.onClipEnded();
    check(!e.advanceSlide && e.restart && s.index() == 1, "clip of unknown length, Loop: an early end restarts it");
    s.setSettings(5, false);

    // Stepping across pictures, GIFs and clips alike, with the counter and wrapping.
    s.setSettings(5, false);
    s.setFolder({"a.jpg", "b.gif", "c.webm", "d.jpg"}, 0, false);
    s.onClipLoaded(1.0);
    check(s.step(1) == 1 && s.step(1) == 2 && s.step(1) == 3 && s.step(1) == 0,
          "stepping forward crosses a picture, a GIF and a clip, and wraps from the last to the first");
    check(s.step(-1) == 3, "stepping back from the first wraps to the last");
    check(!s.isClip() && s.slideElapsedSec() == 0.0, "a step resets the timing (and the clip flag, until the slide loads)");
    s.onSlideLoaded({});
    check(!s.isClip(), "a still loaded over a clip: no clip timing is left");

    // A clip that fails to open goes through the picture rules (skip / pause on a network error).
    s.setFolder({"a.jpg", "b.webm", "c.jpg"}, 1, true);
    s.onClipLoaded(1.0);
    auto fa = s.onSlideLoadFailed(false);
    check(fa.skipToNext && fa.nextIndex == 2, "an unreadable clip in a running slideshow: skip to the next picture");
    fa = s.onSlideLoadFailed(true);
    check(!fa.skipToNext && !s.playing(), "a network error on a clip: the slideshow pauses");
}

// ===========================================================================================================
// .webm clips made here (VP8 / VP9, with and without audio, short and longer than 240 frames): the video
// path the slideshow uses opens each one, decodes frames, and has no GIF frame cap.
static void testWebClips() {
    std::printf("== .webm clips (the video path)\n");
    const std::string d = g_dir + "/clips";
    fs::remove_all(d);
    fs::create_directories(d);
    if (!haveTool("ffmpeg")) { skip("webm clips (no ffmpeg CLI)"); return; }
    struct Clip { const char* name; const char* vcodec; bool audio; int seconds; };
    const Clip clips[] = {
        {"vp8 no audio.webm", "libvpx", false, 2},
        {"vp8 audio.webm", "libvpx", true, 2},
        {"vp9 no audio.webm", "libvpx-vp9", false, 2},
        {"vp9 audio.webm", "libvpx-vp9", true, 2},
        {"vp8 300 frames.webm", "libvpx", false, 12},    // 12 s x 25 fps: more than the GIF cap's 240 frames
        {"vp9 300 frames.webm", "libvpx-vp9", false, 12},
    };
    for (const Clip& c : clips) {
        const std::string out = d + "/" + c.name;
        const std::string fast = std::strcmp(c.vcodec, "libvpx-vp9") == 0 ? " -deadline realtime -cpu-used 8" : "";
        const std::string cmd = "cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=320x240:rate=25 " +
                                (c.audio ? "-f lavfi -i sine=frequency=440:sample_rate=48000 -c:a libopus -b:a 32k " : "") +
                                "-t " + std::to_string(c.seconds) + " -c:v " + c.vcodec + " -b:v 300k" + fast +
                                (c.audio ? " -shortest" : "") + " '" + c.name + "'";
        std::error_code ce;
        if (!run(cmd) || !fs::exists(out) || fs::file_size(out, ce) == 0) {
            skip(std::string("webm: could not encode ") + c.name);
            continue;
        }
        check(isWebClipFile(c.name) && !isPictureFile(c.name), std::string(c.name) + ": a web clip, not a picture");
        MediaEngine e;
        e.setMuted(true);
        e.setSoftwareDecodeUpTo(kClipSoftwareDecodePixels);  // (as every slideshow clip: never the V4L2 decoder)
        if (!e.open(out)) {
            check(false, std::string(c.name) + " opens as a video (" + e.lastError() + ")");
            continue;
        }
        check(e.width() == 320 && e.height() == 240 && std::fabs(e.duration() - c.seconds) < 0.6,
              std::string(c.name) + ": opens as a video, 320x240, " + std::to_string(c.seconds) + " s (" +
                  e.codecName() + ")");
        const bool hasAudio = !e.audioStreams().empty();
        check(!e.audioOnly() && hasAudio == c.audio,
              std::string(c.name) + (c.audio ? ": has its audio track" : ": no audio track (silent clip)"));
        // Frames arrive (the screen shows video): software decode here, hardware on the headset.
        e.setPaused(false);
        VideoFrame f;
        int frames = 0;
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 10.0 && frames < 10) {
            if (e.latestFrame(f) && f.width == 320 && f.height == 240) ++frames;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(frames >= 5, std::string(c.name) + ": decodes frames for the screen (" + std::to_string(frames) + ")");
        if (c.seconds > 10) {
            // 300 frames: far past the 240-frame GIF cap. Seeking there proves nothing caps it.
            e.seek(10.0);
            const auto t1 = std::chrono::steady_clock::now();
            bool past = false;
            while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count() < 10.0 && !past) {
                if (e.latestFrame(f) && f.pts >= 9.9) past = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            check(past, "a 300-frame clip plays past frame 240 (the video path, no GIF cap)");
        }
        e.close();
    }
    // An odd-sized clip (a 700x933 one crashed the player: libswscale wrote NV12's (h + 1) / 2 chroma rows
    // and the odd width's padded row into the tight w x h/2 buffer, corrupting the heap).
    {
        const std::string name = "odd 701x933.webm";
        const std::string out = d + "/" + name;
        std::error_code ce;
        if (!run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc=size=701x933:rate=25 -t 3 -pix_fmt yuv420p -c:v libvpx-vp9 "
                 "-b:v 300k -deadline realtime -cpu-used 8 '" + name + "'") ||
            !fs::exists(out) || fs::file_size(out, ce) == 0) {
            skip("webm: could not encode an odd-sized clip");
        } else {
            MediaEngine e;
            e.setMuted(true);
            e.setSoftwareDecodeUpTo(kClipSoftwareDecodePixels);
            if (!e.open(out)) {
                check(false, "an odd-sized clip opens (" + e.lastError() + ")");
            } else {
                e.setPaused(false);
                VideoFrame f;
                int frames = 0;
                bool sizesOk = true;
                const auto t0 = std::chrono::steady_clock::now();
                while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 15.0 &&
                       frames < 60) {
                    if (e.latestFrame(f)) {
                        ++frames;
                        if (frames == 1) {
                            std::printf("  odd clip frame: %dx%d y=%zu uv=%zu\n", f.width, f.height, f.y.size(),
                                        f.uv.size());
                        }
                        sizesOk = sizesOk && f.width == 701 && f.height == 933 && f.y.size() == 701u * 933u &&
                                  f.uv.size() == 701u * (933u / 2u);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                check(frames >= 30 && sizesOk, "an odd-sized clip (701x933) decodes in software without overrunning "
                                               "its frame (" + std::to_string(frames) + " frames)");
                e.close();
            }
        }
    }
}

// ===========================================================================================================
// A slideshow clip's engine (app/clip_engine.hpp): a step, an end of clip or a close never runs open() or
// close() on the stepping thread, and a stop never waits for a close. A fake engine proves it: it records
// the thread each call ran on and can block its open() like a network connect would.
namespace {

struct FakeEngine {
    static std::mutex recMutex;
    static std::vector<std::thread::id> openThreads;
    static std::vector<std::thread::id> closeThreads;
    static std::atomic<int> closeCount;
    static std::atomic<int> closesDone;
    static std::atomic<bool> blockOpen;
    static std::atomic<bool> openStarted;
    static std::atomic<int> closeSleepMs;
    static std::atomic<int> opensDuringClose;
    static std::mutex gateMutex;
    static std::condition_variable gate;

    std::atomic<bool> abort{false};

    bool open(const std::string&) {
        {
            std::lock_guard<std::mutex> lock(recMutex);
            openThreads.push_back(std::this_thread::get_id());
        }
        openStarted.store(true);
        if (FakeEngine::closeCount.load() > FakeEngine::closesDone.load()) {  // (a close is still running)
            FakeEngine::opensDuringClose.fetch_add(1);
        }
        if (blockOpen.load()) {
            std::unique_lock<std::mutex> lock(gateMutex);
            gate.wait_for(lock, std::chrono::seconds(5), [] { return !blockOpen.load(); });
        }
        return !abort.load();
    }
    void close() {
        {
            std::lock_guard<std::mutex> lock(recMutex);
            closeThreads.push_back(std::this_thread::get_id());
        }
        closeCount.fetch_add(1);
        if (closeSleepMs.load() > 0) std::this_thread::sleep_for(std::chrono::milliseconds(closeSleepMs.load()));
        closesDone.fetch_add(1);
    }
    void abortOpen() { abort.store(true); }
    void setPaused(bool) {}
};
std::mutex FakeEngine::recMutex;
std::vector<std::thread::id> FakeEngine::openThreads;
std::vector<std::thread::id> FakeEngine::closeThreads;
std::atomic<int> FakeEngine::closeCount{0};
std::atomic<int> FakeEngine::closesDone{0};
std::atomic<int> FakeEngine::closeSleepMs{0};
std::atomic<int> FakeEngine::opensDuringClose{0};
std::atomic<bool> FakeEngine::blockOpen{false};
std::atomic<bool> FakeEngine::openStarted{false};
std::mutex FakeEngine::gateMutex;
std::condition_variable FakeEngine::gate;

}  // namespace

static void testClipEngines() {
    std::printf("== slideshow clip engines (a step never opens / closes on the stepping thread)\n");
    const std::thread::id me = std::this_thread::get_id();
    {
        // Stepping across a folder of clips: every open and every close runs on another thread.
        ClipEngineReaper reaper;
        ClipEngineSession<FakeEngine> clip(&reaper);
        FakeEngine::openThreads.clear();
        FakeEngine::closeThreads.clear();
        const std::vector<std::string> folder = {"a.webm", "b.webm", "c.webm", "d.webm", "e.webm"};
        bool allOk = true, allOff = true;
        for (int round = 0; round < 10; ++round) {
            for (const std::string& path : folder) {  // (a step: stop the slide on show, open the next)
                clip.stop();
                bool polling = true, ok = false;
                allOk &= clip.startOpen(path);
                while (polling) {
                    polling = !clip.pollOpen(ok);
                    if (polling) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                allOk &= ok;
                (void)clip.engine();
            }
        }
        clip.stop();
        reaper.drain();
        for (const auto& id : FakeEngine::openThreads) allOff &= id != me;
        for (const auto& id : FakeEngine::closeThreads) allOff &= id != me;
        check(allOk && FakeEngine::openThreads.size() == folder.size() * 10 && !FakeEngine::closeThreads.empty(),
              "clip-to-clip stepping and end-of-clip advance: every open and close runs off the stepping thread");
        check(FakeEngine::closeCount.load() == static_cast<int>(FakeEngine::closeThreads.size()) && allOff,
              "every stopped clip's engine is closed exactly once, on the reaper");
    }
    {
        // A close that would block (a driver, a network unmount) is on the reaper: the stop returns at once.
        FakeEngine::blockOpen.store(true);
        FakeEngine::openStarted.store(false);
        ClipEngineReaper reaper;
        ClipEngineSession<FakeEngine> clip(&reaper);
        check(clip.startOpen("slow.webm"), "a clip open starts on a worker");
        for (int i = 0; i < 500 && !FakeEngine::openStarted.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const auto t0 = std::chrono::steady_clock::now();
        clip.stop();  // (the slide is stepped away while its open still runs)
        const double stopMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        check(stopMs < 50.0, "stopping a clip whose open is still inside the engine returns at once (" +
                                 std::to_string(static_cast<int>(stopMs)) + " ms)");
        bool ok = true;
        check(!clip.pollOpen(ok) && clip.abandoned(), "the open is still running: the session is abandoned, not joined");
        FakeEngine::blockOpen.store(false);
        FakeEngine::gate.notify_all();
        bool polling = true;
        while (polling) {
            polling = !clip.pollOpen(ok);
            if (polling) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(!ok, "an abandoned open reports no clip (the slideshow never shows it)");
        reaper.drain();
        check(FakeEngine::closeCount.load() == static_cast<int>(FakeEngine::closeThreads.size()) && !FakeEngine::closeThreads.empty(),
              "the abandoned clip's engine is still closed once, on the reaper");
    }
    {
        // The next clip's open waits for the reaper's close of the one before (the hardware decoder is one
        // session): the wait is the opener thread's, never the frame thread's.
        ClipEngineReaper reaper;
        FakeEngine::closeSleepMs.store(60);
        FakeEngine::opensDuringClose.store(0);
        {
            ClipEngineSession<FakeEngine> clip(&reaper);
            bool polling = true, ok = false;
            clip.startOpen("first.webm");
            while (polling) {
                polling = !clip.pollOpen(ok);
                if (polling) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const auto t0 = std::chrono::steady_clock::now();
            clip.stop();  // its close takes 60 ms on the reaper
            const double stopMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            polling = true;
            clip.startOpen("next.webm");
            while (polling) {
                polling = !clip.pollOpen(ok);
                if (polling) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            check(stopMs < 30.0 && ok && FakeEngine::opensDuringClose.load() == 0,
                  "the next clip's open starts only after the retired engine's close has finished (the stop itself does not wait)");
            clip.stop();
        }
        reaper.drain();
        FakeEngine::closeSleepMs.store(0);
    }
    {
        // A video that replaces the picture gets the same promise: its open thread (loadMedia) waits for
        // the retired clip engine's close before the video's decoder opens, so the one hardware decoder
        // session is free. Exposed to the video path as ClipEngineSession::previousClose().
        ClipEngineReaper reaper;
        FakeEngine::closeSleepMs.store(60);
        const int closesBefore = FakeEngine::closesDone.load();
        {
            ClipEngineSession<FakeEngine> clip(&reaper);
            bool polling = true, ok = false;
            clip.startOpen("shown.webm");
            while (polling) {
                polling = !clip.pollOpen(ok);
                if (polling) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            clip.stop();  // its close takes 60 ms on the reaper
            const std::shared_future<void> pending = clip.previousClose();
            check(pending.valid(), "a retired clip engine exposes the reaper's close promise to the video path");
            const bool closing = pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout;
            pending.wait_for(std::chrono::seconds(8));
            check(closing && FakeEngine::closesDone.load() == closesBefore + 1,
                  "waiting on that promise means the clip engine is fully closed (a video's decoder can open)");
        }
        reaper.drain();
        FakeEngine::closeSleepMs.store(0);
    }
    {
        // A clip's timeline seek stays inside the clip and a moment before its end (a seek onto the end
        // would make a running slideshow advance at once).
        check(clipSeekTarget(-3.0, 10.0) == 0.0 && clipSeekTarget(4.0, 10.0) == 4.0,
              "a clip timeline seek inside the clip lands where it was let go (before the start: 0)");
        check(std::fabs(clipSeekTarget(10.0, 10.0) - 9.75) < 1e-9 && std::fabs(clipSeekTarget(99.0, 10.0) - 9.75) < 1e-9,
              "a clip timeline seek at or past the end lands 0.25 s before it");
        check(clipSeekTarget(0.1, 0.2) == 0.0, "a clip shorter than 0.25 s is seeked to its start");
    }
}

// ===========================================================================================================
// The same clip engines with the real MediaEngine: local clips step on to the next one without a wait on
// the stepping thread, a vault clip opens through the decrypting reader, and a clip with a damaged Opus
// track neither hangs nor loses its picture.
// Runs ffprobe to find the audio packets (present with the ffmpeg CLI).
static void testRealClipEngines() {
    std::printf("== clips on their own engines (real MediaEngine)\n");
    const std::string d = g_dir + "/realclips";
    fs::remove_all(d);
    fs::create_directories(d + "/vault");
    if (!haveTool("ffmpeg")) {
        skip("clip engines with the real engine (no ffmpeg CLI)");
        return;
    }
    const char* names[3] = {"1.webm", "2.webm", "3.webm"};
    for (int i = 0; i < 3; ++i) {
        const std::string out = d + "/" + names[i];
        run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=160x120:rate=15 -t 1 -c:v libvpx-vp9 "
            "-deadline realtime -cpu-used 8 -b:v 120k '" + names[i] + "'");
        if (!fs::exists(out)) {
            skip("clip engines with the real engine (could not encode a clip)");
            return;
        }
    }
    {
        // Stepping through the clips: every open and close off this thread, and the first frame of each
        // clip arrives (the screen never waits for a decoder in between).
        ClipEngineReaper reaper;
        ClipEngineSession<MediaEngine> clip(&reaper);
        int withFrames = 0;
        double worstStopMs = 0.0;
        for (const char* name : names) {
            bool ok = false;
            clip.startOpen(d + "/" + name);
            bool polling = true;
            while (polling) {
                polling = !clip.pollOpen(ok);
                if (polling) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            MediaEngine* e = clip.engine();
            if (!ok || e == nullptr) continue;
            e->setMuted(true);
            e->setPaused(false);
            VideoFrame f;
            for (int i = 0; i < 3000; ++i) {  // up to 3 s for a frame (software decode here)
                if (e->latestFrame(f) && f.width == 160) {
                    ++withFrames;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const auto t0 = std::chrono::steady_clock::now();
            clip.stop();
            worstStopMs = std::max(worstStopMs, std::chrono::duration<double, std::milli>(
                                                    std::chrono::steady_clock::now() - t0).count());
        }
        reaper.drain();
        check(withFrames == 3, "three clips in a row: each one opens and shows its first frame");
        check(worstStopMs < 50.0, "a clip stop returns straight away, its engine closing on the reaper (" +
                                      std::to_string(static_cast<int>(worstStopMs)) + " ms worst)");
    }
    {
        // A vault clip: opened through the decrypting reader like a vault video, and locked it is refused.
        namespace vc = pixelvr::vaultcrypto;
        std::string err, enc;
        vc::createKeyFile(d + "/vault/vault.key", "A B X Y A B", err);
        vc::unlockKeyFile(d + "/vault/vault.key", "A B X Y A B", err);
        const bool encrypted = vc::encryptFile(d + "/1.webm", d + "/vault", enc, err);
        check(encrypted, "a .webm clip encrypted into the vault");
        ClipEngineSession<MediaEngine> clip;  // (the player's one reaper)
        bool ok = false, polling = true;
        clip.startOpen(enc);
        while (polling) {
            polling = !clip.pollOpen(ok);
            if (polling) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        MediaEngine* e = clip.engine();
        int frames = 0;
        if (ok && e != nullptr) {
            e->setMuted(true);
            e->setPaused(false);
            VideoFrame f;
            for (int i = 0; i < 3000; ++i) {
                if (e->latestFrame(f) && f.width == 160 && ++frames >= 3) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        check(ok && frames >= 3, "a vault clip opens and decodes through its own engine");
        clip.stop();
        vc::clearKey();
        polling = true;
        ok = true;
        clip.startOpen(enc);
        while (polling) {
            polling = !clip.pollOpen(ok);
            if (polling) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(!ok, "a locked vault: the clip's open fails cleanly (the slideshow skips it)");
        clip.stop();
        clipEngineReaper().drain();
    }
    {
        // A clip whose Opus track is damaged: open returns (no hang), and the picture is not lost to it.
        const std::string bad = d + "/bad audio.webm";
        run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=160x120:rate=15 -f lavfi -i "
            "sine=frequency=440:sample_rate=48000 -t 2 -c:v libvpx-vp9 -deadline realtime -cpu-used 8 -b:v 120k "
            "-c:a libopus -b:a 32k -shortest 'bad audio.webm'");
        if (!fs::exists(bad)) {
            skip("a clip with a damaged Opus track (no ffmpeg CLI)");
            return;
        }
        // The audio packets' payload bytes, zeroed in place (the container stays whole: only Opus data goes).
        const std::string probe = "ffprobe -v error -select_streams a:0 -show_entries packet=pos,size -of csv=p=0 '" + bad + "'";
        FILE* pp = ::popen(probe.c_str(), "r");
        std::vector<long long> positions;
        if (pp != nullptr) {
            char line[128];
            while (std::fgets(line, sizeof(line), pp) != nullptr && positions.size() < 4) {
                long long pos = 0, size = 0;
                if (std::sscanf(line, "%lld,%lld", &pos, &size) == 2 && size > 20) positions.push_back(pos);
            }
            ::pclose(pp);
        }
        {
            std::fstream f(bad, std::ios::in | std::ios::out | std::ios::binary);
            const char zeros[16] = {0};
            for (long long pos : positions) {
                f.seekp(pos + 4, std::ios::beg);  // (past the block header: track, timecode, flags)
                f.write(zeros, sizeof(zeros));
            }
        }
        check(!positions.empty(), "the damaged clip: its Opus packets were found and damaged");
        ClipEngineSession<MediaEngine> clip;
        bool ok = false, polling = true;
        const auto t0 = std::chrono::steady_clock::now();
        clip.startOpen(bad);
        while (polling) {
            polling = !clip.pollOpen(ok);
            if (polling) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const double openMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        int frames = 0;
        if (ok) {
            MediaEngine* e = clip.engine();
            if (e != nullptr) {
                e->setMuted(true);
                e->setPaused(false);
                VideoFrame f;
                for (int i = 0; i < 3000; ++i) {
                    if (e->latestFrame(f) && f.width == 160 && ++frames >= 3) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        }
        check(openMs < 10000.0, "a clip with a damaged Opus track opens without a hang (" +
                                    std::to_string(static_cast<int>(openMs)) + " ms)");
        check((ok && frames >= 3) || !ok,
              std::string("its picture plays on (") + std::to_string(frames) +
                  " frames) or it is refused cleanly, so a running slideshow skips it");
        clip.stop();
        // A clip that cannot open at all is refused, and the slideshow's own rule skips it.
        const std::string broken = d + "/broken.webm";
        writeAll(broken, {'n', 'o', 't', ' ', 'a', ' ', 'c', 'l', 'i', 'p'});
        bool brokenOk = true, pollingBroken = true;
        clip.startOpen(broken);
        while (pollingBroken) {
            pollingBroken = !clip.pollOpen(brokenOk);
            if (pollingBroken) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(!brokenOk, "a .webm that is not a video is refused by its engine");
        SlideshowController show;
        show.setFolder({"a.jpg", "broken.webm", "c.jpg"}, 1, true);
        const SlideshowController::FailAction fa = show.onSlideLoadFailed(false);
        check(fa.skipToNext && fa.nextIndex == 2 && show.index() == 2,
              "a running slideshow skips the clip that would not open, on to the next picture");
        clip.stop();
        clipEngineReaper().drain();
    }
}

// ===========================================================================================================
// The stall watchdog (util/stall_watchdog.hpp): the frame thread's own stack when its heartbeat stops, once
// per stall, and nothing while frames come. A fake frame loop is blocked and its stack line looked for.
extern "C" __attribute__((noinline)) void fakeFrameLoopStep(std::atomic<bool>* block, StallWatchdog* dog) {
    dog->beat();  // (the watchdog learns the frame thread from its first beat)
    while (block->load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

static void testStallWatchdog() {
    std::printf("== stall watchdog\n");
    const std::string logPath = g_dir + "/stall.log";
    fs::remove(logPath);
    const int saved = ::dup(2);
    std::fflush(stderr);
    FILE* f = std::fopen(logPath.c_str(), "w");
    if (saved < 0 || f == nullptr) {
        skip("stall watchdog (cannot redirect stderr)");
        return;
    }
    ::dup2(::fileno(f), 2);
    {
        StallWatchdog dog;
        StallWatchdog::Options opt;
        opt.stallMs = 150;
        opt.pollMs = 20;
        opt.fd = 2;
        std::atomic<bool> block{true};
        dog.start(opt);
        std::thread fakeLoop([&] { fakeFrameLoopStep(&block, &dog); });
        for (int i = 0; i < 100 && dog.stallCount() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const bool stalled = dog.stallCount() == 1 && dog.stalledNow();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));  // (one dump per stall)
        const bool onceOnly = dog.stallCount() == 1;
        block.store(false);
        fakeLoop.join();
        for (int i = 0; i < 100 && dog.stalledNow(); ++i) {
            dog.beat();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const bool recovered = !dog.stalledNow();
        dog.stop();
        std::fflush(stderr);
        std::string text;
        {
            std::ifstream in(logPath);
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        const bool hasStack = text.find("frame-thread stack") != std::string::npos &&
                              text.find("fakeFrameLoopStep") != std::string::npos;
        check(stalled && onceOnly, "a blocked frame loop is seen as a stall, once per stall");
        check(hasStack, "the frame thread logs its own stack (the blocked function is in it)");
        check(recovered && text.find("stall over after") != std::string::npos,
              "the stall is announced as over when the heartbeat moves again");
        // No stall while frames come: the frame loop's own cost is one increment.
        StallWatchdog quiet;
        quiet.start(opt);
        for (int i = 0; i < 300; ++i) {
            quiet.beat();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));  // (110 ms: 45 frames a second)
        }
        const bool quietOk = quiet.stallCount() == 0;
        quiet.stop();
        check(quietOk, "frames coming: no stall is reported");
        check(!quiet.running(), "stopping the watchdog leaves nothing running");
        // The headset is off (no XR session: no frame loop runs): that is not a stall.
        StallWatchdog off;
        off.start(opt);
        off.beat();  // (the frame loop ran, then the session ended)
        off.setIdle(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        const bool idleQuiet = off.stallCount() == 0 && !off.stalledNow();
        off.setIdle(false);
        off.stop();
        check(idleQuiet, "no session (headset off): a frame loop that is not running is no stall");
    }
    std::fflush(stderr);
    ::dup2(saved, 2);
    ::close(saved);
    std::fclose(f);
}

// ===========================================================================================================
static Browser::Entry entry(const std::string& path, const std::string& label, long long mtime = 0, long long size = 0, bool dir = false) {
    Browser::Entry e;
    e.path = path;
    e.label = label;
    e.mtime = mtime;
    e.size = size;
    e.isDir = dir;
    e.isVideo = !dir && isPlayableFile(label);
    return e;
}

static std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& p : v) s += fs::path(p).filename().string() + (p.rfind("smb://", 0) == 0 ? "" : "") + " ";
    return s;
}

static void testFolderList() {
    std::printf("== folder list\n");
    const std::string d = g_dir + "/folder";
    fs::remove_all(d);
    fs::create_directories(d + "/sub");
    // name, size, age (seconds ago)
    struct F { const char* name; int size; int age; };
    const F files[] = {{"b.jpg", 300, 30}, {"a.png", 100, 10}, {"c.gif", 200, 50}, {"d.webp", 50, 20},
                       {"e.heic", 400, 40}, {"notes.txt", 10, 5}, {"movie.mp4", 999, 5}, {"song.mp3", 5, 5},
                       {"1 x.mp3", 5, 5}, {"2 x.mp3", 5, 5}, {"10 x.mp3", 5, 5},
                       {".hidden.jpg", 5, 5}, {"f.AVIF", 60, 60},
                       // .webm clips: in the slideshow's list, never in "pictures only"
                       {"clip.webm", 150, 15}, {"z.webm", 250, 25}, {"g.WEBM", 70, 35}};
    const auto now = fs::file_time_type::clock::now();
    for (const F& f : files) {
        std::ofstream(d + "/" + f.name) << std::string(static_cast<std::size_t>(f.size), 'x');
        fs::last_write_time(d + "/" + f.name, now - std::chrono::seconds(f.age));
    }
    const std::string target = d + "/b.jpg";
    auto base = [&](std::vector<std::string> v) {
        std::string s;
        for (auto& p : v) s += fs::path(p).filename().string() + " ";
        return s;
    };
    // disk fallback (the browser shows another folder)
    check(base(collectFolderMedia(target, FolderMediaKind::Pictures, 0, false)) == "a.png b.jpg c.gif d.webp e.heic f.AVIF ",
          "disk, Name A-Z: pictures only, hidden file / video / audio / text skipped");
    check(base(collectFolderMedia(target, FolderMediaKind::Pictures, 0, true)) == "f.AVIF e.heic d.webp c.gif b.jpg a.png ", "disk, Name Z-A");
    check(base(collectFolderMedia(target, FolderMediaKind::Pictures, 1, false)) == "a.png d.webp b.jpg e.heic c.gif f.AVIF ", "disk, Newest first");
    check(base(collectFolderMedia(target, FolderMediaKind::Pictures, 1, true)) == "f.AVIF c.gif e.heic b.jpg d.webp a.png ", "disk, Oldest first");
    check(base(collectFolderMedia(target, FolderMediaKind::Pictures, 2, false)) == "e.heic b.jpg c.gif a.png f.AVIF d.webp ", "disk, Largest first");
    check(base(collectFolderMedia(target, FolderMediaKind::Pictures, 2, true)) == "d.webp f.AVIF a.png c.gif b.jpg e.heic ", "disk, Smallest first");
    check(base(collectFolderMedia(d + "/movie.mp4", FolderMediaKind::Videos, 0, false)) == "clip.webm g.WEBM movie.mp4 z.webm ",
          "videos kind: only the videos (the .webm clips are videos too, as before)");
    // Music from the disk keeps its natural track order ("2 x" before "10 x") in every browser sort
    // mode and direction, as it always did (only the browser's own listing decides the order).
    const std::string audioNatural = "1 x.mp3 2 x.mp3 10 x.mp3 song.mp3 ";
    check(base(collectFolderMedia(d + "/song.mp3", FolderMediaKind::Audio, 0, false)) == audioNatural,
          "audio kind: only the tracks, natural order");
    check(base(collectFolderMedia(d + "/song.mp3", FolderMediaKind::Audio, 0, true)) == audioNatural,
          "audio kind, Name Z-A: the disk still keeps natural order");
    check(base(collectFolderMedia(d + "/song.mp3", FolderMediaKind::Audio, 1, false)) == audioNatural &&
              base(collectFolderMedia(d + "/song.mp3", FolderMediaKind::Audio, 2, false)) == audioNatural,
          "audio kind, Newest / Largest: the disk still keeps natural order");
    check(base(collectFolderMedia(d + "/song.mp3", FolderMediaKind::Audio, 1, true)) == audioNatural &&
              base(collectFolderMedia(d + "/song.mp3", FolderMediaKind::Audio, 2, true)) == audioNatural,
          "audio kind, Oldest / Smallest: the disk still keeps natural order");
    // Pictures and web clips (the slideshow's list): the clips join in the folder's own sort order.
    check(base(collectFolderMedia(target, FolderMediaKind::PicturesAndClips, 0, false)) ==
              "a.png b.jpg c.gif clip.webm d.webp e.heic f.AVIF g.WEBM z.webm ",
          "disk, Name A-Z, pictures and clips: .webm clips are in the list, videos are not");
    check(base(collectFolderMedia(target, FolderMediaKind::PicturesAndClips, 0, true)) ==
              "z.webm g.WEBM f.AVIF e.heic d.webp clip.webm c.gif b.jpg a.png ",
          "disk, Name Z-A, pictures and clips");
    check(base(collectFolderMedia(target, FolderMediaKind::PicturesAndClips, 1, false)) ==
              "a.png clip.webm d.webp z.webm b.jpg g.WEBM e.heic c.gif f.AVIF ",
          "disk, Newest first, pictures and clips");
    check(base(collectFolderMedia(target, FolderMediaKind::PicturesAndClips, 1, true)) ==
              "f.AVIF c.gif e.heic g.WEBM b.jpg z.webm d.webp clip.webm a.png ",
          "disk, Oldest first, pictures and clips");
    check(base(collectFolderMedia(target, FolderMediaKind::PicturesAndClips, 2, false)) ==
              "e.heic b.jpg z.webm c.gif clip.webm a.png g.WEBM f.AVIF d.webp ",
          "disk, Largest first, pictures and clips");
    check(base(collectFolderMedia(target, FolderMediaKind::PicturesAndClips, 2, true)) ==
              "d.webp f.AVIF g.WEBM a.png clip.webm c.gif z.webm b.jpg e.heic ",
          "disk, Smallest first, pictures and clips");
    check(collectFolderMedia(d + "/clip.webm", FolderMediaKind::Pictures, 0, false).size() == 0,
          "a .webm is not in the pictures-only list (music and folder videos are unchanged)");
    check(collectFolderMedia(d + "/notes.txt", FolderMediaKind::Pictures, 0, false).empty(), "a path that is not in the list gives an empty list");
    check(collectFolderMedia("", FolderMediaKind::Pictures, 0, false).empty() &&
              collectFolderMedia("https://example.org/a.jpg", FolderMediaKind::Pictures, 0, false).empty(),
          "empty path and web addresses give an empty list");
    // the browser's own listing (what it shows, in its order: used as it is; also for network shares)
    std::vector<Browser::Entry> ents = {entry("smb://nas/pics", "..", 0, 0, true),
                                        entry("smb://nas/pics/sub", "sub", 0, 0, true),
                                        entry("smb://nas/pics/z.jpg", "z.jpg", 1, 5), entry("smb://nas/pics/note.txt", "note.txt"),
                                        entry("smb://nas/pics/m.mp4", "m.mp4"), entry("smb://nas/pics/y.png", "y.png"),
                                        entry("smb://nas/pics/w.webm", "w.webm"),
                                        entry("smb://nas/other/x.jpg", "x.jpg")};
    ents[0].isBack = true;
    const auto sm = collectFolderMedia("smb://nas/pics/y.png", FolderMediaKind::Pictures, 0, false, &ents, "smb://nas/pics");
    check(joined(sm) == "z.jpg y.png ", "SMB: the browser's order is kept, folders / videos / text / other folders left out");
    const auto smc = collectFolderMedia("smb://nas/pics/y.png", FolderMediaKind::PicturesAndClips, 0, false, &ents, "smb://nas/pics");
    check(joined(smc) == "z.jpg y.png w.webm ", "SMB, pictures and clips: the .webm is in the slideshow's list, in the browser's order");
    const auto smv = collectFolderMedia("smb://nas/pics/m.mp4", FolderMediaKind::Videos, 0, false, &ents, "smb://nas/pics");
    check(joined(smv) == "m.mp4 w.webm ", "SMB, videos: the folder-video list is unchanged (it always had .webm)");
    const auto sm2 = collectFolderMedia("smb://nas/pics/y.png", FolderMediaKind::Pictures, 0, false, &ents, "smb://nas/elsewhere");
    check(joined(sm2) == "z.jpg y.png ", "SMB: the remote listing counts even if the location text differs (network paths)");
    // a vault listing: decrypted labels decide, disk names are random
    std::vector<Browser::Entry> vents = {entry("/v/aaa.pvrv", "holiday.jpg"), entry("/v/bbb.pvrv", "clip.mp4"),
                                         entry("/v/ccc.pvrv", "beach.png"), entry("/v/ddd.pvrv", "movie.webm")};
    const auto vm = collectFolderMedia("/v/ccc.pvrv", FolderMediaKind::Pictures, 0, false, &vents, "/v");
    check(vm.size() == 2 && vm[0] == "/v/aaa.pvrv" && vm[1] == "/v/ccc.pvrv", "vault listing: decrypted labels pick the pictures");
    const auto vmc = collectFolderMedia("/v/ccc.pvrv", FolderMediaKind::PicturesAndClips, 0, false, &vents, "/v");
    check(vmc.size() == 3 && vmc[2] == "/v/ddd.pvrv", "vault listing, pictures and clips: a .webm label is in the slideshow");
    // local fast path: the browser order wins over the disk order
    std::vector<Browser::Entry> loc = {entry(d + "/c.gif", "c.gif"), entry(d + "/a.png", "a.png"), entry(d + "/b.jpg", "b.jpg")};
    check(base(collectFolderMedia(d + "/a.png", FolderMediaKind::Pictures, 0, false, &loc, d)) == "c.gif a.png b.jpg ", "local, browser showing the folder: its order is used");
    // A view that gathers songs from several folders (Bookmarks): the music queue has always queued
    // its audio rows (a playlist across folders); the picture / video lists stay the file's own folder.
    std::vector<Browser::Entry> bm = {entry("/bm/d1/song.mp3", "song.mp3"), entry("/bm/d2/other.mp3", "other.mp3"),
                                     entry("/bm/d2/pic.jpg", "pic.jpg")};
    check(base(collectFolderMedia("/bm/d1/song.mp3", FolderMediaKind::Audio, 0, false, &bm, "bookmarks://all")) ==
              "song.mp3 other.mp3 ",
          "music from a Bookmarks view queues all its audio rows, as before (also from other folders)");
    check(collectFolderMedia("/bm/d1/song.mp3", FolderMediaKind::PicturesAndClips, 0, false, &bm, "bookmarks://all").empty(),
          "the slideshow's list is the file's own folder even from a Bookmarks view");
    // A vault path is private: its name (or its folder) is never read from the disk.
    fs::create_directories(g_dir + "/vaultdir");
    std::ofstream(g_dir + "/vaultdir/secret.jpg") << "x";
    std::ofstream(g_dir + "/vaultdir/enc.pvrv") << "x";
    check(collectFolderMedia(g_dir + "/vaultdir/enc.pvrv", FolderMediaKind::Pictures, 0, false).empty(),
          "a vault path (.pvrv) is never listed from the raw directory on disk");
}

static void testMediaFiles() {
    std::printf("== media file names\n");
    check(isPictureFile("a.JPG") && isPictureFile("a.jpeg") && isPictureFile("a.png") && isPictureFile("a.gif") &&
              isPictureFile("a.webp") && isPictureFile("a.avif") && isPictureFile("a.heic") && isPictureFile("a.heif") &&
              !isPictureFile("a.mp4") && !isPictureFile("a.mp3") && !isPictureFile("a.txt"),
          "isPictureFile: jpg jpeg png gif webp avif heic heif");
    check(isPlayableFile("x.jpg") && isPlayableFile("x.mp4") && isPlayableFile("x.flac") && !isPlayableFile("x.txt"), "pictures are playable (shown and opened)");
    check(isVideoFile("x.mkv") && !isVideoFile("x.jpg") && !isVideoFile("x.flac"), "isVideoFile excludes pictures and audio");
    check(isWebClipFile("clip.webm") && isWebClipFile("CLIP.WebM") && !isWebClipFile("clip.mp4") && !isWebClipFile("clip.webm.txt"),
          "isWebClipFile: .webm only (any case), and a .webm is still a video file");
}

// ===========================================================================================================
static bool waitThumb(ThumbnailCache& c, const std::string& p, std::vector<uint8_t>& out, int ms = 15000) {
    for (int i = 0; i < ms / 20; ++i) {
        if (c.get(p, out)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

// "Play Folder" groups, the step queue (every press counts) and the filmstrip window (600+ items).
static void testFilmstripAndSteps() {
    std::printf("== Play Folder, step queue, filmstrip\n");
    check(folderPlayKind("a.jpg") == FolderPlayKind::Pictures &&
              folderPlayKind("b.PNG") == FolderPlayKind::Pictures &&
              folderPlayKind("c.gif") == FolderPlayKind::Pictures &&
              folderPlayKind("d.webm") == FolderPlayKind::Pictures,
          "pictures, GIFs and .webm: the slideshow's group");
    check(folderPlayKind("movie.mp4") == FolderPlayKind::Videos &&
              folderPlayKind("show.mkv") == FolderPlayKind::Videos &&
              folderPlayKind("clip.webm") == FolderPlayKind::Pictures,
          "other videos: the video playlist's group (.webm is a slideshow clip)");
    check(folderPlayKind("song.mp3") == FolderPlayKind::None && folderPlayKind("notes.txt") == FolderPlayKind::None,
          "audio and other files are offered no Play Folder");
    check(vrNameIsImmersive("VR180_clip.mp4") && vrNameIsImmersive("tour_360.mp4") &&
              vrNameIsImmersive("sphere_tour.mkv"),
          "a 180/360 video name is recognised as VR");
    check(!vrNameIsImmersive("holiday.mp4") && !vrNameIsImmersive("IMG_1234.mp4") &&
              !vrNameIsImmersive("SBS_movie.mkv"),
          "a normal flat video name is not VR");
    const std::vector<std::string> vids = {"/f/a.mp4", "/f/b.mkv", "/f/c.webm"};
    check(nextFolderVideoIndex(vids, "/f/a.mp4") == 1 && nextFolderVideoIndex(vids, "/f/b.mkv") == 2,
          "a video playlist steps to the next video of the folder");
    check(nextFolderVideoIndex(vids, "/f/c.webm") == -1 && nextFolderVideoIndex(vids, "/f/other.mp4") == -1,
          "the last video (or one not in the list) ends the playlist");
    {
        // With other screens open a 180/360 video would close them: the playlist's end-of-video step goes
        // over it (App asks playsAlone only then).
        const std::vector<std::string> mixed = {"/f/flat.mp4", "/f/tour_360.mp4", "/f/next.mp4"};
        auto immersive = [&](std::size_t i) { return mixed[i] == "/f/tour_360.mp4"; };
        check(nextPlaylistVideoIndex(mixed, "/f/flat.mp4", immersive) == 2,
              "a Play Folder playlist steps over a 180/360 video to the next flat one");
        auto skipLast = [&](std::size_t i) { return mixed[i] == "/f/next.mp4"; };
        check(nextPlaylistVideoIndex(mixed, "/f/flat.mp4", skipLast) == 1,
              "a video that may play is not stepped over (only an immersive one is)");
        auto allImmersive = [](std::size_t) { return true; };
        check(nextPlaylistVideoIndex(mixed, "/f/flat.mp4", allImmersive) == -1 &&
                  nextPlaylistVideoIndex(mixed, "/f/none.mp4", allImmersive) == -1,
              "only immersive videos left (or one not in the list) end the playlist");
    }

    PictureStepQueue q;
    q.push(1);
    q.push(1);
    q.push(1);
    check(q.take() == 3 && q.empty(), "three forward presses go three items ahead, together");
    q.push(-1);
    q.push(-1);
    check(q.take() == -2, "backward presses add up too");
    q.push(1);
    q.push(-1);
    check(q.take() == 0, "opposite presses cancel (no move, no reload)");

    SlideshowController s;
    s.setFolder({"a", "b", "c", "d"}, 0, false);
    check(s.step(3) == 3 && s.currentPath() == "d", "a queued +3 lands three items ahead");
    check(s.step(2) == 1 && s.currentPath() == "b", "and wraps around the folder");

    // The filmstrip row: 16:9 cells 0.184 wide, gap 0.012, a 1.752 m strip (9 cells).
    const float W = 0.184f, G = 0.012f, S = 9 * 0.196f - G;
    auto near = [](float a, float b) { return std::fabs(a - b) < 0.002f; };
    FilmstripRow r;
    r.reset(600, S, G, W);
    r.setCurrent(0);
    check(near(r.scroll(), 0.5f * S) && r.itemAtX(-0.5f * S + 0.05f) == 0, "600 items: the strip starts at the first");
    int first = 0, last = -1;
    r.range(0.0f, first, last);
    check(first == 0 && last == 8, "only the items in view are handed over (9 cells)");
    r.setCurrent(12);
    r.tick(0.05f, false);
    check(r.scroll() > 0.5f * S && r.scroll() < r.itemCentre(12), "following: the strip glides toward the new current");
    for (int k = 0; k < 40; ++k) r.tick(0.05f, false);
    check(near(r.scroll(), r.itemCentre(12)) && near(r.itemX(12), 0.0f), "and ends with it centred");
    r.setCurrent(13);
    r.tick(1.0f, false, 0.07f, 0.0f);
    check(near(r.itemX(13), 0.0f), "a step: the current is centred again while following");
    r.dragBy(1.0f);
    check(!r.following() && near(r.itemX(13), 1.0f), "a drag moves the strip with the hand and stops following");
    r.setCurrent(14);
    for (int k = 0; k < 40; ++k) r.tick(0.05f, false);
    check(near(r.itemX(13), 1.0f) && r.awayFromCurrent(), "the slideshow moving on leaves a moved strip where it is");
    r.returnToCurrent();
    for (int k = 0; k < 40; ++k) r.tick(0.05f, false);
    check(r.following() && near(r.itemX(14), 0.0f) && !r.awayFromCurrent(), "back to the current one: centred, following");
    r.dragBy(-1000.0f);
    check(near(r.scroll(), r.total() - 0.5f * S), "a drag stops at the folder's end");
    r.dragBy(1000.0f);
    check(near(r.scroll(), 0.5f * S), "and at its start");
    r.setCurrent(10);
    r.returnToCurrent();
    r.tick(1.0f, false, 0.07f, 0.0f);
    check(near(r.itemX(10), 0.0f), "the current one in the middle of the strip");
    // A portrait's width: the same gap to its neighbours, and the centred item stays put.
    const float before = r.itemX(10);
    r.setWidth(9, 0.078f);
    r.setWidth(11, 0.078f);
    check(near(r.itemX(10), before), "a narrower item left / right of the centre does not move the centred one");
    check(near(r.itemLeft(10) - (r.itemLeft(9) + r.itemWidth(9)), G) &&
              near(r.itemLeft(9) - (r.itemLeft(8) + r.itemWidth(8)), G),
          "a portrait has the same gap to its neighbours as any item");
    check(r.itemAtX(r.itemX(9)) == 9 && r.itemAtX(r.itemX(9) + 0.5f * 0.078f + 0.004f) == 9 &&
              r.itemAtX(r.itemX(9) + 0.5f * 0.078f + 0.008f) == 10,
          "the laser picks the item under it (half the gap each side)");
    r.range(0.0f, first, last);
    check(r.itemX(first) - 0.5f * r.itemWidth(first) < -0.5f * S + G + 0.001f &&
              r.itemX(last) + 0.5f * r.itemWidth(last) > 0.5f * S - G - 0.001f,
          "the items handed over reach both edges of the strip (cut there, no gap)");
    r.dragBy(0.09f);
    r.range(0.0f, first, last);
    check(r.itemX(first) - 0.5f * r.itemWidth(first) < -0.5f * S + G + 0.001f,
          "mid-drag, the item coming in at the edge is already handed over");

    FilmstripRow few;
    few.reset(5, S, G, W);
    few.setCurrent(2);
    check(!few.scrollable() && near(few.halfWidth(), 0.5f * (5 * W + 4 * G)) && near(few.itemX(2), 0.0f),
          "fewer items than the strip holds: the whole folder shows, centred");
    few.dragBy(0.3f);
    check(near(few.itemX(2), 0.0f) && !few.awayFromCurrent(), "nothing to scroll then (no button)");
    few.reset(0, S, G, W);
    few.range(0.0f, first, last);
    check(last < first && few.itemAtX(0.0f) == -1 && few.current() == -1, "an empty folder draws nothing");
}

// The frame thread never waits for a picture: asking for a decode returns at once, and the worker does
// the work (this is the rule the Renderer upload path keeps on its side by retiring textures).
static void testDecodeRequestReturns() {
    std::printf("== frame thread never waits for a picture\n");
    if (!haveTool("ffmpeg")) {
        skip("non-blocking decode request (no ffmpeg CLI)");
        return;
    }
    const std::string d = g_dir + "/nonblock";
    fs::create_directories(d);
    if (!run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=4000x3000 -frames:v 1 -q:v 3 big.jpg")) {
        skip("non-blocking decode request (ffmpeg could not write the picture)");
        return;
    }
    PictureDecodeOptions o;
    o.maxDimension = 2560;  // a flat screen's size class
    const auto t0 = std::chrono::steady_clock::now();
    std::shared_ptr<PictureJob> job = startPictureDecode(d + "/big.jpg", o);
    const double requestMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    check(job != nullptr, "startPictureDecode returns a job");
    check(requestMs < 50.0, "it returns at once (the decode runs on its worker): " +
                                std::to_string(static_cast<int>(requestMs + 0.5)) + " ms");
    for (int i = 0; i < 1000 && !job->finished(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(job->finished() && job->ok && !job->result.frames.empty(), "the worker decodes the picture on its own");
    check(job->result.width <= 2560 && job->result.height <= 2560 && job->result.width > 0,
          "decoded within the screen's size class (never the full 4000 px)");
}

static void testThumbnails() {
    std::printf("== picture thumbnails\n");
    const std::string d = g_dir + "/thumb";
    fs::create_directories(d);
    if (!haveTool("ffmpeg")) { skip("thumbnails (no ffmpeg CLI)"); return; }
    writePpm(d + "/q.ppm", 96, 64);
    run("cd " + d + " && ffmpeg -y -v error -i q.ppm -q:v 1 base.jpg");
    const auto jpg = readAll(d + "/base.jpg");
    writeAll(d + "/rot6.jpg", jpegWithExif(jpg, 6));
    writeAll(d + "/rot1.jpg", jpegWithExif(jpg, 1));
    ThumbnailCache cache;
    std::vector<uint8_t> a, b;
    cache.request(d + "/rot1.jpg", true);
    cache.request(d + "/rot6.jpg", true);
    const bool okA = waitThumb(cache, d + "/rot1.jpg", a);
    const bool okB = waitThumb(cache, d + "/rot6.jpg", b);
    check(okA && okB && a.size() == 384u * 216 * 4 && b.size() == a.size(), "thumbnails of two pictures made, 384x216 RGBA");
    ThumbnailCache::MediaMeta m1, m6;
    check(cache.getMeta(d + "/rot1.jpg", m1) && m1.ready && m1.width == 96 && m1.height == 64 && m1.durationSec == 0.0 &&
              m1.stereoHint == 0 && m1.projectionHint == 0,
          "picture meta: 96x64, no duration, mono, flat");
    check(cache.getMeta(d + "/rot6.jpg", m6) && m6.width == 64 && m6.height == 96, "EXIF 6 picture meta is upright: 64x96");
    if (okA && okB) {
        // rot1 (landscape) fills the card: centre column shows the colour boundary; rot6 (portrait, rotated):
        // upright result is "BRYG" quadrants of a 64x96 picture: cover-cropped to 384x216 the middle band remains.
        auto px = [&](const std::vector<uint8_t>& v, int x, int y) { return classify(&v[(static_cast<std::size_t>(y) * 384 + x) * 4]); };
        check(px(a, 96, 54) == 'R' && px(a, 288, 54) == 'G' && px(a, 96, 162) == 'B' && px(a, 288, 162) == 'Y', "landscape thumbnail: quadrants RGBY");
        // portrait 64x96 upright = BRYG: top half B|R, bottom half Y|G. A portrait thumbnail is fitted whole
        // into the card (216 high, 144 wide, centred: x 120..264) on a transparent canvas.
        check(px(b, 156, 54) == 'B' && px(b, 228, 54) == 'R' && px(b, 156, 162) == 'Y' && px(b, 228, 162) == 'G',
              "EXIF 6 thumbnail is upright (BRYG): the card shows the picture the right way up");
        check(b[(static_cast<std::size_t>(108) * 384 + 40) * 4 + 3] == 0 && b[(static_cast<std::size_t>(108) * 384 + 344) * 4 + 3] == 0,
              "a portrait thumbnail is fitted whole: transparent beside the picture, not cropped");
    }
    // a broken picture: no thumbnail, no crash
    writeAll(d + "/broken.jpg", std::vector<uint8_t>(2000, 7));
    cache.request(d + "/broken.jpg", true);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    std::vector<uint8_t> none;
    check(!cache.get(d + "/broken.jpg", none), "a broken picture gets no thumbnail (and nothing crashes)");
}

// ---- folder card mosaics (local) ----------------------------------------------------------------------
static void writeSolidPpm(const std::string& path, int w, int h, int r, int g, int b) {
    std::ofstream f(path, std::ios::binary);
    f << "P6\n" << w << " " << h << "\n255\n";
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const char px[3] = {static_cast<char>(r), static_cast<char>(g), static_cast<char>(b)};
            f.write(px, 3);
        }
    }
}
static long long dirMtimeSec(const std::string& d) {
    std::error_code ec;
    return std::chrono::duration_cast<std::chrono::seconds>(fs::last_write_time(d, ec).time_since_epoch()).count();
}

// ===========================================================================================================
// "Play Folder" on a folder card (docs/PICTURE_VIEWER.md 10.1): the folder's own listing, in the
// browser's order, split into the slideshow's group (pictures and .webm clips) and the playlist's (flat
// videos; a 180 / 360 video plays alone, so it is left out), and a vault folder's decrypted listing.
static FolderMediaEntry fme(const std::string& name, long long size, long long mtime) {
    FolderMediaEntry e;
    e.name = name;
    e.path = "/f/" + name;
    e.size = size;
    e.mtime = mtime;
    return e;
}

static void testFolderPlayGroups() {
    std::printf("== Play Folder on a folder\n");
    std::vector<FolderMediaEntry> entries = {
        fme("b.jpg", 300, 30), fme("a.png", 100, 10), fme("c.gif", 200, 50), fme("clip.webm", 150, 15),
        fme("m.mp4", 900, 60), fme("VR180_tour.mp4", 800, 70), fme("notes.txt", 5, 5), fme("song.mp3", 5, 5),
    };
    auto names = [](const std::vector<std::string>& v) {
        std::string s;
        for (const std::string& p : v) s += fs::path(p).filename().string() + " ";
        return s;
    };
    FolderPlayGroups g = folderPlayGroups(entries, 0, false);
    check(names(g.pictures) == "a.png b.jpg c.gif clip.webm " && names(g.videos) == "VR180_tour.mp4 m.mp4 ",
          "Name A-Z: pictures and .webm clips in the slideshow's group, flat and VR videos in the playlist's "
          "(non-media files left out)");
    check(g.videoVr.size() == 2 && g.videoVr[0] == 1 && g.videoVr[1] == 0 && g.vrCount() == 1 && g.mixedVideos(),
          "each video says whether it is 180 / 360 (by its name)");
    g = folderPlayGroups(entries, 0, true);
    check(names(g.pictures) == "clip.webm c.gif b.jpg a.png " && names(g.videos) == "m.mp4 VR180_tour.mp4 " &&
              g.videoVr[0] == 0 && g.videoVr[1] == 1,
          "Name Z-A: the browser's reversed order (the VR flag goes with its video)");
    g = folderPlayGroups(entries, 1, false);
    check(names(g.pictures) == "c.gif b.jpg clip.webm a.png " && names(g.videos) == "VR180_tour.mp4 m.mp4 ",
          "Newest first: the same order the browser shows the folder in");
    g = folderPlayGroups(entries, 1, true);
    check(names(g.pictures) == "a.png clip.webm b.jpg c.gif ", "Oldest first");
    g = folderPlayGroups(entries, 2, false);
    check(names(g.pictures) == "b.jpg c.gif clip.webm a.png " && names(g.videos) == "m.mp4 VR180_tour.mp4 ",
          "Largest first");
    g = folderPlayGroups(entries, 2, true);
    check(names(g.pictures) == "a.png clip.webm c.gif b.jpg ", "Smallest first");
    g = folderPlayGroups({fme("only.mp4", 10, 1)}, 0, false);
    check(g.pictures.empty() && g.videos.size() == 1, "a folder of videos only: the playlist's group");
    g = folderPlayGroups({}, 0, false);
    check(g.empty(), "nothing playable: neither group (the row says so)");
    check(folderPlayChoice(folderPlayGroups(entries, 0, false)) == FolderPlayChoice::AskBoth,
          "a folder with pictures and videos: Play Folder asks which");
    check(folderPlayChoice(folderPlayGroups({fme("a.jpg", 1, 1), fme("b.webm", 1, 1)}, 0, false)) ==
              FolderPlayChoice::Pictures,
          "pictures / GIFs / clips only: the slideshow");
    check(folderPlayChoice(folderPlayGroups({fme("a.mp4", 1, 1)}, 0, false)) == FolderPlayChoice::Videos,
          "flat videos only: the playlist");
    check(folderPlayChoice(folderPlayGroups({fme("notes.txt", 1, 1), fme("VR180_x.mp4", 1, 1)}, 0, false)) ==
              FolderPlayChoice::Videos,
          "only a text file and a VR video: the VR video's playlist");
    check(folderPlayChoice(folderPlayGroups({fme("notes.txt", 1, 1)}, 0, false)) == FolderPlayChoice::Nothing,
          "nothing playable: the notice");
    const FolderPlayGroups mixed = folderPlayGroups({fme("a.mp4", 1, 1), fme("b_360.mp4", 1, 2), fme("c.mkv", 1, 3)}, 0, false);
    check(folderPlayChoice(mixed) == FolderPlayChoice::AskBoth && folderPlayChoice(mixed, true) == FolderPlayChoice::Videos,
          "flat and VR videos: Play Folder asks which (a movie folder's card, which starts at its movie, does not)");
    auto rowsOf = [](const std::vector<std::string>& r) {
        std::string s;
        for (const std::string& x : r) s += x + "|";
        return s;
    };
    check(rowsOf(folderPlayRows(mixed)) == "Play All Videos|Only Flat Videos|Only VR Videos|Cancel|",
          "flat and VR videos: all of them first, then only the flat or only the VR ones");
    check(rowsOf(folderPlayRows(folderPlayGroups(entries, 0, false))) ==
              "Play Pictures & Clips|Play All Videos|Only Flat Videos|Only VR Videos|Cancel|",
          "with pictures as well: the slideshow's row first");
    check(rowsOf(folderPlayRows(folderPlayGroups({fme("a.jpg", 1, 1), fme("m.mp4", 1, 1)}, 0, false))) ==
              "Play Pictures & Clips|Play Videos|Cancel|",
          "pictures and one kind of video: the two rows as before");
    check(names(folderPlayVideosFor(mixed, -1)) == "a.mp4 b_360.mp4 c.mkv " &&
              names(folderPlayVideosFor(mixed, 0)) == "a.mp4 c.mkv " && names(folderPlayVideosFor(mixed, 1)) == "b_360.mp4 ",
          "the rows' playlists: all, only the flat ones, only the VR ones (in order)");

    // A local folder read from the disk: subfolders, hidden files and non-media files left out.
    const std::string d = g_dir + "/folderplay";
    fs::remove_all(d);
    fs::create_directories(d + "/sub");
    for (const char* n : {"one.png", "two.webm", "movie.mkv", "readme.txt", ".hidden.jpg"})
        std::ofstream(d + "/" + n) << "x";
    std::vector<FolderMediaEntry> scanned;
    std::string err;
    const bool scannedOk = scanLocalFolderMedia(d, scanned, err);
    FolderPlayGroups fromDisk = folderPlayGroups(scanned, 0, false);
    check(scannedOk && names(fromDisk.pictures) == "one.png two.webm " && names(fromDisk.videos) == "movie.mkv ",
          "a local folder from the disk: its pictures / clips and its video (subfolder, hidden and other files left out)");
    check(!scanLocalFolderMedia(d + "/missing", scanned, err) && err.find('/') == std::string::npos,
          "an unreadable folder says so, and the reason names no path");

    // A vault folder: the names are inside the files, so the listing is decrypted (only while unlocked).
    namespace vc = pixelvr::vaultcrypto;
    const std::string v = g_dir + "/folderplay_vault";
    fs::remove_all(v);
    fs::create_directories(v + "/store");
    vc::createKeyFile(v + "/vault.key", "A B X Y A B", err);
    vc::unlockKeyFile(v + "/vault.key", "A B X Y A B", err);
    std::ofstream(v + "/still.png") << "x";
    std::ofstream(v + "/holiday clip.webm") << "y";
    std::string enc1, enc2;
    const bool vok = vc::encryptFile(v + "/still.png", v + "/store", enc1, err) &&
                     vc::encryptFile(v + "/holiday clip.webm", v + "/store", enc2, err);
    scanned.clear();
    const bool vscan = scanLocalFolderMedia(v + "/store", scanned, err);
    std::vector<std::string> shownNames;  // (the decrypted names, not the encrypted files' names)
    for (const FolderMediaEntry& e : scanned) shownNames.push_back(e.name);
    std::sort(shownNames.begin(), shownNames.end());
    FolderPlayGroups vg = folderPlayGroups(scanned, 0, false);
    check(vok && vscan && shownNames == std::vector<std::string>{"holiday clip.webm", "still.png"} &&
              vg.pictures.size() == 2 && vg.videos.empty(),
          "a vault folder: the decrypted names decide (pictures and clips), never the encrypted file names");
    vc::clearKey();
    scanned.clear();
    check(scanLocalFolderMedia(v + "/store", scanned, err) && scanned.empty(),
          "a locked vault folder lists nothing");
}

// ===========================================================================================================
// "Movie folders" (docs/PICTURE_VIEWER.md 10.1): a folder that directly holds exactly one flat video counts
// as that movie in Play Folder's playlists. The rule, the playlist a browsed folder's rows give (the
// browser's order, in all six sort orders), the chosen folder first under a cap / deadline, a cancel, a
// vault subfolder, and the plan Play Folder makes for a folder card and for a video file. A fake lister
// stands in for a share here; tools/nettest runs the same on real ones.
static FolderMediaEntry dirRow(const std::string& path, long long mtime = 0) {
    FolderMediaEntry e;
    e.path = path;
    e.name = fs::path(path).filename().string();
    e.dir = true;
    e.mtime = mtime;
    return e;
}
static FolderMediaEntry fileRow(const std::string& path, long long size = 1, long long mtime = 0) {
    FolderMediaEntry e;
    e.path = path;
    e.name = fs::path(path).filename().string();
    e.size = size;
    e.mtime = mtime;
    return e;
}

// Flat and 180 / 360 videos in one Play Folder playlist: the VR flag of each item through the movie
// folders and the plan, and the card thumbnail's view straight ahead.
static void testVrPlaylists() {
    std::printf("== VR videos in Play Folder\n");
    const std::string R = "/V";
    std::map<std::string, std::vector<FolderMediaEntry>> tree;
    tree[R] = {dirRow(R + "/Tour", 5), fileRow(R + "/a flat.mp4", 10, 1), fileRow(R + "/b VR180.mp4", 20, 2)};
    tree[R + "/Tour"] = {fileRow(R + "/Tour/tour_360.mp4", 30, 3), fileRow(R + "/Tour/tour.srt", 1, 3)};
    const FolderLister lister = [&](const std::string& dir, std::vector<FolderMediaEntry>& out, std::string& err) {
        const auto it = tree.find(dir);
        if (it == tree.end()) {
            err = "no such folder";
            return false;
        }
        out = it->second;
        return true;
    };
    MoviePlaylist mp = resolveMoviePlaylist(tree[R], std::string(), lister, MovieLimits{});
    std::string flags;
    for (const MovieItem& it : mp.items) flags += it.vr ? "V" : "f";
    check(mp.items.size() == 3 && mp.movieFolders == 1 && flags == "VfV",
          "a VR movie folder's movie and a loose VR file carry their VR flag (got " + flags + ")");
    PlayFolderRequest req;
    req.dir = R;
    PlayFolderPlan plan = planPlayFolder(req, lister);
    check(plan.ok && plan.groups.videos.size() == 3 && plan.groups.videoVr.size() == 3 && plan.groups.vrCount() == 2 &&
              plan.groups.videoVr[0] == 1 && folderPlayChoice(plan.groups) == FolderPlayChoice::AskBoth,
          "Play Folder on the folder: its movie folder's VR movie first, its own flat and VR files, and the question");
    PlayFolderRequest onFile;
    onFile.file = R + "/a flat.mp4";
    onFile.haveRows = true;
    onFile.rows = tree[R];
    plan = planPlayFolder(onFile, lister);
    check(plan.ok && plan.groups.videos.size() == 3 && plan.groups.videoVr.size() == 3 && plan.start == onFile.file,
          "Play Folder on a flat file: the VR videos are in its playlist too");
    double w = 0, h = 0;
    check(vrThumbnailCrop(1, w, h) && std::fabs(w - 0.25) < 1e-9 && std::fabs(h - 0.28125) < 1e-9,
          "a 360 video's card: 90 degrees of the eye's 360 wide, a 16:9 card's height");
    check(vrThumbnailCrop(2, w, h) && std::fabs(w - 0.5) < 1e-9 && !vrThumbnailCrop(0, w, h),
          "a 180 video's card: 90 of its 180 degrees; a flat video is not cropped");
}

static void testMovieFolders() {
    std::printf("== movie folders\n");
    auto mk = [](std::initializer_list<const char*> names) {
        std::vector<FolderMediaEntry> v;
        for (const char* n : names) v.push_back(fme(n, 10, 1));
        return v;
    };
    FolderMediaEntry movie;
    check(movieFolderVideo(mk({"Film.mkv", "Film.srt", "Film.nfo", "poster.jpg"}), movie) && movie.name == "Film.mkv",
          "a video with its subtitle, .nfo and a poster is a movie folder");
    std::vector<FolderMediaEntry> withSubs = mk({"Film.mp4", "notes.txt", "theme.mp3"});
    withSubs.push_back(dirRow("/f/Subs"));
    withSubs.push_back(dirRow("/f/Extras"));
    check(movieFolderVideo(withSubs, movie), "subfolders (Subs/, Extras/), text and audio files are ignored");
    check(!movieFolderVideo(mk({"a.mkv", "b.mkv"}), movie), "two videos: an ordinary folder");
    check(!movieFolderVideo(mk({"clip.webm"}), movie) && !movieFolderVideo(mk({"Film.mkv", "clip.webm"}), movie),
          "a .webm (a slideshow clip) makes it an ordinary folder");
    check(movieFolderVideo(mk({"VR180_tour.mp4", "tour.srt"}), movie) && movie.name == "VR180_tour.mp4",
          "a 180 / 360 video alone in its folder: a movie folder too (the playlist switches to immersive for it)");
    check(!movieFolderVideo(mk({"Film.mkv", "x_360.mp4"}), movie), "a flat and a VR video: two videos, an ordinary folder");
    std::vector<FolderMediaEntry> many = mk({"Film.mkv"});
    for (int i = 0; i < 4; ++i) many.push_back(fme("art" + std::to_string(i) + ".jpg", 1, 1));
    check(movieFolderVideo(many, movie), "four pictures of artwork are fine");
    many.push_back(fme("art4.jpg", 1, 1));
    check(!movieFolderVideo(many, movie), "five pictures: a folder of pictures with a video, not a movie folder");
    check(!movieFolderVideo(mk({".hidden.mkv"}), movie) && movieFolderVideo(mk({".hidden.mkv", "Film.mkv"}), movie),
          "a hidden video does not count");
    check(!movieFolderVideo({}, movie) && !movieFolderVideo(mk({"readme.txt", "a.jpg"}), movie),
          "no video: not a movie folder");
    check(folderParentOf("/a/b/") == "/a" && folderParentOf("/x") == "/" &&
              folderParentOf("smb://srv/share/Movies/A") == "smb://srv/share/Movies" &&
              folderParentOf("sftp://h:22/a/b/") == "sftp://h:22/a" && folderParentOf("smb://srv").empty() &&
              joinFolderPath("smb://s/sh/", "x") == "smb://s/sh/x",
          "folderParentOf / joinFolderPath: trailing slashes, URIs, never above a server");

    // The stale-list fix: a step keeps the screen's list; the file Play Folder was chosen on starts its own.
    const std::vector<std::string> oneMovie = {"/d/Film/Film.mkv"};
    check(keepFolderVideoList(oneMovie, "/d/Film/Film.mkv", "") && !keepFolderVideoList(oneMovie, "/d/other.mp4", ""),
          "a bumper / filmstrip / end-of-video step to a video the list holds keeps the list");
    check(!keepFolderVideoList(oneMovie, "/d/Film/Film.mkv", "/d/Film/Film.mkv") &&
              keepFolderVideoList(oneMovie, "/d/Film/Film.mkv", "/d/elsewhere.mp4"),
          "Play Folder chosen on a file the old one-item list holds: that list is not kept (it played just that movie)");

    // --- the fake share --------------------------------------------------------------------------------
    std::map<std::string, std::vector<FolderMediaEntry>> tree;
    std::vector<std::string> asked;
    auto add = [&](const std::string& dir, const std::string& name, long long size, long long mtime, bool isDir = false) {
        FolderMediaEntry e = isDir ? dirRow(dir + "/" + name, mtime) : fileRow(dir + "/" + name, size, mtime);
        tree[dir].push_back(e);
    };
    const std::string R = "smb://srv/sh/Shelf";
    add(R, "A", 0, 300, true);
    add(R, "A 2", 0, 100, true);
    add(R, "Season", 0, 400, true);
    add(R, "Subbed", 0, 200, true);
    add(R, "Pics", 0, 50, true);
    add(R, "Empty", 0, 60, true);
    add(R, "loose.mp4", 600, 20);
    add(R, "aaa.mkv", 700, 10);
    add(R + "/A", "a.mkv", 5000, 11);
    add(R + "/A", "a.srt", 3, 11);
    add(R + "/A", "poster.jpg", 30, 11);
    add(R + "/A 2", "a2.mp4", 9000, 12);
    add(R + "/Season", "e1.mkv", 1, 13);
    add(R + "/Season", "e2.mkv", 1, 13);
    add(R + "/Subbed", "s.mp4", 7000, 14);
    add(R + "/Subbed", "Subs", 0, 14, true);
    add(R + "/Pics", "1.jpg", 1, 1);
    add(R + "/Pics", "2.jpg", 1, 1);
    const FolderLister lister = [&](const std::string& dir, std::vector<FolderMediaEntry>& out, std::string& err) {
        asked.push_back(dir);
        const auto it = tree.find(dir);
        if (it == tree.end()) {
            err = "no such folder";
            return false;
        }
        out = it->second;
        return true;
    };
    auto base = [](const std::vector<std::string>& v) {
        std::string s;
        for (const std::string& p : v) s += p.substr(p.rfind('/') + 1) + " ";
        return s;
    };
    // The browser's rows (as shown in Name order): folders, then the files' rows.
    std::vector<FolderMediaEntry> rows = {dirRow(R + "/A 2", 100),  dirRow(R + "/A", 300),    dirRow(R + "/Empty", 60),
                                          dirRow(R + "/Pics", 50),  dirRow(R + "/Season", 400), dirRow(R + "/Subbed", 200),
                                          fileRow(R + "/aaa.mkv", 700, 10), fileRow(R + "/loose.mp4", 600, 20)};
    MovieLimits lim;
    MoviePlaylist mp = resolveMoviePlaylist(rows, R + "/A", lister, lim);
    std::vector<std::string> paths;
    for (const MovieItem& it : mp.items) paths.push_back(it.path);
    check(base(paths) == "a2.mp4 a.mkv s.mp4 aaa.mkv loose.mp4 " && mp.movieFolders == 3 && mp.dirsLooked == 6 &&
              mp.dirsSkipped == 0 && !mp.cancelled,
          "the browser's rows give the playlist in their order: each movie folder's movie in its folder's slot "
          "(Season's two videos, Pics, Empty left out), then the files");
    check(asked.front() == R + "/A", "the folder Play Folder was chosen on is listed first");
    check(mp.items[1].size == 5000 && mp.items[1].mtime == 11 && mp.items[1].dir == R + "/A" && mp.items[1].dirMtime == 300 &&
              mp.items[3].dir.empty() && mp.items[3].size == 700,
          "each item keeps the listing's size / date (a share's filmstrip key) and the folder it came from");

    // Cap, deadline, cancel: the chosen folder is always looked into, what was found is kept.
    asked.clear();
    lim.maxDirs = 2;
    mp = resolveMoviePlaylist(rows, R + "/Subbed", lister, lim);
    paths.clear();
    for (const MovieItem& it : mp.items) paths.push_back(it.path);
    check(mp.dirsLooked == 2 && mp.dirsSkipped == 4 && base(paths) == "a2.mp4 s.mp4 aaa.mkv loose.mp4 " &&
              asked.front() == R + "/Subbed",
          "a cap of 2 folders: the chosen one first, then the first in the shown order; the rest left out, "
          "partial result kept");
    asked.clear();
    lim = MovieLimits{};
    lim.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    mp = resolveMoviePlaylist(rows, R + "/A", lister, lim);
    check(mp.dirsLooked == 1 && mp.dirsSkipped == 5 && mp.movieFolders == 1 && mp.items.size() == 3,
          "a deadline already passed: only the chosen folder is looked into, the files stay");
    asked.clear();
    int calls = 0;
    const FolderLister cancelling = [&](const std::string& d, std::vector<FolderMediaEntry>& o, std::string& e) {
        ++calls;
        return lister(d, o, e);
    };
    mp = resolveMoviePlaylist(rows, std::string(), cancelling, MovieLimits{}, [&] { return calls >= 2; });
    check(mp.cancelled && calls == 2, "a cancel stops between folders (no further listing is asked)");

    // --- the plan for a folder card -------------------------------------------------------------------
    PlayFolderRequest req;
    req.dir = R + "/A";
    req.haveRows = true;
    req.rows = rows;
    PlayFolderPlan plan = planPlayFolder(req, lister);
    check(plan.ok && base(plan.groups.videos) == "a2.mp4 a.mkv s.mp4 aaa.mkv loose.mp4 " && plan.start == R + "/A/a.mkv" &&
              plan.groups.pictures.empty() && plan.movieFolders == 3,
          "Play Folder on a movie folder's card: the playlist of the folder it lies in, starting with its movie");
    bool keyOk = false;
    for (const FolderMediaEntry& k : plan.keys) keyOk = keyOk || (k.path == R + "/Subbed/s.mp4" && k.size == 7000 && k.mtime == 14);
    check(keyOk, "the plan carries the listing keys of the movies inside subfolders (the share's filmstrip)");
    asked.clear();
    req.dir = R + "/A";
    plan = planPlayFolder(req, lister);
    int ownListings = 0;
    for (const std::string& a : asked) ownListings += (a == R + "/A") ? 1 : 0;
    check(ownListings == 1, "the chosen folder is listed once (the plan keeps it)");

    // Not a movie folder: the folder's own groups as before, plus its movie folders' movies first.
    tree[R].push_back(fileRow(R + "/pic.jpg", 10, 5));
    req = PlayFolderRequest{};
    req.dir = R;
    plan = planPlayFolder(req, lister);
    check(plan.ok && base(plan.groups.pictures) == "pic.jpg " &&
              base(plan.groups.videos) == "a2.mp4 a.mkv s.mp4 aaa.mkv loose.mp4 " &&
              plan.start.empty() && folderPlayChoice(plan.groups) == FolderPlayChoice::AskBoth,
          "Play Folder on a parent folder: its movie folders' movies and its files in the playlist; pictures as "
          "before; pictures and videos still ask which");
    tree[R].pop_back();

    // The six sort orders, no rows (the browser is not showing that folder): names, dates and sizes.
    // (A share's folder cards have no size in the browser, so Largest keeps their name order there and
    // only the files go by size; on the disk a folder card's size is its largest file's.)
    struct Order { int mode; bool rev; const char* want; const char* wantShare; };
    const Order orders[] = {
        {0, false, "a2.mp4 a.mkv s.mp4 aaa.mkv loose.mp4 ", "a2.mp4 a.mkv s.mp4 aaa.mkv loose.mp4 "},  // "A 2/" < "A/" < "Subbed/"; files A-Z
        {0, true, "s.mp4 a.mkv a2.mp4 loose.mp4 aaa.mkv ", "s.mp4 a.mkv a2.mp4 loose.mp4 aaa.mkv "},
        {1, false, "a.mkv s.mp4 a2.mp4 loose.mp4 aaa.mkv ", "a.mkv s.mp4 a2.mp4 loose.mp4 aaa.mkv "},   // folders by their date, newest first; files too
        {1, true, "a2.mp4 s.mp4 a.mkv aaa.mkv loose.mp4 ", "a2.mp4 s.mp4 a.mkv aaa.mkv loose.mp4 "},
        {2, false, "a2.mp4 s.mp4 a.mkv aaa.mkv loose.mp4 ", "a2.mp4 a.mkv s.mp4 aaa.mkv loose.mp4 "},   // by size, largest first
        {2, true, "a.mkv s.mp4 a2.mp4 loose.mp4 aaa.mkv ", "a2.mp4 a.mkv s.mp4 loose.mp4 aaa.mkv "},
    };
    for (const Order& o : orders) {
        req = PlayFolderRequest{};
        req.dir = R + "/A";
        req.sortMode = o.mode;
        req.sortRev = o.rev;
        plan = planPlayFolder(req, lister);
        check(plan.ok && base(plan.groups.videos) == o.wantShare && plan.start == R + "/A/a.mkv",
              std::string("a movie folder on a share listed without the browser's rows: ") +
                  (o.mode == 0 ? "Name" : o.mode == 1 ? "Newest" : "Largest") + (o.rev ? " reversed" : "") +
                  " order like the browser's (got: " + base(plan.groups.videos) + ")");
    }

    // A cap leaves out the folders the browser would show last: the parent card looks into folders in the
    // browser's order (Newest here: Season, A, ... not the alphabet's A, A 2, ...).
    {
        req = PlayFolderRequest{};
        req.dir = R;
        req.sortMode = 1;
        req.limits.maxDirs = 2;
        asked.clear();
        plan = planPlayFolder(req, lister);
        check(plan.ok && asked.size() == 3 && asked[1] == R + "/Season" && asked[2] == R + "/A" && plan.movieFolders == 1,
              "a cap on a parent card: the folders looked into are the first in the browser's order (Newest), "
              "not the first by name");
        req.sortMode = 0;
        req.sortRev = true;
        asked.clear();
        plan = planPlayFolder(req, lister);
        check(plan.ok && asked.size() == 3 && asked[1] == R + "/Subbed" && asked[2] == R + "/Season",
              "... and Name reversed starts from the other end");
    }

    // --- Play Folder on a video file -------------------------------------------------------------------
    req = PlayFolderRequest{};
    req.file = R + "/loose.mp4";
    req.haveRows = true;
    req.rows = rows;
    req.rows.push_back(fileRow(R + "/notes.txt"));  // (only videos join)
    plan = planPlayFolder(req, lister);
    check(plan.ok && base(plan.groups.videos) == "a2.mp4 a.mkv s.mp4 aaa.mkv loose.mp4 " && plan.start == R + "/loose.mp4",
          "Play Folder on a movie file: the folder's playlist with its movie folders' movies, starting at that file");
    req.haveRows = false;
    check(!planPlayFolder(req, lister).ok, "a file without the browser's rows has no plan (the caller keeps its old path)");

    // A folder that cannot be listed.
    req = PlayFolderRequest{};
    req.dir = R + "/missing";
    check(!planPlayFolder(req, lister).ok, "an unreadable folder card: no plan, the notice says so");

    // --- the disk, and a vault subfolder -----------------------------------------------------------------
    const std::string d = g_dir + "/movieshelf";
    fs::remove_all(d);
    auto put = [&](const std::string& rel, std::size_t size) {
        fs::create_directories(fs::path(d + "/" + rel).parent_path());
        std::ofstream(d + "/" + rel) << std::string(size, 'x');
    };
    put("A/a.mkv", 5000);
    put("A/a.srt", 3);
    put("A/poster.jpg", 30);
    put("A 2/a2.mp4", 9000);
    put("Season/e1.mkv", 1);
    put("Season/e2.mkv", 1);
    put("Subbed/s.mp4", 7000);
    put("Subbed/Subs/s.srt", 3);
    put("Pics/1.jpg", 1);
    fs::create_directories(d + "/Empty");
    put("loose.mp4", 600);
    put("aaa.mkv", 700);
    put("pic.jpg", 10);
    const auto setTime = [&](const std::string& rel, long long secs) {
        std::error_code ec;
        fs::last_write_time(d + "/" + rel, fs::file_time_type(std::chrono::seconds(secs)), ec);
    };
    setTime("A/a.mkv", 11);
    setTime("A 2/a2.mp4", 12);
    setTime("Subbed/s.mp4", 14);
    setTime("loose.mp4", 20);
    setTime("aaa.mkv", 10);
    setTime("A", 300);
    setTime("A 2", 100);
    setTime("Subbed", 200);
    std::vector<FolderMediaEntry> scanned;
    std::string err;
    check(scanLocalFolderMedia(d, scanned, err) &&
              std::none_of(scanned.begin(), scanned.end(), [](const FolderMediaEntry& e) { return e.dir; }),
          "scanLocalFolderMedia without subfolders still leaves them out");
    scanned.clear();
    int nd = 0;
    bool plainNames = true;
    check(scanLocalFolderMedia(d, scanned, err, true), "scanLocalFolderMedia with subfolders reads the folder");
    for (const FolderMediaEntry& e : scanned) {
        nd += e.dir ? 1 : 0;
        plainNames = plainNames && (!e.dir || e.name == fs::path(e.path).filename().string());
    }
    check(nd == 6 && plainNames, "... and lists the 6 subfolders with their plain names");
    const FolderLister disk = [&](const std::string& dir, std::vector<FolderMediaEntry>& out, std::string& e) {
        return scanLocalFolderMedia(dir, out, e, true);
    };
    for (const Order& o : orders) {
        req = PlayFolderRequest{};
        req.dir = d + "/A";
        req.sortMode = o.mode;
        req.sortRev = o.rev;
        req.limits.maxDirs = 2000;
        plan = planPlayFolder(req, disk);
        check(plan.ok && base(plan.groups.videos) == o.want,
              std::string("a movie folder on the disk, no rows: ") + (o.mode == 0 ? "Name" : o.mode == 1 ? "Newest" : "Largest") +
                  (o.rev ? " reversed" : "") + " (got: " + base(plan.groups.videos) + ")");
    }
    req = PlayFolderRequest{};
    req.dir = d;
    plan = planPlayFolder(req, disk);
    check(plan.ok && base(plan.groups.pictures) == "pic.jpg " &&
              base(plan.groups.videos) == "a2.mp4 a.mkv s.mp4 aaa.mkv loose.mp4 " && plan.movieFolders == 3,
          "the disk's parent folder card: pictures as before, the three movie folders' movies, then its files");

    // A vault subfolder: the folder's name is plain, the movie inside is found by its decrypted name, and only
    // while the vault is unlocked.
    namespace vc = pixelvr::vaultcrypto;
    const std::string v = g_dir + "/movieshelf_vault";
    fs::remove_all(v);
    fs::create_directories(v + "/store/Film One");
    vc::createKeyFile(v + "/vault.key", "A B X Y A B", err);
    vc::unlockKeyFile(v + "/vault.key", "A B X Y A B", err);
    std::ofstream(v + "/Film One.mkv") << "movie";
    std::ofstream(v + "/cover.jpg") << "art";
    std::string e1, e2;
    const bool vok = vc::encryptFile(v + "/Film One.mkv", v + "/store/Film One", e1, err) &&
                     vc::encryptFile(v + "/cover.jpg", v + "/store/Film One", e2, err);
    req = PlayFolderRequest{};
    req.dir = v + "/store/Film One";
    plan = planPlayFolder(req, disk);
    check(vok && plan.ok && plan.groups.videos.size() == 1 && plan.start == plan.groups.videos.front() &&
              plan.start.find("Film One.mkv") == std::string::npos,
          "a vault subfolder (unlocked): the movie is found by its decrypted name; its path is the encrypted file's");
    vc::clearKey();
    plan = planPlayFolder(req, disk);
    check(plan.ok && plan.groups.videos.empty() && plan.groups.pictures.empty(),
          "the same vault subfolder locked: nothing found (no names, no movie)");
#ifdef PIXELVR_HAVE_MEDIA
    {
        // The App's own lister (not the bare disk scan): a private folder is refused while locked, so there is
        // no plan at all; a vault-named folder here stands for any private path.
        const std::string priv = g_dir + "/movieshelf_private.pvrv";
        fs::remove_all(priv);
        fs::create_directories(priv);
        std::ofstream(priv + "/Film.mkv") << "movie";
        RemoteFolderLister remote;
        const FolderLister real = makeFolderLister(remote);
        std::vector<FolderMediaEntry> listed;
        std::string lerr;
        check(!VaultManager::instance().isUnlocked() && VaultManager::isPrivatePath(priv) && !real(priv, listed, lerr) &&
                  lerr == "locked" && listed.empty(),
              "the App's lister refuses a private folder while the vault is locked");
        req = PlayFolderRequest{};
        req.dir = priv;
        check(!planPlayFolder(req, real).ok, "so Play Folder on a private folder has no plan while locked");
        // A cancel (the vault locking, a newer Play Folder) and the hard stop end a local listing too.
        listed.clear();
        check(!scanLocalFolderMedia(d, listed, lerr, true, [] { return true; }) && lerr == "cancelled" && listed.empty(),
              "a cancel stops a local listing (nothing listed)");
        const FolderLister stopped = makeFolderLister(remote, {}, std::chrono::steady_clock::now() - std::chrono::seconds(1));
        check(!stopped(d, listed, lerr) && lerr == "cancelled" && listed.empty(),
              "a listing still running past the hard stop is ended");
        const FolderLister notYet = makeFolderLister(remote, {}, std::chrono::steady_clock::now() + std::chrono::seconds(60));
        check(notYet(d, listed, lerr) && !listed.empty(), "... but not before it");
        // The browser's rows, copied by the one function the App and the net tests share.
        struct Row { std::string label, path; bool isDir, isBack, isNetwork; long long size, mtime; };
        std::vector<Row> shown = {{"..", d + "/..", true, true, false, 0, 0},
                                  {"A/", d + "/A", true, false, false, 0, 300},
                                  {"loose.mp4", d + "/loose.mp4", false, false, false, 600, 20},
                                  {"Network (SMB)", "", true, false, true, 0, 0},
                                  {"elsewhere.mp4", "/other/elsewhere.mp4", false, false, false, 5, 5}};
        std::vector<FolderMediaEntry> copied;
        check(copyBrowsedFolderRows(d + "/", d, shown, copied) && copied.size() == 2 && copied[0].name == "A" &&
                  copied[0].dir && copied[0].mtime == 300 && copied[1].name == "loose.mp4" && copied[1].size == 600,
              "the browser's rows are copied: no back / network rows, none from another folder, folder names without '/'");
        check(!copyBrowsedFolderRows(d + "/A", d, shown, copied) && copied.empty(),
              "a browser showing another folder gives no rows");
    }
#endif
}

static void testFolderMosaic() {
    std::printf("== folder mosaics\n");
    const std::string root = g_dir + "/mosaic";
    fs::remove_all(root);
    fs::create_directories(root);
    if (!haveTool("ffmpeg")) { skip("folder mosaics (no ffmpeg CLI)"); return; }
    struct Col { int r, g, b; };
    const Col colours[9] = {{230, 20, 20}, {20, 210, 20}, {20, 20, 230}, {240, 230, 20}, {230, 20, 230},
                            {20, 220, 220}, {245, 245, 245}, {245, 140, 20}, {140, 20, 200}};
    auto addPicture = [&](const std::string& dir, const std::string& base, const Col& c) {
        const std::string ppm = dir + "/" + base + ".ppm";
        writeSolidPpm(ppm, 32, 24, c.r, c.g, c.b);
        run("ffmpeg -y -v error -i " + ppm + " " + dir + "/" + base + ".png");
        fs::remove(ppm);
    };
    auto addVideo = [&](const std::string& dir, const std::string& base, const Col& c) {
        char col[32];
        std::snprintf(col, sizeof(col), "0x%02X%02X%02X", c.r, c.g, c.b);
        run("ffmpeg -y -v error -f lavfi -i color=c=" + std::string(col) +
            ":size=320x240:duration=1:rate=10 -c:v libx264 -preset ultrafast -pix_fmt yuv420p " + dir + "/" + base +
            ".mp4");
    };
    // One folder per member count; every third member is a video (pictures and videos mixed).
    struct Case {
        std::string dir;
        std::vector<std::string> members;
        std::vector<Col> cols;  // one per member, in the order given to the cache
    };
    std::vector<Case> cases;
    for (int n : {1, 2, 3, 4, 9}) {
        Case cs;
        cs.dir = root + "/n" + std::to_string(n);
        fs::create_directories(cs.dir);
        for (int i = 0; i < n; ++i) {
            char name[32];
            std::snprintf(name, sizeof(name), "%02d_%s", i, (i % 3 == 2) ? "clip" : "pic");
            if (i % 3 == 2) addVideo(cs.dir, name, colours[i]);
            else addPicture(cs.dir, name, colours[i]);
            cs.members.push_back(cs.dir + "/" + name + ((i % 3 == 2) ? ".mp4" : ".png"));
            cs.cols.push_back(colours[i]);
        }
        cases.push_back(std::move(cs));
    }
    auto pixel = [](const std::vector<uint8_t>& v, int x, int y) {
        const std::size_t i = (static_cast<std::size_t>(y) * ThumbnailCache::kWidth + x) * 4;
        return Col{v[i], v[i + 1], v[i + 2]};
    };
    auto near = [](const Col& a, const Col& b, int tol) {
        return std::abs(a.r - b.r) <= tol && std::abs(a.g - b.g) <= tol && std::abs(a.b - b.b) <= tol;
    };
    ThumbnailCache cache;
    bool allGood = true;
    for (Case& cs : cases) {
        const long long mtime = dirMtimeSec(cs.dir);
        std::vector<uint8_t> pic;
        bool ready = false;
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 30.0) {
            cache.requestLocalFolder(cs.dir, cs.members, mtime, true);
            if (!cache.get(cs.dir, pic)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            // Every member's cell must hold its picture (a video's YUV colour may be a little off).
            bool full = true;
            for (std::size_t i = 0; i < cs.members.size(); ++i) {
                int x = 0, y = 0, w = 0, h = 0;
                ThumbnailCache::mosaicCell(static_cast<int>(cs.members.size()), static_cast<int>(i), x, y, w, h);
                full = full && near(pixel(pic, x + w / 2, y + h / 2), cs.cols[i], 60);
            }
            ready = true;
            if (full) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const int n = static_cast<int>(cs.members.size());
        check(ready && pic.size() == static_cast<std::size_t>(ThumbnailCache::kWidth) * ThumbnailCache::kHeight * 4,
              "folder of " + std::to_string(n) + ": a 384x216 mosaic");
        bool caseOk = true;
        std::string shown;
        for (int i = 0; i < n; ++i) {
            int x = 0, y = 0, w = 0, h = 0;
            ThumbnailCache::mosaicCell(n, i, x, y, w, h);
            const Col got = pic.empty() ? Col{} : pixel(pic, x + w / 2, y + h / 2);
            const bool ok = near(got, cs.cols[i], 60);
            caseOk = caseOk && ok;
            if (!ok) shown += " cell " + std::to_string(i) + "=" + std::to_string(got.r) + "," + std::to_string(got.g) + "," +
                              std::to_string(got.b);
        }
        allGood = allGood && caseOk;
        check(caseOk, "folder of " + std::to_string(n) + ": each member's picture in its own cell (mixed pictures / videos)" + shown);
        if (n == 3) {
            // (A 2x2 layout: the fourth cell is empty and keeps the gap colour.)
            int x = 0, y = 0, w = 0, h = 0;
            ThumbnailCache::mosaicCell(3, 3, x, y, w, h);
            const Col gap = pic.empty() ? Col{} : pixel(pic, x + w / 2, y + h / 2);
            check(near(gap, Col{20, 22, 28}, 2), "folder of 3: the unused cell is the empty background");
        }
    }
    // From the disk after a restart: the same picture, the members are not read again.
    if (!cases.empty()) {
        const Case& cs = cases.back();
        std::vector<uint8_t> before;
        ThumbnailCache again;
        const bool had = cache.get(cs.dir, before);
        std::vector<uint8_t> after;
        bool ok = false;
        for (int i = 0; i < 500 && !ok; ++i) {
            again.requestLocalFolder(cs.dir, cs.members, dirMtimeSec(cs.dir), true);
            ok = again.get(cs.dir, after);
            if (!ok) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(had && ok && before == after, "a folder mosaic is kept on the disk: after a restart the same picture");
    }
    // A member whose thumbnail arrives later fills its cell (and changes the picture).
    {
        const std::string dir = root + "/late";
        fs::create_directories(dir);
        addPicture(dir, "01_first", colours[0]);
        addPicture(dir, "02_second", colours[1]);
        std::vector<std::string> members = {dir + "/01_first.png", dir + "/02_second.png", dir + "/03_later.png"};
        const long long mtime0 = dirMtimeSec(dir);
        std::vector<uint8_t> pic;
        int x = 0, y = 0, w = 0, h = 0;
        ThumbnailCache::mosaicCell(3, 2, x, y, w, h);
        bool first = false;
        uint64_t version1 = 0;
        for (int i = 0; i < 500 && !first; ++i) {
            cache.requestLocalFolder(dir, members, mtime0, true);
            if (cache.get(dir, pic, &version1)) first = near(pixel(pic, x + w / 2, y + h / 2), Col{20, 22, 28}, 2);
            if (!first) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        addPicture(dir, "03_later", colours[2]);  // arrives after the first composition
        const long long mtime1 = dirMtimeSec(dir);
        bool updated = false;
        uint64_t version2 = 0;
        std::vector<uint8_t> pic2;
        for (int i = 0; i < 500 && !updated; ++i) {
            cache.requestLocalFolder(dir, members, mtime1, true);
            if (cache.get(dir, pic2, &version2)) updated = near(pixel(pic2, x + w / 2, y + h / 2), colours[2], 60);
            if (!updated) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(first && updated && pic != pic2, "a member made later updates the folder's mosaic");
        // The renderer only uploads a card whose picture changed when get() says so: a recomposed
        // mosaic must have a newer version, or the card would keep the old picture.
        check(version1 != 0 && version2 != version1,
              "a recomposed mosaic has a new version (a visible card uploads it again)");
    }
    // The folder's media are deleted: the cached mosaic must go (not keep showing the old pictures).
    {
        const std::string dir = root + "/emptied";
        fs::create_directories(dir);
        addPicture(dir, "01_a", colours[0]);
        addPicture(dir, "02_b", colours[1]);
        std::vector<std::string> members = {dir + "/01_a.png", dir + "/02_b.png"};
        const long long mtime0 = dirMtimeSec(dir);
        std::vector<uint8_t> pic;
        bool shown = false;
        for (int i = 0; i < 500 && !shown; ++i) {
            cache.requestLocalFolder(dir, members, mtime0, true);
            shown = cache.get(dir, pic);
            if (!shown) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        fs::remove(dir + "/01_a.png");
        fs::remove(dir + "/02_b.png");
        // (The browser lists it with no members now; the date may not have changed within the second.)
        const long long mtime1 = dirMtimeSec(dir);
        bool gone = false;
        for (int i = 0; i < 500 && !gone; ++i) {
            cache.requestLocalFolder(dir, {}, mtime1, true);
            gone = !cache.get(dir, pic);
            if (!gone) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        // And it stays gone: the old members' pictures are still in memory, but they are no longer
        // this folder's roster (a stale one must not be composed again).
        for (int i = 0; i < 50 && gone; ++i) {
            cache.requestLocalFolder(dir, {}, mtime1, true);
            gone = !cache.get(dir, pic);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(shown && gone, "a folder whose media all go away stops showing its old mosaic");
    }
    // A mosaic that leaves the memory (the cache cap) is made again from the disk when the card is asked
    // for, instead of staying empty for the rest of the session.
    if (!cases.empty()) {
        const Case& cs = cases.back();
        std::vector<uint8_t> before, after;
        const bool had = cache.get(cs.dir, before);
        cache.evictForTest(cs.dir);
        bool back = false;
        for (int i = 0; i < 500 && !back; ++i) {
            cache.requestLocalFolder(cs.dir, cs.members, dirMtimeSec(cs.dir), true);
            back = cache.get(cs.dir, after);
            if (!back) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(had && back && before == after,
              "a folder mosaic evicted from memory is made again from the disk");
    }
}

static void testVault() {
    std::printf("== vault pictures\n");
    namespace vc = pixelvr::vaultcrypto;
    const std::string d = g_dir + "/vault";
    fs::remove_all(d);
    fs::create_directories(d + "/store");
    if (!haveTool("ffmpeg")) { skip("vault (no ffmpeg CLI)"); return; }
    writePpm(d + "/q.ppm", 64, 48);
    run("cd " + d + " && ffmpeg -y -v error -i q.ppm -q:v 1 secret_holiday.jpg");
    writeAll(d + "/secret_holiday.jpg", jpegWithExif(readAll(d + "/secret_holiday.jpg"), 6));
    std::string err, enc;
    vc::createKeyFile(d + "/vault.key", "A B X Y A B", err);
    vc::unlockKeyFile(d + "/vault.key", "A B X Y A B", err);
    check(vc::encryptFile(d + "/secret_holiday.jpg", d + "/store", enc, err), "picture encrypted into the vault");
    DecodedPicture p;
    check(decodeFile(enc, p) && p.width == 48 && p.height == 64 && quadrants(p.frames[0], p.width, p.height) == kUpright[6],
          "vault picture decodes (EXIF 6 upright) through the decrypting reader");
    ThumbnailCache cache;
    cache.request(enc, true);
    std::vector<uint8_t> t;
    check(waitThumb(cache, enc, t) && t.size() == 384u * 216 * 4, "vault picture thumbnail made");
    // locked: nothing decodes
    vc::clearKey();
    DecodedPicture locked;
    check(!decodeFile(enc, locked), "locked vault: the picture does not load");
    check(locked.error.find("secret") == std::string::npos, "the error text carries no name");
}

// --decode <out dir> <files...>: each file through the decoder as a picture screen (2560) and a card
// thumbnail (320 x 180) would ask, with a PPM of each result to look at. Real-world files the generated
// test set cannot make (a phone's HEIC, say). Exit 1 if any file fails.
static void writePpm(const std::string& path, const std::vector<uint8_t>& rgba, int w, int h) {
    std::ofstream f(path, std::ios::binary);
    f << "P6\n" << w << " " << h << "\n255\n";
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) f.write(reinterpret_cast<const char*>(&rgba[i]), 3);
}

static int decodeFiles(int argc, char** argv) {
    const std::string out = argv[2];
    fs::create_directories(out);
    int failed = 0;
    for (int i = 3; i < argc; ++i) {
        const std::string path = argv[i];
        const std::string stem = fs::path(path).stem().string();
        for (int pass = 0; pass < 2; ++pass) {
            PictureDecodeOptions o;
            o.nameHint = fs::path(path).filename().string();
            if (pass == 0) {
                o.maxDimension = 2560;
            } else {
                o.firstFrameOnly = true;
                o.thumbWidth = 320;
                o.thumbHeight = 180;
            }
            DecodedPicture d;
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = decodePicture(path, o, d);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (!ok || d.frames.empty()) {
                std::printf("FAIL  %s (%s): %s\n", stem.c_str(), pass == 0 ? "screen" : "thumb", d.error.c_str());
                ++failed;
                continue;
            }
            std::printf("OK    %-34s %-6s source %dx%d exif %d -> %dx%d, %.0f ms\n", stem.c_str(),
                        pass == 0 ? "screen" : "thumb", d.sourceWidth, d.sourceHeight, d.exifOrientation, d.width,
                        d.height, ms);
            writePpm(out + "/" + stem + (pass == 0 ? ".ppm" : ".thumb.ppm"), d.frames[0].rgba, d.width, d.height);
        }
    }
    return failed == 0 ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc >= 4 && std::string(argv[1]) == "--decode") return decodeFiles(argc, argv);
    if (argc < 2) {
        std::printf("usage: picture_test <scratch dir> | picture_test --decode <out dir> <files...>\n");
        return 2;
    }
    g_dir = argv[1];
    fs::create_directories(g_dir);
    testMediaFiles();
    testOrientationMath();
    testHeaderParser();
    testNameRules();
    testFormats();
    testOrientationFiles();
    testGif();
    testSizeLimits();
    testProjectionOfFiles();
    testSlideshow();
    testSlideshowProgress();
    testSlideshowClips();
    testWebClips();
    testClipEngines();
    testRealClipEngines();
    testStallWatchdog();
    testFilmstripAndSteps();
    testFolderList();
    testDecodeRequestReturns();
    testThumbnails();
    testFolderPlayGroups();
    testMovieFolders();
    testVrPlaylists();
    testFolderMosaic();
    testVault();
    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return failures == 0 ? 0 : 1;
}
