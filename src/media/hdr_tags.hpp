#pragma once

#include "media/hdr_tone.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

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

// The YCbCr matrix a frame is decoded with (docs/HDR_TO_SDR.md section 6): the frame's own
// colorspace tag, else the stream's; when neither is tagged, BT.2020 for an HDR (PQ / HLG)
// picture whatever its size, else `sdrGuess` (the caller's SDR rule: today 10-bit UHD is
// BT.2020, anything else BT.709). The transfer behind the HDR rule is the stream's (SEI
// 147-corrected at open), else the frame's own tag. Returns an AVCOL_SPC_* value.
int hdrMatrixColorspace(const AVFrame& frame, const AVCodecParameters* par, const HdrInfo& streamHdr,
                        int sdrGuess);

// SEI 147 (alternative transfer) says HLG, which wins over the header (design section 6): the
// transfer becomes HLG and the primaries are re-evaluated with it (untagged primaries with PQ /
// HLG are BT.2020). `par` may be nullptr (the primaries are then untagged).
void hdrApplyHlgSei(HdrInfo& hdr, const AVCodecParameters* par);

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

// True when the stream may carry the HDR SEI messages and its packets are worth scanning (HEVC,
// tagged PQ / HLG / "BT.2020 10-bit", or untagged 10-bit). SDR BT.709 never scans.
bool hdrMayCarrySei(const AVCodecParameters* par);
// The NAL length size of the stream's packets (hvcC extradata: 1..4); 0 = Annex B start codes.
int hdrSeiLenSize(const AVCodecParameters* par);

// The tags for a CPU picture of one decoded frame (thumbnail, hover preview): the stream's tags
// with the SEI scan's findings (147 says HLG, the peak messages fill a missing peak), the frame's
// own tags, and the peak from the frame's side data when the stream had none. Dolby Vision
// without a base layer: none (not converted).
HdrInfo hdrPictureTags(const AVStream& stream, const AVFrame& frame, const HdrSeiScan& scan);

// Scales one decoded frame to dstW x dstH RGBA, as the CPU picture paths do. SDR frames (no PQ /
// HLG tag) take the plain sws_scale call, unchanged, bit for bit. HDR frames go to RGB48 with the
// source matrix and range set (sws_setColorspaceDetails), then through the curves, so the 10-bit
// signal is not cut to 8 bits before the conversion (docs/HDR_TO_SDR.md section 1). The matrix is
// the one the screen decodes with (hdrMatrixColorspace: the frame's tag, else the stream's —
// `par`, may be nullptr — else BT.2020 for HDR), not the primaries'. `srcW` / `srcH` are the
// source rectangle (a stereo frame's eye may be half of it). `gain` is the brightness (1 = normal).
// False when the scale failed; outRgba is then left untouched.
bool scaleVideoToRgba(const AVFrame& frame, const AVCodecParameters* par, int srcW, int srcH, int dstW, int dstH,
                      const HdrInfo& hdr, float gain, std::vector<uint8_t>& outRgba);

}  // namespace pixelvr
