// Live scrub on the hardware decoder (docs/FRAME_STEP.md "Live scrub"): the screen's own V4L2 session is
// fed one keyframe packet per preview. A decoder that keeps pictures for reordering may hold that
// picture until more come; an end-of-sequence NAL unit after the keyframe tells a conforming H.264 / HEVC
// decoder that nothing more of this sequence follows, so it outputs it, and the next keyframe starts a
// new sequence (no picture order carried across a jump back). This is the byte work for that: pure, no
// FFmpeg, so tools/decoder_policy_test checks it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pixelvr::keyframe_feed {

enum class Codec { H264, Hevc, Other };

// The NAL length size (1, 2 or 4) of a length-prefixed stream (MP4 / MKV: avcC / hvcC extradata), 0 for
// an Annex B stream (start codes; also no extradata), -1 when the extradata cannot be read.
inline int nalLengthSize(Codec c, const uint8_t* extra, size_t n) {
    if (c == Codec::Other) return -1;
    if (extra == nullptr || n == 0) return 0;
    if (n >= 3 && extra[0] == 0 && extra[1] == 0 && (extra[2] == 1 || (n >= 4 && extra[2] == 0 && extra[3] == 1))) return 0;
    if (extra[0] != 1) return -1;
    const size_t at = c == Codec::H264 ? 4 : 21;
    if (n <= at) return -1;
    const int len = (extra[at] & 3) + 1;
    return len == 3 ? -1 : len;
}

inline int nalType(Codec c, uint8_t header) { return c == Codec::H264 ? (header & 0x1f) : ((header >> 1) & 0x3f); }

// Calls f(first byte of the NAL unit) for each NAL unit of a packet. False on a malformed packet.
template <class F>
bool forEachNal(int lengthSize, const uint8_t* p, size_t n, F f) {
    if (p == nullptr) return false;
    if (lengthSize > 0) {
        size_t i = 0;
        while (i < n) {
            if (n - i < static_cast<size_t>(lengthSize)) return false;
            size_t len = 0;
            for (int k = 0; k < lengthSize; ++k) len = (len << 8) | p[i + k];
            i += static_cast<size_t>(lengthSize);
            if (len == 0 || len > n - i) return false;
            f(p[i]);
            i += len;
        }
        return true;
    }
    // Annex B: 00 00 01 (or 00 00 00 01) before each unit.
    bool any = false;
    for (size_t i = 0; i + 3 < n; ++i) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            f(p[i + 3]);
            any = true;
            i += 2;
        }
    }
    return any;
}

// The packet holds a picture a new coded video sequence may start with: H.264 an IDR (type 5), HEVC an
// IRAP picture (BLA / IDR / CRA, types 16..21). An end-of-sequence NAL unit is only appended to those.
inline bool startsSequence(Codec c, int lengthSize, const uint8_t* p, size_t n) {
    if (c == Codec::Other || lengthSize < 0) return false;
    bool irap = false;
    const bool ok = forEachNal(lengthSize, p, n, [&](uint8_t h) {
        const int t = nalType(c, h);
        if (c == Codec::H264 ? t == 5 : (t >= 16 && t <= 21)) irap = true;
    });
    return ok && irap;
}

// The packet followed by an end-of-sequence NAL unit (H.264 type 10, HEVC type 36) in the packet's own
// framing. False (and `out` untouched) when it is not a keyframe a sequence may start with.
inline bool withEndOfSequence(Codec c, int lengthSize, const uint8_t* p, size_t n, std::vector<uint8_t>& out) {
    if (!startsSequence(c, lengthSize, p, n)) return false;
    const uint8_t h264[] = {0x0a};
    const uint8_t hevc[] = {0x48, 0x01};  // type 36, layer 0, temporal id 0
    const uint8_t* eos = c == Codec::H264 ? h264 : hevc;
    const size_t eosLen = c == Codec::H264 ? 1 : 2;
    out.assign(p, p + n);
    if (lengthSize > 0) {
        for (int k = lengthSize - 1; k >= 0; --k) out.push_back(static_cast<uint8_t>((eosLen >> (8 * k)) & 0xff));
    } else {
        out.insert(out.end(), {0, 0, 0, 1});
    }
    out.insert(out.end(), eos, eos + eosLen);
    return true;
}

// The keyframe index answers "the keyframe at or before t" only for the part of the file it covers. Its
// last entry may be just where the demuxer has read up to (fragmented MP4 with a complete sidx: the
// fragments are indexed when read; MPEG-TS: indexed while reading), so a lookup that lands on the last
// entry is trusted only when that entry lies within `slack` of the stream's end (endTs <= 0: unknown).
// Untrusted: seek and look at the packet itself.
inline bool indexEntryTrusted(bool isLastEntry, int64_t lastTs, int64_t endTs, int64_t slack) {
    return !isLastEntry || (endTs > 0 && slack >= 0 && lastTs >= endTs - slack);
}

}  // namespace pixelvr::keyframe_feed
