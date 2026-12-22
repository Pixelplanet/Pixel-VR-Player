#pragma once

// The dock's geometry in panel metres (the panel is pitched -0.22 rad; y grows upward, the dock's centre
// is kBarY below the panel's own centre). Pure: the renderer draws and hit-tests with it and the headless
// check (tools/ui_color_test.cpp) proves the rows never overlap.
//
// The Now Playing strip (docs/concepts/MUSIC_PANEL_CONCEPT.md section 5.2) is a 10 cm row fused to the
// dock's BOTTOM edge while background music plays: everything above the dock (the filmstrip, the hint /
// gauge / tooltip row, the 3D settings panel) and every row inside it stay where they were. The dock
// itself never moves sideways; the side panel (stage S2) sits to its right.

#include "gfx/frame_step_plate.hpp"
#include "gfx/ui_tokens.hpp"

#include <algorithm>
#include <cmath>

namespace pixelvr::dock {

// ---- The dock ----
constexpr float kBarY = -0.95f;
// 1.60 m (was 1.84 m before 2026-12-21, docs/concepts/DOCK_WIDTH_PROPOSAL.md): the dead bands beside the
// flank pills are gone, so the side panel (placed from this edge) sits 12 cm (3 degrees) closer.
constexpr float kDockHalfW = 0.80f;
// The flank pills (Main Menu / Loop / Volume left, Format / Audio / Screen right): one width both sides,
// 6.9 cm from the transport cluster and 7.5 cm from the dock's edge.
constexpr float kFlankPillCx = 0.55f;
constexpr float kFlankPillHw = 0.175f;
// The timeline track (the top row): +-kTimelineHalfW; its laser band reaches a little past each end; the
// clickable total / remaining time right of it ends at kTimelineTimeHitR (the groove's inner edge).
constexpr float kTimelineHalfW = 0.46f;
constexpr float kTimelineHitHalfW = 0.48f;
constexpr float kTimelineTimeGap = 0.026f;      // track end -> the time readouts
constexpr float kTimelineTimeMaxW = 0.25f;      // the readouts' room (they shrink to fit, never cut)
constexpr float kTimelineTimeHitR = 0.73f;
constexpr float kTimelineTimeTipCx = 0.60f;     // the "Show time left" tooltip's anchor
// Where along the timeline panel x `hx` is (0..1, clamped).
constexpr float timelineFrac(float hx) {
    const float f = (hx + kTimelineHalfW) / (2.0f * kTimelineHalfW);
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}
constexpr float kDockHalfH = 0.23f;
// The multi-screen row extends the dock downward by this much when shown.
constexpr float kDockScreenRowExtra = 0.100f;
// Dock top -> filmstrip bottom, and filmstrip top -> the hint row.
constexpr float kStripGapY = 0.024f;
// The divider above the multi-screen row (under kBarY).
constexpr float kScreenRowDividerBelowBar = 0.188f;
// The multi-screen row's round buttons: centre 0.250 under kBarY, half-size 0.046.
constexpr float kScreenRowBelowBar = 0.250f;
constexpr float kScreenRowButtonHalf = 0.046f;

// ---- The filmstrip (mirrors VulkanRenderer::kFilmstrip*, static_asserted there) ----
// 7 cells of 19.4 x 10.9 cm (2026-12-21, docs/concepts/PICKER_FILMSTRIP_PLAN.md part B): the narrow dock
// had shrunk 9 cells to 15 x 8.4 cm; 7 keep the strip's 1.43 m and make each cell 29 % wider (an odd
// count: the current item has 3 neighbours each side).
constexpr int kFilmstripCells = 7;
constexpr float kFilmstripPitch = 0.206f;
constexpr float kFilmstripCellW = 0.194f;
constexpr float kFilmstripCellH = 0.109f;
constexpr float kFilmstripHalfW =
    0.5f * (kFilmstripCells * kFilmstripPitch - (kFilmstripPitch - kFilmstripCellW));  // half of kFilmstripStripW
constexpr float kFilmstripReturnR = 0.030f;    // "back to the current one": a round button
constexpr float kFilmstripReturnGap = 0.014f;  // (right of the strip)

// Where the filmstrip's cells are (panel y) and how much room above the dock it needs.
constexpr float stripCentreY() { return kBarY + kDockHalfH + kStripGapY + 0.5f * kFilmstripCellH; }
constexpr float stripRoomY() { return kStripGapY + kFilmstripCellH + kStripGapY; }
// The row above the dock the return hint, a pill's tooltip and the plugin gauge use (centre 4 cm above
// the dock's top edge): moves up for the filmstrip and the 3D settings panel (its room, in metres).
constexpr float dockOverlayY(bool stripOn, float tuningRoom = 0.0f) {
    return kBarY + kDockHalfH + 0.040f + (stripOn ? stripRoomY() : 0.0f) + tuningRoom;
}

// ---- The Now Playing strip at the dock's bottom ----
constexpr float kMusicStripH = 0.100f;
// Its top edge, under kBarY, without the multi-screen row (with it: kDockScreenRowExtra lower).
constexpr float kMusicStripTopBelowBar = kDockHalfH;
// The side panel's button (2026-12-22, docs/concepts/MUSIC_PANEL_TAB.md): a pill like the dock's others at the
// strip's right end, its right edge on the timeline groove's (it was a tab half over the dock's edge). Its
// target is the strip's whole corner: from kMusicStripPanelBtnHitL to the dock's edge, the strip's full height.
constexpr float kMusicStripPanelBtnX = 0.699f;
constexpr float kMusicStripPanelBtnHw = 0.056f;
constexpr float kMusicStripPanelBtnHh = 0.034f;
constexpr float kMusicStripPanelBtnHitL = 0.625f;
// Its icon, "a panel on the right": a small frame with a fold line, an accent leaf right of the fold (as wide
// as the drawer is out) and a chevron that turns with the drawer.
constexpr float kPanelIconFrameX = 0.682f;
constexpr float kPanelIconFrameHw = 0.0200f;
constexpr float kPanelIconFrameHh = 0.0155f;
constexpr float kPanelIconFrameRadius = 0.006f;
constexpr float kPanelIconLine = 0.003f;
constexpr float kPanelIconFoldX = 0.688f;   // the fold line's centre, the leaf's left edge
constexpr float kPanelIconLeafW = 0.0125f;  // the drawer all the way out
constexpr float kPanelIconLeafHh = 0.0140f;
constexpr float kPanelIconLeafRadius = 0.0035f;
constexpr float kPanelIconChevronX = 0.728f;
constexpr float kPanelIconChevronH = 0.022f;     // half-size
constexpr float kPanelIconChevronLean = 0.003f;  // under the laser: towards where the panel goes
// Its tooltip, above it (a glass pill 2 x kMusicStripTipHh high).
constexpr float kMusicStripTipAbove = 0.080f;
constexpr float kMusicStripTipHh = 0.026f;
// Cover, title / artist.
constexpr float kMusicStripCoverX = -0.725f;
constexpr float kMusicStripCoverHalf = 0.034f;
constexpr float kMusicStripTextL = -0.675f;
constexpr float kMusicStripTextR = -0.270f;
constexpr float kMusicStripTitleDy = 0.018f;   // title centre above the strip's centre
constexpr float kMusicStripArtistDy = -0.020f;  // artist centre
// The cover + title zone is a second (bigger) target for the panel button's action.
constexpr float kMusicStripInfoL = -0.760f;
// The seek bar (a timeline like the dock's: click to seek, drag and the seek lands on release) and the
// time "1:48 / 4:12" right of it.
constexpr float kMusicStripTrackL = -0.240f;
constexpr float kMusicStripTrackRTransport = 0.100f;  // with |< || >| (a screen is open)
constexpr float kMusicStripTrackRAlone = 0.420f;      // music only
constexpr float kMusicStripTrackHh = 0.004f;
constexpr float kMusicStripTrackHoverHh = 0.007f;  // drawn thicker under the laser / while dragged
constexpr float kMusicStripKnobR = 0.014f;         // the knob at the play position (hover / drag)
// Its target: the line's length plus a little at each end, and a band far taller than the line. A laser
// target in VR is at least kVrMinTargetH tall (6 cm: about 2.3 degrees at the dock's 1.5 m).
constexpr float kVrMinTargetH = 0.060f;
constexpr float kMusicStripSeekPadX = 0.010f;
constexpr float kMusicStripSeekHitHh = 0.040f;
constexpr float kMusicStripTimeGap = 0.020f;
constexpr float kMusicStripTimeMaxW = 0.170f;
// |< || >| (only while a screen is open: then the dock belongs to that screen).
constexpr float kMusicStripBtnX[3] = {0.365f, 0.465f, 0.565f};
constexpr float kMusicStripBtnR = 0.034f;
constexpr float kMusicStripBtnHitR = 0.040f;
// The divider on the strip's top edge.
constexpr float kMusicStripDividerHw = kDockHalfW - 0.06f;
constexpr float kMusicStripDividerHh = 0.0012f;

// Hit ids (the renderer's pointer button ids; 103 / 104 stay the hub mini-player's Restore / Close).
constexpr int kStripPrevious = 100;
constexpr int kStripPlayPause = 101;
constexpr int kStripNext = 102;
constexpr int kStripArrow = 105;  // the panel button (and the cover / title zone)
constexpr int kStripSeek = 106;  // the seek bar (StripHit::seekFrac says where)

// ---- The side panel (stage S2), to the dock's right ----
// A 1.6 cm seam: dock and panel read as two leaves of one object. Not less: the panel's layer window hides what
// the dock's layer has there (the filmstrip's return button, its glow).
constexpr float kMusicPanelGap = 0.016f;
constexpr float kMusicPanelW = 0.64f;
constexpr float kMusicPanelH = 0.92f;
constexpr float kMusicPanelMargin = 0.008f;  // its own layer's window margin

struct Rect {
    float cx = 0.0f, cy = 0.0f, hw = 0.0f, hh = 0.0f;
    constexpr float left() const { return cx - hw; }
    constexpr float right() const { return cx + hw; }
    constexpr float bottom() const { return cy - hh; }
    constexpr float top() const { return cy + hh; }
};

constexpr float rowExtra(bool rowOn) { return rowOn ? kDockScreenRowExtra : 0.0f; }
// The dock outline's bottom edge: the body, the multi-screen row and the Now Playing strip.
constexpr float dockOutlineBottom(bool rowOn, bool stripOn) {
    return kBarY - kDockHalfH - rowExtra(rowOn) - (stripOn ? kMusicStripH : 0.0f);
}
// The dock outline (glass slab) as a rect.
constexpr Rect dockOutline(bool rowOn, bool stripOn) {
    const float extra = rowExtra(rowOn) + (stripOn ? kMusicStripH : 0.0f);
    return Rect{0.0f, kBarY - 0.5f * extra, kDockHalfW, kDockHalfH + 0.5f * extra};
}
constexpr float musicStripTopY(bool rowOn) { return kBarY - kMusicStripTopBelowBar - rowExtra(rowOn); }
constexpr float musicStripCentreY(bool rowOn) { return musicStripTopY(rowOn) - 0.5f * kMusicStripH; }
constexpr float musicStripTrackR(bool transport) {
    return transport ? kMusicStripTrackRTransport : kMusicStripTrackRAlone;
}

// Line heights (metres) of the strip's title and artist at a Text Size: their text steps, capped so
// the two lines stay inside the 10 cm row at 175 %.
inline float musicStripTitleSize(float textScale) {
    return std::min(uitok::kTextSecondary * std::clamp(textScale, 0.85f, 1.75f), 0.040f);
}
inline float musicStripArtistSize(float textScale) {
    return std::min(uitok::kTextCaption * std::clamp(textScale, 0.85f, 1.75f), 0.032f);
}
// How much the time readout shrinks to fit its room (1 = full size; it is never cut).
inline float musicStripTimeScale(float widthAtFullSize) {
    return widthAtFullSize > kMusicStripTimeMaxW ? kMusicStripTimeMaxW / widthAtFullSize : 1.0f;
}

// Where along the seek bar panel x `hx` is (0 = its left end, 1 = its right end; clamped: a drag that
// leaves the bar sideways holds its end).
inline float musicStripSeekFrac(float hx, bool transport) {
    const float l = kMusicStripTrackL, r = musicStripTrackR(transport);
    return std::clamp((hx - l) / (r - l), 0.0f, 1.0f);
}

// The panel button's tooltip: its centre for a half-width, kept inside the dock.
constexpr float musicStripTipX(float hw) {
    const float r = kDockHalfW - hw - 0.01f;
    return kMusicStripPanelBtnX < r ? kMusicStripPanelBtnX : r;
}
// The icon's chevron: its half-width (negative = mirrored, "<") for the drawer's eased place e (0 = in: ">",
// 1 = out: "<"). It turns by its width, never thinner than 15 % (no zero-width quad).
constexpr float panelIconChevronHw(float e) {
    const float k = 1.0f - 2.0f * e;
    const float a = k < 0.0f ? -k : k;
    return (k < 0.0f ? -1.0f : 1.0f) * (a < 0.15f ? 0.15f : a) * kPanelIconChevronH;
}

struct StripHit {
    bool onStrip = false;  // the laser is on the strip: the strip takes the ray
    int id = -1;           // kStripPrevious / PlayPause / Next / Arrow / Seek, or -1 (the bare band)
    float seekFrac = 0.0f; // kStripSeek: where on the bar (0..1)
};
// What the laser at panel point (hx, hyy) is on. `transport`: the |< || >| buttons show; `seekable`: the
// track's length is known (the seek bar shows and takes the laser).
inline StripHit hitTestMusicStrip(float hx, float hyy, bool rowOn, bool transport, bool seekable = true) {
    StripHit h;
    const float cy = musicStripCentreY(rowOn);
    const float dy = std::fabs(hyy - cy);
    if (hx < -kDockHalfW || hx > kDockHalfW || dy > 0.5f * kMusicStripH) return h;
    h.onStrip = true;
    if (hx >= kMusicStripPanelBtnHitL) {  // the panel button: the strip's whole right corner
        h.id = kStripArrow;
        return h;
    }
    if (transport) {
        const int ids[3] = {kStripPrevious, kStripPlayPause, kStripNext};
        for (int i = 0; i < 3; ++i) {
            if (std::fabs(hx - kMusicStripBtnX[i]) <= kMusicStripBtnHitR && dy <= kMusicStripBtnHitR) {
                h.id = ids[i];
                return h;
            }
        }
    }
    if (seekable && dy <= kMusicStripSeekHitHh && hx >= kMusicStripTrackL - kMusicStripSeekPadX &&
        hx <= musicStripTrackR(transport) + kMusicStripSeekPadX) {
        h.id = kStripSeek;
        h.seekFrac = musicStripSeekFrac(hx, transport);
        return h;
    }
    if (hx >= kMusicStripInfoL && hx <= kMusicStripTextR) h.id = kStripArrow;
    return h;
}

// The side panel (stage S2): right of the dock, bottom-aligned with the dock and its strip.
constexpr Rect musicPanelRect(bool rowOn) {
    const float bottom = dockOutlineBottom(rowOn, true);
    const float left = kDockHalfW + kMusicPanelGap;
    return Rect{left + 0.5f * kMusicPanelW, bottom + 0.5f * kMusicPanelH, 0.5f * kMusicPanelW, 0.5f * kMusicPanelH};
}

// ---- Invariants (section 5.2) ----
// The strip starts below the frame-step plate (the plate is never on it) ...
static_assert(kMusicStripTopBelowBar > frame_step_plate::kBelowBar + frame_step_plate::kHalfH,
              "the strip overlaps the frame-step plate");
// ... and with the multi-screen row, below that row's buttons.
static_assert(kMusicStripTopBelowBar + kDockScreenRowExtra > kScreenRowBelowBar + kScreenRowButtonHalf,
              "the strip overlaps the multi-screen row");
// Its last button's target ends before the panel button's.
static_assert(kMusicStripBtnX[2] + kMusicStripBtnHitR < kMusicStripPanelBtnHitL,
              "the strip's Next button reaches the panel button");
// The panel button is drawn inside its target, its right edge on the timeline groove's.
static_assert(kMusicStripPanelBtnHitL <= kMusicStripPanelBtnX - kMusicStripPanelBtnHw, "the panel button is drawn outside its target");
static_assert(kMusicStripPanelBtnX + kMusicStripPanelBtnHw <= kDockHalfW - 0.045f + 1e-4f, "the panel button passes the groove's edge");
static_assert(kMusicStripPanelBtnHh < 0.5f * kMusicStripH, "the panel button is taller than the strip");
static_assert(kPanelIconFrameX - kPanelIconFrameHw > kMusicStripPanelBtnX - kMusicStripPanelBtnHw &&
                  kPanelIconFrameX + kPanelIconFrameHw < kPanelIconChevronX - 0.5f * kPanelIconChevronH &&
                  kPanelIconChevronX + 0.5f * kPanelIconChevronH + kPanelIconChevronLean < kMusicStripPanelBtnX + kMusicStripPanelBtnHw,
              "the panel button's icon does not fit it");
// The time readout ends before the first button's target (with transport) / the panel button's (alone).
static_assert(kMusicStripTrackRTransport + kMusicStripTimeGap + kMusicStripTimeMaxW < kMusicStripBtnX[0] - kMusicStripBtnHitR,
              "the strip's time reaches its Previous button");
static_assert(kMusicStripTrackRAlone + kMusicStripTimeGap + kMusicStripTimeMaxW < kMusicStripPanelBtnHitL,
              "the strip's time reaches the panel button");
// The title zone ends before the seek bar's target, which ends before the time readout.
static_assert(kMusicStripTextR < kMusicStripTrackL - kMusicStripSeekPadX, "the strip's title runs into its seek bar");
static_assert(kMusicStripSeekPadX < kMusicStripTimeGap, "the seek bar's target reaches the time readout");
// The seek bar is a VR-sized target inside the strip's band.
static_assert(2.0f * kMusicStripSeekHitHh >= kVrMinTargetH, "the strip's seek bar is too thin a target");
static_assert(kMusicStripSeekHitHh <= 0.5f * kMusicStripH, "the strip's seek bar reaches out of the strip");
// The dock itself and the filmstrip's return button (with a glow) stay left of the side panel's layer window.
static_assert(kDockHalfW < kDockHalfW + kMusicPanelGap - kMusicPanelMargin, "the side panel's window covers the dock");
static_assert(kFilmstripHalfW + kFilmstripReturnGap + 2.0f * kFilmstripReturnR + uitok::kGlowSpread < kDockHalfW + kMusicPanelGap - kMusicPanelMargin,
              "the filmstrip's return button reaches the side panel");

// ---- The narrow dock's rows (DOCK_WIDTH_PROPOSAL.md) ----
// The flank pills stay inside the dock with a margin, clear of the transport cluster (+-0.306) and its
// well (+-0.34).
static_assert(kFlankPillCx + kFlankPillHw <= kDockHalfW - 0.07f, "the flank pills reach the dock's edge");
static_assert(kFlankPillCx - kFlankPillHw >= 0.34f + 0.03f, "the flank pills reach the transport well");
// The frame-step plate stays between the flank pills' inner edges.
static_assert(frame_step_plate::kMaxHalfW < kFlankPillCx - kFlankPillHw, "the frame-step plate overlaps the flank pills");
// The timeline's target, the time readouts and their target stay inside the groove (kDockHalfW - 0.045).
static_assert(kTimelineHitHalfW < kTimelineHalfW + kTimelineTimeGap, "the timeline's target takes the time readout");
static_assert(kTimelineHalfW + kTimelineTimeGap + kTimelineTimeMaxW <= kDockHalfW - 0.045f + 1e-4f,
              "the time readout runs out of the groove");
static_assert(kTimelineTimeHitR <= kDockHalfW - 0.045f + 1e-4f, "the time readout's target leaves the groove");

}  // namespace pixelvr::dock
