// Checks the UI colour code without the headset's display: the colour helpers (hex, HSV, the
// guard rails against too dark colours) and what the Settings menu does with the two colours
// (old saved choices become their colour, the picker pages, saving). Development tool, never
// released. It works in a temporary HOME, so the real settings are not touched.
// Also: which Settings choices open the picker dialog at each Text Size (measured with the bundled
// UI font), that explanations wrap in full on the status line and in the picker, and the picker's
// answer reaching the setting.
// Also: the dock's Now Playing strip (gfx/dock_layout.hpp): its rows, targets and text room.
// Also: "Play on which screen?" (app/screen_join.hpp, gfx/screen_picker_layout.hpp): where a new screen
// joins (the plan the picker previews and joinArrangement applies), the fitted tiles of every layout,
// the controller's reading order and the new screen's dashed tile.
//
// Also: the performance overlay's layers (gfx/stats_layer.hpp): the window round its text, the layer budget.
//
//   ui_color_test [font dir]   (default: the source tree's assets/fonts)

#include "app/music_queue.hpp"
#include "app/screen_join.hpp"
#include "gfx/dock_layout.hpp"
#include "gfx/frame_step_plate.hpp"
#include "gfx/screen_picker_layout.hpp"
#include "gfx/stats_layer.hpp"
#include "gfx/text_atlas.hpp"
#include "gfx/ui_text_measure.hpp"
#include "gfx/ui_tokens.hpp"
#include "ui/settings_menu.hpp"
#include "ui/settings_picker.hpp"
#include "ui/ui_colors.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace pixelvr;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

std::string slurp(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

float lum(uint32_t rgb) {
    float c[3];
    uicolor::toFloat(rgb, c);
    return uicolor::luminance(c);
}

// Opens the picker page from its row on UI & Appearance.
bool openPicker(SettingsMenu& m, const char* rowLabel) {
    m.setSection(1);
    for (int i = 0; i < static_cast<int>(m.rows().size()); ++i) {
        if (m.rows()[static_cast<std::size_t>(i)].label == rowLabel) {
            m.setSelected(i);
            m.activate();
            return true;
        }
    }
    return false;
}

}  // namespace

namespace sp = settings_picker;

// Wrapping keeps every word, in order.
bool sameWords(const std::string& text, const std::vector<std::string>& lines) {
    auto words = [](const std::string& t) {
        std::vector<std::string> w;
        std::istringstream in(t);
        for (std::string x; in >> x;) w.push_back(x);
        return w;
    };
    std::string joined;
    for (const std::string& l : lines) joined += l + " ";
    return words(text) == words(joined);
}

// The pure parts with a stand-in measure (1 cm per character).
void pickerLogicChecks() {
    const sp::Measure cm = [](const std::string& t) { return 0.01f * static_cast<float>(t.size()); };
    const auto lines = sp::wrapWords("aaa bbb ccc ddd", 0.075f, cm);
    check(lines.size() == 2 && lines[0] == "aaa bbb" && lines[1] == "ccc ddd", "words wrap at the width");
    const auto lone = sp::wrapWords("x averyveryverylongword y", 0.05f, cm);
    check(lone.size() == 3 && lone[1] == "averyveryverylongword", "a word wider than the line keeps a line of its own");
    const auto bars = sp::wrapWords("Up / Down: Select  |  A: Change", 0.18f, cm);
    check(!bars.empty() && bars[0].back() != '|' && bars.back().front() != '|', "a break at a | separator drops the bar");
    check(sameWords("one two\nthree", sp::wrapWords("one two\nthree", 1.0f, cm)) &&
              sp::wrapWords("one two\nthree", 1.0f, cm).size() == 2,
          "a line break starts a new line");

    check(sp::segmentedNeedsPicker({"a", "b", "c", "d", "e"}, false, cm) == sp::Reason::TooMany, "5 options: picker");
    check(sp::segmentedNeedsPicker({"Off", "On"}, false, cm) == sp::Reason::None, "2 short options: pills");
    check(sp::segmentedNeedsPicker({"Off", "On"}, true, cm) == sp::Reason::Explained, "explained options: picker");
    check(sp::segmentedNeedsPicker({"A really very long option name", "B"}, false, cm) == sp::Reason::TooWide,
          "an option wider than its pill: picker");
    check(sp::segmentedNeedsPicker({"a", "b"}, false, nullptr) == sp::Reason::None, "no font yet: nothing is too wide");

    // A long list scrolls and keeps the selected option in view.
    std::vector<std::string> opts, notes;
    for (int i = 0; i < 12; ++i) {
        opts.push_back("Option " + std::to_string(i));
        notes.push_back("A long explanation of this option that needs more than one line of the dialog to be read in full.");
    }
    int scroll = 0;
    sp::PickerLayout L = sp::layoutPicker(opts, notes, "Intro", 0, scroll, 0.036f, 0.031f, cm);
    check(L.first == 0 && L.last < 11 && L.moreBelow && !L.moreAbove, "a long picker scrolls (top)");
    L = sp::layoutPicker(opts, notes, "Intro", 11, scroll, 0.036f, 0.031f, cm);
    check(L.visible(11) && L.last == 11 && L.moreAbove && !L.moreBelow && scroll == L.first, "... to the last option");
    bool inside = L.halfH <= sp::kPickerMaxHalfH + 1e-4f;
    for (int i = L.first; i <= L.last; ++i) {
        const sp::PickerRow& r = L.rows[static_cast<std::size_t>(i)];
        inside = inside && r.cy + r.halfH <= L.halfH - 0.09f && r.cy - r.halfH >= -L.halfH + sp::kPickerFooterH - 0.001f;
    }
    check(inside, "the rows shown stay inside the dialog, under the title, above the footer");
    int scroll2 = 0;
    const sp::PickerLayout S = sp::layoutPicker({"a", "b"}, {}, "", 1, scroll2, 0.036f, 0.031f, cm);
    check(S.first == 0 && S.last == 1 && !S.moreAbove && !S.moreBelow, "a short picker shows every option");
}

// The dock's geometry (gfx/dock_layout.hpp): the Now Playing strip at its bottom, and nothing above the
// dock moved for it.
// Passthrough: its page, the saved values, a headset without it.
void passthroughChecks(const std::string& conf) {
    using A = SettingsMenu::Action;
    auto write = [&](const char* text) {
        std::ofstream f(conf);
        f << text;
    };
    auto row = [](const SettingsMenu& m, A a) {
        for (int i = 0; i < static_cast<int>(m.rows().size()); ++i) {
            if (m.rows()[static_cast<std::size_t>(i)].action == a) return i;
        }
        return -1;
    };
    write("ui_text_scale=2\nroom=3\n");  // a file from before the setting
    {
        SettingsMenu m;
        check(!m.passthrough() && m.passthroughDimming() == 30, "passthrough: off by default, dimming 30 %");
        const float rooms[4][3] = {{0.020f, 0.020f, 0.050f}, {0.0f, 0.0f, 0.0f}, {0.036f, 0.040f, 0.046f}, {0.052f, 0.033f, 0.022f}};
        bool colours = m.roomIdx() == 3;
        m.setSection(0);
        const std::size_t cards = m.rows().size();
        const int pt = row(m, A::EnterPassthrough), room = row(m, A::CycleRoom);
        check(pt >= 0 && room == pt + 1 && row(m, A::CyclePassthroughDimming) < 0 && row(m, A::TogglePassthrough) < 0 &&
                  m.rows()[pt].value == "On a Button" && m.rows()[room].options.size() == 4 && cards <= 12,
              "Display & Cinema: Passthrough leads to its page, then Room with its four colours; at most 12 cards");
        for (int i = 0; i < 4; ++i) {
            m.pickOption(A::CycleRoom, i);
            for (int k = 0; k < 3; ++k) colours = colours && m.roomIdx() == i && m.roomColor()[k] == rooms[i][k];
        }
        check(colours, "the four Room colours are the ones from before");
        check(m.passthroughButton() && m.passthroughPause() && m.passthroughScreens() == 20 && m.passthroughLookDimming() == 0,
              "the button: on by default, pausing, screens at 20 %, no dimming");
        m.setSelected(pt);
        m.activate();
        const int always = row(m, A::TogglePassthrough), dim = row(m, A::CyclePassthroughDimming);
        check(m.section() == SettingsMenu::kPassthroughSection && m.parentSection() == 0 && m.railPos() == 0 && m.rows().size() == 7 &&
                  row(m, A::TogglePassthroughButton) == 0 && always >= 0 && !m.rows()[dim].enabled && !m.rows()[dim].reason.empty(),
              "its page: seven rows, Room Dimming greyed out until the room is always shown");
        m.setSelected(always);
        m.press();
        check(m.passthrough() && m.selected() == always && m.rows()[dim].enabled && m.rows()[dim].steps == 10 &&
                  m.rows()[dim].value == "30%" && m.rows().size() == 7,
              "Always Show Room on: Room Dimming can be set, nothing moves");
        bool screens = true;
        for (int i = 0; i < 5; ++i) {
            screens = screens && m.pickOption(A::CyclePassthroughScreens, i) == A::CyclePassthroughScreens &&
                      m.passthroughScreens() == pixelvr::passthrough::kScreenSteps[i];
        }
        m.pickOption(A::CyclePassthroughScreens, 3);
        m.pickOption(A::CyclePassthroughLookDimming, 4);
        m.setSelected(row(m, A::TogglePassthroughPause));
        m.press();
        check(screens && m.passthroughLookDimming() == 40 && !m.passthroughPause(), "the button's own settings can be picked");
        m.setSelected(row(m, A::TogglePassthroughButton));
        m.press();
        check(!m.passthroughButton() && !m.rows()[row(m, A::CyclePassthroughScreens)].enabled &&
                  !m.rows()[row(m, A::CyclePassthroughScreens)].reason.empty() && m.rows()[always].enabled,
              "the button off: its settings are greyed out with the reason, Always Show Room is not");
        m.setSelected(row(m, A::Back));
        m.activate();
        check(m.section() == 0 && m.selected() == pt && m.rows().size() == cards && m.rows()[pt].value == "Always On" &&
                  row(m, A::CycleRoom) == room,
              "Back: on the row it was opened from, Room still beside it");
        m.activate();
        check(m.pickOption(A::CyclePassthroughDimming, 9) == A::CyclePassthroughDimming && m.passthroughDimming() == 90 &&
                  m.pickOption(A::CyclePassthroughDimming, 0) == A::CyclePassthroughDimming && m.passthroughDimming() == 0 &&
                  m.pickOption(A::CyclePassthroughDimming, 6) == A::CyclePassthroughDimming && m.passthroughDimming() == 60,
              "dimming: every step from 0 to 90 % can be picked");
    }
    {
        SettingsMenu m;
        check(m.passthrough() && m.passthroughDimming() == 60 && m.roomIdx() == 3 && !m.passthroughButton() &&
                  !m.passthroughPause() && m.passthroughScreens() == 35 && m.passthroughLookDimming() == 40,
              "all of it is read back, and Room is kept");
        m.open();
        m.setSection(0);
        m.setPassthroughOffered(false, false);
        const int pt = row(m, A::EnterPassthrough);
        const std::string missing = m.rows()[pt].reason;
        m.setSelected(pt);
        m.press();
        check(m.section() == 0 && !m.rows()[pt].enabled && !missing.empty() && row(m, A::CycleRoom) == pt + 1 && m.passthrough() &&
                  m.status() == missing,
              "not offered: greyed out with the reason, its page stays shut, the choice is kept");
        m.setPassthroughOffered(false, true);
        check(!m.rows()[pt].reason.empty() && m.rows()[pt].reason != missing, "refused by the runtime: another reason");
        m.setSection(SettingsMenu::kPassthroughSection);
        bool grey = true;
        for (const SettingsMenu::Row& r : m.rows()) grey = grey && (r.action == A::Back ? r.enabled : !r.enabled && !r.reason.empty());
        m.setSelected(row(m, A::TogglePassthrough));
        m.press();
        check(grey && m.passthrough(), "... meanwhile on the page: all of it greyed out, nothing changes");
        m.setPassthroughOffered(true, false);
        check(m.rows()[row(m, A::TogglePassthrough)].value == "On", "offered again: as it was");
    }
    struct Bad { const char* text; bool on; int dim; };
    bool corrected = true;
    for (const Bad& b : {Bad{"passthrough=1\npassthrough_dimming=-5\n", true, 0}, Bad{"passthrough=1\npassthrough_dimming=250\n", true, 90},
                         Bad{"passthrough=7\npassthrough_dimming=34\n", false, 30}, Bad{"passthrough=\npassthrough_dimming=\n", false, 30},
                         Bad{"passthrough=yes\npassthrough_dimming=dark\n", false, 30},
                         Bad{"passthrough=true\npassthrough_dimming=99999999999999999999\n", true, 30}}) {
        write(b.text);
        SettingsMenu m;
        corrected = corrected && m.passthrough() == b.on && m.passthroughDimming() == b.dim;
        m.saveConfig();
        const std::string s = slurp(conf);
        corrected = corrected && s.find("passthrough_dimming=" + std::to_string(b.dim) + "\n") != std::string::npos &&
                    s.find(std::string("passthrough=") + (b.on ? "1" : "0") + "\n") != std::string::npos;
    }
    struct BadLook { const char* text; bool button, pause; int screens, dim; };
    for (const BadLook& b : {BadLook{"passthrough_screens=-9\npassthrough_look_dimming=-9\n", true, true, 0, 0},
                             BadLook{"passthrough_screens=900\npassthrough_look_dimming=900\n", true, true, 50, 90},
                             BadLook{"passthrough_button=0\npassthrough_screens=22\npassthrough_look_dimming=22\n", false, true, 20, 20},
                             BadLook{"passthrough_button=\npassthrough_pause=false\npassthrough_screens=some\n", true, false, 20, 0},
                             BadLook{"passthrough_button=yes\npassthrough_look_dimming=99999999999999999999\n", true, true, 20, 0}}) {
        write(b.text);
        SettingsMenu m;
        m.saveConfig();
        SettingsMenu again;
        for (const SettingsMenu* x : {&m, &again}) {
            corrected = corrected && x->passthroughButton() == b.button && x->passthroughPause() == b.pause &&
                        x->passthroughScreens() == b.screens && x->passthroughLookDimming() == b.dim;
        }
    }
    check(corrected, "damaged values in the file are corrected (and saved corrected)");
    write("ui_text_scale=2\n");
}

void dockLayoutChecks() {
    namespace dl = pixelvr::dock;
    namespace fsp = pixelvr::frame_step_plate;
    const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-5f; };
    // The narrow dock (2026-12-21, DOCK_WIDTH_PROPOSAL.md): 1.60 m. The filmstrip (PICKER_FILMSTRIP_PLAN.md
    // part B): 7 cells of 19.4 x 10.9 cm in the same 1.43 m (the band 2.5 cm taller than with 9 cells of
    // 15 x 8.4 cm, the hint / tooltip row and the 3D panel above it follow).
    check(near(dl::kDockHalfW, 0.80f), "dock: 1.60 m wide (the narrow dock)");
    check(near(dl::stripCentreY(), -0.6415f) && near(dl::stripRoomY(), 0.157f), "dock: the filmstrip band sits on the dock");
    check(near(dl::dockOverlayY(false), -0.680f) && near(dl::dockOverlayY(true), -0.523f) &&
              near(dl::dockOverlayY(true, 0.25f), -0.273f) && near(dl::dockOverlayY(false, 0.25f), -0.430f),
          "dock: the hint / tooltip / gauge row sits above the filmstrip and the 3D panel");
    check(dl::kFilmstripCells == 7 && dl::kFilmstripCells % 2 == 1 && dl::kFilmstripCellW >= 0.18f &&
              near(dl::kFilmstripCellW / dl::kFilmstripCellH, 0.194f / 0.109f) &&
              near(dl::kFilmstripPitch - dl::kFilmstripCellW, 0.012f),
          "filmstrip: 7 cells (odd: the current one has as many neighbours each side), each at least 18 cm wide, 16:9, 1.2 cm apart");
    check(near(dl::kFilmstripHalfW, 0.715f) &&
              2.0f * dl::kFilmstripHalfW <= 2.0f * (dl::kDockHalfW - dl::kFilmstripReturnGap - 2.0f * dl::kFilmstripReturnR) + 1e-5f,
          "filmstrip: the strip keeps its 1.43 m, room for the return button on both sides inside the dock");
    check(dl::stripCentreY() - 0.5f * dl::kFilmstripCellH - 0.010f > dl::kBarY + dl::kDockHalfH &&
              dl::stripCentreY() + 0.5f * dl::kFilmstripCellH + 0.010f < dl::dockOverlayY(true) &&
              near(dl::stripCentreY() - 0.5f * dl::kFilmstripCellH, dl::kBarY + dl::kDockHalfH + dl::kStripGapY),
          "filmstrip: its laser band (cells + 1 cm) never reaches the dock body or the hint row above");
    check(near(dl::dockOutlineBottom(false, false), -1.18f) && near(dl::dockOutlineBottom(true, false), -1.28f) &&
              near(dl::dockOutlineBottom(false, true), -1.28f) && near(dl::dockOutlineBottom(true, true), -1.38f),
          "dock: the outline grows 10 cm down for the strip (and the multi-screen row)");
    const dl::Rect o = dl::dockOutline(true, true);
    check(near(o.top(), dl::kBarY + dl::kDockHalfH) && near(o.bottom(), -1.38f) && near(o.hw, dl::kDockHalfW),
          "dock: its top edge and width never change");

    bool targets = true, button = true, between = true, outside = true, rows = true, panel = true, seek = true;
    for (const bool rowOn : {false, true}) {
        const float cy = dl::musicStripCentreY(rowOn);
        const float top = dl::musicStripTopY(rowOn);
        // The strip lies under the dock body (and its multi-screen row), the plate and the row's buttons.
        rows = rows && near(top, dl::kBarY - dl::kDockHalfH - (rowOn ? dl::kDockScreenRowExtra : 0.0f));
        rows = rows && top < dl::kBarY - (fsp::kBelowBar + fsp::kHalfH);
        if (rowOn) rows = rows && top < dl::kBarY - (dl::kScreenRowBelowBar + dl::kScreenRowButtonHalf);
        rows = rows && near(top - dl::kMusicStripH, dl::dockOutlineBottom(rowOn, true));
        for (const bool transport : {false, true}) {
            auto id = [&](float x, float y) { return dl::hitTestMusicStrip(x, y, rowOn, transport).id; };
            auto on = [&](float x, float y) { return dl::hitTestMusicStrip(x, y, rowOn, transport).onStrip; };
            const int ids[3] = {dl::kStripPrevious, dl::kStripPlayPause, dl::kStripNext};
            for (int i = 0; i < 3; ++i) {
                const float bx = dl::kMusicStripBtnX[i];
                if (transport) {
                    const int want = ids[i];
                    targets = targets && id(bx, cy) == want && id(bx + 0.039f, cy) == want && id(bx - 0.039f, cy) == want &&
                              id(bx, cy + 0.039f) == want && id(bx, cy - 0.039f) == want;
                    between = between && on(bx + 0.045f, cy) && id(bx + 0.045f, cy) == -1;
                } else {
                    // Music only: no buttons (the seek bar runs on, the time readout sits where they were).
                    for (const float dx : {-0.039f, 0.0f, 0.039f}) {
                        const int got = id(bx + dx, cy);
                        targets = targets && got != dl::kStripPrevious && got != dl::kStripPlayPause && got != dl::kStripNext;
                    }
                }
            }
            // The panel button: every point it is drawn on, and the strip's whole corner around it.
            for (float x = dl::kMusicStripPanelBtnX - dl::kMusicStripPanelBtnHw;
                 x <= dl::kMusicStripPanelBtnX + dl::kMusicStripPanelBtnHw; x += 0.004f) {
                for (const float dy : {-dl::kMusicStripPanelBtnHh, 0.0f, dl::kMusicStripPanelBtnHh}) {
                    button = button && id(x, cy + dy) == dl::kStripArrow;
                }
            }
            for (const float dy : {-0.049f, 0.0f, 0.049f}) {
                button = button && id(dl::kMusicStripPanelBtnHitL + 0.001f, cy + dy) == dl::kStripArrow &&
                         id(dl::kDockHalfW - 0.001f, cy + dy) == dl::kStripArrow &&
                         id(dl::kMusicStripPanelBtnHitL - 0.001f, cy + dy) != dl::kStripArrow &&
                         !on(dl::kDockHalfW + 0.001f, cy + dy);
            }
            // Along the strip its targets come in the order they are drawn, each once.
            {
                std::vector<int> seen;
                for (float x = -0.85f; x < 0.85f; x += 0.001f) {
                    const int got = dl::hitTestMusicStrip(x, cy, rowOn, transport, true).id;
                    if (got >= 0 && (seen.empty() || seen.back() != got)) seen.push_back(got);
                }
                const std::vector<int> want =
                    transport ? std::vector<int>{dl::kStripArrow, dl::kStripSeek, dl::kStripPrevious, dl::kStripPlayPause,
                                                 dl::kStripNext, dl::kStripArrow}
                              : std::vector<int>{dl::kStripArrow, dl::kStripSeek, dl::kStripArrow};
                button = button && seen == want;
            }
            targets = targets && id(dl::kMusicStripCoverX, cy) == dl::kStripArrow && id(-0.50f, cy - 0.03f) == dl::kStripArrow &&
                      id(dl::kMusicStripTextR - 0.005f, cy) == dl::kStripArrow;
            // Between the title zone and the seek bar, between Next (or the time) and the panel button, and
            // left of the cover: the bare band.
            const float gapX = 0.5f * (dl::kMusicStripTextR + dl::kMusicStripTrackL - dl::kMusicStripSeekPadX);
            const float rightGapX = dl::kMusicStripPanelBtnHitL - 0.005f;
            between = between && on(gapX, cy) && id(gapX, cy) == -1 && id(rightGapX, cy) == -1 &&
                      on(-dl::kDockHalfW + 0.005f, cy) && id(-dl::kDockHalfW + 0.005f, cy) == -1;
            // The seek bar: its whole length (plus 1 cm at each end) in a band at least the VR minimum target
            // tall; the place along it is the fraction; with no known length it is the bare band.
            {
                const float tl = dl::kMusicStripTrackL, tr = dl::musicStripTrackR(transport);
                auto sh = [&](float x, float y) { return dl::hitTestMusicStrip(x, y, rowOn, transport, true); };
                const float hh = dl::kMusicStripSeekHitHh - 0.001f;
                seek = seek && sh(tl, cy).id == dl::kStripSeek && sh(tr, cy).id == dl::kStripSeek &&
                       sh(0.5f * (tl + tr), cy + hh).id == dl::kStripSeek && sh(0.5f * (tl + tr), cy - hh).id == dl::kStripSeek &&
                       sh(tl - 0.009f, cy).id == dl::kStripSeek && sh(tr + 0.009f, cy).id == dl::kStripSeek &&
                       sh(tl - 0.012f, cy).id != dl::kStripSeek && sh(tr + 0.012f, cy).id != dl::kStripSeek &&
                       sh(0.0f, cy + dl::kMusicStripSeekHitHh + 0.002f).id == -1;
                seek = seek && near(sh(tl, cy).seekFrac, 0.0f) && near(sh(tr, cy).seekFrac, 1.0f) &&
                       near(sh(0.5f * (tl + tr), cy).seekFrac, 0.5f) && near(sh(tl - 0.009f, cy).seekFrac, 0.0f) &&
                       near(sh(tr + 0.009f, cy).seekFrac, 1.0f);
                seek = seek && near(dl::musicStripSeekFrac(tl - 0.5f, transport), 0.0f) &&
                       near(dl::musicStripSeekFrac(tr + 0.5f, transport), 1.0f);
                seek = seek && dl::hitTestMusicStrip(0.0f, cy, rowOn, transport, false).id == -1 &&
                       dl::hitTestMusicStrip(0.0f, cy, rowOn, transport, false).onStrip;
                // Its target never takes the title zone, the time readout, a button or the panel button.
                seek = seek && sh(dl::kMusicStripTextR, cy).id == dl::kStripArrow &&
                       sh(tr + dl::kMusicStripTimeGap + 0.001f, cy).id == -1;
                seek = seek && 2.0f * dl::kMusicStripSeekHitHh >= dl::kVrMinTargetH;
            }
            outside = outside && !on(0.0f, cy + 0.0505f) && !on(0.0f, cy - 0.0505f) && !on(-dl::kDockHalfW - 0.01f, cy) &&
                      !on(dl::kDockHalfW + 0.002f, cy) && !on(dl::kMusicStripPanelBtnX, cy + 0.0505f) &&
                      !on(0.48f, dl::kBarY - dl::kDockHalfH + 0.01f);
        }
        const dl::Rect pr = dl::musicPanelRect(rowOn);
        panel = panel && near(pr.bottom(), dl::dockOutlineBottom(rowOn, true)) && near(pr.left(), 0.816f) &&
                near(pr.right(), 1.456f) && near(pr.top() - pr.bottom(), 0.92f);
    }
    check(targets, "strip: |< || >| (only with a screen open), the cover / title zone at centres and edges");
    check(button, "strip: the panel button takes the laser wherever it is drawn and in the strip's whole right corner, nothing past the dock");
    check(between, "strip: between its targets the band catches the laser with no target");
    check(seek, "strip: the seek bar is a VR-sized target along the whole line (click / drag place 0..1), never on its neighbours");
    check(outside, "strip: nothing outside its band is taken");
    check(rows, "strip: under the dock body, the frame-step plate and the multi-screen row, never on them");
    check(panel, "side panel: right of the dock, bottom-aligned with the dock and its strip");
    const float panelWindowLeft = dl::kDockHalfW + dl::kMusicPanelGap - dl::kMusicPanelMargin;
    check(dl::kDockHalfW < panelWindowLeft &&
              dl::kFilmstripHalfW + dl::kFilmstripReturnGap + 2.0f * dl::kFilmstripReturnR + uitok::kGlowSpread < panelWindowLeft,
          "the dock and the filmstrip's return button (glow included) stay left of the side panel's window");
    const float btnL = dl::kMusicStripPanelBtnX - dl::kMusicStripPanelBtnHw, btnR = dl::kMusicStripPanelBtnX + dl::kMusicStripPanelBtnHw;
    check(near(btnR, dl::kDockHalfW - 0.045f) && near(dl::kMusicStripPanelBtnHh, uitok::kCtlM) &&
              dl::kDockHalfW - dl::kMusicStripPanelBtnHitL >= 0.053f && dl::kMusicStripH >= 0.053f &&
              btnL - (dl::kMusicStripBtnX[2] + dl::kMusicStripBtnR) > dl::kMusicStripBtnX[1] - dl::kMusicStripBtnX[0] - 2.0f * dl::kMusicStripBtnR,
          "panel button: a dock pill ending on the groove's right edge, its target over 1.6 degrees both ways, a group of its own");
    bool tip = true;
    for (const float hw : {0.052f, 0.15f, 0.30f}) {  // (up to Text Size 175 %)
        tip = tip && dl::musicStripTipX(hw) + hw <= dl::kDockHalfW - 0.01f + 1e-5f && dl::musicStripTipX(hw) - hw >= -dl::kDockHalfW;
    }
    // (Under the lowest flank pill, 0.128 + kCtlM below kBarY, and above the button.)
    const float tipY = dl::musicStripCentreY(false) + dl::kMusicStripTipAbove;
    tip = tip && tipY + dl::kMusicStripTipHh < dl::kBarY - 0.128f - uitok::kCtlM - 0.010f &&
          tipY - dl::kMusicStripTipHh > dl::musicStripCentreY(false) + dl::kMusicStripPanelBtnHh + uitok::kGlowSpread;
    check(tip, "panel button: its tooltip stays inside the dock, between the lowest flank pill and the button");
    check(near(dl::panelIconChevronHw(0.0f), dl::kPanelIconChevronH) && near(dl::panelIconChevronHw(1.0f), -dl::kPanelIconChevronH) &&
              std::fabs(dl::panelIconChevronHw(0.5f)) >= 0.0032f && dl::panelIconChevronHw(0.4f) > 0.0f && dl::panelIconChevronHw(0.6f) < 0.0f,
          "panel button: the chevron turns from > to < with the drawer and is never a zero-width quad");

    // The narrow dock's rows (DOCK_WIDTH_PROPOSAL.md): one pill width both sides, margins to the edge and
    // to the transport well; the frame-step plate between the pills' inner edges; the timeline, its time
    // readouts and their target inside the groove; the filmstrip inside the dock with its return button
    // left of the side panel.
    const float pillL = dl::kFlankPillCx - dl::kFlankPillHw, pillR = dl::kFlankPillCx + dl::kFlankPillHw;
    const float groove = dl::kDockHalfW - 0.045f;
    check(near(pillL, 0.375f) && near(pillR, 0.725f) && dl::kDockHalfW - pillR >= 0.074f && pillL - 0.306f >= 0.068f,
          "dock: flank pills 35 cm wide at +-0.55, 7.5 cm from the edge and 6.9 cm from Stop / Hide");
    check(fsp::kMaxHalfW < pillL, "dock: the frame-step plate (widest) stays between the flank pills' inner edges");
    check(dl::kTimelineHalfW + dl::kTimelineTimeGap + dl::kTimelineTimeMaxW <= groove + 1e-5f &&
              dl::kTimelineTimeHitR <= groove + 1e-5f && dl::kTimelineHitHalfW < dl::kTimelineHalfW + dl::kTimelineTimeGap,
          "dock: the timeline, its time readouts and the time's target stay inside the groove");
    check(near(dl::timelineFrac(-dl::kTimelineHalfW), 0.0f) && near(dl::timelineFrac(dl::kTimelineHalfW), 1.0f) &&
              near(dl::timelineFrac(0.0f), 0.5f) && near(dl::timelineFrac(-dl::kTimelineHitHalfW), 0.0f) &&
              near(dl::timelineFrac(dl::kTimelineHitHalfW), 1.0f),
          "dock: the timeline maps its ends to 0 and 1 (its target's ends hold them)");
    check(dl::kFilmstripHalfW + dl::kFilmstripReturnGap + 2.0f * dl::kFilmstripReturnR <= dl::kDockHalfW &&
              dl::kFilmstripHalfW < groove,
          "dock: the filmstrip and its return button stay over the dock");
    check(dl::kMusicStripCoverX - dl::kMusicStripCoverHalf > -dl::kDockHalfW && dl::kMusicStripInfoL > -dl::kDockHalfW &&
              dl::kMusicStripBtnX[2] + dl::kMusicStripBtnHitR < dl::kDockHalfW,
          "strip: its cover, title zone and buttons stay inside the narrow dock");
}

int main(int argc, char** argv) {
    dockLayoutChecks();
    char tmpl[] = "/tmp/pvr-colour-test-XXXXXX";
    const char* home = mkdtemp(tmpl);
    if (!home) {
        std::printf("no temporary folder\n");
        return 2;
    }
    setenv("HOME", home, 1);
    const std::string conf = std::string(home) + "/.config/pixelvr/settings.conf";
    std::filesystem::create_directories(std::string(home) + "/.config/pixelvr");

    // --- helpers ---
    // The swatches are the colours the fixed choices had (the renderer's old float tables).
    const float oldText[5][3] = {{0.97f, 0.98f, 1.00f}, {0.82f, 0.95f, 1.00f}, {1.00f, 0.96f, 0.88f},
                                 {1.00f, 0.90f, 0.58f}, {0.78f, 0.98f, 0.86f}};
    const float oldAccent[5][3] = {{0.25f, 0.78f, 1.00f}, {0.18f, 0.85f, 0.52f}, {1.00f, 0.68f, 0.20f},
                                   {0.68f, 0.42f, 1.00f}, {0.96f, 0.28f, 0.36f}};
    bool same = true, untouched = true;
    for (int i = 0; i < 5; ++i) {
        same = same && uicolor::fromFloat(oldText[i]) == uicolor::kTextSwatches[i].rgb &&
               uicolor::fromFloat(oldAccent[i]) == uicolor::kAccentSwatches[i].rgb;
        untouched = untouched && uicolor::usable(false, uicolor::kTextSwatches[i].rgb) == uicolor::kTextSwatches[i].rgb &&
                    uicolor::usable(true, uicolor::kAccentSwatches[i].rgb) == uicolor::kAccentSwatches[i].rgb;
    }
    check(same, "swatches equal the old fixed colours");
    check(untouched, "the guard rails leave every swatch as it is");

    uint32_t c = 0;
    check(uicolor::parseHex("40c7ff", c) && c == 0x40C7FF && uicolor::parseHex("#40C7FF", c) && c == 0x40C7FF, "hex is read");
    check(!uicolor::parseHex("40c7f", c) && !uicolor::parseHex("40c7fg", c) && !uicolor::parseHex("", c), "bad hex is refused");
    check(uicolor::toHex(0x0A0B0C) == "0A0B0C", "hex is written");

    bool round = true;
    for (uint32_t rgb : {0x40C7FFu, 0xF5475Cu, 0x123456u, 0xFFFFFFu, 0x808080u, 0x00FF00u, 0xFF00FFu}) {
        float f[3], back[3], h = 0.0f, s = 0.0f, v = 0.0f;
        uicolor::toFloat(rgb, f);
        uicolor::rgbToHsv(f, h, s, v);
        uicolor::hsvToRgb(h, s, v, back);
        round = round && uicolor::fromFloat(back) == rgb;
    }
    check(round, "RGB -> HSV -> RGB gives the same colour");

    bool bright = true, stable = true;
    for (uint32_t rgb : {0x000000u, 0x0000FFu, 0x200000u, 0x101010u, 0x003300u, 0x4B0082u, 0x00007Fu}) {
        const uint32_t t = uicolor::usable(false, rgb), a = uicolor::usable(true, rgb);
        std::printf("      %06X -> text %06X (lum %.3f), accent %06X (lum %.3f)\n", rgb, t, lum(t), a, lum(a));
        bright = bright && lum(t) >= uicolor::kMinTextLuminance - 0.006f && lum(a) >= uicolor::kMinAccentLuminance - 0.006f;
        stable = stable && uicolor::usable(false, t) == t && uicolor::usable(true, a) == a;
    }
    check(bright, "too dark colours are brightened to the minimum");
    check(stable, "a brightened colour is not changed again");
    {
        float f[3], h = 0.0f, s = 0.0f, v = 0.0f, hb = 0.0f;
        uicolor::toFloat(0x0000FF, f);
        uicolor::rgbToHsv(f, h, s, v);
        uicolor::toFloat(uicolor::usable(false, 0x0000FF), f);
        uicolor::rgbToHsv(f, hb, s, v);
        check(std::fabs(h - hb) < 0.01f, "a brightened blue is still blue");
    }

    // --- design tokens: text roles, labels on accent fills, meaning colours ---
    {
        // Every text role keeps its contrast on the lightest surface text sits on, for the
        // swatches and for the darkest text colours the guard allows.
        bool roles = true, order = true;
        std::vector<uint32_t> texts;
        for (const auto& sw : uicolor::kTextSwatches) texts.push_back(sw.rgb);
        for (uint32_t rgb : {0x000000u, 0x0000FFu, 0x400000u, 0x606060u}) texts.push_back(uicolor::usable(false, rgb));
        const float* surf = uitok::kTextGuardSurface.data();
        for (uint32_t rgb : texts) {
            float t[3];
            uicolor::toFloat(rgb, t);
            const auto sec = uitok::textSecondary(t), dis = uitok::textDisabled(t);
            const float cp = uitok::contrast(t, surf), cs = uitok::contrast(sec.data(), surf),
                        cd = uitok::contrast(dis.data(), surf);
            std::printf("      text %06X: primary %.1f:1, secondary %.1f:1, disabled %.1f:1\n", rgb, cp, cs, cd);
            roles = roles && cs >= std::min(cp, uitok::kSecondaryContrast) - 0.05f &&
                    cd >= std::min(cp, uitok::kDisabledContrast) - 0.05f;
            order = order && cp >= cs - 0.01f && cs >= cd - 0.01f;
        }
        check(roles, "secondary and disabled text keep their contrast guard");
        check(order, "primary >= secondary >= disabled");

        // A label on an accent fill is readable for any accent (stock and picked, guarded), at rest
        // and under the laser, with one label colour for both.
        bool labels = true;
        std::vector<uint32_t> accents;
        for (const auto& sw : uicolor::kAccentSwatches) accents.push_back(sw.rgb);
        for (uint32_t rgb : {0xFFFF00u, 0x00FFAAu, 0x1A237Eu, 0x4B0082u, 0x000000u, 0x808080u, 0xFFFFFFu})
            accents.push_back(uicolor::usable(true, rgb));
        for (uint32_t rgb : accents) {
            float a[3];
            uicolor::toFloat(rgb, a);
            const auto lab = uitok::labelOnAccent(a);
            for (float k : {uitok::kPrimaryRest, 1.0f}) {
                const float fill[3] = {a[0] * k, a[1] * k, a[2] * k};
                const float c = uitok::contrast(lab.data(), fill);
                std::printf("      accent %06X x%.2f: label %s %.1f:1\n", rgb, k, lab[0] > 0.5f ? "light" : "dark", c);
                labels = labels && c >= 3.5f;
            }
        }
        check(labels, "the primary button's label has at least 3.5:1 (bold text) on every accent");

        // Accent text is never darker than the text guard.
        float deep[3];
        uicolor::toFloat(uicolor::usable(true, 0x1A237E), deep);
        check(uicolor::luminance(uitok::accentText(deep).data()) >= uicolor::kMinTextLuminance - 0.01f,
              "a dark accent is brightened for text");

        // Collisions: Crimson looks like Delete, Emerald like Done, Amber like a warning; Cyan / Purple like none.
        auto coll = [](uint32_t rgb, const uitok::Semantic& s) {
            float a[3];
            uicolor::toFloat(rgb, a);
            return uitok::collides(a, s);
        };
        check(coll(0xF5475C, uitok::kDanger) && coll(0x2ED985, uitok::kSuccess) && coll(0xFFAD33, uitok::kWarning),
              "red / green / amber accents are recognised as close to the meaning colours");
        check(!coll(0x40C7FF, uitok::kDanger) && !coll(0x40C7FF, uitok::kSuccess) && !coll(0x40C7FF, uitok::kWarning) &&
                  !coll(0xAD6BFF, uitok::kDanger) && !coll(0x808080, uitok::kDanger),
              "cyan, purple and grey accents collide with none");
    }

    // --- Settings: a new install, and an update from a version that knew none of these keys ---
    {
        const auto look = [](const SettingsMenu& m) {
            return std::to_string(m.screenDistance()).substr(0, 3) + " " + std::to_string(m.curvatureIdx()) + " " +
                   uicolor::toHex(m.uiAccentRgb()) + " " +
                   std::to_string(m.slideshowIntervalSec()) + " " + std::to_string(m.silentScrub()) +
                   std::to_string(m.silentZoom()) + std::to_string(m.silentRecenter()) + std::to_string(m.moveShowsUi()) +
                   std::to_string(m.lyricsOnline());  // (2D to 3D: depth3d_test)
        };
        const std::string played = std::string(home) + "/.config/pixelvr/playback_state.tsv";
        std::filesystem::remove(conf);
        SettingsMenu fresh;
        check(look(fresh) == "3.0 2 F5475C 10 11100", ("a new install starts with the chosen defaults: " + look(fresh)).c_str());
        { std::ofstream f(played); }
        check(look(SettingsMenu()) == look(fresh), "... and keeps them at the next start, with nothing changed");
        std::filesystem::remove(conf);
        const std::string untouched = look(SettingsMenu());
        std::filesystem::remove(played);
        const std::string manifest = std::string(home) + "/.config/pixelvr/pixelvr.vrmanifest";
        std::filesystem::remove(conf);
        { std::ofstream f(manifest); }
        const std::string onlyStarted = look(SettingsMenu());
        std::filesystem::remove(manifest);
        { std::ofstream f(conf); f << "stereo=0\n"; }
        SettingsMenu old;
        check(look(old) == "4.0 0 40C7FF 5 00010", ("an old settings file keeps what it was used to: " + look(old)).c_str());
        check(onlyStarted == look(old), "... nor one who only looked at pictures or the web (the SteamVR manifest is there)");
        check(untouched == look(old), "... and so does one who never changed a setting (no file, but something played)");
        check(old.glowReach() > fresh.glowReach(), "... and its wide glow");
        old.saveConfig();
        check(look(SettingsMenu()) == look(old), "... also once it is saved again");
        fresh.saveConfig();
        check(look(SettingsMenu()) == look(fresh), "the new defaults are saved and read back");
    }

    // --- Settings: a file from before the picker ---
    {
        std::ofstream f(conf);
        f << "ui_text_scale=2\nui_text_color=3\nui_accent_color=4\n";
    }
    {
        SettingsMenu m;
        check(m.uiTextRgb() == uicolor::kTextSwatches[3].rgb && m.uiAccentRgb() == uicolor::kAccentSwatches[4].rgb,
              "old saved choices become their colours");
        m.saveConfig();
        const std::string s = slurp(conf);
        check(s.find("ui_text_rgb=FFE694") != std::string::npos && s.find("ui_accent_rgb=F5475C") != std::string::npos &&
                  s.find("ui_text_color=") == std::string::npos,
              "they are saved as RGB");

        // The picker pages.
        check(openPicker(m, "Accent Color") && m.colorPickerTarget() == 1 && m.rows().empty(), "the accent row opens its picker");
        std::printf("      title: %s | status: %s\n", m.title().c_str(), m.status().c_str());
        float f3[3], h = 0.0f, s2 = 0.0f, v = 0.0f;
        uicolor::toFloat(uicolor::kAccentSwatches[4].rgb, f3);
        uicolor::rgbToHsv(f3, h, s2, v);
        check(std::fabs(m.pickerHue() - h) < 1e-4f && std::fabs(m.pickerSat() - s2) < 1e-4f && std::fabs(m.pickerVal() - v) < 1e-4f,
              "the markers start on the colour in use");
        m.pickerSetHue(1.0f / 3.0f);  // green
        m.pickerSetSatVal(1.0f, 1.0f);
        check(m.uiAccentRgb() == 0x00FF00 && !m.pickerAdjusted(), "dragging changes the colour at once");
        check(slurp(conf).find("ui_accent_rgb=F5475C") != std::string::npos, "... without writing the file on every step");
        m.pickerSetSatVal(1.0f, 0.05f);  // nearly black
        check(m.pickerAdjusted() && lum(m.uiAccentRgb()) >= uicolor::kMinAccentLuminance - 0.006f && m.pickerVal() == 0.05f,
              "a nearly black accent is brightened, the marker stays where it was put");
        m.pickerReset();
        check(m.uiAccentRgb() == 0xF5475C, "Reset gives the default accent");
        m.pickerSetSatVal(0.5f, 0.9f);
        m.pickerSetHue(1.0f / 3.0f);
        const uint32_t picked = m.uiAccentRgb();
        check(m.navigateBack() && m.section() == 1 && m.selected() == 2, "Back returns to the row");
        check(slurp(conf).find("ui_accent_rgb=" + uicolor::toHex(picked)) != std::string::npos, "Back keeps (saves) the colour");
        std::printf("      row value: %s\n", m.rows()[2].value.c_str());

        check(openPicker(m, "Text Color") && m.colorPickerTarget() == 0, "the text row opens its picker");
        m.pickerSetHue(2.0f / 3.0f);  // blue
        m.pickerSetSatVal(1.0f, 1.0f);
        check(m.pickerAdjusted() && lum(m.uiTextRgb()) >= uicolor::kMinTextLuminance - 0.006f, "a pure blue text colour is lightened");
        m.pickerCommit();
        m.pickerPickSwatch(1);
        check(m.uiTextRgb() == uicolor::kTextSwatches[1].rgb && slurp(conf).find("ui_text_rgb=D1F2FF") != std::string::npos,
              "a suggested colour is taken and saved");
        m.pickerReset();
        check(m.uiTextRgb() == uicolor::kTextSwatches[0].rgb, "Reset gives the default");
        m.pickerSetSatVal(0.3f, 0.8f);
        m.close();  // leaving Settings mid-change keeps the colour too
        check(slurp(conf).find("ui_text_rgb=" + uicolor::toHex(m.uiTextRgb())) != std::string::npos, "closing Settings saves the colour");
        m.open();
        check(m.colorPickerTarget() < 0 && m.section() == 1, "Settings reopens on UI & Appearance");
    }
    {
        SettingsMenu m;  // a new start reads the RGB values
        const std::string s = slurp(conf);
        check(s.find("ui_text_rgb=" + uicolor::toHex(m.uiTextRgb())) != std::string::npos &&
                  s.find("ui_accent_rgb=" + uicolor::toHex(m.uiAccentRgb())) != std::string::npos && m.uiAccentRgb() != 0x40C7FF,
              "the saved colours are read back");
    }
    {
        std::ofstream f(conf);  // a hand-edited file: black text, a broken accent value
        f << "ui_text_rgb=000000\nui_accent_rgb=zzzzzz\nui_accent_color=2\n";
    }
    {
        SettingsMenu m;
        check(lum(m.uiTextRgb()) >= uicolor::kMinTextLuminance - 0.006f, "black text from the file is brightened");
        check(m.uiAccentRgb() == uicolor::kAccentSwatches[2].rgb, "a broken RGB value falls back to the old choice");
    }

    // --- Passthrough and its dimming (Display & Cinema) ---
    passthroughChecks(conf);

    // --- Settings choices that do not fit their card: the picker dialog ---
    pickerLogicChecks();
    {
        std::ofstream f(conf);
        f << "ui_text_scale=2\n";
    }
    {
        SettingsMenu m;  // the answer of the picker reaches the setting (no measure: 5 options are enough)
        m.setSection(3);
        int row = -1;
        for (int i = 0; i < static_cast<int>(m.rows().size()); ++i) {
            if (m.rows()[static_cast<std::size_t>(i)].action == SettingsMenu::Action::CycleKeyboardLayout) row = i;
        }
        check(row >= 0 && m.rows()[static_cast<std::size_t>(row)].picker, "Keyboard Layout opens the picker");
        if (row >= 0) {
            m.setSelected(row);
            check(m.press() == SettingsMenu::Action::OpenSettingPicker && m.keyboardLayout() == 0,
                  "A on it asks for the dialog and changes nothing");
            check(m.pickOption(SettingsMenu::Action::CycleKeyboardLayout, 3) == SettingsMenu::Action::CycleKeyboardLayout &&
                      m.keyboardLayout() == 3 && slurp(conf).find("keyboard_layout=3") != std::string::npos,
                  "the picked option is set and saved");
            check(m.pickOption(SettingsMenu::Action::CycleKeyboardLayout, 1) == SettingsMenu::Action::CycleKeyboardLayout &&
                      m.keyboardLayout() == 1, "... also one before it (it cycles round)");
            bool changed = false;
            m.setSelected(row);
            m.navLeftRight(1, changed);
            check(changed && m.keyboardLayout() == 2, "Right still steps a picker row");
            check(m.pickOption(SettingsMenu::Action::CycleKeyboardLayout, 9) == SettingsMenu::Action::None &&
                      m.keyboardLayout() == 2, "an option out of range changes nothing");
        }
    }
#ifdef PIXELVR_HAVE_FREETYPE
    {
        std::string dir = argc > 1 ? argv[1] : "";
#ifdef PVR_TEST_FONT_DIR
        if (dir.empty()) dir = PVR_TEST_FONT_DIR;
#endif
        for (const char* d : {"assets/fonts", "../assets/fonts", "../../assets/fonts"}) {  // (run from the source tree)
            std::error_code fe;
            if ((dir.empty() || !std::filesystem::exists(dir + "/Inter-Medium.ttf", fe)) &&
                std::filesystem::exists(std::string(d) + "/Inter-Medium.ttf", fe)) {
                dir = d;
            }
        }
        const FontAtlas reg = buildFontAtlas((dir + "/Inter-Medium.ttf").c_str(), 96);
        const FontAtlas bold = buildFontAtlas((dir + "/Inter-SemiBold.ttf").c_str(), 96);
        check(reg.ok && bold.ok, "the UI fonts load (assets/fonts)");
        if (reg.ok) {
            const char* const kSizes[] = {"90%", "105%", "120%", "140%", "160%"};
            const int kSections[] = {0, 1, 5, 2, 3, 4, SettingsMenu::kPassthroughSection};
            bool kbAlways = true, comboAlways = true, kbSeen = false, comboSeen = false, pillsFit = true, slidersFit = true, notesFit = true, hintsFit = true;
            bool cardsFit = true, reasonsFit = true;
            bool pickerWrap = true, pickerNoScroll = true, pickerValueFits = true;
            for (int ti = 0; ti < 5; ++ti) {
                {
                    std::ofstream f(conf);
                    f << "ui_text_scale=" << ti << "\n";
                }
                SettingsMenu m;
                const float ts = m.uiTextScale();
                m.setTextMeasure([&](int role, float t, const std::string& s) {
                    return uiTextWidth(reg, &bold, role == SettingsMenu::kMeasureCaption ? uitok::kTextCaption : uitok::kTextSecondary, t, s);
                });
                const sp::Measure sec = [&](const std::string& s) { return uiTextWidth(reg, &bold, uitok::kTextSecondary, ts, s); };
                const sp::Measure cap = [&](const std::string& s) { return uiTextWidth(reg, &bold, uitok::kTextCaption, ts, s); };
                std::string list, smallStatus;
                // Display & Cinema and the Passthrough page also with the room always on, and not offered.
                for (int pass = 0; pass < static_cast<int>(std::size(kSections)) + 4; ++pass) {
                    const int section = pass < 2 ? 0 : (pass < 4 ? SettingsMenu::kPassthroughSection : kSections[pass - 4]);
                    m.setPassthroughOffered(pass != 1 && pass != 3, false);
                    m.benchSetPassthrough(pass == 0 || pass == 2);
                    m.setSection(section);
                    if (section == 0 || section == SettingsMenu::kPassthroughSection) {
                        cardsFit = cardsFit && m.rows().size() <= 12;
                        for (const SettingsMenu::Row& r : m.rows()) {
                            // (On the card the value text is Secondary size and cut at the well's width.)
                            if (section == 0 && r.label.rfind("Passthrough", 0) != 0) continue;
                            cardsFit = cardsFit && sec(r.label) <= 0.55f;
                            reasonsFit = reasonsFit && (r.enabled || sec(r.reason) <= 0.51f);
                        }
                    }
                    const sp::StatusFit hf = sp::fitStatus(m.status(), sec, cap);
                    if (!hf.fits) {
                        hintsFit = false;
                        std::printf("      page %d hint does not fit at %s\n", section, kSizes[ti]);
                    }
                    for (const SettingsMenu::Row& r : m.rows()) {
                        const bool kb = r.action == SettingsMenu::Action::CycleKeyboardLayout;
                        const bool combo = r.action == SettingsMenu::Action::CycleVaultComboFeedback;
                        if (kb) { kbSeen = true; kbAlways = kbAlways && r.picker; }
                        if (combo) { comboSeen = true; comboAlways = comboAlways && r.picker; }
                        if (!r.note.empty()) {
                            const sp::StatusFit nf = sp::fitStatus(r.note, sec, cap);
                            if (!nf.fits) {
                                notesFit = false;
                                std::printf("      \"%s\" explanation: %d lines at %s\n", r.label.c_str(),
                                            static_cast<int>(nf.lines.size()), kSizes[ti]);
                            }
                            if (nf.caption) smallStatus += " " + r.label + ";";
                        }
                        if (r.picker) {
                            const bool seg = r.kind == SettingsMenu::Kind::Segmented;
                            const sp::Reason why = seg ? sp::segmentedNeedsPicker(r.options, !r.optionNotes.empty(), sec)
                                                       : sp::sliderNeedsPicker(r.options, cap);
                            list += " " + r.label + " (" + sp::reasonName(why) + ");";
                            // (The card's value text: the renderer's action-row room, 0.48 m.)
                            for (const std::string& o : r.options) pickerValueFits = pickerValueFits && sec(o) <= 0.48f;
                            int scroll = 0;
                            const sp::PickerLayout L = sp::layoutPicker(r.options, r.optionNotes, r.note, r.stepIdx, scroll,
                                                                        uitok::kTextBody * ts, uitok::kTextSecondary * ts, sec);
                            if (L.moreAbove || L.moreBelow) {
                                pickerNoScroll = false;
                                std::printf("      %s picker scrolls at %s\n", r.label.c_str(), kSizes[ti]);
                            }
                            for (std::size_t o = 0; o < r.optionNotes.size(); ++o) {
                                const auto& lines = L.rows[o].noteLines;
                                bool ok = sameWords(r.optionNotes[o], lines);
                                for (const std::string& l : lines) {
                                    ok = ok && (sec(l) <= sp::pickerNoteWidth() + 1e-4f || l.find(' ') == std::string::npos);
                                }
                                pickerWrap = pickerWrap && ok;
                            }
                            pickerWrap = pickerWrap && sameWords(r.note, L.introLines);
                        } else if (r.kind == SettingsMenu::Kind::Segmented) {
                            for (const std::string& o : r.options) {
                                if (sec(o) > sp::segmentTextRoom(static_cast<int>(r.options.size())) + 1e-4f) pillsFit = false;
                            }
                        } else if (r.kind == SettingsMenu::Kind::Choice && static_cast<int>(r.options.size()) == r.steps) {
                            for (const std::string& o : r.options) {
                                if (cap(o) > sp::sliderValueRoom() + 1e-4f) slidersFit = false;
                            }
                        }
                    }
                }
                std::printf("      Text Size %s pickers:%s\n", kSizes[ti], list.c_str());
                if (!smallStatus.empty()) std::printf("      Text Size %s explanations at Caption:%s\n", kSizes[ti], smallStatus.c_str());
            }
            check(cardsFit, "Display & Cinema, Passthrough: 12 cards at most, the passthrough labels fit their card at every Text Size");
            check(reasonsFit, "... and so does the reason why passthrough is off");
            check(kbSeen && kbAlways, "Keyboard Layout is a picker at every Text Size");
            check(comboSeen && comboAlways, "Combo Feedback (vault rumble) is a picker at every Text Size");
            check(pillsFit, "every choice left as pills fits its pills");
            check(slidersFit, "every slider left in its card fits its step names");
            check(notesFit, "every row explanation fits the status line in full (4 Caption lines at most)");
            check(hintsFit, "every page hint fits the status line in full");
            check(pickerWrap, "picker explanations wrap in full inside the row (no word lost)");
            check(pickerNoScroll, "every settings picker shows all its options without scrolling");
            check(pickerValueFits, "a picker row shows the option in use in full on its card");

            // The frame-step timecode plate (gfx/frame_step_plate.hpp), in the heading face as drawn:
            // the widest readout fits the plate at every Text Size, a usual one keeps its full size, and
            // the digits stay inside the plate's height.
            namespace fsp = pixelvr::frame_step_plate;
            const auto headingWidth = [&](float size, const std::string& run) {
                const float sc = size / reg.lineHeight;
                float w = 0.0f;
                for (std::size_t i = 0; i < run.size(); ++i) {
                    unsigned c = static_cast<unsigned char>(run[i]);
                    if ((c & 0xE0) == 0xC0 && i + 1 < run.size()) {
                        c = ((c & 0x1F) << 6) | (static_cast<unsigned char>(run[++i]) & 0x3F);
                    }
                    w += bold.glyphs[c < 256 ? c : '?'].advance * sc;
                }
                return w;
            };
            const auto readoutWidth = [&](float size, const std::string& s) {
                float digitW = 0.0f;
                for (char c = '0'; c <= '9'; ++c) digitW = std::max(digitW, headingWidth(size, std::string(1, c)));
                return fsp::tabularWidth(s, digitW, [&](const std::string& run) { return headingWidth(size, run); });
            };
            check(bold.glyphs[0xB7].advance > 0.0f, "the plate's separator (middle dot) is in the heading face");
            bool widestFits = true, usualFull = true, digitsInside = true, plateInDock = true;
            const std::string widest = "88:88:88.888  \xC2\xB7  F 888888";
            const std::string usual = "1:23:45.678  \xC2\xB7  F 150000";
            for (int ti = 0; ti < 5; ++ti) {
                {
                    std::ofstream f(conf);
                    f << "ui_text_scale=" << ti << "\n";
                }
                SettingsMenu m;
                const float ts = m.uiTextScale();
                const float nominal = fsp::nominalTextSize(ts);
                const float fitted = fsp::fittedTextSize(nominal, readoutWidth(nominal, widest));
                const float wWidest = readoutWidth(fitted, widest);
                widestFits = widestFits && wWidest <= fsp::maxTextWidth() + 1e-4f;
                const float wUsual = readoutWidth(nominal, usual);
                usualFull = usualFull && fsp::fittedTextSize(nominal, wUsual) == nominal;
                const float digitH = bold.glyphs['8'].height * nominal / reg.lineHeight;
                digitsInside = digitsInside && digitH <= 2.0f * fsp::kHalfH - 0.010f;
                plateInDock = plateInDock && fsp::halfWidth(wWidest) <= fsp::kMaxHalfW;
                std::printf("      Text Size %s plate: size %.4f (dock time %.4f), widest %.3f m at %.4f, usual %.3f m, "
                            "digits %.4f m of %.4f\n", kSizes[ti], nominal, uitok::kTextTitle * ts, wWidest, fitted,
                            wUsual, digitH, 2.0f * fsp::kHalfH);
            }
            check(widestFits, "frame step: the widest timecode readout fits its plate at every Text Size");
            check(usualFull, "frame step: an H:MM:SS.mmm readout with a 6-digit frame keeps its full size");
            check(digitsInside, "frame step: the readout's digits stay inside the plate (5 mm margins)");
            check(plateInDock, "frame step: the plate stays between the flank pills");

            // The dock's Now Playing strip: its two lines fit the 10 cm row, the time fits its room (or
            // shrinks a little, never below 70 %), and a usual title shows in full.
            namespace dl = pixelvr::dock;
            bool linesFit = true, timeFits = true, titleFull = true, pickerCaptionClear = true;
            for (int ti = 0; ti < 5; ++ti) {
                {
                    std::ofstream f(conf);
                    f << "ui_text_scale=" << ti << "\n";
                }
                SettingsMenu m;
                const float ts = m.uiTextScale();
                const float tSize = dl::musicStripTitleSize(ts), aSize = dl::musicStripArtistSize(ts);
                linesFit = linesFit && tSize + aSize + 0.012f <= 0.090f &&
                           dl::kMusicStripTitleDy + 0.5f * tSize <= 0.5f * dl::kMusicStripH &&
                           dl::kMusicStripArtistDy - 0.5f * aSize >= -0.5f * dl::kMusicStripH &&
                           tSize >= uitok::kTextCaption * 0.85f && aSize >= uitok::kTextCaption * 0.85f;
                const float timeW = uiTextWidth(reg, &bold, uitok::kTextCaption, ts, "59:59 / 59:59");
                const float k = dl::musicStripTimeScale(timeW);
                timeFits = timeFits && k >= 0.70f && timeW * k <= dl::kMusicStripTimeMaxW + 1e-5f;
                // (Sizes in metres at this Text Size: measured as the renderer draws them.)
                const float titleW = uiTextWidth(reg, &bold, tSize / ts, ts, "Midnight City (Live)");
                titleFull = titleFull && titleW <= dl::kMusicStripTextR - dl::kMusicStripTextL;
                std::printf("      Text Size %s strip: title %.4f, artist %.4f, time %.3f m (x%.2f), title %.3f m of %.3f\n",
                            kSizes[ti], tSize, aSize, timeW, k, titleW, dl::kMusicStripTextR - dl::kMusicStripTextL);
                // "Play on which screen?" (owner 2026-12-21: "Add as screen 3" sat on Cancel): the caption line
                // under the screens clears the preview / tiles above and Cancel below (>= 8 mm), Cancel stays
                // inside the dialog, and the widest caption fits its room.
                // (Also the Text Size range's ends, 0.85 and 1.75, which the layout clamps to.)
                for (const float tsP : {ts, 0.85f, 1.75f}) {
                    if (tsP != ts && ti != 0) continue;  // (the ends once)
                    namespace spl = pixelvr::screen_picker;
                    const spl::Rect cancel = spl::cancel(tsP);
                    const float capH = spl::captionH(tsP);
                    bool ok = cancel.bottom() >= -spl::kHalfH + 0.005f;
                    for (const bool spatial : {false, true}) {
                        const float y = spl::captionY(spatial, tsP);
                        const float above = spatial ? spl::preview().bottom() : spl::tileFrame(0).bottom();
                        ok = ok && y + 0.5f * capH <= above - 0.005f && y - 0.5f * capH >= cancel.top() + 0.008f;
                    }
                    // The spatial captions (the renderer falls back to the short "where" when the long one
                    // does not fit, see below; these must fit as they are).
                    float capW = 0.0f;
                    for (const char* c : {"Point at a screen", "Replace screen 3",
                                          "No decoder capacity left: close a screen first", "Add as screen 3 (on top)",
                                          "Add as screen 2 (at the bottom)", "Add as screen 2 (in the middle)"}) {
                        capW = std::max(capW, uiTextWidth(reg, &bold, uitok::kTextSecondary, tsP, c));
                    }
                    ok = ok && capW <= 2.0f * spl::preview().hw;
                    pickerCaptionClear = pickerCaptionClear && ok;
                    const float longW = uiTextWidth(reg, &bold, uitok::kTextSecondary, tsP,
                                                    "Add as screen 3 (opens above screens 1 and 2)");
                    std::printf("      Text Size %s (x%.2f) screen picker: caption %.4f m at %.3f / %.3f, Cancel %.3f..%.3f (dialog %.3f), "
                                "widest short caption %.3f m, long \"where\" %.3f m of %.3f (%s)\n",
                                kSizes[ti], tsP, capH, spl::captionY(true, tsP), spl::captionY(false, tsP),
                                cancel.top(), cancel.bottom(), -spl::kHalfH, capW, longW, 2.0f * spl::preview().hw,
                                longW <= 2.0f * spl::preview().hw ? "fits" : "short form");
                }
            }
            check(pickerCaptionClear, "screen picker: the caption under the screens never touches Cancel at any Text Size");
            // The narrow dock (DOCK_WIDTH_PROPOSAL.md): the flank pill labels fit their pills, shrunk at most to
            // 85 % (as the renderer's drawPillLabel), and the timeline's times fit their 25 cm rooms (shrunk
            // at most a little: the renderer's floor is 80 %).
            bool pillsLabelFit = true, timesFit = true;
            {
                const float pillHw = dl::kFlankPillHw;
                struct PillLabel { const char* text; float room; };
                const PillLabel labels[] = {
                    {"Main Menu", pillHw * 1.6f}, {"Repeat: All", pillHw * 1.55f}, {"Repeat: One", pillHw * 1.55f},
                    {"Loop: Off", pillHw * 1.7f}, {"Shuffle: On", pillHw * 1.88f}, {"Shuffle: Off", pillHw * 1.88f},
                    {"Maximize", pillHw * 1.6f}, {"Minimize", pillHw * 1.6f}, {"Reset Horizon", pillHw * 1.88f},
                    {"Curve: 55 %", pillHw * 1.88f}, {"Audio: English", pillHw * 1.88f}, {"Every 20 s", pillHw * 1.88f},
                    {"3D: Off", (2.0f * pillHw - 0.080f) * 0.9f}};
                // Every preset, and the renderer's clamp (175 %).
                for (int ti = 0; ti < 6; ++ti) {
                    float ts = 1.75f;
                    if (ti < 5) {
                        {
                            std::ofstream f(conf);
                            f << "ui_text_scale=" << ti << "\n";
                        }
                        SettingsMenu m;
                        ts = m.uiTextScale();
                    }
                    float worst = 1.0f;
                    for (const PillLabel& l : labels) {
                        const float w = uiTextWidth(reg, &bold, uitok::kTextBody, ts, l.text);
                        const float k = w <= l.room ? 1.0f : 0.92f * l.room / w;
                        worst = std::min(worst, k);
                    }
                    pillsLabelFit = pillsLabelFit && worst >= 0.85f;
                    const float tSize = uitok::kTextTitle * std::clamp(ts, 0.85f, 1.75f);
                    const float wl = headingWidth(tSize, "1:58:03");
                    const float wr = uiTextWidth(reg, &bold, uitok::kTextTitle, ts, "-1:58:03");
                    const float kl = wl <= dl::kTimelineTimeMaxW ? 1.0f : 0.92f * dl::kTimelineTimeMaxW / wl;
                    const float kr = wr <= dl::kTimelineTimeMaxW ? 1.0f : 0.92f * dl::kTimelineTimeMaxW / wr;
                    timesFit = timesFit && kl >= 0.80f && kr >= 0.80f && wl <= dl::kTimelineTimeMaxW + 1e-4f;
                    std::printf("      Text Size %s dock: smallest pill label x%.2f, times %.3f / %.3f m of %.3f\n",
                                ti < 5 ? kSizes[ti] : "175% (clamp)", worst, wl, wr, dl::kTimelineTimeMaxW);
                }
            }
            check(pillsLabelFit, "dock: every flank pill label fits its 35 cm pill (shrunk at most to 85 %) at every Text Size");
            check(timesFit, "dock: an H:MM:SS elapsed time fits its room in full, -H:MM:SS shrinks at most to 80 %");

            check(linesFit, "strip: title and artist fit the 10 cm row at every Text Size");
            check(timeFits, "strip: \"59:59 / 59:59\" fits its room (shrunk at most to 70 %) at every Text Size");
            check(titleFull, "strip: a 20-character title shows in full at every Text Size (longer ones end in ...)");

            // The music side panel's header tabs: every word fits under its icon, with and without Library, shrunk
            // at most to 85 %.
            bool tabsFit = true;
            for (int ti = 0; ti < 5; ++ti) {
                {
                    std::ofstream f(conf);
                    f << "ui_text_scale=" << ti << "\n";
                }
                SettingsMenu m;
                const float ts = m.uiTextScale();
                float worst = 1.0f;
                for (int tabs = pixelvr::kMusicPanelTabs - 1; tabs <= pixelvr::kMusicPanelTabs; ++tabs) {
                    const pixelvr::MusicPanelLayout pl = pixelvr::computeMusicPanelLayout(1.9f, ts, tabs);
                    for (int i = 0; i < tabs; ++i) {
                        const float avail = 2.0f * pl.tabHw(i) - pl.tabLabelPad;  // (as the renderer)
                        const float w = uiTextWidth(reg, &bold, pl.tabLabelH / ts, ts, pixelvr::musicPanelTabLabel(i, tabs));
                        worst = std::min(worst, std::min(1.0f, avail / std::max(0.001f, w)));
                    }
                }
                tabsFit = tabsFit && worst >= 0.85f;
                std::printf("      Text Size %s side panel tabs: smallest label scale x%.2f\n", kSizes[ti], worst);
            }
            check(tabsFit, "side panel: the tabs' words fit under their icons (shrunk at most to 85 %) at every Text Size");

            // The maximized music screen (MAXIMIZED_PLAYER_REWORK): on a big near, a small far and a tall screen,
            // its tab labels, "Minimize" and "Save as new..." fit as drawn (shrunk at most to 85 %), every
            // transport button stays >= 1.6 degrees.
            {
                struct Scr {
                    float h, d;
                    const char* name;
                };
                const Scr scrs[] = {{1.8f, 3.0f, "1.8 m at 3 m"}, {1.0f, 3.0f, "1.0 m at 3 m"}, {0.6f, 4.0f, "0.6 m at 4 m"},
                                    {2.7f, 2.0f, "2.7 m at 2 m"}, {1.3f, 6.0f, "1.3 m at 6 m"}};
                bool labelsFit = true, targetsOk = true;
                float tinyWorst = 1.0f;
                const float lh = reg.lineHeight > 0.0f ? reg.lineHeight : 1.0f;
                (void)lh;
                for (int ti = 0; ti < 6; ++ti) {
                    float ts = 1.75f;
                    if (ti < 5) {
                        {
                            std::ofstream f(conf);
                            f << "ui_text_scale=" << ti << "\n";
                        }
                        SettingsMenu m;
                        ts = m.uiTextScale();
                    }
                    float worst = 1.0f;
                    std::string worstWhat;
                    for (const Scr& sc : scrs) {
                        const pixelvr::MusicViewLayout ml = pixelvr::computeMusicViewLayout(sc.h, sc.d, ts, nullptr);
                        const pixelvr::MusicScreenLayout& S = ml.scr;
                        const float e = S.ell;
                        auto k = [](float room, float w) { return w <= room ? 1.0f : 0.96f * room / std::max(1e-4f, w); };
                        auto note = [&](float v, const char* what) {
                            if (v < worst) {
                                worst = v;
                                worstWhat = std::string(what) + " on " + sc.name;
                            }
                        };
                        // (Tiny, below 8.5 body lines: the labels may shrink to drawSegTabs' floor of 55 %, never
                        // cut off; Queue / Lyrics are off there.)
                        const bool tiny = ml.cls == pixelvr::MusicScreenClass::Tiny;
                        for (int i = 0; i < 3; ++i) {
                            const char* name = (i == 0 && S.tabShort) ? "Now" : pixelvr::kMusicPanelTabNames[i];
                            const float room = S.tabR[i] - S.tabL[i] - 2.0f * S.tabInset - S.tabLabelPad - S.tabIconW;
                            const float v = k(room, headingWidth(S.tabLabelH, name));
                            if (tiny) {
                                tinyWorst = std::min(tinyWorst, v);
                            } else {
                                note(v, name);
                            }
                        }
                        if (!S.minIconOnly) {
                            const float ic = 0.5f * S.minIconH;
                            const float textL = S.minL() + S.minPad + 2.0f * ic + 0.45f * e;
                            const float room = S.minCx + S.minHw - 0.8f * S.minPad - textL;
                            note(k(room, headingWidth(S.minLabelH, "Minimize")), "Minimize");
                        }
                        const pixelvr::MusicQueueLayout& Q = S.queue;
                        if (ml.cls != pixelvr::MusicScreenClass::Tiny && !Q.iconSave) {
                            const float l = Q.saveNewL + 1.9f * Q.footerHh;
                            const float room = Q.saveNewR - 0.4f * Q.footerHh - l;
                            note(k(room, headingWidth(Q.labelH, "Save as new...")), "Save as new...");
                            const float sl = Q.saveL + 1.9f * Q.footerHh;
                            note(k(Q.saveR - 0.4f * Q.footerHh - sl, headingWidth(Q.labelH, "Save")), "Save");
                        }
                        for (bool nowTab : {true, false}) {
                            const pixelvr::MusicTransportLayout& T = S.transport(nowTab);
                            for (int i = 0; i < 5; ++i) {
                                if (T.shown(i) && 2.0f * T.r[i] < ml.minTarget - 1e-4f) targetsOk = false;
                            }
                        }
                        if (2.0f * S.barHh < ml.minTarget - 1e-4f) targetsOk = false;
                    }
                    labelsFit = labelsFit && worst >= 0.85f;
                    std::printf("      Text Size %s maximized music screen: smallest label scale x%.2f%s%s\n",
                                ti < 5 ? kSizes[ti] : "175% (clamp)", worst, worstWhat.empty() ? "" : " - ",
                                worstWhat.c_str());
                }
                check(labelsFit, "music screen: tabs, Minimize, Save / Save as new... fit as drawn (>= 85 %) on every "
                                 "screen and Text Size");
                std::printf("      Tiny screens: smallest tab label scale x%.2f\n", tinyWorst);
                check(tinyWorst >= 0.55f, "music screen (Tiny): the tab labels shrink at most to 55 % (never cut off)");
                check(targetsOk, "music screen: transport buttons and the header row stay >= 1.6 degrees");
            }
        }
    }
#else
    (void)argc;
    (void)argv;
#endif

    // "Play on which screen?": the new screen shows where it will be opened (owner 2026-12-21).
    {
        namespace sj = pixelvr::screen_join;
        const auto wide = [](const sj::ScreenFit& f, float aspect) { return 1.8f * aspect * sj::fitScale(f, aspect); };
        constexpr float kTv = 16.0f / 9.0f, kFilm = 2.4f, kPhone = 9.0f / 16.0f;
        check(std::fabs(wide(sj::kFitAlone, kTv) - 4.4f) < 1e-3f && std::fabs(wide(sj::kFitAlone, kFilm) - 4.4f) < 1e-3f,
              "screen size: a film and a 16:9 video are as wide");
        check(std::fabs(sj::fitScale(sj::kFitAlone, kPhone) - sj::fitScale(sj::kFitAlone, kTv)) < 1e-3f,
              "screen size: an upright one is as high as a 16:9 one, no higher");
        const auto tv = [](const sj::ScreenFit& f, float was) { return std::fabs(sj::fitScale(f, 16.0f / 9.0f) - was) < 1e-3f; };
        check(tv(sj::kFitTwoBeside, 0.90f) && tv(sj::kFitThreeBeside, 0.72f) && tv(sj::kFitTwoStacked, 0.75f) && tv(sj::kFitThreeStacked, 0.58f) &&
                  tv(sj::kFitCinemaMain, 1.0f) && tv(sj::kFitCinemaSide, 0.62f) && sj::fitScale(sj::kFitTwoBelowOneAbove, kTv) > 0.66f,
              "screen size: 16:9 videos in the layouts are as big as before, or bigger");
        namespace spl = pixelvr::screen_picker;
        auto plan = [](std::vector<int> order, int preset, bool active, bool broken, bool row3, std::vector<int> busy,
                       int slot) {
            sj::JoinInput in;
            in.order = std::move(order);
            in.preset = preset;
            in.layoutActive = active;
            in.layoutBroken = broken;
            in.rowOfThreeChosen = row3;
            in.busyLeftToRight = std::move(busy);
            in.slot = slot;
            return sj::planJoin(in);
        };
        auto is = [](const std::vector<int>& a, std::vector<int> b) { return a == b; };
        // Two side by side + a new one: "two below, one above", the new screen on top.
        sj::JoinPlan p = plan({0, 1}, sj::kSideBySide, true, false, false, {0, 1}, 2);
        check(p.layout && p.preset == sj::kTwoBelowOneAbove && is(p.order, {2, 0, 1}) && p.pruned.empty() &&
                  sj::describe(p, 2).full == "(opens above screens 1 and 2)" && sj::describe(p, 2).brief == "(on top)",
              "screen join: 2 side by side + new = two below, one above, new on top (\"opens above screens 1 and 2\")");
        // After Stop on screen 3 the preset is still "two below, one above" (shown as side by side with two).
        p = plan({0, 1}, sj::kTwoBelowOneAbove, true, false, false, {0, 1}, 2);
        check(p.preset == sj::kTwoBelowOneAbove && is(p.order, {2, 0, 1}),
              "screen join: after Stop on screen 3 the new screen goes on top again");
        p = plan({0, 1}, sj::kSideBySide, true, false, true, {0, 1}, 2);
        check(p.preset == sj::kSideBySide && is(p.order, {0, 1, 2}) && sj::describe(p, 2).full == "(opens right of screen 2)",
              "screen join: \"three in a row\" chosen = appended on the right");
        p = plan({1, 0}, sj::kStacked, true, false, false, {0, 1}, 2);
        check(p.preset == sj::kStacked && is(p.order, {1, 0, 2}) && sj::describe(p, 2).full == "(opens below screen 1)",
              "screen join: stacked = appended below");
        p = plan({0, 1}, sj::kCinema, true, false, false, {0, 1}, 2);
        check(p.preset == sj::kCinema && is(p.order, {0, 1, 2}) && sj::describe(p, 2).full == "(opens right of screen 1)" &&
                  sj::describe(p, 1).full == "(opens left of screen 1)",
              "screen join: cinema = beside the main screen");
        // No layout yet: one starts with the screens on show, left to right, the new one on the right.
        p = plan({}, sj::kSideBySide, false, false, false, {0}, 1);
        check(p.layout && is(p.order, {0, 1}) && sj::describe(p, 1).full == "(opens right of screen 1)",
              "screen join: no layout yet = side by side starts, new screen on the right");
        p = plan({2}, sj::kSideBySide, false, false, false, {1, 0}, 2);
        check(p.layout && p.preset == sj::kTwoBelowOneAbove && is(p.order, {2, 1, 0}),
              "screen join: no layout yet with two screens = the old order is ignored, new on top");
        p = plan({0, 1}, sj::kSideBySide, false, true, false, {0, 1}, 2);
        check(!p.layout && sj::describeFree(2, {1, 0}).full == "(opens right of the others)" &&
                  sj::describeFree(1, {0}).full == "(opens left of screen 1)" && sj::describeFree(0, {1}).brief == "(in front)",
              "screen join: a moved screen = free placement (screen 2 left, screen 3 right)");
        // Free placement, a slot with its own place still (a moved music screen, minimized): described from there.
        {
            const std::vector<sj::Spot> two = {{0, -0.3f, 0.0f}, {1, 0.3f, 0.0f}};
            const bool ok = sj::describeFreeAt({2, 0.0f, 0.6f}, two).full == "(opens above the others)" &&
                            sj::describeFreeAt({2, 0.0f, 0.6f}, two).brief == "(on top)" &&
                            sj::describeFreeAt({2, -0.9f, 0.1f}, two).full == "(opens left of the others)" &&
                            sj::describeFreeAt({2, 0.0f, 0.05f}, two).full == "(opens between screens 1 and 2)" &&
                            sj::describeFreeAt({2, 0.1f, -0.7f}, {{0, 0.0f, 0.0f}}).full == "(opens below screen 1)" &&
                            sj::describeFreeAt({2, 0.8f, 0.2f}, {{0, 0.0f, 0.0f}}).full == "(opens right of screen 1)" &&
                            sj::describeFreeAt({2, 0.0f, 0.0f}, {}).full.empty();
            check(ok, "screen join: free placement, a minimized music screen's own place is described from where it is");
        }
        // A stale entry (a minimized music screen kept its place): the new screen takes it, others drop.
        p = plan({2, 0, 1}, sj::kTwoBelowOneAbove, true, false, false, {0, 1}, 2);
        check(is(p.order, {2, 0, 1}) && p.pruned.empty(), "screen join: the new screen's own old place is kept");
        p = plan({0, 2}, sj::kSideBySide, true, false, false, {0}, 1);
        check(is(p.order, {0, 1}) && is(p.pruned, {2}) && sj::describe(p, 1).full == "(opens right of screen 1)",
              "screen join: a stale entry of another slot is dropped when a screen joins");
        // A reopen of a screen already in the layout (Play Folder's next video, a Replace, an audio-track
        // reopen; busy, or in loadMedia momentarily not) leaves the layout and the music's place alone.
        p = plan({2, 0, 1}, sj::kTwoBelowOneAbove, true, false, false, {0, 1}, 0);
        check(p.layout && p.preset == sj::kTwoBelowOneAbove && is(p.order, {2, 0, 1}) && p.pruned.empty(),
              "screen join: a reopen keeps a minimized music screen's place (two below, one above stays)");
        p = plan({2, 0, 1}, sj::kTwoBelowOneAbove, true, false, false, {1}, 0);
        check(is(p.order, {2, 0, 1}) && p.pruned.empty(), "screen join: a reopen while its screen is closed for it keeps the layout");
        p = plan({0, 1}, sj::kSideBySide, true, false, false, {0}, 0);
        check(p.preset == sj::kSideBySide && is(p.order, {0, 1}) && p.pruned.empty(),
              "screen join: side by side with a minimized music screen: the other screen's reopen keeps both places");
        p = plan({0, 1}, sj::kSideBySide, true, false, false, {0, 1}, 2);  // 1 still loading = busy
        check(p.pruned.empty() && is(p.order, {2, 0, 1}), "screen join: a loading screen keeps its place");
        p = plan({0, 2}, sj::kSideBySide, true, false, false, {2, 0}, 1);
        sj::JoinPlan p3 = plan({1, 0, 2}, sj::kStacked, true, false, false, {1, 0, 2}, 0);
        check(sj::describe(p, 1).full == "(opens above screens 1 and 3)" && sj::describe(p3, 0).full == "(opens between screens 2 and 3)",
              "screen join: the caption names the right neighbours");

        // Every layout fits the preview: inside it, no overlaps, every screen at least 6 cm tall; the
        // controller walks them in reading order; the new screen's "+" and "New screen" stay in its tile.
        struct Case { const char* name; std::vector<spl::Rect> view; };
        const float u = 1.6f, v = 0.9f;
        auto sbs = [&](int n, float k) {
            std::vector<spl::Rect> r;
            for (int i = 0; i < n; ++i) r.push_back({(2.0f * i - (n - 1)) * u * k, 0.0f, u * k, v * k});
            return r;
        };
        const float t = 0.66f, st = 0.58f, ci = 0.62f;
        const std::vector<Case> cases = {
            {"side by side 2", sbs(2, 0.90f)},
            {"side by side 3", sbs(3, 0.72f)},
            {"two below one above", {{0.0f, v * t, u * t, v * t}, {-u * t, -v * t, u * t, v * t}, {u * t, -v * t, u * t, v * t}}},
            {"stacked 3", {{0.0f, 2.0f * v * st, u * st, v * st}, {0.0f, 0.0f, u * st, v * st}, {0.0f, -2.0f * v * st, u * st, v * st}}},
            {"cinema 3", {{-(u + u * ci), 0.0f, u * ci, v * ci}, {0.0f, 0.0f, u, v}, {u + u * ci, 0.0f, u * ci, v * ci}}},
        };
        const spl::Rect box = spl::preview();
        bool inside = true, apart = true, tall = true, labelOk = true;
        for (const Case& c : cases) {
            std::vector<spl::Rect> out(c.view.size());
            spl::fitTiles(c.view.data(), static_cast<int>(c.view.size()), box, out.data());
            float minH = 1.0f;
            for (std::size_t i = 0; i < out.size(); ++i) {
                const spl::Rect& r = out[i];
                inside = inside && r.left() >= box.left() - 1e-4f && r.right() <= box.right() + 1e-4f &&
                         r.bottom() >= box.bottom() - 1e-4f && r.top() <= box.top() + 1e-4f;
                tall = tall && 2.0f * r.hh >= pixelvr::dock::kVrMinTargetH;
                minH = std::min(minH, 2.0f * r.hh);
                for (std::size_t j = i + 1; j < out.size(); ++j) {
                    const float ox = std::min(r.right(), out[j].right()) - std::max(r.left(), out[j].left());
                    const float oy = std::min(r.top(), out[j].top()) - std::max(r.bottom(), out[j].bottom());
                    apart = apart && (ox <= 1e-4f || oy <= 1e-4f);  // (snapped edges touch)
                }
                for (const float ts : {0.85f, 1.0f, 1.4f, 1.75f}) {
                    const float h = 2.0f * r.hh;
                    const float arm = std::min(0.026f, 0.30f * h);
                    if (!spl::ghostLabelFits(h, ts)) {
                        labelOk = labelOk && arm <= r.hh;  // the "+" alone, centred
                        continue;
                    }
                    const float plusTop = spl::kGhostPlusLift + arm, plusBottom = spl::kGhostPlusLift - arm;
                    const float labTop = spl::ghostLabelDy(ts) + 0.5f * spl::ghostLabelH(ts);
                    const float labBottom = spl::ghostLabelDy(ts) - 0.5f * spl::ghostLabelH(ts);
                    labelOk = labelOk && plusTop <= r.hh && plusBottom >= labTop + 0.004f && labBottom >= -r.hh + 0.004f;
                }
            }
            std::printf("      screen picker %s: smallest screen %.3f m tall in the %.2f x %.2f m preview\n", c.name, minH,
                        2.0f * box.hw, 2.0f * box.hh);
        }
        check(inside, "screen picker: every layout's screens fit inside the preview");
        check(apart, "screen picker: no two screens overlap in the preview");
        check(tall, "screen picker: every screen tile is at least 6 cm tall (a laser target)");
        check(labelOk, "screen picker: the new screen's \"+\" and \"New screen\" stay inside its tile at every Text Size");
        // Reading order and Up / Down: two below, one above (top = 2, below 0 | 1) and cinema (1 | 0 | 2).
        {
            std::vector<spl::Rect> out(3);
            spl::fitTiles(cases[2].view.data(), 3, box, out.data());
            const std::vector<int> ids = {2, 0, 1};
            const auto rows = spl::readingRows(ids, out);
            const bool order = rows.size() == 2 && rows[0] == std::vector<int>{2} && rows[1] == std::vector<int>{0, 1};
            const bool steps = spl::verticalStep(ids, out, 2, 1) == 0 && spl::verticalStep(ids, out, 1, -1) == 2 &&
                               spl::verticalStep(ids, out, 0, 1) == spl::kBelow && spl::verticalStep(ids, out, 2, -1) == spl::kNone &&
                               spl::verticalStep(ids, out, 7, 1) == spl::kNone;
            std::vector<spl::Rect> cin(3);
            spl::fitTiles(cases[4].view.data(), 3, box, cin.data());
            const auto crow = spl::readingRows({1, 0, 2}, cin);
            const bool cinema = crow.size() == 1 && crow[0] == std::vector<int>{1, 0, 2} &&
                                spl::verticalStep({1, 0, 2}, cin, 0, 1) == spl::kBelow;
            check(order && steps && cinema, "screen picker: the controller walks the tiles in reading order, Up / Down "
                                            "between rows, Down from the bottom row to Cancel");
        }
    }

    // The performance overlay's image and layers.
    {
        namespace st = pixelvr::stats;
        bool holds = true, inImage = true, square = true;
        for (const float tw : {0.05f, 0.4f, 0.72f, 1.6f, 4.0f}) {
            for (const float th : {0.03f, 0.3f, 0.62f, 1.5f}) {
                const float x0 = st::kTextX, y1 = st::kTextY + 0.025f, x1 = x0 + tw, y0 = y1 - th;
                const st::Window w = st::windowFor(x0, y0, x1, y1);
                const float tx = 2.0f * w.hw / static_cast<float>(w.pw);  // one texel, metres
                holds = holds && w.cx - w.hw <= x0 - 1.5f * tx && w.cx + w.hw >= x1 + 1.5f * tx &&
                        w.cy - w.hh <= y0 - 1.5f * tx && w.cy + w.hh >= y1 + 1.5f * tx;
                inImage = inImage && w.pw > 0 && w.ph > 0 && w.pw < st::kImageW && w.ph < st::kImageH;
                square = square && std::fabs(tx - 2.0f * w.hh / static_cast<float>(w.ph)) < 1e-6f;
            }
        }
        check(holds, "performance overlay: the window holds the text and a transparent rim");
        check(inImage, "performance overlay: the window fits the image, however long the text");
        check(square, "performance overlay: square texels (the text keeps its shape)");
        check(st::windowFor(0.0f, 0.0f, 0.0f, 0.0f).pw == 0, "performance overlay: no text, no window");
        // The eye buffers, the UI, the music panel, the two model layers, a laser, the cursor.
        constexpr int kRest = 1 + 1 + 1 + 2 + 1 + 1;
        check(st::fits(kRest + 3 * st::screenLayers(false, false), 16) && st::fits(kRest + 3 * st::screenLayers(true, false), 16) &&
                  st::fits(kRest + 3 * st::screenLayers(false, true), 16) && !st::fits(kRest + 3 * st::screenLayers(true, true), 16) &&
                  kRest + 3 * st::screenLayers(true, true) == 16,
              "performance overlay: fits SteamVR's 16 layers beside three screens (not beside three 3D slideshows)");
    }

    std::error_code ec;
    std::filesystem::remove_all(home, ec);
    std::printf("%s\n", failures == 0 ? "ALL OK" : "FAILURES");
    return failures == 0 ? 0 : 1;
}
