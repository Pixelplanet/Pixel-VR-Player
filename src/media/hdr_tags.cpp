#include "media/hdr_tags.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/codec_par.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixfmt.h>
}

namespace pixelvr {

namespace {

HdrInfo::Transfer transferOf(AVColorTransferCharacteristic trc) {
    switch (trc) {
        case AVCOL_TRC_SMPTE2084: return HdrInfo::Transfer::Pq;
        case AVCOL_TRC_ARIB_STD_B67: return HdrInfo::Transfer::Hlg;
        default: return HdrInfo::Transfer::None;  // anything else is SDR
    }
}

bool trcTagged(AVColorTransferCharacteristic t) {
    return t != AVCOL_TRC_UNSPECIFIED && t != AVCOL_TRC_RESERVED && t != AVCOL_TRC_RESERVED0;
}

bool priTagged(AVColorPrimaries p) {
    return p != AVCOL_PRI_UNSPECIFIED && p != AVCOL_PRI_RESERVED && p != AVCOL_PRI_RESERVED0;
}

// Primaries: BT.2020 runs the matrix; untagged with PQ / HLG is BT.2020; anything else is BT.709.
bool bt2020Of(AVColorPrimaries p, HdrInfo::Transfer transfer) {
    return p == AVCOL_PRI_BT2020 || (!priTagged(p) && transfer != HdrInfo::Transfer::None);
}

int masteringMaxOf(const AVMasteringDisplayMetadata* m) {
    if (!m || !m->has_luminance || m->max_luminance.num <= 0 || m->max_luminance.den <= 0) return 0;
    return static_cast<int>(m->max_luminance.num / m->max_luminance.den + 0.5);
}

int contentMaxOf(const AVContentLightMetadata* c) {
    return c ? static_cast<int>(c->MaxCLL) : 0;
}

const AVPacketSideData* streamSideData(const AVStream* stream, AVPacketSideDataType type) {
    if (!stream || !stream->codecpar) return nullptr;
    return av_packet_side_data_get(stream->codecpar->coded_side_data, stream->codecpar->nb_coded_side_data, type);
}

// Side data is only read when it is at least as large as the struct (picture_decoder.cpp does
// the same); a truncated record must not be cast.
template <typename T>
const T* packetDataAs(const AVPacketSideData* sd) {
    return sd && sd->size >= sizeof(T) ? reinterpret_cast<const T*>(sd->data) : nullptr;
}

template <typename T>
const T* frameDataAs(const AVFrameSideData* sd) {
    return sd && sd->size >= sizeof(T) ? reinterpret_cast<const T*>(sd->data) : nullptr;
}

// NAL payload without emulation-prevention bytes (00 00 03 -> 00 00), as in media_engine.cpp.
std::vector<uint8_t> rbsp(const uint8_t* p, size_t n) {
    std::vector<uint8_t> out;
    out.reserve(n);
    int zeros = 0;
    for (size_t i = 0; i < n; ++i) {
        if (zeros >= 2 && p[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = p[i] == 0 ? zeros + 1 : 0;
        out.push_back(p[i]);
    }
    return out;
}

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

// One SEI NAL (header removed): reads payloads 137 (mastering display), 144 (content light
// level) and 147 (alternative transfer). All their fields are whole bytes, big-endian.
void scanSei(const std::vector<uint8_t>& r, HdrSeiScan& out) {
    size_t i = 0;
    while (i + 2 <= r.size() && r[i] != 0x80) {
        uint32_t type = 0, size = 0;
        while (i < r.size() && r[i] == 0xFF) type += 255, ++i;
        if (i >= r.size()) break;
        type += r[i++];
        while (i < r.size() && r[i] == 0xFF) size += 255, ++i;
        if (i >= r.size()) break;
        size += r[i++];
        if (i + size > r.size()) break;
        const uint8_t* p = r.data() + i;
        if (type == 137 && size >= 24) {
            // 3 primaries (x, y) + white point (x, y), then max / min luminance, u(32) each,
            // in units of 0.0001 cd/m2.
            out.masteringMax = static_cast<int>(be32(p + 16) / 10000u);
        } else if (type == 144 && size >= 2) {
            out.maxCll = (static_cast<int>(p[0]) << 8) | p[1];  // cd/m2
        } else if (type == 147 && size >= 1) {
            if (p[0] == 18) out.hlg = true;  // ARIB STD-B67: HLG, whatever the header says
        }
        i += size;
    }
}

}  // namespace

HdrInfo hdrStreamTags(const AVCodecParameters* par, const AVStream* stream) {
    HdrInfo h;
    if (!par) return h;
    h.transfer = transferOf(par->color_trc);
    h.bt2020 = bt2020Of(par->color_primaries, h.transfer);
    int maxCll = 0, mastering = 0;
    if (const auto* c = packetDataAs<AVContentLightMetadata>(
            streamSideData(stream, AV_PKT_DATA_CONTENT_LIGHT_LEVEL))) {
        maxCll = contentMaxOf(c);
    }
    if (const auto* m = packetDataAs<AVMasteringDisplayMetadata>(
            streamSideData(stream, AV_PKT_DATA_MASTERING_DISPLAY_METADATA))) {
        mastering = masteringMaxOf(m);
    }
    h.peak = hdrCombinePeak(maxCll, mastering);
    return h;
}

HdrInfo hdrFrameTags(const AVFrame& frame, const AVCodecParameters* par, const HdrInfo& streamTags,
                     bool hardware) {
    HdrInfo h = streamTags;  // the peak is fixed at open (no pumping)
    if (hardware) {
        // The stream's tag first (the V4L2 wrapper copies the driver's values, and V4L2 has no
        // HLG value at all), else the frame's. The stream's transfer may have been corrected by
        // the SEI scan at open (SEI 147 wins over the header).
        const bool streamSays = (par && trcTagged(par->color_trc)) || streamTags.transfer != HdrInfo::Transfer::None;
        if (streamSays) return h;
        h.transfer = transferOf(frame.color_trc);
        h.bt2020 = bt2020Of(frame.color_primaries, h.transfer);
        return h;
    }
    // Software: the frame's own tag wins (the decoder applies SEI 147), else the stream's.
    if (trcTagged(frame.color_trc)) {
        h.transfer = transferOf(frame.color_trc);
        h.bt2020 = bt2020Of(priTagged(frame.color_primaries) ? frame.color_primaries
                                                             : (par ? par->color_primaries : AVCOL_PRI_UNSPECIFIED),
                            h.transfer);
    }
    return h;
}

int hdrFramePeak(const AVFrame& frame) {
    int maxCll = 0, mastering = 0;
    if (const auto* c = frameDataAs<AVContentLightMetadata>(
            av_frame_get_side_data(&frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL))) {
        maxCll = contentMaxOf(c);
    }
    if (const auto* m = frameDataAs<AVMasteringDisplayMetadata>(
            av_frame_get_side_data(&frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA))) {
        mastering = masteringMaxOf(m);
    }
    return hdrCombinePeak(maxCll, mastering);
}

bool hdrDolbyVisionNoBaseRecord(const uint8_t* record, size_t size) {
    // The side data holds an AVDOVIDecoderConfigurationRecord (libavcodec/packet.h).
    if (!record || size < sizeof(AVDOVIDecoderConfigurationRecord)) return false;
    const auto* r = reinterpret_cast<const AVDOVIDecoderConfigurationRecord*>(record);
    return r->dv_bl_signal_compatibility_id == 0 && (r->dv_profile == 5 || r->dv_profile == 10);
}

bool hdrDolbyVisionNoBase(const AVStream* stream) {
    const AVPacketSideData* sd = streamSideData(stream, AV_PKT_DATA_DOVI_CONF);
    return sd && hdrDolbyVisionNoBaseRecord(sd->data, sd->size);
}

void hdrScanPacket(const uint8_t* data, size_t size, int lenSize, HdrSeiScan& out) {
    auto nal = [&](const uint8_t* p, size_t len) {
        if (len < 3) return;
        const int t = (p[0] >> 1) & 0x3f;  // HEVC NAL type
        if (t != 39 && t != 40) return;    // prefix / suffix SEI
        scanSei(rbsp(p + 2, len - 2), out);
    };
    if (lenSize > 0) {
        size_t i = 0;
        while (i + static_cast<size_t>(lenSize) <= size) {
            size_t len = 0;
            for (int k = 0; k < lenSize; ++k) len = (len << 8) | data[i + static_cast<size_t>(k)];
            i += static_cast<size_t>(lenSize);
            if (len == 0 || i + len > size) break;
            nal(data + i, len);
            i += len;
        }
        return;
    }
    size_t i = 0;
    auto start = [&](size_t at) { return at + 3 <= size && data[at] == 0 && data[at + 1] == 0 && data[at + 2] == 1; };
    while (i + 3 <= size && !start(i)) ++i;
    while (i + 3 <= size) {
        const size_t b = i + 3;
        size_t e = b;
        while (e + 3 <= size && !start(e)) ++e;
        size_t end = e + 3 <= size ? e : size;
        while (end > b && data[end - 1] == 0) --end;  // trailing zero of a 4-byte start code
        nal(data + b, end - b);
        i = e;
    }
}

}  // namespace pixelvr
