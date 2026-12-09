#pragma once
// Background picture & animated-GIF decoder (JPEG, PNG, GIF, WebP, AVIF, single
// and tiled HEIC/HEIF) over local files, encrypted vault (.pvrv), and remote
// shares (smb://, sftp://, dav://, davs://), with EXIF / HEIF orientation (1..8)
// and GPano XMP / spherical 180/360 detection.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pixelvr {

struct PictureFrame {
    std::vector<uint8_t> rgba;  // width * height * 4, composited opaque (A = 255)
    int durationMs = 100;       // animated GIF frame delay in milliseconds
};

enum class PictureProjectionHint {
    Flat = 0,
    Equirect360 = 1,
    Equirect180 = 2,
};

enum class PictureErrorKind {
    None = 0,
    Cancelled = 1,
    Network = 2,
    LoginRequired = 3,
    Unsupported = 4,
    CorruptOrUnreadable = 5,
};

struct DecodedPicture {
    int width = 0;                  // final oriented & downscaled width
    int height = 0;                 // final oriented & downscaled height
    int sourceWidth = 0;            // oriented width before downscaling
    int sourceHeight = 0;           // oriented height before downscaling
    int exifOrientation = 1;        // 1..8 detected from file metadata
    PictureProjectionHint projectionHint = PictureProjectionHint::Flat;
    bool animated = false;          // frames.size() > 1
    std::vector<PictureFrame> frames;
    PictureErrorKind errorKind = PictureErrorKind::None;
    std::string error;
};

struct PictureDecodeOptions {
    int maxDimension = 4096;                     // fit within maxDimension x maxDimension
    int maxSphereDimension = 0;                  // > maxDimension: higher horizontal cap for 180/360 stills
    int maxAnimatedDimension = 2048;             // per-axis cap for multi-frame GIFs
    std::size_t maxAnimatedBytes = 128ull << 20; // 128 MiB total RGBA cap across GIF frames
    int maxAnimatedFrames = 240;                 // max frames decoded from a long GIF
    int extraQuarterTurnsCw = 0;                 // 0..3 user 90-degree CW steps composed with EXIF
    bool firstFrameOnly = false;                 // true for card thumbnails
    int thumbWidth = 0;                          // > 0 && thumbHeight > 0: center-crop cover to card size
    int thumbHeight = 0;
    const std::atomic<bool>* cancel = nullptr;
    std::string displayNameHint;                 // decrypted/basename hint for VR filename rules
};

// Abstract random-access byte stream so ThumbnailCache's NetRead (with its own
// byte/seek accounting and decode-slot serialization) and PictureDecoder's
// direct local/vault/remote readers share the exact same decode pipeline.
class PictureByteSource {
public:
    virtual ~PictureByteSource() = default;
    virtual int64_t size() const = 0;
    virtual int read(uint8_t* buf, int n) = 0;  // >0 bytes, 0 EOF, <0 error
    virtual bool seek(int64_t pos) = 0;
    virtual bool cancelled() const { return false; }
};

struct PictureHeaderInfo {
    int exifOrientation = 1;  // 1..8
    bool hasOrientation = false;
    PictureProjectionHint projectionHint = PictureProjectionHint::Flat;
    bool hasProjection = false;
    bool webpAnimated = false;
};

// Parses EXIF (1..8), PNG eXIf, WebP EXIF, ISOBMFF/HEIF irot/imir + Exif, and
// GPano XMP metadata from an in-memory buffer or random-access source.
PictureHeaderInfo parsePictureHeaderBytes(const uint8_t* data, std::size_t size);

// Composes two EXIF orientations (1..8): applies `first` to the image, then `second`.
int composeExifOrientation(int first, int second);

// Composes EXIF orientation (1..8) with `quarterTurnsCw` (0..3, or negative for CCW).
int composeExifWithQuarterTurnsCw(int exifOrientation, int quarterTurnsCw);

// Transforms an RGBA image in place or into a new buffer according to EXIF 1..8.
void applyExifOrientationRgba(const uint8_t* src, int srcW, int srcH,
                              int exifOrientation,
                              std::vector<uint8_t>& dst, int& dstW, int& dstH);

// Rotates already-decoded picture frames in memory by `quarterTurnsCw` (90-degree CW steps).
void rotatePictureFramesQuarterTurnsCw(std::vector<PictureFrame>& frames,
                                       int& width, int& height,
                                       int quarterTurnsCw);

// Photo-safe 180 / 360 filename detection (avoids false positives on camera
// names like IMG_3600.JPG or cropped 2:1 flat panoramas without VR tokens).
// Pass orientedWidth/Height = 0 before decode to match only unambiguous tokens
// (vr360, 360vr, vr180, 180vr, equirect, photosphere).
PictureProjectionHint detectPictureProjectionFromName(const std::string& fileName,
                                                      int orientedWidth = 0,
                                                      int orientedHeight = 0);

// Decodes from an abstract byte source. Optional `takeSlot`/`giveSlot` callbacks
// let ThumbnailCache serialize CPU decoding with its local worker slot.
bool decodePictureFromSource(PictureByteSource& source,
                             const PictureDecodeOptions& opts,
                             DecodedPicture& out,
                             const std::function<bool()>& takeSlot = {},
                             const std::function<void()>& giveSlot = {});

// Decodes a picture from a local path, encrypted vault (.pvrv) path, or network
// share URI (smb://, sftp://, dav://, davs://). Safe to run on any worker thread.
bool decodePicture(const std::string& path,
                   const PictureDecodeOptions& opts,
                   DecodedPicture& out);

}  // namespace pixelvr
