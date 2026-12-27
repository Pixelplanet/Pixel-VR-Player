#pragma once
// Picture decoding for the picture screens and the file browser's picture thumbnails: JPEG, PNG, GIF
// (animated), WebP (still), AVIF and HEIC / HEIF (single image, or a grid of tiles), from a local file,
// an encrypted vault file (.pvrv) or a network share (smb://, sftp://, dav://, davs://).
//
// The whole file is read into memory first (a picture is needed whole anyway; a network drop then ends
// the load cleanly instead of in the middle of FFmpeg's reader), then decoded with FFmpeg's software
// decoders, scaled with swscale to what a screen can show, and turned upright (EXIF / HEIF orientation,
// plus the user's own 90-degree steps). All of it is meant for a worker thread, never the frame thread.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "util/lens_shape.hpp"

struct AVStream;
struct AVFrame;

namespace pixelvr {

struct PictureFrame {
    std::vector<uint8_t> rgba;  // width * height * 4, composited on black (alpha 255)
    int durationMs = 100;       // animated picture: how long this frame shows
};

enum class PictureProjectionHint {
    Flat = 0,
    Equirect360 = 1,
    Equirect180 = 2,
};

enum class PictureErrorKind {
    None = 0,
    Cancelled,
    Network,        // the share could not be reached / the connection dropped
    LoginRequired,  // the share wants a (new) login
    Unsupported,    // a format we cannot decode (animated WebP, no decoder for it)
    TooLarge,       // file bigger than kMaxPictureFileBytes
    Corrupt,        // unreadable or damaged file
};

struct DecodedPicture {
    int width = 0;                  // upright, scaled size of every frame
    int height = 0;
    int sourceWidth = 0;            // upright size of the picture as shown, with the user's turns (before scaling)
    int sourceHeight = 0;
    int exifOrientation = 1;        // what the file asked for (1..8; 1 = none)
    // What the frames were turned by to be upright: the file's own plus the user's turns, or the
    // override; turned along with the frames (rotateDecodedQuarterTurnsCw).
    int finalOrientation = 1;
    PictureProjectionHint projectionHint = PictureProjectionHint::Flat;
    bool animated = false;          // frames.size() > 1
    bool framesTruncated = false;   // a long GIF was cut at the frame limit
    std::vector<PictureFrame> frames;
    PictureErrorKind errorKind = PictureErrorKind::None;
    std::string error;              // short text for the user (never a path or host)
    // The file as it was read: its size and, for a local file, its date (seconds); -1 when not known.
    // The player's memory of a turn is made for exactly this file (app/picture_orientation.hpp).
    long long fileSize = -1;
    long long fileMtime = -1;
};

struct PictureDecodeOptions {
    int maxDimension = 4096;          // a still fits within maxDimension x maxDimension (never enlarged)
    int maxAnimatedDimension = 2048;  // an animated picture's per-side limit (before the memory budget)
    std::size_t maxAnimatedBytes = 128ull << 20;  // all frames of an animation together
    int maxAnimatedFrames = 240;
    int extraQuarterTurnsCw = 0;      // the user's own turns, added to the file's orientation
    // 1..8: the absolute orientation to show the stored pixels in (what the player remembers for a picture
    // the user turned); it replaces the file's own orientation and extraQuarterTurnsCw. 0 = not used.
    int orientationOverride = 0;
    bool firstFrameOnly = false;      // a thumbnail: no animation
    int thumbWidth = 0;               // > 0 (with thumbHeight): cover-fit centre crop to exactly this size
    int thumbHeight = 0;
    const std::atomic<bool>* cancel = nullptr;
    std::string nameHint;             // the file's own name (VR file name rules); never logged
};

constexpr std::size_t kMaxPictureFileBytes = 256ull << 20;

// ---- pure helpers (no FFmpeg; unit-tested) ----------------------------------------------------------

// What the header bytes of a file say. `data` = the first bytes of the file (a few hundred KiB are
// enough), `size` its length.
struct PictureHeaderInfo {
    int exifOrientation = 1;  // 1..8
    bool hasOrientation = false;
    PictureProjectionHint projectionHint = PictureProjectionHint::Flat;
    bool hasProjection = false;
    bool webpAnimated = false;
};
PictureHeaderInfo parsePictureHeader(const uint8_t* data, std::size_t size);

// EXIF orientation 1..8 followed by `quarterTurnsCw` extra clockwise quarter turns (any integer).
int composeExifWithQuarterTurnsCw(int exifOrientation, int quarterTurnsCw);
// EXIF `first` applied, then `second`.
int composeExifOrientation(int first, int second);

// Card thumbnails: true when a picture of w x h would look wrong filled into tw x th (its shape differs by
// more than 15 %: portrait, square, ultra-wide). It is then fitted whole, centred on a transparent canvas
// (the card's own background shows at the sides), instead of stretched or cropped.
bool thumbnailShouldFit(int w, int h, int tw, int th);
// A 180 / 360 video's card (`projection` 1 = 360, 2 = the 180 family; one eye of the frame): the view
// straight ahead, 90 degrees wide and a 16:9 card high (about 51 degrees), not the whole eye squeezed.
// `lens` gives the span (a fisheye angle, or an equirect span other than 180 from the file's bounds;
// the default lens is 180 x 180), `eyeAspect` the eye's width / height (a fisheye circle is round
// across the width). The share of the eye's width / height to keep, centred; false for anything else.
bool vrThumbnailCrop(int projection, const LensShape& lens, double eyeAspect, double& widthShare, double& heightShare);
// The lens a VR video's card is cropped with (vrThumbnailCrop): a lens word in the name wins over
// the file's metadata, as when the file plays; the metadata's equirect bounds give the span only
// where the name says no VR word at all (a name that says VR180 / VR360 keeps its own angle, as
// when the file plays). `lowerName` is the lower-cased file name (the last path part) for the VR
// words, `nameLens` the lens word read from the name (0 = none; a network entry's is read from its
// URI, which cuts the query and percent-decodes), the rest the file's metadata hint (projection 2
// with hAngle > 0: centred bounds gave a span).
LensShape vrCardLens(const std::string& lowerName, int nameLens, int projectionHint, int hAngle, int vAngle);
// px (w x h, already scaled to fit) centred on a transparent tw x th canvas; w / h become tw / th.
void padCentreRgba(std::vector<uint8_t>& px, int& w, int& h, int tw, int th);
// The EXIF-style orientation (1..8) a video stream / frame asks for through FFmpeg's display matrix
// (a phone's portrait video is stored landscape with a 90-degree turn); 0 when it says nothing.
int sideDataOrientation(const AVStream* st, const AVFrame* fr);

// Turns an RGBA image upright by EXIF orientation 1..8 (dst is resized; dims swap for 5..8).
void applyExifOrientationRgba(const uint8_t* src, int srcW, int srcH, int exifOrientation,
                              std::vector<uint8_t>& dst, int& dstW, int& dstH);
// The same for finished frames (a user's 90-degree step on a loaded picture, no re-download).
void rotateDecodedQuarterTurnsCw(DecodedPicture& pic, int quarterTurnsCw);

// A 360 / 180 hint from a file name and the (upright) size, with the care a photo needs:
// "IMG_3600.JPG" and a plain 2:1 panorama are flat. With size 0 only unambiguous words count.
PictureProjectionHint pictureProjectionFromName(const std::string& fileName, int width = 0, int height = 0);

// Largest scale-down fit: (w, h) -> fits in maxDim x maxDim, never enlarged, both sides >= 1.
void fitWithin(int w, int h, int maxDim, int& outW, int& outH);

// ---- decoding ---------------------------------------------------------------------------------------

// An abstract way to read a file's bytes (the thumbnail cache has its own for network reads).
class PictureByteSource {
public:
    virtual ~PictureByteSource() = default;
    virtual int64_t size() const = 0;               // -1 unknown
    virtual int read(uint8_t* buf, int n) = 0;      // > 0 bytes, 0 end, < 0 error
    virtual bool cancelled() const { return false; }
};
// Reads the whole source (up to maxBytes). false = failed; `kind` says why.
bool readPictureBytes(PictureByteSource& src, std::vector<uint8_t>& out, PictureErrorKind& kind,
                      std::size_t maxBytes = kMaxPictureFileBytes);

// Decodes from memory. Returns false (out.errorKind / out.error set) when nothing could be decoded.
bool decodePictureFromMemory(const uint8_t* data, std::size_t size, const PictureDecodeOptions& opts,
                             DecodedPicture& out);

// Loads and decodes a local file, vault file (.pvrv) or network path. Blocks: worker thread only.
bool decodePicture(const std::string& path, const PictureDecodeOptions& opts, DecodedPicture& out);

}  // namespace pixelvr
