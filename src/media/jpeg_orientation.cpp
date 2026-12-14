#include "media/jpeg_orientation.hpp"

#include "media/picture_decoder.hpp"

#include <algorithm>
#include <cstring>

namespace pixelvr {

namespace {

uint16_t rd16(const uint8_t* p, bool le) {
    return le ? static_cast<uint16_t>(p[0] | (p[1] << 8)) : static_cast<uint16_t>((p[0] << 8) | p[1]);
}
uint32_t rd32(const uint8_t* p, bool le) {
    return le ? (static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
                 (static_cast<uint32_t>(p[3]) << 24))
              : ((static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                 (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]));
}
void put16(std::vector<uint8_t>& v, unsigned x, bool le) {
    if (le) { v.push_back(x & 255); v.push_back((x >> 8) & 255); }
    else { v.push_back((x >> 8) & 255); v.push_back(x & 255); }
}
void put32(std::vector<uint8_t>& v, uint32_t x, bool le) {
    if (le) { for (int i = 0; i < 4; ++i) v.push_back((x >> (8 * i)) & 255); }
    else { for (int i = 3; i >= 0; --i) v.push_back((x >> (8 * i)) & 255); }
}

struct Segment {
    std::size_t at = 0;   // the 0xFF of the marker
    std::size_t len = 0;  // the length field (counts itself, not the marker)
    uint8_t marker = 0;
    std::size_t end() const { return at + 2 + len; }
};

// The segments before the scan. false: no JPEG, a cut-off header, or no scan within `n` bytes.
bool walkSegments(const uint8_t* d, std::size_t n, std::vector<Segment>& out, const char*& why) {
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) { why = "not a JPEG"; return false; }
    std::size_t p = 2;
    while (p + 4 <= n) {
        if (d[p] != 0xFF) { why = "unexpected bytes in the header"; return false; }
        const uint8_t m = d[p + 1];
        if (m == 0xFF) { ++p; continue; }  // fill byte
        if (m == 0xDA) return true;         // the scan: the header is complete
        if (m == 0xD9) { why = "no picture data"; return false; }
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { p += 2; continue; }
        Segment s;
        s.at = p;
        s.marker = m;
        s.len = static_cast<std::size_t>(d[p + 2] << 8 | d[p + 3]);
        if (s.len < 2 || s.end() > n) { why = "the header is cut off"; return false; }
        out.push_back(s);
        p = s.end();
    }
    why = "the header is cut off";
    return false;
}

// What an Exif segment's IFD 0 holds.
struct Ifd0 {
    bool ok = false;         // a TIFF block with a readable first IFD
    bool le = true;
    std::size_t tiff = 0;    // file offset of the TIFF header
    std::size_t tiffLen = 0;
    std::size_t ifd = 0;     // IFD 0's offset in the TIFF block
    unsigned count = 0;
    int tag = -1;            // index of the Orientation entry, -1 = none
    std::size_t entryAt(unsigned i) const { return tiff + ifd + 2 + static_cast<std::size_t>(i) * 12; }
};

Ifd0 readIfd0(const uint8_t* d, const Segment& s) {
    Ifd0 r;
    if (s.len < 2 + 6 + 8 || std::memcmp(d + s.at + 4, "Exif\0\0", 6) != 0) return r;
    r.tiff = s.at + 10;
    r.tiffLen = s.len - 2 - 6;
    const uint8_t* t = d + r.tiff;
    if (t[0] == 'I' && t[1] == 'I') r.le = true;
    else if (t[0] == 'M' && t[1] == 'M') r.le = false;
    else return r;
    if (rd16(t + 2, r.le) != 42) return r;
    const uint32_t ifd = rd32(t + 4, r.le);
    if (ifd < 8 || static_cast<std::size_t>(ifd) + 2 > r.tiffLen) return r;
    r.ifd = ifd;
    r.count = rd16(t + ifd, r.le);
    // The entries and the next-IFD pointer must lie inside the block.
    if (r.ifd + 2 + static_cast<std::size_t>(r.count) * 12 + 4 > r.tiffLen) return r;
    for (unsigned i = 0; i < r.count; ++i) {
        if (rd16(d + r.entryAt(i), r.le) == 0x0112) {
            r.tag = static_cast<int>(i);
            break;
        }
    }
    r.ok = true;
    return r;
}

std::vector<uint8_t> newExifSegment(int target) {
    std::vector<uint8_t> v = {0xFF, 0xE1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0};
    v.push_back('M');
    v.push_back('M');
    put16(v, 42, false);
    put32(v, 8, false);
    put16(v, 1, false);       // one entry
    put16(v, 0x0112, false);  // Orientation
    put16(v, 3, false);       // SHORT
    put32(v, 1, false);
    put16(v, static_cast<unsigned>(target), false);
    put16(v, 0, false);
    put32(v, 0, false);       // no next IFD
    return v;
}

}  // namespace

JpegOrientationPlan planJpegOrientation(const uint8_t* d, std::size_t n, int target) {
    JpegOrientationPlan plan;
    if (!d || target < 1 || target > 8) {
        plan.why = "bad orientation";
        return plan;
    }
    std::vector<Segment> segs;
    if (!walkSegments(d, n, segs, plan.why)) return plan;
    // What the player's reader finds now (the same walk as parsePictureHeader: first valid tag wins).
    const PictureHeaderInfo head = parsePictureHeader(d, n);
    plan.current = head.hasOrientation ? head.exifOrientation : 1;
    // A Multi-Picture file (MPF, APP2 "MPF"): the primary picture's length is written inside it.
    bool mpf = false;
    for (const Segment& s : segs) {
        if (s.marker == 0xE2 && s.len >= 6 && std::memcmp(d + s.at + 4, "MPF\0", 4) == 0) mpf = true;
    }

    // The first Exif segment with an Orientation entry, else the first readable Exif segment.
    const Segment* withTag = nullptr;
    const Segment* readable = nullptr;
    Ifd0 withTagIfd, readableIfd;
    for (const Segment& s : segs) {
        if (s.marker != 0xE1) continue;
        const Ifd0 ifd = readIfd0(d, s);
        if (!ifd.ok) continue;
        if (ifd.tag >= 0 && !withTag) {
            withTag = &s;
            withTagIfd = ifd;
        }
        if (!readable) {
            readable = &s;
            readableIfd = ifd;
        }
    }

    if (plan.current == target) {
        // Already so; unless a tag is there that other readers would take differently (not a SHORT).
        bool clean = true;
        if (withTag) {
            const uint8_t* e = d + withTagIfd.entryAt(static_cast<unsigned>(withTagIfd.tag));
            clean = rd16(e + 2, withTagIfd.le) == 3 && rd16(e + 8, withTagIfd.le) == static_cast<unsigned>(target);
        }
        if (clean) {
            plan.kind = JpegOrientationPlan::Kind::NoChange;
            return plan;
        }
    }
    if (withTag) {
        // The entry becomes: tag, SHORT, count 1, the value (also for a LONG-typed one, whose value then
        // reads the same). 10 bytes after the tag number; the file's byte order is kept.
        const bool le = withTagIfd.le;
        const std::size_t e = withTagIfd.entryAt(static_cast<unsigned>(withTagIfd.tag));
        std::vector<uint8_t> v;
        put16(v, 3, le);
        put32(v, 1, le);
        put16(v, static_cast<unsigned>(target), le);
        put16(v, 0, le);
        plan.offset = e + 2;
        plan.oldLen = 10;
        plan.replacement = std::move(v);
        plan.kind = JpegOrientationPlan::Kind::Edit;
        return plan;
    }
    if (mpf) {
        plan.why = "a multi-picture file";
        return plan;
    }
    if (readable) {
        // IFD 0 has no Orientation entry: a copy of it with one more entry is appended to the TIFF block
        // (every offset in the block stays valid; the old IFD stays as unreferenced bytes) and the
        // header's pointer is moved to it. The next-IFD pointer (a thumbnail) is carried over.
        const Ifd0& f = readableIfd;
        const uint8_t* t = d + f.tiff;
        std::vector<uint8_t> block(t, t + f.tiffLen);
        if (block.size() & 1) block.push_back(0);
        const std::size_t newIfd = block.size();
        std::vector<uint8_t> ifd;
        put16(ifd, f.count + 1, f.le);
        bool added = false;
        for (unsigned i = 0; i < f.count; ++i) {
            const uint8_t* ent = d + f.entryAt(i);
            if (!added && rd16(ent, f.le) > 0x0112) {
                put16(ifd, 0x0112, f.le);
                put16(ifd, 3, f.le);
                put32(ifd, 1, f.le);
                put16(ifd, static_cast<unsigned>(target), f.le);
                put16(ifd, 0, f.le);
                added = true;
            }
            ifd.insert(ifd.end(), ent, ent + 12);
        }
        if (!added) {
            put16(ifd, 0x0112, f.le);
            put16(ifd, 3, f.le);
            put32(ifd, 1, f.le);
            put16(ifd, static_cast<unsigned>(target), f.le);
            put16(ifd, 0, f.le);
        }
        const uint8_t* next = d + f.entryAt(f.count);
        ifd.insert(ifd.end(), next, next + 4);
        block.insert(block.end(), ifd.begin(), ifd.end());
        // The header's IFD 0 pointer.
        for (int i = 0; i < 4; ++i) {
            block[4 + static_cast<std::size_t>(i)] =
                static_cast<uint8_t>(f.le ? (newIfd >> (8 * i)) & 255 : (newIfd >> (8 * (3 - i))) & 255);
        }
        const std::size_t segLen = 2 + 6 + block.size();
        if (segLen > 65535) {
            plan.why = "the Exif block is full";
            return plan;
        }
        std::vector<uint8_t> seg = {0xFF, 0xE1, static_cast<uint8_t>(segLen >> 8), static_cast<uint8_t>(segLen & 255),
                                    'E', 'x', 'i', 'f', 0, 0};
        seg.insert(seg.end(), block.begin(), block.end());
        plan.offset = readable->at;
        plan.oldLen = 2 + readable->len;
        plan.replacement = std::move(seg);
        plan.kind = JpegOrientationPlan::Kind::Edit;
        return plan;
    }
    // No Exif at all: a new segment right after SOI, or after a leading JFIF / JFXX segment.
    std::size_t at = 2;
    if (!segs.empty() && segs[0].at == 2 && segs[0].marker == 0xE0 && segs[0].len >= 7 &&
        (std::memcmp(d + 6, "JFIF\0", 5) == 0)) {
        at = segs[0].end();
        // (JFXX extension segments follow JFIF directly)
        for (std::size_t i = 1; i < segs.size() && segs[i].at == at && segs[i].marker == 0xE0 && segs[i].len >= 7 &&
                                std::memcmp(d + segs[i].at + 4, "JFXX\0", 5) == 0;
             ++i) {
            at = segs[i].end();
        }
    }
    if (mpf) {
        plan.why = "a multi-picture file";
        return plan;
    }
    plan.offset = at;
    plan.oldLen = 0;
    plan.replacement = newExifSegment(target);
    plan.kind = JpegOrientationPlan::Kind::Edit;
    return plan;
}

}  // namespace pixelvr
