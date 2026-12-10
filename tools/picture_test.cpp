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

#include "app/filmstrip.hpp"
#include "app/folder_media.hpp"
#include "app/picture_job.hpp"
#include "app/slideshow.hpp"
#include "app/vault_crypto.hpp"
#include "media/media_engine.hpp"
#include "media/picture_decoder.hpp"
#include "ui/thumbnail_cache.hpp"
#include "util/media_files.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
        // portrait 64x96 upright = BRYG: top half B|R, bottom half Y|G; the card crops the middle 216/ (384*96/64=576) of it:
        // the centre rows around y=108 sit exactly on the B/R-Y/G boundary, so sample slightly above and below
        check(px(b, 96, 60) == 'B' && px(b, 288, 60) == 'R' && px(b, 96, 156) == 'Y' && px(b, 288, 156) == 'G',
              "EXIF 6 thumbnail is upright (BRYG): the card shows the picture the right way up");
    }
    // a broken picture: no thumbnail, no crash
    writeAll(d + "/broken.jpg", std::vector<uint8_t>(2000, 7));
    cache.request(d + "/broken.jpg", true);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    std::vector<uint8_t> none;
    check(!cache.get(d + "/broken.jpg", none), "a broken picture gets no thumbnail (and nothing crashes)");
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

// Play Folder's video lists (a flat playlist skips VR videos), the folder listing on a worker thread,
// and the step queue's semantics (a burst of presses is one folder move that always lands where the
// presses add up to; nothing is dropped while a decode runs).
static void testPlayFolderAndQueue() {
    std::printf("== play folder and the step queue\n");
    check(!isVrVideoName("holiday.mp4"), "a plain video is flat");
    check(isVrVideoName("clip_vr180.mp4") && isVrVideoName("beach_360_sbs.mp4") && isVrVideoName("vr360.mp4"),
          "VR 180 / 360 videos are recognised by their names");
    check(!isVrVideoName("IMG_3600.mp4") && !isVrVideoName("party_1980.mp4"),
          "a resolution-like number in a name is not a VR token");
    std::vector<std::string> list = {"/v/a.mp4", "/v/vr180_b.mp4", "/v/c.mkv", "/v/x_360.mp4", "/v/d.webm"};
    const std::vector<std::string> flat = flatVideoPlaylist(list);
    check(flat == std::vector<std::string>{"/v/a.mp4", "/v/c.mkv", "/v/d.webm"},
          "a flat Play Folder playlist keeps the order and leaves the VR videos out");

    // The folder listing runs on a worker thread and returns at once (the frame thread never scans).
    const std::string d = g_dir + "/playfolder";
    fs::remove_all(d);
    fs::create_directories(d);
    for (int i = 0; i < 40; ++i) {
        std::ofstream(d + "/p" + std::to_string(i) + ".jpg") << "x";
        std::ofstream(d + "/v" + std::to_string(i) + ".mp4") << "x";
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::shared_ptr<FolderMediaJob> job =
        startFolderMediaScan(d + "/p7.jpg", FolderMediaKind::PicturesAndClips, 0, false, {}, d);
    const double startMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    check(startMs < 25.0, "startFolderMediaScan returns at once (it does not list on the caller's thread)");
    for (int i = 0; i < 500 && !job->finished(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    check(job->finished() && job->paths.size() == 40, "the worker listed the folder's pictures and clips");
    check(job->paths[0] == d + "/p0.jpg" &&
              std::find(job->paths.begin(), job->paths.end(), d + "/p39.jpg") != job->paths.end(),
          "the worker's listing is the folder's pictures (in the browser's order)");
    // The worker reads the snapshot of the browser's listing it was given (the frame thread's view of
    // the folder), not the disk: the snapshot's order and its other folders win.
    std::vector<Browser::Entry> snap = {entry(d + "/v3.mp4", "v3.mp4"), entry(d + "/p2.jpg", "p2.jpg"),
                                        entry(d + "/v1.mp4", "v1.mp4"), entry(d + "/p1.jpg", "p1.jpg")};
    std::shared_ptr<FolderMediaJob> snapJob =
        startFolderMediaScan(d + "/p1.jpg", FolderMediaKind::PicturesAndClips, 0, false, snap, d);
    for (int i = 0; i < 500 && !snapJob->finished(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    check(snapJob->finished() && snapJob->paths.size() == 2 && snapJob->paths[0] == d + "/p2.jpg" &&
              snapJob->paths[1] == d + "/p1.jpg",
          "the worker uses the browser listing snapshot it was handed (order kept, files not in it left out)");
    std::shared_ptr<FolderMediaJob> vidsJob =
        startFolderMediaScan(d + "/v1.mp4", FolderMediaKind::Videos, 0, false, snap, d);
    for (int i = 0; i < 500 && !vidsJob->finished(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    check(vidsJob->finished() && vidsJob->paths.size() == 2 && vidsJob->paths[0] == d + "/v3.mp4",
          "the Videos kind from the same snapshot is the video group in its order (a Play Folder list)");

    // A burst of steps: the index moves by the presses, whatever the decode is doing, and a picture
    // requested by a click is the one that ends up current.
    SlideshowController s;
    std::vector<std::string> paths;
    for (int i = 0; i < 600; ++i) paths.push_back("/pics/" + std::to_string(i) + ".jpg");
    s.setFolder(paths, 0, false);
    int applied = 0;
    for (int i = 0; i < 3; ++i) applied = s.step(1);
    check(applied == 3 && s.index() == 3, "three forward presses move the folder index three ahead");
    check(s.step(-4) == 599 && s.index() == 599, "steps wrap around the folder (3 - 4 = 599 of 600)");
    check(s.jumpTo(42) && s.index() == 42, "a filmstrip click jumps to its item");
    // The folder list arriving after the picture started does not restart the slide or lose the index.
    SlideshowController r;
    r.setFolder({"/pics/0.jpg"}, 0, true);
    r.onSlideLoaded({100});
    r.relist(paths, 0);
    check(r.count() == 600 && r.index() == 0 && r.playing() && r.frameCount() == 1,
          "relist keeps the slide on show (its frame timing and play state) and adds the folder around it");
    r.step(1);
    check(r.index() == 1 && r.count() == 600, "a step after the folder arrives moves within it");
}

// The filmstrip model: which items a folder draws (only the visible window of 600+), where the current
// one is, and how scrolling and selection behave.
static void testFilmstrip() {
    std::printf("== filmstrip\n");
    FilmstripWindow w = filmstripWindow(1, 0);
    check(w.count == 1 && w.first == 0 && w.currentSlot == 0, "a one-item folder draws one item");
    w = filmstripWindow(600, 0);
    check(w.count == 7 && w.first == 0 && w.currentSlot == 0, "600 items, at the start: the first seven, the current in slot 0");
    w = filmstripWindow(600, 300);
    check(w.count == 7 && w.first == 297 && w.currentSlot == 3, "600 items, in the middle: the current is centred");
    w = filmstripWindow(600, 599);
    check(w.count == 7 && w.first == 593 && w.currentSlot == 6, "600 items, at the end: the current is the last slot");
    w = filmstripWindow(600, 2);
    check(w.first == 0 && w.currentSlot == 2, "near the start the window cannot move left (the current is off-centre)");
    check(filmstripWindow(0, 0).count == 0 && filmstripWindow(600, 0, 0).count == 0, "no items / no slots: nothing drawn");

    FilmstripScroll s;
    s.setItems(600, 300);
    check(s.first() == 297 && s.visible() == 7 && s.itemAt(3) == 300 && s.slotOf(300) == 3,
          "the scroll keeps the current centred and maps slots to items");
    check(!s.scrollBy(-1000) || s.first() == 0, "scrolling left clamps at the first item");
    s.setItems(600, 300);
    s.scrollBy(-2);
    check(s.first() == 295 && s.slotOf(300) == 5 && s.current() == 300,
          "sliding the strip moves the window, not the selection");
    s.setCurrent(300);
    check(s.first() == 297 && s.slotOf(300) == 3, "a selection re-centres the window");
    s.setItems(600, 599);
    check(s.first() == 593 && !s.canScrollRight() && s.canScrollLeft(), "at the end the strip cannot slide further right");
    s.setItems(3, 1);
    check(s.visible() == 3 && s.first() == 0 && s.itemAt(2) == 2, "a short folder shows every item");
    s.scrollBy(5);
    check(s.first() == 0, "a short folder does not scroll");
    s.setItems(600, 0);
    for (int i = 0; i < 1000; ++i) s.scrollBy(1);
    check(s.first() == 593, "scrolling right a thousand times stops at the last window (600 items)");
    check(s.itemAt(0) == 593 && s.itemAt(6) == 599 && s.itemAt(7) == -1, "only the visible window is addressable");
}

// The decode side of "the frame thread never waits": a still is decoded to the size the screen needs
// (its own size class), so a 4096 px photo never becomes a 4096 px texture + upload.
static void testPictureScreenDecodeSize() {
    std::printf("== picture screen decode size\n");
    const std::string d = g_dir + "/screen";
    fs::remove_all(d);
    fs::create_directories(d);
    if (!haveTool("ffmpeg")) { skip("screen decode size (no ffmpeg CLI)"); return; }
    run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=4096x3037 -frames:v 1 -q:v 4 photo.jpg");  // (mjpeg rounds to 3036)
    PictureDecodeOptions o;
    o.maxDimension = 2048;
    o.sizeQuantum = 8;
    DecodedPicture p;
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = decodeFile(d + "/photo.jpg", p, o);
    const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    check(ok && p.width == 2048 && p.height % 8 == 0 && p.height <= 1518,
          "a 4096-wide photo decodes to 2048 x " + std::to_string(p.height) + " (not 4096)");
    check(p.sourceWidth == 4096 && p.sourceHeight == 3036, "the reported source size is unchanged");
    // A small picture is not rounded down to the size class: it shows at its own size.
    run("cd " + d + " && ffmpeg -y -v error -f lavfi -i testsrc2=size=100x62 -frames:v 1 small.jpg");
    DecodedPicture small;
    check(decodeFile(d + "/small.jpg", small, o) && small.width == 100 && small.height == 62,
          "a 100 x 62 photo is not rounded to the size class (shown at its own size)");
    check(took < 10000.0, "the scaled decode finishes");
    // The request itself only starts a thread and returns: no decode on the caller.
    const auto r0 = std::chrono::steady_clock::now();
    std::shared_ptr<PictureJob> job = startPictureDecode(d + "/photo.jpg", o);
    const double requestMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count();
    check(requestMs < 25.0, "startPictureDecode returns at once (the decode runs on its own thread)");
    for (int i = 0; i < 5000 && !job->finished(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    check(job->finished() && job->ok && job->result.width == 2048, "the job finishes with the scaled picture");
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: picture_test <scratch dir>\n");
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
    testSlideshowClips();
    testWebClips();
    testFolderList();
    testPlayFolderAndQueue();
    testFilmstrip();
    testPictureScreenDecodeSize();
    testThumbnails();
    testVault();
    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return failures == 0 ? 0 : 1;
}
