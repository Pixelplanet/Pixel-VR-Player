#pragma once

#include "media/hdr_tone.hpp"

#include <cstddef>
#include <cstdint>

struct AVFrame;
struct AVStream;
struct AVCodecParameters;

// The HDR tags from the file to the renderer (docs/HDR_TO_SDR.md section 6). FFmpeg-dependent;
// the conversion itself is in hdr_tone.hpp.
namespace pixelvr {

// The stream's tags at open: the header's transfer and primaries, the peak from the container's
// side data (mastering display / content light level).
HdrInfo hdrStreamTags(const AVCodecParameters* par, const AVStream* stream);

// One frame's tags. Software decode: the frame's own tag wins (the decoder applies SEI 147,
// alternative transfer), else the stream's. Hardware: the stream's first (the V4L2 wrapper copies
// the driver's values, and V4L2 has no HLG value), else the frame's; the stream's transfer may
// have been corrected by the SEI scan at open. The peak is the stream's (fixed at open, no
// pumping); hdrFramePeak is only for the first software frame.
HdrInfo hdrFrameTags(const AVFrame& frame, const AVCodecParameters* par, const HdrInfo& streamTags,
                     bool hardware);

// The peak in a decoded frame's side data (software decoders): mastering display and content
// light level, combined (hdrCombinePeak). 0 = none.
int hdrFramePeak(const AVFrame& frame);

// Dolby Vision without a compatible base layer (profile 5 / 10, base-layer compatibility 0):
// not converted, whatever the other tags say. Reads the stream's DOVI configuration side data.
bool hdrDolbyVisionNoBase(const AVStream* stream);
// The same check on a raw AVDOVIDecoderConfigurationRecord (tests).
bool hdrDolbyVisionNoBaseRecord(const uint8_t* record, size_t size);

// The result of scanning the first packets for the HDR SEI messages (HEVC): the peak from
// payload 137 (mastering display) / 144 (content light level), and payload 147 (alternative
// transfer) saying HLG, which wins over the header's "BT.2020 10-bit".
struct HdrSeiScan {
    int maxCll = 0;       // payload 144, cd/m2
    int masteringMax = 0;  // payload 137, cd/m2
    bool hlg = false;      // payload 147 says ARIB STD-B67
    int peak() const { return hdrCombinePeak(maxCll, masteringMax); }
};
// One packet (length-prefixed when lenSize > 0, else Annex B start codes), like the frame-packing
// scan in media_engine.cpp. Reads payloads 137 / 144 / 147; later payloads add to what earlier
// ones found (both peak messages may appear).
void hdrScanPacket(const uint8_t* data, size_t size, int lenSize, HdrSeiScan& out);

}  // namespace pixelvr
