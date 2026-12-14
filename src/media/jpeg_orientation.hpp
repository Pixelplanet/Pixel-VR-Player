#pragma once
// Writing a picture's orientation into a JPEG without touching its pixels: the standard EXIF Orientation
// tag (0x0112) is changed in place, or the APP1 Exif segment is rewritten / inserted. Only bytes before the
// start of the scan change; the compressed picture data is never read or re-encoded. The planner here is
// pure (bytes in, a plan out; no file access, no FFmpeg); picture_orientation_writer.cpp carries a plan out
// on a local file or a network share.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pixelvr {

struct JpegOrientationPlan {
    enum class Kind {
        Refuse,    // not changed: `why` says what stopped it (the player then remembers the turn itself)
        NoChange,  // the file already reads as the target
        Edit,      // replace file bytes [offset, offset + oldLen) by `replacement`
    };
    Kind kind = Kind::Refuse;
    const char* why = "";
    int current = 1;  // the orientation the player's reader finds in the file now (1 = none)
    std::size_t offset = 0;
    std::size_t oldLen = 0;
    std::vector<uint8_t> replacement;  // the same length as oldLen: an in-place patch (the tag only)
    bool sameLength() const { return replacement.size() == oldLen; }
};

// `data` = the file's first bytes, at least up to the start of the scan (a header is rarely over a few
// hundred KiB; the caller reads min(size, kJpegPlanHeaderBytes)); `n` its length. `target` 1..8 is the
// EXIF orientation the file should read as. The edit is the first Exif segment that has an Orientation
// tag (the one the player's own reader uses), else the first Exif segment (a tag is added to its first
// IFD), else a new Exif segment after SOI / a leading JFIF segment.
constexpr std::size_t kJpegPlanHeaderBytes = 1u << 20;
JpegOrientationPlan planJpegOrientation(const uint8_t* data, std::size_t n, int target);

}  // namespace pixelvr
