#pragma once

// The settings pages' layout: the sections on the rail, and a page's rows in titled groups (a heading, a
// framed box, one line per row: name left, control right). Pure (panel metres, y up, (0, 0) = the hub's
// centre), shared by the drawing, the laser test, the button focus and the headless test
// (tools/ui_color_test.cpp), so they can not disagree.

#include <algorithm>
#include <string>
#include <vector>

namespace pixelvr::settings_layout {

// The sections in rail order; the last one only while the vault is open. (Their ids: settings_menu.cpp.)
constexpr int kSectionCount = 8;
constexpr const char* kSectionNames[kSectionCount] = {"Screens", "Room & Passthrough", "Playback", "Files & Web",
                                                      "Menus", "Controllers", "Plugins & Logs", "Vault"};

// --- The content area ---
constexpr float kCx = 0.20f, kHalfW = 0.65f;
constexpr float kTop = 0.374f;      // under the header's divider (0.39)
constexpr float kBottom = -0.405f;  // above the status line, whatever its number of lines
// --- A group: its heading, the frame around its rows, the gap to the next group ---
constexpr float kHeadingH = 0.032f;
constexpr float kFramePad = 0.003f;
constexpr float kGroupGap = 0.009f;
// --- A row: as high as the page allows, up to this ---
constexpr float kMaxRowH = 0.064f;
constexpr float kPadL = 0.028f, kPadR = 0.019f;  // the row's edges to its name and its control
constexpr float kTextGap = 0.020f;               // a name to the control or value right of it
// --- The well of pills and sliders, at the row's right end ---
constexpr float kWellHalfW = 0.330f, kWellHalfH = 0.0205f;
constexpr float kWellCx = kCx + kHalfW - kPadR - kWellHalfW;
// A value left of its switch / chevron / swatch.
constexpr float kSwitchHalfW = 0.031f, kSwitchHalfH = 0.0150f;
constexpr float kChevronRoom = 0.034f;
constexpr float kUpdateR = 0.0145f, kUpdateGap = 0.012f;  // plugin updates in the list: a green circle left of the value
constexpr float kUpdateHalfW = 0.062f, kUpdateHalfH = 0.0205f;  // a plugin's Update button, left of the chevron

constexpr float rowLeft() { return kCx - kHalfW + kPadL; }
constexpr float rowRight() { return kCx + kHalfW - kPadR; }
// The most room for a row's name next to a well.
constexpr float labelRoomAtWell() { return kWellCx - kWellHalfW - kTextGap - rowLeft(); }

struct Group {
    std::string name;
    int first = 0, count = 0;
    float headingY = 0.0f;
    float top = 0.0f, bottom = 0.0f;  // the frame
};
struct Page {
    std::vector<Group> groups;
    std::vector<float> rowY;  // each row's centre
    float rowHalfH = 0.0f;    // the same for all of them
    bool empty() const { return rowY.empty(); }
};

// `groupOf`: the group's name of every row, top to bottom. No page (empty) when a row has none: that page
// has a layout of its own (cards, lists, the colour picker).
inline Page layout(const std::vector<std::string>& groupOf) {
    Page p;
    for (std::size_t i = 0; i < groupOf.size(); ++i) {
        if (groupOf[i].empty()) return {};
        if (i == 0 || groupOf[i] != groupOf[i - 1]) p.groups.push_back({groupOf[i], static_cast<int>(i), 0});
        ++p.groups.back().count;
    }
    if (p.groups.empty()) return p;
    const float extra = static_cast<float>(p.groups.size()) * (kHeadingH + 2.0f * kFramePad + kGroupGap) - kGroupGap;
    const float rowH = std::min(kMaxRowH, (kTop - kBottom - extra) / static_cast<float>(groupOf.size()));
    p.rowHalfH = 0.5f * rowH;
    float y = kTop;
    for (Group& g : p.groups) {
        g.headingY = y - 0.5f * kHeadingH;
        g.top = y - kHeadingH;
        y = g.top - kFramePad;
        for (int k = 0; k < g.count; ++k, y -= rowH) p.rowY.push_back(y - 0.5f * rowH);
        g.bottom = y - kFramePad;
        y = g.bottom - kGroupGap;
    }
    return p;
}

}  // namespace pixelvr::settings_layout
