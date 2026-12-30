// Interlaced H.264 behind the decoder choice (src/media/decoder_policy.hpp section 8): the sequence
// parameter set says whether the stream is interlaced (frame_mbs_only_flag = 0), and the engine reads
// it from the stream before any decoder is opened - the extradata (MP4 / MKV: avcC) or the first
// packets (MPEG-TS: Annex B), never by opening and closing a hardware decoder to find out. Pure byte
// work, no FFmpeg, so tools/decoder_policy_test checks it.
#pragma once

#include <cstddef>
#include <cstdint>

namespace pixelvr::h264sps {

// What the sequence parameters say about the picture structure.
enum class Interlace { Unknown = 0, Progressive = 1, Interlaced = 2 };

struct SpsInfo {
    Interlace interlace = Interlace::Unknown;
    bool mbAdaptiveFrameField = false;  // MBAFF (else PAFF) when interlaced
    int codedWidth = 0;                 // in pixels, macroblock-aligned (no cropping applied)
    int codedHeight = 0;
};

// A bit reader over a NAL payload, most significant bit first (H.264 7.3.1).
class Bits {
public:
    Bits(const uint8_t* data, size_t size) : d_(data), n_(size) {}
    bool more() const { return pos_ < n_ * 8; }
    uint32_t bit() {
        if (!more()) return 0;
        const uint32_t b = (d_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1u;
        ++pos_;
        return b;
    }
    uint32_t bits(int n) {
        uint32_t v = 0;
        while (n-- > 0) v = (v << 1) | bit();
        return v;
    }
    uint32_t ue() {
        int zeros = 0;
        while (more() && bit() == 0 && zeros < 31) ++zeros;
        return (1u << zeros) - 1u + bits(zeros);
    }
    int32_t se() {
        const uint32_t k = ue();
        return (k & 1u) ? static_cast<int32_t>((k + 1) / 2) : -static_cast<int32_t>(k / 2);
    }

private:
    const uint8_t* d_;
    size_t n_;
    size_t pos_ = 0;  // in bits
};

// One scaling list (H.264 7.3.2.1.1.1): only skipped over, the values are not needed here.
inline void skipScalingList(Bits& b, int size) {
    int lastScale = 8, nextScale = 8;
    for (int j = 0; j < size; ++j) {
        if (nextScale != 0) {
            const int32_t delta = b.se();
            nextScale = (lastScale + delta + 256) % 256;
        }
        lastScale = nextScale == 0 ? lastScale : nextScale;
    }
}

// Parses one SPS NAL unit (header byte included, emulation prevention bytes still in) up to
// frame_mbs_only_flag - everything the decoder choice needs. False when the unit is not a readable
// SPS. The bit reader runs off the end gracefully (reads 0), so a truncated unit simply answers
// "unknown" rather than crashing.
inline bool parseSps(const uint8_t* nal, size_t n, SpsInfo& out) {
    if (nal == nullptr || n < 4 || (nal[0] & 0x1f) != 7) return false;
    // RBSP: drop the emulation prevention bytes (00 00 03 -> 00 00).
    uint8_t rbsp[1024];
    if (n - 1 > sizeof(rbsp)) return false;
    size_t m = 0;
    int zeros = 0;
    for (size_t i = 1; i < n; ++i) {
        if (zeros >= 2 && nal[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = nal[i] == 0 ? zeros + 1 : 0;
        rbsp[m++] = nal[i];
    }
    Bits b(rbsp, m);
    const uint32_t profileIdc = b.bits(8);
    b.bits(8);   // constraint flags
    b.bits(8);   // level_idc
    b.ue();      // seq_parameter_set_id
    uint32_t chromaFormatIdc = 1;
    const bool highProfile = profileIdc == 100 || profileIdc == 110 || profileIdc == 122 || profileIdc == 244 ||
                             profileIdc == 44 || profileIdc == 83 || profileIdc == 86 || profileIdc == 118 ||
                             profileIdc == 128 || profileIdc == 138 || profileIdc == 139 || profileIdc == 134 ||
                             profileIdc == 135;
    if (highProfile) {
        chromaFormatIdc = b.ue();
        if (chromaFormatIdc == 3) b.bit();  // separate_colour_plane_flag
        b.ue();                             // bit_depth_luma_minus8
        b.ue();                             // bit_depth_chroma_minus8
        b.bit();                            // qpprime_y_zero_transform_bypass_flag
        if (b.bit()) {                      // seq_scaling_matrix_present_flag
            const int count = chromaFormatIdc == 3 ? 12 : 8;
            for (int i = 0; i < count; ++i) {
                if (b.bit()) skipScalingList(b, i < 6 ? 16 : 64);
            }
        }
    }
    b.ue();  // log2_max_frame_num_minus4
    const uint32_t pocType = b.ue();
    if (pocType == 0) {
        b.ue();  // log2_max_pic_order_cnt_lsb_minus4
    } else if (pocType == 1) {
        b.bit();   // delta_pic_order_always_zero_flag
        b.se();    // offset_for_non_ref_pic
        b.se();    // offset_for_top_to_bottom_field
        const uint32_t cycle = b.ue();
        if (cycle > 255) return false;
        for (uint32_t i = 0; i < cycle; ++i) b.se();  // offset_for_ref_frame[i]
    }
    b.ue();  // max_num_ref_frames
    b.bit();  // gaps_in_frame_num_value_allowed_flag
    const uint32_t widthMbs = b.ue() + 1;   // pic_width_in_mbs_minus1
    const uint32_t heightMapUnits = b.ue() + 1;  // pic_height_in_map_units_minus1
    if (widthMbs > 8192 / 16 || heightMapUnits > 8192 / 16) return false;
    const uint32_t frameMbsOnly = b.bit();
    out.interlace = frameMbsOnly ? Interlace::Progressive : Interlace::Interlaced;
    out.mbAdaptiveFrameField = frameMbsOnly ? false : b.bit() != 0;
    out.codedWidth = static_cast<int>(widthMbs * 16);
    out.codedHeight = static_cast<int>((frameMbsOnly ? 1 : 2) * heightMapUnits * 16);
    (void)chromaFormatIdc;
    return true;
}

// Calls f(nal, n) for each NAL unit of a length-prefixed (avcC style, lengthSize > 0) or Annex B
// (lengthSize == 0) buffer, header byte included. False on a malformed buffer.
template <class F>
bool forEachNalUnit(int lengthSize, const uint8_t* p, size_t n, F f) {
    if (p == nullptr) return false;
    if (lengthSize > 0) {
        size_t i = 0;
        while (i < n) {
            if (n - i < static_cast<size_t>(lengthSize)) return false;
            size_t len = 0;
            for (int k = 0; k < lengthSize; ++k) len = (len << 8) | p[i + static_cast<size_t>(k)];
            i += static_cast<size_t>(lengthSize);
            if (len == 0 || len > n - i) return false;
            f(p + i, len);
            i += len;
        }
        return true;
    }
    // Annex B: 00 00 01 (or 00 00 00 01) before each unit.
    bool any = false;
    size_t i = 0;
    while (i + 3 <= n) {
        size_t start = i;
        while (start + 3 <= n && !(p[start] == 0 && p[start + 1] == 0 && p[start + 2] == 1)) ++start;
        if (start + 3 > n) break;
        const size_t begin = start + 3;
        size_t end = begin;
        while (end + 3 <= n && !(p[end] == 0 && p[end + 1] == 0 && p[end + 2] == 1)) ++end;
        if (end + 3 > n) end = n;
        size_t stop = end;
        while (stop > begin && p[stop - 1] == 0) --stop;  // trailing zero of a 4-byte start code
        if (stop > begin) {
            f(p + begin, stop - begin);
            any = true;
        }
        i = end;
    }
    return any;
}

// The SPS units of an avcC extradata record (MP4 / MKV): configurationVersion, profile, compatibility,
// level, lengthSizeMinusOne, then the counted SPS units with 2-byte lengths. False when the record is
// not an avcC.
template <class F>
bool forEachAvcCSps(const uint8_t* extra, size_t n, F f) {
    if (extra == nullptr || n < 7 || extra[0] != 1) return false;
    const int numSps = extra[5] & 0x1f;
    size_t i = 6;
    for (int s = 0; s < numSps; ++s) {
        if (i + 2 > n) return false;
        const size_t len = (static_cast<size_t>(extra[i]) << 8) | extra[i + 1];
        i += 2;
        if (len == 0 || i + len > n) return false;
        f(extra + i, len);
        i += len;
    }
    return true;
}

// The first readable SPS of an extradata buffer, whatever its framing (avcC record, or Annex B units
// as some Matroska / raw streams carry). False when there is none.
inline bool firstSpsInExtradata(const uint8_t* extra, size_t n, SpsInfo& out) {
    if (extra == nullptr || n == 0) return false;
    bool found = false;
    const auto tryUnit = [&](const uint8_t* nal, size_t len) {
        if (!found && (nal[0] & 0x1f) == 7) found = parseSps(nal, len, out);
    };
    if (extra[0] == 1) {
        forEachAvcCSps(extra, n, tryUnit);
    } else {
        forEachNalUnit(0, extra, n, tryUnit);
    }
    return found;
}

}  // namespace pixelvr::h264sps
