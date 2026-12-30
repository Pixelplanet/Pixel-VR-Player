#pragma once
// Telling 3D / VR layouts apart when the file name doesn't say: from the
// container's stereo / spherical metadata, or from the picture itself.

#include <string>

struct AVStream;
struct AVFrame;

namespace pixelvr {

// Values follow VulkanRenderer's modes; -1 = unknown.
struct FormatHint {
    int projection = -1;  // 0 flat, 1 360, 2 180
    int stereo = -1;      // 0 mono, 1 side-by-side, 2 top-bottom
    // The equirect span the container's bounds say, in degrees (0 = nothing said / 180):
    // set only for centred bounds under 300° across, with projection 2.
    int hAngle = 0;
    int vAngle = 0;
    bool rightFirst = false;  // stereo 1 / 2: the right eye's picture is the left / upper one
};

// MKV StereoMode / MP4 st3d+sv3d, as FFmpeg exports them.
FormatHint formatFromMetadata(const AVStream* stream);

// Compares the frame's halves: a stereo pair's halves are nearly the same
// picture (shifted by the eyes' disparity), a normal frame's are not.
// Returns 0 mono, 1 side-by-side, 2 top-bottom, -1 too little detail to tell.
// `score` (optional) receives {side-by-side, top-bottom} similarity scores.
int stereoFromPicture(const AVFrame* frame, float* scores = nullptr);
// The layout a file name says (lower-case name, no folders): the same rules as the player's own guess
// when it opens a file. 1 side-by-side (also "3d" and VR180 names), 2 top-bottom, -1 the name says nothing.
int stereoFromName(const std::string& lowerName);
// "_3dv" as a word of its own: the views one above the other ("_3dh": side by side). Not "3dvideo".
bool nameSays3dVertical(const std::string& lowerName);

}  // namespace pixelvr
