#pragma once

// The main menu's (the "hub's") Now Playing strip and the music side panel's place beside the hub, in panel
// metres (origin = the hub's centre, y up). Pure: the renderer draws and hit-tests with it, music_test checks it.
//
// The strip is a 10 cm row fused to the hub's BOTTOM edge while background music plays, under every tab's content
// and status line (at the top it would cover the file browser's two header rows). It is the dock's strip
// (gfx/dock_layout.hpp: the same sizes, icons, targets and tooltip) on a wider plate: cover, title / artist, the
// seek bar with its time, then Stop (only here: the dock has its own), a gap, |< || >|, and at the far right end
// the side panel's button. The panel itself stands right of the hub, on the same
// surface, with the dock's seam between them.

#include "gfx/dock_layout.hpp"

#include <algorithm>
#include <cmath>

namespace pixelvr::hub_strip {

// ---- The hub's glass ----
constexpr float kHubHalfW = 0.90f;  // 1.80 m
constexpr float kHubHalfH = 0.56f;  // 1.12 m

// ---- The strip ----
constexpr float kH = dock::kMusicStripH;
constexpr float kCy = -kHubHalfH - 0.5f * kH;
constexpr float kBottom = -kHubHalfH - kH;
// The hub's glass with the strip under it (one slab).
constexpr dock::Rect hubOutline(bool stripOn) {
    const float extra = stripOn ? kH : 0.0f;
    return dock::Rect{0.0f, -0.5f * extra, kHubHalfW, kHubHalfH + 0.5f * extra};
}
// The dock's places, as far from the hub's edges as they are from the dock's.
constexpr float kEdge = kHubHalfW - dock::kDockHalfW;
constexpr float kCoverX = dock::kMusicStripCoverX - kEdge;
constexpr float kCoverHalf = dock::kMusicStripCoverHalf;
constexpr float kTextL = dock::kMusicStripTextL - kEdge;
constexpr float kTextR = dock::kMusicStripTextR - kEdge;
constexpr float kTitleDy = dock::kMusicStripTitleDy;    // title centre above the strip's centre
constexpr float kArtistDy = dock::kMusicStripArtistDy;  // artist centre
// The cover and the title are a second, bigger target for the panel button's action, as on the dock.
constexpr float kInfoL = dock::kMusicStripInfoL - kEdge;
// The seek bar and the time right of it.
constexpr float kTrackL = dock::kMusicStripTrackL - kEdge;
constexpr float kTrackR = 0.088f;
// Stop, |<, || / >, >|. Stop ends the music: it stands apart, so that it is not hit by accident on the way to |<.
constexpr int kButtons = 4;
constexpr float kBtnX[kButtons] = {0.322f, dock::kMusicStripBtnX[0] + kEdge, dock::kMusicStripBtnX[1] + kEdge,
                                   dock::kMusicStripBtnX[2] + kEdge};
constexpr float kBtnR = dock::kMusicStripBtnR;
constexpr float kBtnHitR = dock::kMusicStripBtnHitR;
constexpr float kStopGap = 0.050f;  // at least this between Stop's target and Previous's
// The side panel's button: as far from the hub's edge as the dock's is from the dock's (its target is the
// strip's whole right corner there too).
constexpr float kPanelBtnX = dock::kMusicStripPanelBtnX + kEdge;
constexpr float kPanelBtnHitL = dock::kMusicStripPanelBtnHitL + kEdge;

// Hit ids, those of the dock's strip where it has the same control.
constexpr int kStop = 104;
constexpr int kBtnIds[kButtons] = {kStop, dock::kStripPrevious, dock::kStripPlayPause, dock::kStripNext};

// Line heights (metres) of the two lines at a Text Size: capped so that both stay inside the row at 175 %.
inline float titleSize(float textScale) { return dock::musicStripTitleSize(textScale); }
inline float artistSize(float textScale) { return dock::musicStripArtistSize(textScale); }

// Where along the seek bar panel x `hx` is (0..1, clamped: a drag past an end holds that end).
inline float seekFrac(float hx) { return std::clamp((hx - kTrackL) / (kTrackR - kTrackL), 0.0f, 1.0f); }

// What the laser at panel point (hx, hy) is on (id -1: the bare strip, which catches the laser). `seekable`:
// the track's length is known (the seek bar shows and takes the laser).
inline dock::StripHit hitTest(float hx, float hy, bool seekable = true) {
    dock::StripHit h;
    const float dy = std::fabs(hy - kCy);
    if (std::fabs(hx) > kHubHalfW || dy > 0.5f * kH) return h;
    h.onStrip = true;
    if (hx >= kPanelBtnHitL) {
        h.id = dock::kStripArrow;
        return h;
    }
    for (int i = 0; i < kButtons; ++i) {
        if (std::fabs(hx - kBtnX[i]) <= kBtnHitR && dy <= kBtnHitR) {
            h.id = kBtnIds[i];
            return h;
        }
    }
    if (seekable && dy <= dock::kMusicStripSeekHitHh && hx >= kTrackL - dock::kMusicStripSeekPadX &&
        hx <= kTrackR + dock::kMusicStripSeekPadX) {
        h.id = dock::kStripSeek;
        h.seekFrac = seekFrac(hx);
        return h;
    }
    if (hx >= kInfoL && hx <= kTextR) h.id = dock::kStripArrow;
    return h;
}

// Where a hovered button's tooltip is (above it), kept inside the hub.
constexpr float tipX(float buttonX, float hw) {
    const float r = kHubHalfW - hw - 0.01f;
    return buttonX < r ? buttonX : r;
}
constexpr float kTipY = kCy + 0.064f;  // (nearer than on the dock: the status / hints line above stays readable)

// ---- The side panel beside the hub ----
// Right of the glass, its bottom on the strip's.
constexpr dock::Rect panelRect() {
    const float left = kHubHalfW + dock::kMusicPanelGap;
    return dock::Rect{left + 0.5f * dock::kMusicPanelW, kBottom + 0.5f * dock::kMusicPanelH, 0.5f * dock::kMusicPanelW,
                      0.5f * dock::kMusicPanelH};
}

// ---- Invariants ----
static_assert(kTextR < kTrackL - dock::kMusicStripSeekPadX, "the hub strip's title runs into its seek bar");
static_assert(kTrackR + dock::kMusicStripTimeGap + dock::kMusicStripTimeMaxW < kBtnX[0] - kBtnHitR,
              "the hub strip's time reaches its Stop button");
static_assert(kTrackR - kTrackL >= dock::kMusicStripTrackRTransport - dock::kMusicStripTrackL,
              "the hub strip's seek bar is shorter than the dock's");
static_assert(kCoverX - kCoverHalf > -kHubHalfW + 0.03f && kInfoL > -kHubHalfW, "the hub strip's cover reaches the hub's edge");
static_assert(kBtnX[0] + kBtnHitR + kStopGap <= kBtnX[1] - kBtnHitR, "the hub strip's Stop is too close to |<");
static_assert(kBtnX[1] + kBtnHitR < kBtnX[2] - kBtnHitR && kBtnX[2] + kBtnHitR < kBtnX[3] - kBtnHitR,
              "the hub strip's buttons overlap");
static_assert(kBtnX[3] + kBtnHitR < kPanelBtnHitL, "the hub strip's >| reaches the panel button");
static_assert(kPanelBtnHitL <= kPanelBtnX - dock::kMusicStripPanelBtnHw, "the panel button is drawn outside its target");
static_assert(kPanelBtnX + dock::kMusicStripPanelBtnHw < kHubHalfW - 0.04f, "the panel button reaches the hub's edge");
static_assert(2.0f * kBtnHitR >= dock::kVrMinTargetH && kH >= dock::kVrMinTargetH &&
                  kHubHalfW - kPanelBtnHitL >= dock::kVrMinTargetH,
              "a target on the hub's strip is too small");
static_assert(kTipY - dock::kMusicStripTipHh > kCy + kBtnR && kTipY + dock::kMusicStripTipHh < -0.510f,
              "a tooltip covers its button or the hub's hints line");
static_assert(kBtnHitR <= 0.5f * kH && dock::kMusicStripPanelBtnHh < 0.5f * kH, "the hub strip's buttons reach out of it");
// The panel's layer window (its margin included) stays off the hub's glass, its bottom on the strip's.
static_assert(panelRect().left() - dock::kMusicPanelMargin > kHubHalfW, "the side panel's window covers the hub");
static_assert(panelRect().top() <= kHubHalfH, "the side panel is taller than the hub");
// Its far edge stays on the front half of the tightest Menu Curve (a cylinder of the nearest distance, 1.2 m):
// the laser test ends there.
static_assert(panelRect().right() < 1.2f * 1.5707f, "the side panel wraps past the laser's half of the curve");

}  // namespace pixelvr::hub_strip
