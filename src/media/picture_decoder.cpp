#include "media/picture_decoder.hpp"

#include "app/vault_crypto.hpp"
#include "util/logging.hpp"
#include "util/vr_names.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>

#include <sys/stat.h>

#ifdef PIXELVR_HAVE_MEDIA
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}
#include "media/media_engine.hpp"
#include "net/remote_fs.hpp"
#endif

namespace pixelvr {

// ===========================================================================================
// Orientation
// ===========================================================================================

namespace {

struct Mat2 {
    int a, b, c, d;  // [[a b][c d]] acting on (x, y), y down
};

constexpr Mat2 kExifMat[9] = {
    {1, 0, 0, 1},    // (unused: 0)
    {1, 0, 0, 1},    // 1
    {-1, 0, 0, 1},   // 2 mirror left-right
    {-1, 0, 0, -1},  // 3 rotate 180
    {1, 0, 0, -1},   // 4 mirror top-bottom
    {0, 1, 1, 0},    // 5 transpose
    {0, -1, 1, 0},   // 6 rotate 90 clockwise
    {0, -1, -1, 0},  // 7 transverse
    {0, 1, -1, 0},   // 8 rotate 90 counter-clockwise
};

Mat2 mul(const Mat2& s, const Mat2& f) {  // f first, then s
    return {s.a * f.a + s.b * f.c, s.a * f.b + s.b * f.d, s.c * f.a + s.d * f.c, s.c * f.b + s.d * f.d};
}

int exifOf(const Mat2& m) {
    for (int i = 1; i <= 8; ++i) {
        const Mat2& k = kExifMat[i];
        if (k.a == m.a && k.b == m.b && k.c == m.c && k.d == m.d) return i;
    }
    return 1;
}

int clampExif(int o) { return (o >= 1 && o <= 8) ? o : 1; }

}  // namespace

int composeExifOrientation(int first, int second) {
    return exifOf(mul(kExifMat[clampExif(second)], kExifMat[clampExif(first)]));
}

int composeExifWithQuarterTurnsCw(int exifOrientation, int quarterTurnsCw) {
    const int t = ((quarterTurnsCw % 4) + 4) % 4;
    static const int kTurn[4] = {1, 6, 3, 8};
    return composeExifOrientation(exifOrientation, kTurn[t]);
}

void applyExifOrientationRgba(const uint8_t* src, int srcW, int srcH, int exif, std::vector<uint8_t>& dst,
                              int& dstW, int& dstH) {
    exif = clampExif(exif);
    const bool swap = exif >= 5;
    dstW = swap ? srcH : srcW;
    dstH = swap ? srcW : srcH;
    dst.resize(static_cast<std::size_t>(dstW) * dstH * 4);
    if (srcW <= 0 || srcH <= 0) return;
    const uint32_t* s = reinterpret_cast<const uint32_t*>(src);
    uint32_t* d = reinterpret_cast<uint32_t*>(dst.data());
    for (int y = 0; y < srcH; ++y) {
        for (int x = 0; x < srcW; ++x) {
            int nx, ny;
            switch (exif) {
                case 2: nx = srcW - 1 - x; ny = y; break;
                case 3: nx = srcW - 1 - x; ny = srcH - 1 - y; break;
                case 4: nx = x; ny = srcH - 1 - y; break;
                case 5: nx = y; ny = x; break;
                case 6: nx = srcH - 1 - y; ny = x; break;
                case 7: nx = srcH - 1 - y; ny = srcW - 1 - x; break;
                case 8: nx = y; ny = srcW - 1 - x; break;
                default: nx = x; ny = y; break;
            }
            d[static_cast<std::size_t>(ny) * dstW + nx] = s[static_cast<std::size_t>(y) * srcW + x];
        }
    }
}

void rotateDecodedQuarterTurnsCw(DecodedPicture& pic, int quarterTurnsCw) {
    const int exif = composeExifWithQuarterTurnsCw(1, quarterTurnsCw);
    if (exif == 1) return;
    pic.finalOrientation = composeExifWithQuarterTurnsCw(pic.finalOrientation, quarterTurnsCw);
    int nw = pic.width, nh = pic.height;
    for (PictureFrame& f : pic.frames) {
        std::vector<uint8_t> out;
        applyExifOrientationRgba(f.rgba.data(), pic.width, pic.height, exif, out, nw, nh);
        f.rgba = std::move(out);
    }
    if (exif >= 5) {
        std::swap(pic.width, pic.height);
        std::swap(pic.sourceWidth, pic.sourceHeight);
    }
}

void fitWithin(int w, int h, int maxDim, int& outW, int& outH) {
    outW = std::max(1, w);
    outH = std::max(1, h);
    if (maxDim > 0 && std::max(w, h) > maxDim) {
        const double s = static_cast<double>(maxDim) / static_cast<double>(std::max(w, h));
        outW = std::max(1, static_cast<int>(std::lround(w * s)));
        outH = std::max(1, static_cast<int>(std::lround(h * s)));
    }
}

// ===========================================================================================
// Header parsing: orientation and 360 / 180 hints
// ===========================================================================================

namespace {

uint16_t rd16(const uint8_t* p, bool le) { return le ? static_cast<uint16_t>(p[0] | (p[1] << 8)) : static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t rd32(const uint8_t* p, bool le) {
    return le ? (static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
                 (static_cast<uint32_t>(p[3]) << 24))
              : ((static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                 (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]));
}

// A TIFF block (what EXIF is): the Orientation tag of IFD 0. 0 = none found.
int tiffOrientation(const uint8_t* t, std::size_t n) {
    if (n < 8) return 0;
    bool le;
    if (t[0] == 'I' && t[1] == 'I') le = true;
    else if (t[0] == 'M' && t[1] == 'M') le = false;
    else return 0;
    if (rd16(t + 2, le) != 42) return 0;
    const uint32_t ifd = rd32(t + 4, le);
    if (ifd < 8 || static_cast<std::size_t>(ifd) + 2 > n) return 0;
    const unsigned count = rd16(t + ifd, le);
    for (unsigned i = 0; i < count; ++i) {
        const std::size_t e = static_cast<std::size_t>(ifd) + 2 + static_cast<std::size_t>(i) * 12;
        if (e + 12 > n) break;
        if (rd16(t + e, le) == 0x0112 && rd16(t + e + 2, le) == 3 /* SHORT */) {
            const int v = rd16(t + e + 8, le);
            return (v >= 1 && v <= 8) ? v : 0;
        }
    }
    return 0;
}

int exifBlockOrientation(const uint8_t* p, std::size_t n) {
    if (n >= 6 && std::memcmp(p, "Exif\0\0", 6) == 0) return tiffOrientation(p + 6, n - 6);
    return tiffOrientation(p, n);
}

int jpegOrientation(const uint8_t* d, std::size_t n) {
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return 0;
    std::size_t p = 2;
    while (p + 4 <= n) {
        if (d[p] != 0xFF) { ++p; continue; }
        const uint8_t m = d[p + 1];
        if (m == 0xFF) { ++p; continue; }
        if (m == 0xDA || m == 0xD9) break;  // scan data / end
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { p += 2; continue; }
        const std::size_t len = static_cast<std::size_t>(d[p + 2] << 8 | d[p + 3]);
        if (len < 2 || p + 2 + len > n) break;
        if (m == 0xE1) {
            const int o = exifBlockOrientation(d + p + 4, len - 2);
            if (o) return o;
        }
        p += 2 + len;
    }
    return 0;
}

int pngOrientation(const uint8_t* d, std::size_t n) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (n < 16 || std::memcmp(d, sig, 8) != 0) return 0;
    std::size_t p = 8;
    while (p + 12 <= n) {
        const uint32_t len = rd32(d + p, false);
        if (len > n || p + 12 + len > n) break;
        if (std::memcmp(d + p + 4, "eXIf", 4) == 0) return exifBlockOrientation(d + p + 8, len);
        if (std::memcmp(d + p + 4, "IDAT", 4) == 0) break;  // (eXIf comes before the data in practice)
        p += 12 + static_cast<std::size_t>(len);
    }
    return 0;
}

int webpOrientation(const uint8_t* d, std::size_t n, bool& animated) {
    if (n < 20 || std::memcmp(d, "RIFF", 4) != 0 || std::memcmp(d + 8, "WEBP", 4) != 0) return 0;
    int found = 0;
    std::size_t p = 12;
    while (p + 8 <= n) {
        const uint32_t len = rd32(d + p + 4, true);
        const std::size_t body = p + 8;
        if (std::memcmp(d + p, "ANIM", 4) == 0 || std::memcmp(d + p, "ANMF", 4) == 0) animated = true;
        if (std::memcmp(d + p, "VP8X", 4) == 0 && len >= 1 && body < n && (d[body] & 0x02)) animated = true;
        if (std::memcmp(d + p, "EXIF", 4) == 0 && body + len <= n) found = exifBlockOrientation(d + body, len);
        p = body + len + (len & 1);
    }
    return found;
}

// HEIF / AVIF: the transformative properties (irot, imir) in the property container, in order.
// Returns an EXIF orientation, 0 when there is none.
struct BoxIter {
    const uint8_t* d;
    std::size_t end;
    std::size_t p;
    std::size_t boxStart = 0, bodyStart = 0, boxEnd = 0;
    char type[5] = {};
    bool next() {
        if (p + 8 > end) return false;
        uint64_t sz = rd32(d + p, false);
        std::size_t hdr = 8;
        std::memcpy(type, d + p + 4, 4);
        type[4] = 0;
        if (sz == 1) {
            if (p + 16 > end) return false;
            sz = (static_cast<uint64_t>(rd32(d + p + 8, false)) << 32) | rd32(d + p + 12, false);
            hdr = 16;
        } else if (sz == 0) {
            sz = end - p;
        }
        if (sz < hdr || p + sz > end) {
            // A box that runs past what we hold (mdat): clamp so the walk can end.
            if (sz < hdr) return false;
            sz = end - p;
        }
        boxStart = p;
        bodyStart = p + hdr;
        boxEnd = p + static_cast<std::size_t>(sz);
        p = boxEnd;
        return true;
    }
};

int heifOrientation(const uint8_t* d, std::size_t n, int& exifItem) {
    exifItem = 0;
    if (n < 16 || std::memcmp(d + 4, "ftyp", 4) != 0) return 0;
    BoxIter top{d, n, 0};
    while (top.next()) {
        if (std::strcmp(top.type, "meta") != 0) continue;
        BoxIter meta{d, top.boxEnd, top.bodyStart + 4};  // (a full box: version + flags first)
        while (meta.next()) {
            if (std::strcmp(meta.type, "iprp") != 0) continue;
            BoxIter prp{d, meta.boxEnd, meta.bodyStart};
            while (prp.next()) {
                if (std::strcmp(prp.type, "ipco") != 0) continue;
                BoxIter co{d, prp.boxEnd, prp.bodyStart};
                Mat2 m = kExifMat[1];
                bool any = false;
                while (co.next()) {
                    if (std::strcmp(co.type, "irot") == 0 && co.bodyStart < co.boxEnd) {
                        const int ccw = d[co.bodyStart] & 3;  // anti-clockwise quarter turns
                        static const int kCw[4] = {1, 8, 3, 6};
                        m = mul(kExifMat[kCw[ccw]], m);
                        any = true;
                    } else if (std::strcmp(co.type, "imir") == 0 && co.bodyStart < co.boxEnd) {
                        // axis 0: the rows swap places (top-bottom), 1: the columns (left-right): what libheif
                        // and phones write (tested against libheif's own encoder for all 8 orientations)
                        m = mul((d[co.bodyStart] & 1) ? kExifMat[2] : kExifMat[4], m);
                        any = true;
                    }
                }
                if (any) return exifOf(m);
            }
        }
    }
    return 0;
}

bool memFind(const uint8_t* d, std::size_t n, const char* needle, std::size_t& at) {
    const std::size_t k = std::strlen(needle);
    if (k == 0 || n < k) return false;
    const void* p = nullptr;
    // memmem is a GNU extension: fine on every target of this player.
    p = memmem(d, n, needle, k);
    if (!p) return false;
    at = static_cast<std::size_t>(static_cast<const uint8_t*>(p) - d);
    return true;
}

// The number after `key` in XMP text (attribute `key="123"` or element `<key>123</key>`); -1 if none.
long long xmpNumber(const uint8_t* d, std::size_t n, const char* key) {
    std::size_t at = 0;
    if (!memFind(d, n, key, at)) return -1;
    std::size_t p = at + std::strlen(key);
    for (int skip = 0; p < n && skip < 6 && !std::isdigit(d[p]); ++p, ++skip) {
    }
    if (p >= n || !std::isdigit(d[p])) return -1;
    long long v = 0;
    for (int i = 0; p < n && std::isdigit(d[p]) && i < 12; ++p, ++i) v = v * 10 + (d[p] - '0');
    return v;
}

bool xmpEquirect(const uint8_t* d, std::size_t n) {
    std::size_t at = 0;
    if (!memFind(d, n, "ProjectionType", at)) return false;
    // "equirectangular" shortly after (attribute or element).
    const std::size_t end = std::min(n, at + 80);
    std::string s(reinterpret_cast<const char*>(d + at), end - at);
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s.find("equirectangular") != std::string::npos;
}

}  // namespace

PictureHeaderInfo parsePictureHeader(const uint8_t* d, std::size_t n) {
    PictureHeaderInfo info;
    if (!d || n < 8) return info;
    int o = 0;
    if (d[0] == 0xFF && d[1] == 0xD8) o = jpegOrientation(d, n);
    else if (d[0] == 0x89 && d[1] == 'P') o = pngOrientation(d, n);
    else if (std::memcmp(d, "RIFF", 4) == 0) o = webpOrientation(d, n, info.webpAnimated);
    else if (n >= 12 && std::memcmp(d + 4, "ftyp", 4) == 0) {
        int exifItem = 0;
        o = heifOrientation(d, n, exifItem);
    }
    if (o >= 1 && o <= 8) {
        info.exifOrientation = o;
        info.hasOrientation = true;
    }
    // GPano (Google Photo Sphere XMP; 360 cameras write it): read from the first part of the file.
    const std::size_t scan = std::min<std::size_t>(n, 512 * 1024);
    if (xmpEquirect(d, scan)) {
        const long long full = xmpNumber(d, scan, "FullPanoWidthPixels");
        const long long crop = xmpNumber(d, scan, "CroppedAreaImageWidthPixels");
        info.hasProjection = true;
        info.projectionHint = PictureProjectionHint::Equirect360;
        if (full > 0 && crop > 0) {
            const double r = static_cast<double>(crop) / static_cast<double>(full);
            if (r >= 0.35 && r <= 0.65) info.projectionHint = PictureProjectionHint::Equirect180;
        }
    }
    return info;
}

PictureProjectionHint pictureProjectionFromName(const std::string& fileName, int width, int height) {
    std::string s;
    for (char c : fileName) s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::size_t dot = s.rfind('.');
    if (dot != std::string::npos && s.size() - dot <= 6) s.resize(dot);
    // Words that mean it without doubt.
    auto has = [&](const char* w) { return s.find(w) != std::string::npos; };
    if (has("vr180") || has("180vr") || has("180x180") || has("vr_180") || has("180_vr")) return PictureProjectionHint::Equirect180;
    if (has("vr360") || has("360vr") || has("360x180") || has("equirect") || has("photosphere") ||
        has("vr_360") || has("360_vr") || has("360_equi")) {
        return PictureProjectionHint::Equirect360;
    }
    if (width <= 0 || height <= 0) return PictureProjectionHint::Flat;
    // A bare 360 / 180 token (not part of a longer number: IMG_3600, 1800) and a matching shape.
    std::vector<std::string> tokens;
    std::string cur;
    for (char c : s) {
        if (std::isalnum(static_cast<unsigned char>(c))) cur += c;
        else if (!cur.empty()) { tokens.push_back(cur); cur.clear(); }
    }
    if (!cur.empty()) tokens.push_back(cur);
    const double ar = static_cast<double>(width) / static_cast<double>(height);
    const bool twoToOne = ar >= 1.85 && ar <= 2.15;
    const bool square = ar >= 0.90 && ar <= 1.10;
    for (const std::string& t : tokens) {
        if (t == "360" && twoToOne) return PictureProjectionHint::Equirect360;
        if (t == "180" && (twoToOne || square)) return PictureProjectionHint::Equirect180;
    }
    return PictureProjectionHint::Flat;
}

// ===========================================================================================
// Reading the bytes
// ===========================================================================================

bool readPictureBytes(PictureByteSource& src, std::vector<uint8_t>& out, PictureErrorKind& kind,
                      std::size_t maxBytes) {
    out.clear();
    kind = PictureErrorKind::None;
    const int64_t sz = src.size();
    if (sz > 0 && static_cast<uint64_t>(sz) > maxBytes) {
        kind = PictureErrorKind::TooLarge;
        return false;
    }
    if (sz > 0) out.reserve(static_cast<std::size_t>(sz));
    std::vector<uint8_t> buf(256 * 1024);
    for (;;) {
        if (src.cancelled()) {
            kind = PictureErrorKind::Cancelled;
            return false;
        }
        const int n = src.read(buf.data(), static_cast<int>(buf.size()));
        if (n < 0) {
            kind = PictureErrorKind::Network;
            return false;
        }
        if (n == 0) break;
        if (out.size() + static_cast<std::size_t>(n) > maxBytes) {
            kind = PictureErrorKind::TooLarge;
            return false;
        }
        out.insert(out.end(), buf.begin(), buf.begin() + n);
    }
    if (out.empty()) kind = PictureErrorKind::Corrupt;
    return !out.empty();
}

namespace {

class FileSource : public PictureByteSource {
public:
    FileSource(const std::string& path, const std::atomic<bool>* cancel) : in_(path, std::ios::binary), cancel_(cancel) {
        if (in_) {
            in_.seekg(0, std::ios::end);
            size_ = static_cast<int64_t>(in_.tellg());
            in_.seekg(0, std::ios::beg);
        }
    }
    bool ok() const { return static_cast<bool>(in_); }
    int64_t size() const override { return size_; }
    int read(uint8_t* buf, int n) override {
        in_.read(reinterpret_cast<char*>(buf), n);
        const std::streamsize got = in_.gcount();
        if (got > 0) return static_cast<int>(got);
        return in_.eof() ? 0 : -1;
    }
    bool cancelled() const override { return cancel_ && cancel_->load(); }

private:
    std::ifstream in_;
    int64_t size_ = -1;
    const std::atomic<bool>* cancel_;
};

class VaultSource : public PictureByteSource {
public:
    VaultSource(const std::string& path, const std::atomic<bool>* cancel) : cancel_(cancel) { ok_ = reader_.open(path); }
    bool ok() const { return ok_; }
    const std::string& name() const { return reader_.name(); }
    int64_t size() const override { return ok_ ? static_cast<int64_t>(reader_.size()) : -1; }
    int read(uint8_t* buf, int n) override {
        const long got = reader_.read(pos_, buf, static_cast<std::size_t>(n));
        if (got > 0) pos_ += static_cast<uint64_t>(got);
        return static_cast<int>(got);
    }
    bool cancelled() const override { return (cancel_ && cancel_->load()) || !vaultcrypto::hasKey(); }

private:
    vaultcrypto::Reader reader_;
    uint64_t pos_ = 0;
    bool ok_ = false;
    const std::atomic<bool>* cancel_;
};

#ifdef PIXELVR_HAVE_MEDIA
class RemoteSource : public PictureByteSource {
public:
    RemoteSource(const std::string& path, const std::atomic<bool>* cancel, std::string& err) : cancel_(cancel) {
        file_ = openRemoteMedia(path, err, false, [cancel] { return cancel && cancel->load(); });
    }
    bool ok() const { return file_ != nullptr; }
    int64_t size() const override { return file_ ? file_->size() : -1; }
    int read(uint8_t* buf, int n) override {
        netplay::Waiting w;  // background network work (thumbnails) keeps out of the way
        return file_->read(buf, n);
    }
    bool cancelled() const override { return cancel_ && cancel_->load(); }

private:
    std::unique_ptr<RemoteFile> file_;
    const std::atomic<bool>* cancel_;
};
#endif

}  // namespace

// ===========================================================================================
// FFmpeg decoding
// ===========================================================================================

#ifdef PIXELVR_HAVE_MEDIA

namespace {

struct MemIo {
    const uint8_t* d = nullptr;
    std::size_t n = 0;
    std::size_t pos = 0;
};

int memRead(void* opaque, uint8_t* buf, int size) {
    auto* m = static_cast<MemIo*>(opaque);
    if (m->pos >= m->n) return AVERROR_EOF;
    const std::size_t k = std::min<std::size_t>(static_cast<std::size_t>(size), m->n - m->pos);
    std::memcpy(buf, m->d + m->pos, k);
    m->pos += k;
    return static_cast<int>(k);
}

int64_t memSeek(void* opaque, int64_t off, int whence) {
    auto* m = static_cast<MemIo*>(opaque);
    if (whence & AVSEEK_SIZE) return static_cast<int64_t>(m->n);
    int64_t p;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: p = off; break;
        case SEEK_CUR: p = static_cast<int64_t>(m->pos) + off; break;
        case SEEK_END: p = static_cast<int64_t>(m->n) + off; break;
        default: return -1;
    }
    if (p < 0 || p > static_cast<int64_t>(m->n)) return -1;
    m->pos = static_cast<std::size_t>(p);
    return p;
}

// An opened in-memory picture container.
struct MemFormat {
    MemIo io;
    AVIOContext* avio = nullptr;
    AVFormatContext* fmt = nullptr;
    ~MemFormat() {
        if (fmt) avformat_close_input(&fmt);
        if (avio) {
            av_freep(&avio->buffer);
            avio_context_free(&avio);
        }
    }
    bool open(const uint8_t* d, std::size_t n) {
        io = {d, n, 0};
        constexpr int kBuf = 64 * 1024;
        auto* buf = static_cast<unsigned char*>(av_malloc(kBuf));
        if (!buf) return false;
        avio = avio_alloc_context(buf, kBuf, 0, &io, &memRead, nullptr, &memSeek);
        if (!avio) {
            av_free(buf);
            return false;
        }
        fmt = avformat_alloc_context();
        if (!fmt) return false;
        fmt->pb = avio;
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        // (No name for FFmpeg: its messages must never carry a file name.)
        if (avformat_open_input(&fmt, nullptr, nullptr, nullptr) < 0) {
            fmt = nullptr;  // freed by avformat_open_input on failure
            return false;
        }
        return avformat_find_stream_info(fmt, nullptr) >= 0;
    }
};

struct CodecHolder {
    AVCodecContext* ctx = nullptr;
    ~CodecHolder() {
        if (ctx) avcodec_free_context(&ctx);
    }
    bool open(const AVCodecParameters* par, int lowres, int threads) {
        const AVCodec* dec = softwareDecoderFor(par->codec_id);
        if (!dec) return false;
        ctx = avcodec_alloc_context3(dec);
        if (!ctx) return false;
        if (avcodec_parameters_to_context(ctx, par) < 0) return false;
        ctx->thread_count = threads;
        ctx->thread_type = FF_THREAD_SLICE;
        if (lowres > 0 && dec->max_lowres >= lowres) ctx->lowres = lowres;
        return avcodec_open2(ctx, dec, nullptr) >= 0;
    }
};

int swsCsFor(const AVFrame* f) {
    switch (f->colorspace) {
        case AVCOL_SPC_BT709: return SWS_CS_ITU709;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL: return SWS_CS_BT2020;
        case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
        default: return SWS_CS_ITU601;  // JFIF and "unspecified" stills
    }
}

// Converts one decoded frame to RGBA at dw x dh (the frame's own orientation), written into `dst` at
// (dx, dy) of a canvas `canvasW` pixels wide. Transparent pixels are composited on black.
class Scaler {
public:
    ~Scaler() { sws_freeContext(sws_); }
    bool convert(const AVFrame* f, uint8_t* canvas, int canvasW, int dx, int dy, int dw, int dh) {
        const int flags = (f->width > dw * 2 || f->height > dh * 2) ? SWS_AREA : SWS_BICUBIC;
        sws_ = sws_getCachedContext(sws_, f->width, f->height, static_cast<AVPixelFormat>(f->format), dw, dh,
                                    AV_PIX_FMT_RGBA, flags, nullptr, nullptr, nullptr);
        if (!sws_) return false;
        const bool yuv = !(av_pix_fmt_desc_get(static_cast<AVPixelFormat>(f->format))->flags & AV_PIX_FMT_FLAG_RGB);
        if (yuv) {
            const int srcRange = f->color_range == AVCOL_RANGE_JPEG ||
                                         f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_YUVJ422P ||
                                         f->format == AV_PIX_FMT_YUVJ444P || f->format == AV_PIX_FMT_YUVJ440P
                                     ? 1 : 0;
            sws_setColorspaceDetails(sws_, sws_getCoefficients(swsCsFor(f)), srcRange,
                                     sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
        }
        uint8_t* dstData[4] = {canvas + (static_cast<std::size_t>(dy) * canvasW + dx) * 4, nullptr, nullptr, nullptr};
        const int dstStride[4] = {canvasW * 4, 0, 0, 0};
        if (sws_scale(sws_, f->data, f->linesize, 0, f->height, dstData, dstStride) <= 0) return false;
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(f->format));
        if (desc && (desc->flags & AV_PIX_FMT_FLAG_ALPHA)) {
            for (int y = 0; y < dh; ++y) {
                uint8_t* row = dstData[0] + static_cast<std::size_t>(y) * canvasW * 4;
                for (int x = 0; x < dw; ++x) {
                    const unsigned a = row[x * 4 + 3];
                    if (a != 255) {
                        row[x * 4 + 0] = static_cast<uint8_t>(row[x * 4 + 0] * a / 255);
                        row[x * 4 + 1] = static_cast<uint8_t>(row[x * 4 + 1] * a / 255);
                        row[x * 4 + 2] = static_cast<uint8_t>(row[x * 4 + 2] * a / 255);
                        row[x * 4 + 3] = 255;
                    }
                }
            }
        }
        return true;
    }

private:
    SwsContext* sws_ = nullptr;
};

}  // namespace

// Orientation of a stream / frame from FFmpeg's own side data (when the header parser found none).
int sideDataOrientation(const AVStream* st, const AVFrame* fr) {
    const int32_t* m = nullptr;
    if (fr) {
        if (const AVFrameSideData* sd = av_frame_get_side_data(fr, AV_FRAME_DATA_DISPLAYMATRIX)) {
            if (sd->size >= 9 * 4) m = reinterpret_cast<const int32_t*>(sd->data);
        }
    }
    if (!m && st) {
        if (const AVPacketSideData* sd = av_packet_side_data_get(st->codecpar->coded_side_data,
                                                                 st->codecpar->nb_coded_side_data,
                                                                 AV_PKT_DATA_DISPLAYMATRIX)) {
            if (sd->size >= 9 * 4) m = reinterpret_cast<const int32_t*>(sd->data);
        }
    }
    if (!m) return 0;
    const double rot = -av_display_rotation_get(m);  // clockwise degrees
    const int q = ((static_cast<int>(std::lround(rot / 90.0)) % 4) + 4) % 4;
    return composeExifWithQuarterTurnsCw(1, q);
}

bool thumbnailShouldFit(int w, int h, int tw, int th) {
    if (w <= 0 || h <= 0 || tw <= 0 || th <= 0) return false;
    const double ratio = (static_cast<double>(w) / h) / (static_cast<double>(tw) / th);
    return ratio < 1.0 / 1.15 || ratio > 1.15;
}

bool vrThumbnailCrop(int projection, const LensShape& lens, double eyeAspect, double& widthShare, double& heightShare) {
    if (projection != 1 && projection != 2) return false;
    if (projection == 1) {  // 360: no lens
        widthShare = 90.0 / 360.0;
        heightShare = (90.0 * 9.0 / 16.0) / 180.0;
        return true;
    }
    const double hAngle = lens.hAngleOr180();
    widthShare = 90.0 / hAngle;
    if (lens.fisheye) {
        // The circle is round across the eye's width: the card's height is that share of the width too.
        heightShare = (90.0 * 9.0 / 16.0) / hAngle * (eyeAspect > 0.0 ? eyeAspect : 1.0);
    } else {
        heightShare = (90.0 * 9.0 / 16.0) / lens.vAngleOr180();
    }
    return true;
}

LensShape vrCardLens(const std::string& lowerName, int nameLens, int projectionHint, int hAngle, int vAngle) {
    LensShape lens;
    if (nameLens > 0) {  // a lens word wins over the metadata, as when the file plays
        lens.fisheye = true;
        lens.hAngle = nameLens;
    } else if (projectionHint == 2 && hAngle > 0 && !is_vr180_text(lowerName) && !is_vr360_text(lowerName)) {
        // The bounds give the card's span only where they give the playback's: a name that says
        // VR180 / VR360 keeps its own angle (docs/VR_FISHEYE.md section 8, step 5).
        lens.hAngle = hAngle;
        lens.vAngle = vAngle;
    }
    return lens;
}

void padCentreRgba(std::vector<uint8_t>& px, int& w, int& h, int tw, int th) {
    if (w == tw && h == th) return;
    std::vector<uint8_t> out(static_cast<std::size_t>(tw) * th * 4, 0);  // transparent
    const int cw = std::min(w, tw), ch = std::min(h, th);
    const int x0 = (tw - cw) / 2, y0 = (th - ch) / 2;
    const int sx = (w - cw) / 2, sy = (h - ch) / 2;
    for (int y = 0; y < ch; ++y) {
        std::memcpy(out.data() + (static_cast<std::size_t>(y + y0) * tw + x0) * 4,
                    px.data() + (static_cast<std::size_t>(y + sy) * w + sx) * 4, static_cast<std::size_t>(cw) * 4);
    }
    px = std::move(out);
    w = tw;
    h = th;
}

void cropCentre(std::vector<uint8_t>& px, int& w, int& h, int tw, int th) {
    if (w == tw && h == th) return;
    std::vector<uint8_t> out(static_cast<std::size_t>(tw) * th * 4);
    const int x0 = std::max(0, (w - tw) / 2);
    const int y0 = std::max(0, (h - th) / 2);
    for (int y = 0; y < th; ++y) {
        std::memcpy(out.data() + static_cast<std::size_t>(y) * tw * 4,
                    px.data() + (static_cast<std::size_t>(y + y0) * w + x0) * 4, static_cast<std::size_t>(tw) * 4);
    }
    px = std::move(out);
    w = tw;
    h = th;
}

namespace {

void fail(DecodedPicture& out, PictureErrorKind k, const char* text) {
    out.errorKind = k;
    out.error = text;
    out.frames.clear();
}

}  // namespace

bool decodePictureFromMemory(const uint8_t* data, std::size_t size, const PictureDecodeOptions& opts,
                             DecodedPicture& out) {
    out = DecodedPicture{};
    if (!data || size < 8) {
        fail(out, PictureErrorKind::Corrupt, "This file is not a readable picture");
        return false;
    }
    auto cancelled = [&] { return opts.cancel && opts.cancel->load(); };
    const PictureHeaderInfo head = parsePictureHeader(data, std::min<std::size_t>(size, 1024 * 1024));
    if (head.webpAnimated) {
        fail(out, PictureErrorKind::Unsupported, "Animated WebP pictures are not supported");
        return false;
    }
    MemFormat mf;
    if (!mf.open(data, size)) {
        fail(out, PictureErrorKind::Corrupt, "This file is not a readable picture");
        return false;
    }
    AVFormatContext* fmt = mf.fmt;

    // A grid of tiles (iPhone HEIC, large AVIF)?
    const AVStreamGroup* grid = nullptr;
    for (unsigned i = 0; i < fmt->nb_stream_groups; ++i) {
        if (fmt->stream_groups[i]->type == AV_STREAM_GROUP_PARAMS_TILE_GRID &&
            fmt->stream_groups[i]->params.tile_grid && fmt->stream_groups[i]->params.tile_grid->nb_tiles > 0) {
            grid = fmt->stream_groups[i];
            break;
        }
    }

    // The picture's stream (not for a grid): the default one, else the biggest video stream.
    int vIdx = -1;
    if (!grid) {
        long long best = -1;
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            const AVStream* s = fmt->streams[i];
            if (s->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) continue;
            long long score = static_cast<long long>(s->codecpar->width) * s->codecpar->height;
            if (s->disposition & AV_DISPOSITION_DEFAULT) score += 1LL << 40;
            if (s->disposition & AV_DISPOSITION_ATTACHED_PIC) score -= 1LL << 41;
            if (score > best) {
                best = score;
                vIdx = static_cast<int>(i);
            }
        }
        if (vIdx < 0) {
            fail(out, PictureErrorKind::Corrupt, "This file is not a readable picture");
            return false;
        }
    }
    const AVCodecParameters* par = grid ? nullptr : fmt->streams[vIdx]->codecpar;
    const AVStreamGroupTileGrid* tg = grid ? grid->params.tile_grid : nullptr;
    int srcW = grid ? tg->width : par->width;
    int srcH = grid ? tg->height : par->height;
    if (srcW <= 0 || srcH <= 0 || static_cast<long long>(srcW) * srcH > 400LL * 1000 * 1000) {
        fail(out, srcW > 0 ? PictureErrorKind::TooLarge : PictureErrorKind::Corrupt,
             srcW > 0 ? "This picture is too large" : "This file is not a readable picture");
        return false;
    }

    // Is it animated? (A GIF with more than one frame.) Count the packets first (cheap: no decoding).
    int packetCount = 0;
    bool maybeAnimated = !grid && !opts.firstFrameOnly && par->codec_id == AV_CODEC_ID_GIF;
    if (maybeAnimated) {
        MemFormat counter;  // its own reader: the main one stays at the start
        if (counter.open(data, size)) {
            AVPacket* pk = av_packet_alloc();
            int cIdx = -1;
            for (unsigned i = 0; i < counter.fmt->nb_streams; ++i) {
                if (counter.fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { cIdx = static_cast<int>(i); break; }
            }
            while (cIdx >= 0 && av_read_frame(counter.fmt, pk) >= 0 && packetCount < 100000) {
                if (pk->stream_index == cIdx) {
                    ++packetCount;
                }
                av_packet_unref(pk);
                if (cancelled()) break;
            }
            av_packet_free(&pk);
        }
        if (cancelled()) {
            fail(out, PictureErrorKind::Cancelled, "Cancelled");
            return false;
        }
    }
    const bool animated = maybeAnimated && packetCount > 1;

    // Orientation: the file's own (header), else FFmpeg's side data.
    int exif = head.hasOrientation ? head.exifOrientation : 0;
    if (!exif && !grid) exif = sideDataOrientation(fmt->streams[vIdx], nullptr);
    if (!exif) exif = 1;
    out.exifOrientation = exif;
    // What the pixels have to be turned by to look upright: the file's own orientation plus the user's turns,
    // or (orientationOverride) the absolute orientation the player remembers for this file. The sizes below
    // all come from this one value: a picture turned a quarter is as tall as it was wide, and a thumbnail
    // (cover-fit or fitted whole) has to be sized for the shape it will have, not for the file's own.
    const int userTurns = ((opts.extraQuarterTurnsCw % 4) + 4) % 4;
    const int finalExif = (opts.orientationOverride >= 1 && opts.orientationOverride <= 8)
                              ? opts.orientationOverride
                              : composeExifWithQuarterTurnsCw(exif, userTurns);
    out.finalOrientation = finalExif;
    const bool swapWH = finalExif >= 5;
    const int upW = swapWH ? srcH : srcW;  // upright size
    const int upH = swapWH ? srcW : srcH;
    out.sourceWidth = upW;
    out.sourceHeight = upH;

    // Target size (upright).
    int tw, th;
    // A thumbnail fills the card when its shape is close; a portrait / square / very wide one is fitted
    // whole (centred, transparent sides) instead of cut down to the card's middle.
    const bool thumbFit = opts.thumbWidth > 0 && opts.thumbHeight > 0 &&
                          thumbnailShouldFit(upW, upH, opts.thumbWidth, opts.thumbHeight);
    if (opts.thumbWidth > 0 && opts.thumbHeight > 0 && thumbFit) {
        const double s = std::min(static_cast<double>(opts.thumbWidth) / upW, static_cast<double>(opts.thumbHeight) / upH);
        tw = std::clamp(static_cast<int>(std::lround(upW * s)), 1, opts.thumbWidth);
        th = std::clamp(static_cast<int>(std::lround(upH * s)), 1, opts.thumbHeight);
    } else if (opts.thumbWidth > 0 && opts.thumbHeight > 0) {
        const double s = std::max(static_cast<double>(opts.thumbWidth) / upW, static_cast<double>(opts.thumbHeight) / upH);
        tw = std::max(opts.thumbWidth, static_cast<int>(std::ceil(upW * s)));
        th = std::max(opts.thumbHeight, static_cast<int>(std::ceil(upH * s)));
    } else if (animated) {
        int maxDim = std::max(64, opts.maxAnimatedDimension);
        const int frames = std::min(packetCount, std::max(1, opts.maxAnimatedFrames));
        fitWithin(upW, upH, maxDim, tw, th);
        // All frames together within the memory budget: shrink until they fit.
        while (static_cast<std::size_t>(tw) * th * 4 * static_cast<std::size_t>(frames) > opts.maxAnimatedBytes &&
               std::max(tw, th) > 96) {
            maxDim = std::max(96, static_cast<int>(std::max(tw, th) * 0.85));
            fitWithin(upW, upH, maxDim, tw, th);
        }
    } else {
        fitWithin(upW, upH, std::max(64, opts.maxDimension), tw, th);
        if (tw > upW || th > upH) { tw = upW; th = upH; }  // never enlarged
    }
    // The decode size (before turning upright).
    const int dw = swapWH ? th : tw;
    const int dh = swapWH ? tw : th;

    // DCT / wavelet shortcut for big photos: decode at 1/2, 1/4, 1/8 when that is still enough.
    int lowres = 0;
    if (!grid) {
        while (lowres < 3 && (srcW >> (lowres + 1)) >= dw && (srcH >> (lowres + 1)) >= dh) ++lowres;
    }

    Scaler scaler;
    std::vector<uint8_t> canvas;

    auto finishFrame = [&](std::vector<uint8_t>& px, int& w, int& h) {
        // px is dw x dh in the file's orientation: turn it upright (plus the user's turns).
        if (finalExif != 1) {
            std::vector<uint8_t> rot;
            int nw = 0, nh = 0;
            applyExifOrientationRgba(px.data(), w, h, finalExif, rot, nw, nh);
            px = std::move(rot);
            w = nw;
            h = nh;
        }
        if (opts.thumbWidth > 0 && opts.thumbHeight > 0) {
            if (thumbFit) padCentreRgba(px, w, h, opts.thumbWidth, opts.thumbHeight);
            else cropCentre(px, w, h, opts.thumbWidth, opts.thumbHeight);
        }
    };

    // -------- a grid of tiles
    if (grid) {
        // Scale of the visible area to the decode size.
        const double sx = static_cast<double>(dw) / tg->width;
        const double sy = static_cast<double>(dh) / tg->height;
        const int cw = std::max(1, static_cast<int>(std::lround(tg->coded_width * sx)));
        const int ch = std::max(1, static_cast<int>(std::lround(tg->coded_height * sy)));
        canvas.assign(static_cast<std::size_t>(cw) * ch * 4, 0);
        // The tile streams of the group (their indices in the container).
        std::vector<int> streamOfIdx;
        for (unsigned i = 0; i < grid->nb_streams; ++i) streamOfIdx.push_back(grid->streams[i]->index);
        CodecHolder codec;
        if (grid->nb_streams == 0 || !codec.open(grid->streams[0]->codecpar, 0, 2)) {
            fail(out, PictureErrorKind::Unsupported, "This picture format is not supported");
            return false;
        }
        // Tile placements by container stream index.
        std::vector<std::vector<int>> placeByStream(fmt->nb_streams);
        for (unsigned i = 0; i < tg->nb_tiles; ++i) {
            const unsigned gi = tg->offsets[i].idx;
            if (gi < streamOfIdx.size()) placeByStream[static_cast<std::size_t>(streamOfIdx[gi])].push_back(static_cast<int>(i));
        }
        AVPacket* pk = av_packet_alloc();
        AVFrame* fr = av_frame_alloc();
        int placed = 0;
        auto place = [&](const AVFrame* f, int streamIndex) {
            for (int ti : placeByStream[static_cast<std::size_t>(streamIndex)]) {
                const int x0 = static_cast<int>(std::lround(tg->offsets[ti].horizontal * sx));
                const int y0 = static_cast<int>(std::lround(tg->offsets[ti].vertical * sy));
                const int x1 = static_cast<int>(std::lround((tg->offsets[ti].horizontal + f->width) * sx));
                const int y1 = static_cast<int>(std::lround((tg->offsets[ti].vertical + f->height) * sy));
                const int w = std::min(x1, cw) - x0, h = std::min(y1, ch) - y0;
                if (w <= 0 || h <= 0 || x0 < 0 || y0 < 0) continue;
                if (scaler.convert(f, canvas.data(), cw, x0, y0, w, h)) ++placed;
            }
        };
        while (av_read_frame(fmt, pk) >= 0) {
            if (cancelled()) { av_packet_unref(pk); break; }
            const int si = pk->stream_index;
            if (si >= 0 && static_cast<std::size_t>(si) < placeByStream.size() && !placeByStream[si].empty()) {
                if (avcodec_send_packet(codec.ctx, pk) >= 0) {
                    while (avcodec_receive_frame(codec.ctx, fr) >= 0) {
                        place(fr, si);
                        av_frame_unref(fr);
                    }
                }
            }
            av_packet_unref(pk);
        }
        // (Decoders that hold frames back.)
        avcodec_send_packet(codec.ctx, nullptr);
        av_packet_free(&pk);
        av_frame_free(&fr);
        if (cancelled()) {
            fail(out, PictureErrorKind::Cancelled, "Cancelled");
            return false;
        }
        if (placed == 0) {
            fail(out, PictureErrorKind::Corrupt, "This file is not a readable picture");
            return false;
        }
        // Cut the visible part out of the coded canvas.
        PictureFrame f;
        const int ox = static_cast<int>(std::lround(tg->horizontal_offset * sx));
        const int oy = static_cast<int>(std::lround(tg->vertical_offset * sy));
        f.rgba.resize(static_cast<std::size_t>(dw) * dh * 4);
        for (int y = 0; y < dh; ++y) {
            const int sy2 = std::min(ch - 1, y + oy);
            for (int x = 0; x < dw; ++x) {
                const int sx2 = std::min(cw - 1, x + ox);
                std::memcpy(f.rgba.data() + (static_cast<std::size_t>(y) * dw + x) * 4,
                            canvas.data() + (static_cast<std::size_t>(sy2) * cw + sx2) * 4, 4);
            }
        }
        int w = dw, h = dh;
        finishFrame(f.rgba, w, h);
        out.width = w;
        out.height = h;
        out.frames.push_back(std::move(f));
    } else {
        // -------- single image or animation
        CodecHolder codec;
        if (!codec.open(par, lowres, animated ? 1 : 2)) {
            fail(out, PictureErrorKind::Unsupported, "This picture format is not supported");
            return false;
        }
        AVPacket* pk = av_packet_alloc();
        AVFrame* fr = av_frame_alloc();
        const AVRational tb = fmt->streams[vIdx]->time_base;
        int curW = 0, curH = 0;
        bool truncated = false;
        const std::size_t maxFrames = animated ? static_cast<std::size_t>(std::max(1, opts.maxAnimatedFrames)) : 1;
        auto takeFrame = [&](AVFrame* f, int durMs) {
            if (out.frames.size() >= maxFrames) {
                truncated = true;
                return;
            }
            PictureFrame pf;
            pf.rgba.resize(static_cast<std::size_t>(dw) * dh * 4);
            if (!scaler.convert(f, pf.rgba.data(), dw, 0, 0, dw, dh)) return;
            int w = dw, h = dh;
            finishFrame(pf.rgba, w, h);
            curW = w;
            curH = h;
            pf.durationMs = durMs;
            out.frames.push_back(std::move(pf));
        };
        bool stop = false;
        while (!stop && av_read_frame(fmt, pk) >= 0) {
            if (cancelled()) { av_packet_unref(pk); break; }
            if (pk->stream_index == vIdx) {
                int durMs = static_cast<int>(std::lround(pk->duration * av_q2d(tb) * 1000.0));
                if (durMs <= 10) durMs = 100;  // browser convention: 0 / 1 centisecond delays mean 100 ms
                if (avcodec_send_packet(codec.ctx, pk) >= 0) {
                    while (avcodec_receive_frame(codec.ctx, fr) >= 0) {
                        takeFrame(fr, durMs > 0 ? durMs : 100);
                        av_frame_unref(fr);
                        if (!animated || out.frames.size() >= maxFrames) stop = true;
                        if (stop) break;
                    }
                }
            }
            av_packet_unref(pk);
        }
        if (!stop && !cancelled()) {
            avcodec_send_packet(codec.ctx, nullptr);
            while (!stop && avcodec_receive_frame(codec.ctx, fr) >= 0) {
                takeFrame(fr, 100);
                av_frame_unref(fr);
                if (!animated || out.frames.size() >= maxFrames) stop = true;
            }
        }
        av_packet_free(&pk);
        av_frame_free(&fr);
        if (cancelled()) {
            fail(out, PictureErrorKind::Cancelled, "Cancelled");
            return false;
        }
        if (out.frames.empty()) {
            fail(out, PictureErrorKind::Corrupt, "This file is not a readable picture");
            return false;
        }
        out.width = curW;
        out.height = curH;
        out.framesTruncated = truncated || (animated && packetCount > static_cast<int>(maxFrames));
    }

    out.animated = out.frames.size() > 1;
    out.projectionHint = head.hasProjection ? head.projectionHint
                                            : pictureProjectionFromName(opts.nameHint, out.sourceWidth, out.sourceHeight);
    return true;
}

#else  // !PIXELVR_HAVE_MEDIA

bool decodePictureFromMemory(const uint8_t*, std::size_t, const PictureDecodeOptions&, DecodedPicture& out) {
    out = DecodedPicture{};
    out.errorKind = PictureErrorKind::Unsupported;
    out.error = "Pictures are not supported in this build";
    return false;
}

#endif

bool decodePicture(const std::string& path, const PictureDecodeOptions& optsIn, DecodedPicture& out) {
    out = DecodedPicture{};
    PictureDecodeOptions opts = optsIn;
    std::vector<uint8_t> bytes;
    PictureErrorKind kind = PictureErrorKind::None;
    bool read = false;
    std::string err;
    long long fileMtime = -1;
    if (vaultcrypto::isEncrypted(path)) {
        VaultSource src(path, opts.cancel);
        if (!src.ok()) {
            out.errorKind = PictureErrorKind::Corrupt;
            out.error = "Cannot open this picture";
            return false;
        }
        if (opts.nameHint.empty()) opts.nameHint = src.name();
        read = readPictureBytes(src, bytes, kind);
#ifdef PIXELVR_HAVE_MEDIA
    } else if (isRemotePath(path)) {
        RemoteSource src(path, opts.cancel, err);
        if (!src.ok()) {
            const bool login = isRemoteLoginError(err) || err.find("user name or password") != std::string::npos ||
                               err.find("needs a user name") != std::string::npos;
            out.errorKind = login ? PictureErrorKind::LoginRequired : PictureErrorKind::Network;
            out.error = login ? "This share needs a login (open it in Files to sign in)" : "Cannot reach the network share";
            if (opts.cancel && opts.cancel->load()) out.errorKind = PictureErrorKind::Cancelled;
            return false;
        }
        if (opts.nameHint.empty()) {
            const std::size_t s = path.find_last_of('/');
            opts.nameHint = s == std::string::npos ? path : path.substr(s + 1);
        }
        read = readPictureBytes(src, bytes, kind);
#endif
    } else {
        FileSource src(path, opts.cancel);
        if (!src.ok()) {
            out.errorKind = PictureErrorKind::Corrupt;
            out.error = "Cannot open this picture";
            return false;
        }
        struct stat st{};
        if (::stat(path.c_str(), &st) == 0) fileMtime = static_cast<long long>(st.st_mtim.tv_sec);
        if (opts.nameHint.empty()) {
            const std::size_t s = path.find_last_of('/');
            opts.nameHint = s == std::string::npos ? path : path.substr(s + 1);
        }
        read = readPictureBytes(src, bytes, kind);
    }
    if (!read) {
        out.errorKind = kind == PictureErrorKind::None ? PictureErrorKind::Corrupt : kind;
        switch (out.errorKind) {
            case PictureErrorKind::TooLarge: out.error = "This picture is too large"; break;
            case PictureErrorKind::Network: out.error = "Network error while loading the picture"; break;
            case PictureErrorKind::Cancelled: out.error = "Cancelled"; break;
            default: out.error = "This file is not a readable picture"; break;
        }
        return false;
    }
    const bool ok = decodePictureFromMemory(bytes.data(), bytes.size(), opts, out);
    // (Nothing about a vault file: its size and date say nothing the player needs.)
    if (!vaultcrypto::isEncrypted(path)) {
        out.fileSize = static_cast<long long>(bytes.size());
        out.fileMtime = fileMtime;
    }
    return ok;
}

}  // namespace pixelvr
