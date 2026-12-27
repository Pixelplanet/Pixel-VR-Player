#pragma once

// Settings choices that do not fit their card or row: which ones open a picker dialog instead of showing
// their options in the card, the picker dialog's layout, and the status line's wrapping. Pure
// functions (a text measure is passed in), shared by the menu, the renderer and the headless test
// (tools/ui_color_test.cpp), so all three agree on what fits.

#include <algorithm>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace pixelvr::settings_picker {

// Width of a text in metres on the panel (at one text role and the Text Size in use).
using Measure = std::function<float(const std::string&)>;

// --- What fits a settings card (mirrors hub::settingsCard / settingsSegment / the slider
// constants in gfx/vulkan_renderer.cpp: change them together) ---
constexpr float kWellHalfW = 0.275f;       // the control well of a card (grouped rows: settings_layout::kWellHalfW)
constexpr float kSegInset = 0.006f;        // well edge to the first pill
constexpr float kSegTextPad = 0.0145f;     // a pill's width minus its text's room, times the Text Size
constexpr float kSliderRightPad = 0.022f;  // slider: track end to the well's right edge
constexpr float kSliderMinTrack = 0.180f;  // ... the shortest track
constexpr float kSliderValueInset = 0.020f;
constexpr float kSliderValueGap = 0.014f;
// More options than this never sit side by side in a card, whatever their length.
constexpr int kMaxInlineOptions = 4;

// The room one of `n` pills has for its label.
inline float segmentTextRoom(int n, float wellHalfW = kWellHalfW, float textScale = 1.0f) {
    return n <= 0 ? 0.0f : (2.0f * wellHalfW - 2.0f * kSegInset) / static_cast<float>(n) - kSegTextPad * textScale;
}
// The most room a slider's value text can get (the track at its shortest).
inline float sliderValueRoom(float wellHalfW = kWellHalfW) {
    return 2.0f * wellHalfW - kSliderRightPad - kSliderMinTrack - kSliderValueInset - kSliderValueGap;
}

enum class Reason { None, TooMany, TooWide, Explained };
inline const char* reasonName(Reason r) {
    switch (r) {
        case Reason::TooMany: return "more than 4 options";
        case Reason::TooWide: return "options do not fit";
        case Reason::Explained: return "options are explained";
        default: return "fits";
    }
}

// Pills in the card (`value`: the Secondary text measure), or a picker row?
// Options that each have an explanation always get the picker: the explanations need its room.
inline Reason segmentedNeedsPicker(const std::vector<std::string>& options, bool explained, const Measure& value,
                                   float wellHalfW = kWellHalfW, float textScale = 1.0f) {
    const int n = static_cast<int>(options.size());
    if (n > kMaxInlineOptions) return Reason::TooMany;
    if (explained) return Reason::Explained;
    const float room = segmentTextRoom(n, wellHalfW, textScale);
    for (const std::string& o : options) {
        if (value && value(o) > room) return Reason::TooWide;
    }
    return Reason::None;
}
// A stepped slider shows one step name at a time; it only needs the picker when a step name does
// not fit even at the Caption size (the floor the slider shrinks a name to).
inline Reason sliderNeedsPicker(const std::vector<std::string>& stepNames, const Measure& caption,
                                float wellHalfW = kWellHalfW) {
    const float room = sliderValueRoom(wellHalfW);
    for (const std::string& o : stepNames) {
        if (caption && caption(o) > room) return Reason::TooWide;
    }
    return Reason::None;
}

// Word wrap at `maxW`. Nothing is dropped: a single word wider than the line gets a line of its own.
// '\n' starts a new line. A break at a " | " separator leaves the bar out of both lines.
inline std::vector<std::string> wrapWords(const std::string& text, float maxW, const Measure& m) {
    std::vector<std::string> out;
    std::string line, word;
    auto trimBreak = [](std::string& s, bool front) {
        if (front) {
            while (!s.empty() && (s.front() == ' ' || s.front() == '|')) s.erase(0, 1);
        } else {
            while (!s.empty() && (s.back() == ' ' || s.back() == '|')) s.pop_back();
        }
    };
    auto pushLine = [&] {
        trimBreak(line, false);
        if (!line.empty()) out.push_back(line);
        line.clear();
    };
    for (std::size_t i = 0; i <= text.size(); ++i) {
        const bool end = i == text.size();
        const char ch = end ? ' ' : text[i];
        if (ch != ' ' && ch != '\n') {
            word += ch;
            continue;
        }
        if (!word.empty()) {
            const std::string trial = line.empty() ? word : line + " " + word;
            if (!line.empty() && m && m(trial) > maxW) {
                pushLine();
                line = word;
                trimBreak(line, true);
            } else {
                line = trial;
            }
            word.clear();
        }
        if (ch == '\n') pushLine();
    }
    pushLine();
    return out;
}

// --- The status line under the settings cards (a selected row's explanation, a page's hint) ---
// Up to kStatusLinesSecondary lines at the Secondary size; longer texts drop to Caption with up to
// kStatusLinesCaption lines. Every explanation must fit that (checked by the headless test).
constexpr float kStatusW = 1.30f;
constexpr int kStatusLinesSecondary = 3;
constexpr int kStatusLinesCaption = 4;
struct StatusFit {
    std::vector<std::string> lines;
    bool caption = false;  // drawn at the Caption size
    bool fits = true;      // false: more lines than kStatusLinesCaption (the rest is drawn anyway, smaller)
};
inline StatusFit fitStatus(const std::string& text, const Measure& secondary, const Measure& caption) {
    StatusFit f;
    f.lines = wrapWords(text, kStatusW, secondary);
    if (static_cast<int>(f.lines.size()) <= kStatusLinesSecondary) return f;
    f.caption = true;
    f.lines = wrapWords(text, kStatusW, caption);
    f.fits = static_cast<int>(f.lines.size()) <= kStatusLinesCaption;
    return f;
}

// --- The picker dialog (a centred glass panel over the settings page) ---
// Panel coordinates in metres, y up, (0, 0) = the panel's centre.
constexpr float kPickerHalfW = 0.60f;
constexpr float kPickerRowHalfW = 0.54f;
constexpr float kPickerMaxHalfH = 0.53f;  // the hub panel is 0.56
constexpr float kPickerRowGap = 0.012f;
constexpr float kPickerTextInset = 0.040f;   // row text from the row's left edge
constexpr float kPickerCheckRoom = 0.080f;   // the tick of the option in use, at the right
constexpr float kPickerFooterH = 0.062f;     // "B: Cancel"
constexpr float kPickerArrowH = 0.040f;      // "more above / below" arrows while it scrolls
inline float pickerNoteWidth() { return 2.0f * kPickerRowHalfW - kPickerTextInset - kPickerCheckRoom; }
inline float pickerIntroWidth() { return 2.0f * kPickerHalfW - 0.12f; }

struct PickerRow {
    float cy = 0.0f, halfH = 0.0f;
    float labelY = 0.0f;                 // the option's name
    std::vector<std::string> noteLines;  // its explanation, wrapped
    float noteTopY = 0.0f;               // centre of the first note line
};
struct PickerLayout {
    float halfW = kPickerHalfW, halfH = 0.22f;
    float titleY = 0.0f;
    std::vector<std::string> introLines;  // the setting's own explanation under the title
    float introTopY = 0.0f;
    float pitch = 0.03f;                  // note / intro line pitch
    std::vector<PickerRow> rows;          // every option; only first..last are shown
    int first = 0, last = -1;
    bool moreAbove = false, moreBelow = false;
    float arrowUpY = 0.0f, arrowDownY = 0.0f;
    float footerY = 0.0f;
    bool visible(int i) const { return i >= first && i <= last; }
};

// `lineBody` / `lineSecondary`: the Body and Secondary text heights at the Text Size in use (m);
// `secondary`: the Secondary measure (notes and the intro are set at that size, never smaller).
// `scrollFirst` is the first row shown last time; it moves so `selected` stays in view.
inline PickerLayout layoutPicker(const std::vector<std::string>& options, const std::vector<std::string>& notes,
                                 const std::string& intro, int selected, int& scrollFirst, float lineBody,
                                 float lineSecondary, const Measure& secondary) {
    PickerLayout L;
    const int n = static_cast<int>(options.size());
    L.pitch = std::max(0.028f, 1.15f * lineSecondary);
    const float labelH = std::max(0.040f, 1.10f * lineBody);
    if (!intro.empty()) L.introLines = wrapWords(intro, pickerIntroWidth(), secondary);
    const float headerH = 0.100f + static_cast<float>(L.introLines.size()) * L.pitch + (L.introLines.empty() ? 0.0f : 0.012f);
    L.rows.resize(static_cast<std::size_t>(n));
    std::vector<float> h(static_cast<std::size_t>(n));
    float total = 0.0f;
    for (int i = 0; i < n; ++i) {
        PickerRow& r = L.rows[static_cast<std::size_t>(i)];
        if (i < static_cast<int>(notes.size()) && !notes[static_cast<std::size_t>(i)].empty()) {
            r.noteLines = wrapWords(notes[static_cast<std::size_t>(i)], pickerNoteWidth(), secondary);
        }
        const float body = labelH + static_cast<float>(r.noteLines.size()) * L.pitch;
        h[static_cast<std::size_t>(i)] = std::max(0.060f, body + 0.030f);
        total += h[static_cast<std::size_t>(i)] + (i > 0 ? kPickerRowGap : 0.0f);
    }
    const float maxRows = 2.0f * kPickerMaxHalfH - headerH - kPickerFooterH;
    L.first = 0;
    L.last = n - 1;
    if (total > maxRows && n > 0) {
        // Scrolls: a window of rows around the selected one, arrows above / below it.
        const float room = maxRows - 2.0f * kPickerArrowH;
        selected = std::clamp(selected, 0, n - 1);
        int first = std::clamp(scrollFirst, 0, n - 1);
        if (selected < first) first = selected;
        auto lastFrom = [&](int f) {
            float used = 0.0f;
            int last = f;
            for (int i = f; i < n; ++i) {
                used += h[static_cast<std::size_t>(i)] + (i > f ? kPickerRowGap : 0.0f);
                if (used > room && i > f) break;
                last = i;
            }
            return last;
        };
        while (first < selected && lastFrom(first) < selected) ++first;
        // Fill the window: no empty room under the last row while rows above are hidden.
        auto span = [&](int f, int l) {
            float used = 0.0f;
            for (int i = f; i <= l; ++i) used += h[static_cast<std::size_t>(i)] + (i > f ? kPickerRowGap : 0.0f);
            return used;
        };
        while (first > 0 && lastFrom(first) == n - 1 && span(first - 1, n - 1) <= room) --first;
        L.first = first;
        L.last = lastFrom(first);
        L.moreAbove = L.first > 0;
        L.moreBelow = L.last < n - 1;
        total = 0.0f;
        for (int i = L.first; i <= L.last; ++i) total += h[static_cast<std::size_t>(i)] + (i > L.first ? kPickerRowGap : 0.0f);
        total += 2.0f * kPickerArrowH;
    }
    scrollFirst = L.first;
    L.halfH = std::clamp(0.5f * (headerH + total + kPickerFooterH), 0.22f, kPickerMaxHalfH);
    L.titleY = L.halfH - 0.050f;
    L.introTopY = L.halfH - 0.100f;
    float top = L.halfH - headerH;
    if (L.moreAbove || L.moreBelow) {
        L.arrowUpY = top - 0.5f * kPickerArrowH;
        top -= kPickerArrowH;
    }
    for (int i = 0; i < n; ++i) {
        PickerRow& r = L.rows[static_cast<std::size_t>(i)];
        if (!L.visible(i)) continue;
        const float hi = h[static_cast<std::size_t>(i)];
        r.halfH = 0.5f * hi;
        r.cy = top - r.halfH;
        r.labelY = top - 0.015f - 0.5f * labelH;
        r.noteTopY = top - 0.015f - labelH - 0.5f * L.pitch + 0.004f;
        if (r.noteLines.empty()) r.labelY = r.cy;  // a lone name: centred in its row
        top -= hi + kPickerRowGap;
    }
    L.arrowDownY = top + kPickerRowGap - 0.5f * kPickerArrowH;
    L.footerY = -L.halfH + 0.034f;
    return L;
}

}  // namespace pixelvr::settings_picker
