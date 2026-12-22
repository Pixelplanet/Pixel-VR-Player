#pragma once

// The performance overlay (Settings > Debug Statistics) as composition layers over the screens: where its
// text stands, the image it is drawn into and how many layers a frame may have. Pure: the renderer draws
// with it and tools/ui_color_test.cpp / tools/music_shimmer_test.cpp --stats check it.
//
// The text is head-locked and was always drawn per eye with the same offset from that eye (no parallax
// between the eyes), so its layer is one quad per eye, fixed to that eye: the text stays exactly where the
// eye buffers show it, at whatever distance the quad stands.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace pixelvr::stats {

// The first line's start on the plane 1 m in front of the eye, the line height there, line to line.
constexpr float kTextX = -0.24f;
constexpr float kTextY = 0.24f;
constexpr float kLineH = 0.032f;
constexpr float kLineStep = 1.35f;  // x the line height

// The quads' distance: nearer than every other layer (the controller models' quads are clamped to 0.2 m),
// as SteamVR depth-tests layers against the ones submitted before them.
constexpr float kDist = 0.19f;

// The image (made when the overlay first needs it, released when it is switched off).
constexpr int kImageW = 1536;
constexpr int kImageH = 1024;
constexpr float kTexelsPerDegree = 28.0f;  // as every layer: about 1.3x the display's density

// A rectangle on the plane 1 m in front of the eye and the pixels it is drawn into.
struct Window {
    float cx = 0.0f, cy = 0.0f, hw = 0.0f, hh = 0.0f;
    int pw = 0, ph = 0;
};

// The window round text that covers x0..x1, y0..y1: two transparent texels on every side (the compositor
// cuts a layer's outline hard), whole pixels, scaled down when it would not fit the image.
inline Window windowFor(float x0, float y0, float x1, float y1) {
    Window w;
    if (!(x1 > x0) || !(y1 > y0)) return w;
    constexpr int kMargin = 2;
    float perMetre = kTexelsPerDegree * 57.2958f;
    // (One texel of the image stays free on the right and below: cleared with the window, see recordView.)
    perMetre = std::min(perMetre, static_cast<float>(kImageW - 2 - 2 * kMargin) / (x1 - x0));
    perMetre = std::min(perMetre, static_cast<float>(kImageH - 2 - 2 * kMargin) / (y1 - y0));
    w.pw = std::min(static_cast<int>(std::ceil((x1 - x0) * perMetre)) + 2 * kMargin, kImageW - 1);
    w.ph = std::min(static_cast<int>(std::ceil((y1 - y0) * perMetre)) + 2 * kMargin, kImageH - 1);
    w.cx = 0.5f * (x0 + x1);
    w.cy = 0.5f * (y0 + y1);
    w.hw = 0.5f * static_cast<float>(w.pw) / perMetre;
    w.hh = 0.5f * static_cast<float>(w.ph) / perMetre;
    return w;
}

constexpr int kLayers = 2;  // one per eye

// What a screen adds to the frame: a layer, or one per eye for 3D, and the slideshow's progress bar.
constexpr int screenLayers(bool stereo, bool progressBar) { return (stereo ? 2 : 1) + (progressBar ? 1 : 0); }

// Whether the overlay's layers still fit beside `others` (the eye buffers' projection layer included).
constexpr bool fits(int others, uint32_t maxLayers) {
    return others >= 1 && static_cast<uint32_t>(others + kLayers) <= maxLayers;
}

}  // namespace pixelvr::stats
