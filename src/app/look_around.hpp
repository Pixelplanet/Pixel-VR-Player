// "Look around": the real room on a button during playback, to grab something or answer somebody. What was
// playing pauses, the screens turn nearly transparent, and the same button brings everything back. Here is
// who is paused for it and who goes on afterwards, without any engine, renderer or OpenXR, so
// tools/passthrough_test.cpp can check every combination. (How it looks: src/xr/passthrough_blend.hpp.)
//
// Nothing of it is saved, and it knows no names: a source is a number.
#pragma once

#include <cstdint>

namespace pixelvr::look {

// The screens (a video, a music screen or a web page each), then the background music. Slideshows are not
// in here: they stand still for as long as holding() says, as they do while the headset is off.
constexpr int kSources = 4;

struct Source {
    bool present = false;  // open and ready (not still opening)
    bool playing = false;
    bool plays = false;     // it plays, but is not ours to pause (a livestream that is left alone)
    std::uint64_t key = 0;  // which file it is: another one in the same place is not ours to start
    bool late = false;      // a web page: what it says about itself lags behind what it was told
};

struct Input {
    bool press = false;      // the button, when nothing else owns it (a menu, the keyboard, the vault combo)
    bool play = false;       // Play, likewise
    bool wanted = false;     // the Passthrough Button setting
    bool offered = false;    // the headset can show the room
    bool pause = true;       // Pause in Passthrough
    bool anything = false;   // there is something to look past; when that is gone (the vault locked), so is this
    bool menu = false;       // the hub, Settings, a dialog or the keyboard is up
    bool away = false;       // nobody wears the headset
    bool selectedPlays = false;  // the slideshow Play would act on is running (a picture screen)
    int selected = -1;       // the source Play would act on; -1: a picture screen or nothing
    double now = 0.0;        // seconds
    Source src[kSources];
};

struct Output {
    bool entered = false;
    bool ended = false;
    bool refused = false;    // pressed, but the headset cannot show the room: say so
    bool eatPlay = false;    // this Play only meant "back": what it would toggle goes on by itself
    bool pause[kSources] = {};
    bool resume[kSources] = {};
};

class LookAround {
public:
    // A page is told again only after this long: it may just not have said yet that it stopped.
    static constexpr double kLateSec = 1.0;

    bool active() const { return active_; }
    bool holding() const { return active_ && pausing_; }  // slideshows stand still
    bool held(int i) const { return i >= 0 && i < kSources && held_[i]; }

    // What played at `from` plays on at `to` (music that makes room for a file which finishes opening, or
    // Maximize): it is still ours to start.
    void moved(int from, int to) {
        if (from == to || from < 0 || from >= kSources || to < 0 || to >= kSources) return;
        held_[to] = held_[from];
        key_[to] = key_[from];
        toldAt_[to] = toldAt_[from];
        held_[from] = false;
    }

    // The same music went on to its next track by itself (gapless): still ours to start.
    void renamed(int i, std::uint64_t key) {
        if (held(i)) key_[i] = key;
    }

    Output update(const Input& in) {
        Output out;
        if (!active_) {
            if (!in.press || in.menu || !in.wanted || !in.anything) return out;
            if (!in.offered) {
                out.refused = true;
                return out;
            }
            active_ = out.entered = true;
            pausing_ = in.pause;
            for (int i = 0; i < kSources; ++i) held_[i] = false;
            if (pausing_) hold(in, out);
            return out;
        }
        if (pausing_) hold(in, out);
        const bool play = in.play && !in.menu;
        if (!in.press && !play && !in.menu && in.wanted && in.offered && in.anything) return out;
        // Over. (Whatever ends it, what was paused for it goes on: nobody would know why it stands still.
        // Only an empty headset gets nothing started.)
        if (play) {
            const int s = in.selected;
            out.eatPlay = s >= 0 && s < kSources ? held_[s] || in.src[s].playing || in.src[s].plays : in.selectedPlays;
        }
        active_ = false;
        out.ended = true;
        for (int i = 0; i < kSources; ++i) {
            out.pause[i] = false;
            out.resume[i] = held_[i] && !in.away;
            held_[i] = false;
        }
        return out;
    }

private:
    // Everything that plays is paused and remembered, also what only starts now: a file that finishes
    // opening, the next track, a clip that the returning headset started. What the user had paused is
    // never seen playing, so it is never started either.
    void hold(const Input& in, Output& out) {
        for (int i = 0; i < kSources; ++i) {
            const Source& s = in.src[i];
            if (!s.present || (held_[i] && key_[i] != s.key)) held_[i] = false;  // closed, or another file
            if (!s.present || !s.playing) continue;
            if (held_[i] && s.late && in.now - toldAt_[i] < kLateSec) continue;
            out.pause[i] = true;
            held_[i] = true;
            key_[i] = s.key;
            toldAt_[i] = in.now;
        }
    }

    bool active_ = false;
    bool pausing_ = false;
    bool held_[kSources] = {};
    std::uint64_t key_[kSources] = {};
    double toldAt_[kSources] = {};
};

}  // namespace pixelvr::look
