// Passthrough without a headset: the decision helper (xr/passthrough_blend.hpp) in every combination, the
// premultiplied alpha it relies on, the menu backing's contrast, and the alpha the eye-pass shaders and
// pipelines write (read from their sources). And looking around, the same room on a button: how the screens
// fade for it, and who pauses and goes on (app/look_around.hpp). Exit code 0 = all checks passed.
// Usage: passthrough_test [source tree]
#include "app/look_around.hpp"
#include "gfx/ui_tokens.hpp"
#include "ui/ui_colors.hpp"
#include "xr/passthrough_blend.hpp"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace pt = pixelvr::passthrough;
namespace tok = pixelvr::uitok;

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}
bool near(float a, float b, float eps = 1e-5f) { return std::fabs(a - b) <= eps; }

constexpr pt::Content kContents[] = {pt::Content::Flat, pt::Content::Sphere180, pt::Content::Sphere360};
// The four Room colours (SettingsMenu::roomColor; ui_color_test checks that those have not moved).
constexpr float kRooms[4][3] = {{0.020f, 0.020f, 0.050f}, {0.0f, 0.0f, 0.0f}, {0.036f, 0.040f, 0.046f}, {0.052f, 0.033f, 0.022f}};

pt::Input input(bool on, bool offered, pt::Content c, int dim, const float room[3]) {
    pt::Input in;
    in.on = on;
    in.offered = offered;
    in.content = c;
    in.dimPercent = dim;
    for (int k = 0; k < 3; ++k) in.room[k] = room[k];
    return in;
}
pt::Output settle(pt::Blend& b, const pt::Input& in) {
    pt::Output o;
    for (int i = 0; i < 200; ++i) o = b.update(in, 1.0f / 72.0f);
    return o;
}
// Exactly what the app did before passthrough existed: OPAQUE, the Room colour, alpha 1.
bool isToday(const pt::Output& o, const float room[3]) {
    return !o.alphaBlend && o.clear[0] == room[0] && o.clear[1] == room[1] && o.clear[2] == room[2] && o.clear[3] == 1.0f;
}

void helperChecks() {
    std::printf("Helper:\n");
    bool offToday = true, missingToday = true, sphereBlack = true, flatRight = true, valid = true;
    for (const auto& room : kRooms) {
        for (pt::Content c : kContents) {
            for (int dim = 0; dim <= 90; dim += 10) {
                for (bool offered : {false, true}) {
                    pt::Blend b;  // never switched on: identical from the first frame, not only once settled
                    for (int i = 0; i < 40; ++i) {
                        offToday = offToday && isToday(b.update(input(false, offered, c, dim, room), i * 0.01f), room);
                    }
                }
                pt::Blend no;
                for (int i = 0; i < 40; ++i) missingToday = missingToday && isToday(no.update(input(true, false, c, dim, room), 0.02f), room);
                pt::Blend b;
                const pt::Output o = settle(b, input(true, true, c, dim, room));
                const bool black = o.clear[0] == 0.0f && o.clear[1] == 0.0f && o.clear[2] == 0.0f;
                if (c == pt::Content::Flat) {
                    flatRight = flatRight && o.alphaBlend && black && near(o.clear[3], static_cast<float>(dim) / 100.0f);
                } else {
                    sphereBlack = sphereBlack && !o.alphaBlend && black && o.clear[3] == 1.0f;
                }
            }
        }
    }
    check(offToday, "off: exactly the Room colour, alpha 1, OPAQUE, from the first frame (4 rooms x 3 contents x 10 dimmings)");
    check(missingToday, "on, but ALPHA_BLEND not offered: the same as off");
    check(flatRight, "on, flat: ALPHA_BLEND, black at the dimming's opacity (0 % = fully transparent)");
    check(sphereBlack, "on, 180 / 360: OPAQUE and solid black");

    // Every change of state, sampled at several frame rates: no step backwards, done in time, always a
    // valid premultiplied colour, and never transparent without ALPHA_BLEND.
    bool monotonic = true, inTime = true, exactAgain = true;
    for (const auto& room : kRooms) {
        for (float hz : {60.0f, 72.0f, 120.0f}) {
            for (int from = 0; from < 4; ++from) {
                for (int to = 0; to < 4; ++to) {  // 0 = off, 1..3 = on with flat / 180 / 360
                    auto state = [&](int s) { return input(s > 0, true, s > 0 ? kContents[s - 1] : pt::Content::Flat, 30, room); };
                    pt::Blend b;
                    pt::Output last = settle(b, state(from));
                    const float dir = (to == 1 ? 0.0f : 1.0f) - (from == 1 ? 0.0f : 1.0f);
                    float t = 0.0f;
                    while (t < pt::kFadeSec + 0.03f) {
                        const pt::Output o = b.update(state(to), 1.0f / hz);
                        t += 1.0f / hz;
                        const float d = o.clear[3] - last.clear[3];
                        monotonic = monotonic && d * dir >= -1e-6f && std::fabs(d) < 0.12f;
                        valid = valid && (o.alphaBlend || o.clear[3] == 1.0f);
                        for (int k = 0; k < 3; ++k) valid = valid && o.clear[k] >= 0.0f && o.clear[k] <= o.clear[3];
                        last = o;
                    }
                    pt::Blend fresh;
                    const pt::Output end = settle(fresh, state(to));
                    inTime = inTime && last.alphaBlend == end.alphaBlend && near(last.clear[3], end.clear[3]) &&
                             near(last.clear[0], end.clear[0]) && near(last.clear[2], end.clear[2]);
                    if (to == 0) exactAgain = exactAgain && isToday(last, room);
                }
            }
        }
    }
    check(monotonic, "changes fade evenly, without a flash the other way or a jump");
    check(inTime, "... and are over within 0.28 s");
    check(valid, "... premultiplied at every step, never transparent without ALPHA_BLEND");
    check(exactAgain, "switched off again: bit for bit the Room colour and OPAQUE");

    {
        pt::Blend b;  // the runtime refuses the mode in the middle of it: solid at once, no fade
        settle(b, input(true, true, pt::Content::Flat, 0, kRooms[0]));
        check(isToday(b.update(input(true, false, pt::Content::Flat, 0, kRooms[0]), 0.001f), kRooms[0]),
              "refused by the runtime: solid from the next frame on");
        pt::Blend long0;  // (the frame loop stood still, or a clock went backwards)
        const pt::Output big = long0.update(input(true, true, pt::Content::Flat, 30, kRooms[1]), 1e6f);
        pt::Blend neg;
        const pt::Output back = neg.update(input(true, true, pt::Content::Flat, 30, kRooms[1]), -5.0f);
        check(near(big.clear[3], 0.3f) && isToday(back, kRooms[1]), "a very long or negative frame time does no harm");
    }
    bool dims = pt::correctedDim(-5) == 0 && pt::correctedDim(34) == 30 && pt::correctedDim(35) == 40 &&
                pt::correctedDim(95) == 90 && pt::correctedDim(2000000000) == 90 && pt::correctedDim(-2000000000) == 0;
    for (int d = 0; d <= 90; d += 10) dims = dims && pt::correctedDim(d) == d;
    check(dims, "dimming: 0..90 in steps of 10, everything else is corrected");
}

// Opening files on the main screen: `content` says Flat until the format is known.
void openingChecks() {
    std::printf("Opening files:\n");
    constexpr float dt = 1.0f / 72.0f;
    auto opening = [&](pt::Content c, bool expectImmersive) {
        pt::Input in = input(true, true, c, 30, kRooms[0]);
        in.opening = true;
        in.expectImmersive = expectImmersive;
        return in;
    };
    const auto playing = [&](pt::Content c) { return input(true, true, c, 30, kRooms[0]); };
    auto isBlack = [](const pt::Output& o) { return !o.alphaBlend && o.clear[0] == 0.0f && o.clear[2] == 0.0f && o.clear[3] == 1.0f; };
    auto isRoom = [](const pt::Output& o) { return o.alphaBlend && near(o.clear[3], 0.3f); };

    bool stays = true, thenRoom = true, closed = true;
    for (pt::Content before : {pt::Content::Sphere180, pt::Content::Sphere360}) {
        for (pt::Content after : {pt::Content::Sphere180, pt::Content::Sphere360}) {
            pt::Blend b;
            settle(b, playing(before));
            for (int clip = 0; clip < 3; ++clip) {  // (seconds of "Loading..." between the clips of a folder)
                for (int i = 0; i < 300; ++i) stays = stays && isBlack(b.update(opening(pt::Content::Flat, false), dt));
                for (int i = 0; i < 30; ++i) stays = stays && isBlack(b.update(playing(after), dt));
            }
        }
        pt::Blend flat;
        settle(flat, playing(before));
        for (int i = 0; i < 300; ++i) flat.update(opening(pt::Content::Flat, false), dt);
        const pt::Output first = flat.update(playing(pt::Content::Flat), dt);
        thenRoom = thenRoom && first.alphaBlend && first.clear[3] > 0.9f && isRoom(settle(flat, playing(pt::Content::Flat)));
        pt::Blend shut;  // (Stop, or a failed open: nothing is opening any more)
        settle(shut, playing(before));
        settle(shut, opening(pt::Content::Flat, false));
        closed = closed && isRoom(settle(shut, playing(pt::Content::Flat)));
    }
    check(stays, "from one 180 / 360 clip to the next: black all the time, whatever is known while it opens");
    check(thenRoom, "a flat file after a 180 / 360 one: the room fades in once it is open");
    check(closed, "an open that was cancelled or failed: the room fades in");

    pt::Blend flat;
    settle(flat, playing(pt::Content::Flat));
    check(isRoom(settle(flat, opening(pt::Content::Flat, false))), "flat to a file of unknown format: the room stays");
    check(isBlack(settle(flat, opening(pt::Content::Flat, true))), "a file known to be 180 / 360: black already while it opens");
    check(isRoom(settle(flat, playing(pt::Content::Flat))), "... and the room again if it turned out flat");
    pt::Blend off;
    pt::Input in = opening(pt::Content::Flat, true);
    in.on = false;
    check(isToday(settle(off, in), kRooms[0]), "off: opening changes nothing");
}

void refusalChecks() {
    std::printf("Refused by the runtime:\n");
    using E = pt::EndFrame;
    {
        pt::Refusal r;
        const bool again = r.alphaEnded(E::BlendUnsupported);
        check(again && r.refused(), "the blend mode's own error: refused, and the frame goes out again as solid");
        pt::Refusal late;
        late.alphaEnded(E::Ok);
        check(late.alphaEnded(E::BlendUnsupported) && late.refused(), "... also after frames that worked");
    }
    {
        pt::Refusal r;
        const bool again = r.alphaEnded(E::OtherError);
        r.opaqueEnded(true);
        check(again && r.refused(), "another error, but the same frame works as solid: refused");
    }
    {
        pt::Refusal r;  // (a bad time or pose in the first frames of a session)
        bool again = true;
        for (int i = 0; i < 3; ++i) {
            again = again && r.alphaEnded(E::OtherError);
            r.opaqueEnded(false);
        }
        const bool kept = !r.refused() && !r.probeDue();
        r.alphaEnded(E::Ok);
        check(again && kept && !r.refused(), "an error that solid frames have too: not refused, the next frame tries again");
        check(!r.alphaEnded(E::OtherError) && !r.refused(), "an ordinary error once it has worked: no second try, not refused");
    }
    {
        pt::Refusal r;
        check(!r.alphaEnded(E::SessionGone) && !r.refused(), "the session is gone: no second try, not refused");
    }
    // A runtime that counts the failed frame as ended: the second try always fails.
    pt::Refusal r;
    int frames = 0;
    while (!r.probeDue() && frames < 1000) {
        r.alphaEnded(E::OtherError);
        r.opaqueEnded(false);
        ++frames;
    }
    pt::Refusal broken = r;
    r.opaqueEnded(true);
    broken.opaqueEnded(false);
    check(frames == pt::Refusal::kProbeAfter && r.refused(), "failing both ways ten times: one solid frame settles it");
    check(!broken.refused() && !broken.probeDue(), "... and if that fails too, the blend mode is not blamed");
}

// What the eye passes do on the target (buildPipeline's blend state) and the compositor on top of it.
struct Px {
    float c, a;
};
Px over(Px dst, float colour, float alpha) { return {colour * alpha + dst.c * (1.0f - alpha), alpha + dst.a * (1.0f - alpha)}; }

void alphaChecks() {
    std::printf("Premultiplied alpha:\n");
    bool same = true, opaqueStays = true, premult = true;
    const float as[] = {0.0f, 0.2f, 0.55f, 1.0f};
    for (float dim : {0.0f, 0.3f, 0.9f}) {
        for (float a1 : as) for (float a2 : as) for (float c1 : {0.0f, 0.4f, 1.0f}) for (float camera : {0.0f, 0.5f, 1.0f}) {
            Px t{0.0f, dim};  // the clear colour
            t = over(t, c1, a1);    // a glow
            t = over(t, 0.7f, a2);  // a label over it
            // The same drawn straight onto the dimmed camera picture.
            float want = camera * (1.0f - dim);
            want = c1 * a1 + want * (1.0f - a1);
            want = 0.7f * a2 + want * (1.0f - a2);
            same = same && near(t.c + camera * (1.0f - t.a), want, 1e-5f);
            premult = premult && t.c <= t.a + 1e-6f;
            opaqueStays = opaqueStays && near(over(t, 0.5f, 1.0f).a, 1.0f) && near(over({0.1f, 1.0f}, c1, a1).a, 1.0f);
        }
    }
    check(same, "eye picture over the camera = glow and labels drawn straight onto the dimmed room (no dark or bright rim)");
    check(premult, "the eye picture stays premultiplied");
    check(opaqueStays, "opaque things stay opaque, and a solid background never becomes transparent");
}

// The room on a button: over everything, 180 / 360 too, whatever the setting for the permanent room says.
void lookChecks() {
    std::printf("Looking around, the picture:\n");
    bool offSame = true, inTime = true, valid = true, monotonic = true, exactAgain = true, colourGone = true;
    for (const auto& room : kRooms) for (pt::Content c : kContents) for (bool always : {false, true})
    for (int screens : pt::kScreenSteps) for (int dim : {0, 40, 90}) {
        pt::Input in = input(always, true, c, 30, room);
        in.screensPercent = screens;
        in.lookDimPercent = dim;
        pt::Blend b, plain;
        const pt::Output before = settle(b, in), ref = settle(plain, input(always, true, c, 30, room));
        offSame = offSame && before.look == 0.0f && before.scene == 1.0f && before.alphaBlend == ref.alphaBlend &&
                  before.clear[0] == ref.clear[0] && before.clear[3] == ref.clear[3];
        for (bool on : {true, false}) {
            in.look = on;
            pt::Output o, last = on ? before : settle(b, [&] { pt::Input i = in; i.look = true; return i; }());
            float t = 0.0f;
            while (t < pt::kFadeSec + 0.03f) {
                o = b.update(in, 1.0f / 72.0f);
                t += 1.0f / 72.0f;
                monotonic = monotonic && (on ? o.look >= last.look && o.scene <= last.scene : o.look <= last.look && o.scene >= last.scene) &&
                            std::fabs(o.scene - last.scene) < 0.07f && std::fabs(o.clear[3] - last.clear[3]) < 0.07f;
                valid = valid && (o.alphaBlend || (o.clear[3] == 1.0f && o.look == 0.0f));
                for (int k = 0; k < 3; ++k) valid = valid && o.clear[k] >= 0.0f && o.clear[k] <= o.clear[3] + 1e-6f;
                last = o;
            }
            if (on) {
                inTime = inTime && o.look == 1.0f && o.alphaBlend && near(o.scene, 0.01f * screens) && near(o.clear[3], 0.01f * dim);
                colourGone = colourGone && o.clear[0] == 0.0f && o.clear[2] == 0.0f;
            } else {
                exactAgain = exactAgain && o.look == 0.0f && o.scene == 1.0f && o.alphaBlend == before.alphaBlend &&
                             o.clear[0] == before.clear[0] && o.clear[3] == before.clear[3];
            }
        }
    }
    check(offSame, "not looking around: exactly what the settings alone give");
    check(inTime, "on: within 0.28 s the screens at their setting, the room at its dimming; flat, 180 and 360");
    check(colourGone, "... without a trace of the Room colour");
    check(monotonic, "in and out evenly, no jump and no step back");
    check(valid, "... premultiplied at every step, never transparent without ALPHA_BLEND");
    check(exactAgain, "off again: bit for bit as before");
    {
        pt::Blend b;
        pt::Input in = input(false, true, pt::Content::Sphere360, 30, kRooms[0]);
        in.look = true;
        settle(b, in);
        in.offered = false;
        const pt::Output o = b.update(in, 0.001f);
        check(isToday(o, kRooms[0]) && o.look == 0.0f && o.scene == 1.0f, "refused by the runtime meanwhile: solid from the next frame on");
    }
    const int asked[] = {-3, 0, 4, 6, 14, 16, 27, 28, 42, 43, 50, 51, 2000000000, -2000000000};
    const int given[] = {0, 0, 0, 10, 10, 20, 20, 35, 35, 50, 50, 50, 50, 0};
    bool corrected = pt::correctedScreens(pt::kScreensDefault) == pt::kScreensDefault;
    for (int i = 0; i < 14; ++i) corrected = corrected && pt::correctedScreens(asked[i]) == given[i];
    check(corrected, "Screens in Passthrough: only its own steps, everything else to the nearest");

    // What reaches the compositor, against "the scene as it always was, seen through at `scene`".
    bool same = true, premult = true;
    for (float scene : {0.0f, 0.2f, 0.7f, 1.0f}) for (float clearA : {0.0f, 0.3f, 1.0f})
    for (float a : {0.0f, 0.4f, 1.0f}) for (float col : {0.0f, 0.5f, 1.0f}) for (float camera : {0.0f, 1.0f}) {
        const float clearC = 0.05f * clearA;
        const Px drawn = over({0.0f, 0.0f}, col, a);  // a glow (soft) or a screen (solid) on nothing
        const Px eye{pt::sceneOver(drawn.c, drawn.a, scene, clearC), pt::sceneOver(drawn.a, drawn.a, scene, clearA)};
        const float room = clearC + camera * (1.0f - clearA);
        const float want = col * a * scene + room * (1.0f - a * scene);
        same = same && near(eye.c + camera * (1.0f - eye.a), want);
        premult = premult && eye.c <= eye.a + 1e-6f && eye.a <= 1.0f + 1e-6f;
    }
    check(same, "eye picture over the camera = the scene at that opacity over the dimmed room");
    check(premult, "... premultiplied");
}

namespace lk = pixelvr::look;
// A made-up player: four sources that do what they are told, a web page one that answers late.
struct Player {
    lk::LookAround look;
    lk::Input in;
    double late = 0.0;  // seconds until a page says what it does
    struct Late { double at; bool playing; };
    std::vector<Late> page;
    int pauses = 0, resumes = 0;

    Player() {
        in.wanted = in.offered = in.anything = true;
        in.selected = 0;
        for (int i = 0; i < lk::kSources; ++i) in.src[i].key = static_cast<std::uint64_t>(i + 1);
    }
    void open(int i, bool playing) { in.src[i].present = true, in.src[i].playing = playing; }
    lk::Output frame(bool press = false, bool play = false) {
        in.now += 1.0 / 72.0;
        for (std::size_t k = 0; k < page.size(); ++k) {
            if (page[k].at <= in.now) in.src[2].playing = page[k].playing;
        }
        while (!page.empty() && page.front().at <= in.now) page.erase(page.begin());
        in.press = press, in.play = play;
        const lk::Output o = look.update(in);
        in.press = in.play = false;
        for (int i = 0; i < lk::kSources; ++i) {
            if (!o.pause[i] && !o.resume[i]) continue;
            (o.pause[i] ? pauses : resumes)++;
            if (i == 2 && late > 0.0) page.push_back({in.now + late, o.resume[i]});
            else in.src[i].playing = o.resume[i];
        }
        return o;
    }
    void run(int frames) { for (int i = 0; i < frames; ++i) frame(); }
    std::string playing() const {
        std::string s;
        for (const lk::Source& x : in.src) s += x.present ? (x.playing ? '>' : '=') : '.';
        return s;
    }
};

void lookStateChecks() {
    std::printf("Looking around, who pauses and goes on:\n");
    {
        bool ok = true;  // every mix of nothing / paused / playing on the four sources
        for (int mix = 0; mix < 81; ++mix) {
            Player p;
            for (int i = 0, m = mix; i < 4; ++i, m /= 3) if (m % 3) p.open(i, m % 3 == 2);
            const std::string before = p.playing();
            const lk::Output on = p.frame(true);
            p.run(50);
            const std::string during = p.playing();
            ok = ok && on.entered && p.look.active() && p.look.holding() && during.find('>') == std::string::npos;
            const lk::Output off = p.frame(true);
            p.run(3);
            ok = ok && off.ended && !p.look.active() && !p.look.holding() && p.playing() == before && p.pauses == p.resumes;
        }
        check(ok, "Y pauses all that plays, Y again starts exactly that (81 mixes); what the user had paused stays paused");
    }
    {
        Player p;
        p.open(0, true);
        p.in.pause = false;
        p.frame(true);
        const bool on = p.look.active() && !p.look.holding() && p.playing() == ">...";
        p.in.pause = true;  // (as it was when it began)
        p.run(5);
        const lk::Output o = p.frame(false, true);
        check(on && p.playing() == ">..." && p.pauses == 0 && o.ended && o.eatPlay, "Pause in Passthrough off: nothing is paused; Play only leads back");
    }
    {
        Player p;
        p.open(0, true);
        p.open(1, false);
        p.frame(true);
        const lk::Output held = p.frame(false, true);
        Player q;
        q.open(0, false);
        q.open(1, true);
        q.frame(true);
        const lk::Output other = q.frame(false, true);
        check(held.ended && held.eatPlay && p.playing() == ">=..", "Play, the selected video was playing: back, and it plays (not paused again)");
        check(other.ended && !other.eatPlay && other.resume[1], "Play, the user had paused it: back, and Play is Play");
        Player s;  // (a picture screen)
        s.in.selected = -1;
        s.in.selectedPlays = true;
        s.frame(true);
        const bool runs = s.frame(false, true).eatPlay;
        s.in.selectedPlays = false;
        s.frame(true);
        check(runs && !s.frame(false, true).eatPlay, "... the same for a slideshow that ran, or did not");
        Player w;  // (a page's livestream that Pause Livestreams Too leaves alone)
        w.in.src[0].plays = true;
        w.frame(true);
        const lk::Output live = w.frame(false, true);
        w.in.src[0].plays = false;
        w.frame(true);
        check(live.ended && live.eatPlay && w.pauses == 0 && !w.frame(false, true).eatPlay,
              "a livestream that went on all the time: Play leads back and leaves it running");
    }
    {
        Player p;
        p.open(0, true);
        p.frame(true);
        p.in.menu = true;
        const lk::Output o = p.frame();
        const bool ended = o.ended && p.playing() == ">...";
        const lk::Output again = p.frame(true);
        check(ended && !again.entered && !p.look.active(), "the hub, Settings, a dialog or the keyboard opens: over, all goes on; Y is theirs then");
    }
    {
        Player p;
        p.in.anything = false;
        const bool empty = !p.frame(true).entered;
        p.in.anything = true;
        p.in.wanted = false;
        const lk::Output off = p.frame(true);
        p.in.wanted = true;
        p.in.offered = false;
        const lk::Output none = p.frame(true);
        check(empty && !off.entered && !off.refused && !none.entered && none.refused,
              "nothing open, or the setting off: nothing happens; not offered by the headset: only the notice");
        p.in.offered = true;
        p.open(0, true);
        p.frame(true);
        p.in.offered = false;
        const lk::Output refused = p.frame();
        p.in.offered = true;
        p.frame(true);
        p.in.wanted = false;
        const lk::Output cut = p.frame();
        check(refused.ended && !refused.refused && cut.ended && p.playing() == ">...", "refused by the runtime or switched off meanwhile: over, all goes on");
    }
    {
        Player p;  // a file is still opening when Y is pressed
        p.open(1, true);
        p.frame(true);
        p.run(40);
        p.open(0, true);
        p.frame();
        const bool held = p.playing() == "==..";
        p.in.src[0].key = 77;  // the next one in its place
        p.in.src[0].playing = true;
        p.run(3);
        const bool next = p.playing() == "==..";
        p.frame(true);
        check(held && next && p.playing() == ">>..", "a file that finishes opening waits too, and starts on the way back");
        p.frame(true);
        p.in.src[0].key = 78;  // replaced by one that opened paused
        p.run(3);
        p.frame(true);
        check(p.playing() == "=>..", "another file in its place that is paused is not started");
        p.frame(true);
        p.in.src[0].present = false;  // closed (a vault lock)
        p.run(2);
        p.in.src[0].present = true;
        const bool still = p.look.active();
        p.frame(true);
        check(still && p.playing() == "=>..", "what was closed meanwhile (the vault locks) is forgotten; the rest goes on");
    }
    {
        Player p;  // the only video is closed while the room shows (the vault locks)
        p.open(0, true);
        p.frame(true);
        p.in.src[0].present = false;
        p.in.anything = false;
        const bool over = p.frame().ended && !p.look.active();
        p.in.anything = true;
        p.run(3);
        check(over && !p.look.active() && p.resumes == 0, "nothing left to go back to: over by itself");
    }
    {
        Player p;  // a gapless change in the very frame of the press: the paused engine is one track on
        p.open(0, true);
        p.open(1, false);
        p.frame(true);
        p.in.src[0].key = 91, p.look.renamed(0, 91);
        p.in.src[1].key = 92, p.look.renamed(1, 92);
        p.run(3);
        p.frame(true);
        check(p.playing() == ">=..", "music that went on to its next track in the frame of the press goes on too; paused music does not");
    }
    {
        Player p;  // music on a screen, and a file that finishes opening takes that screen
        p.open(0, true);
        p.frame(true);
        p.run(20);
        std::swap(p.in.src[0], p.in.src[3]);
        p.look.moved(0, 3);
        p.open(0, true);
        p.in.src[0].key = 90;
        p.run(3);
        const bool waits = p.playing() == "=..=";
        p.frame(true);
        const bool both = p.playing() == ">..>";
        p.in.src[3].playing = false;  // the same with music the user had paused
        p.frame(true);
        std::swap(p.in.src[3], p.in.src[1]);
        p.look.moved(3, 1);
        p.run(3);
        p.frame(true);
        check(waits && both && p.playing() == ">=..", "music that moves to the side panel meanwhile waits there, and goes on if it played");
    }
    {
        Player p;  // the headset comes off; the pause-on-removal finds everything paused already
        p.open(0, true);
        p.open(1, false);
        p.frame(true);
        p.in.away = true;
        p.run(500);
        p.in.away = false;
        p.run(20);
        const bool waits = p.look.active() && p.playing() == "==..";
        p.frame(true);
        check(waits && p.playing() == ">=..", "headset off and on: still looking around, nothing starts by itself; Y brings back what played");
        p.frame(true);
        p.in.src[0].playing = true;  // (the returning headset started a clip)
        p.run(2);
        const bool caught = p.playing() == "==..";
        p.in.away = true;
        p.in.offered = false;
        p.frame();
        check(caught && !p.look.active() && p.playing() == "==..", "... and nothing starts for an empty headset");
    }
    {
        Player p;  // a web page answers 0.4 s late
        p.late = 0.4;
        p.open(2, true);
        p.in.src[2].late = true;
        p.frame(true);
        p.run(10);
        const bool once = p.pauses == 1;
        p.run(60);
        p.frame(true);
        p.run(60);
        const bool back = p.playing() == "..>." && p.pauses == 1 && p.resumes == 1;
        p.frame(true);  // in and out within its delay
        p.run(5);
        p.frame(true);
        p.run(80);
        const bool quick = p.playing() == "..>.";
        p.frame(true);
        p.run(5);
        p.frame(true);
        p.run(5);
        p.frame(true);
        p.run(200);
        const bool quiet = p.playing() == "..=.";
        p.frame(true);
        p.run(60);
        check(once && back, "a web page is told once, and goes on afterwards");
        check(quick && quiet && p.playing() == "..>.", "... also with quick presses inside its delay");
    }
}

void menuChecks() {
    std::printf("Menus:\n");
    bool off = true, readable = true, solid = true, order = true;
    const float opacity[] = {1.0f, 0.60f, 0.45f};  // SettingsMenu: Solid / Frosted / Glass
    const float white[3] = {1.0f, 1.0f, 1.0f};
    const auto second = tok::textSecondary(white);
    // Everything blends in linear light (the shaders decode the sRGB colours, the target is sRGB).
    const float slabLight = pixelvr::uicolor::luminance(tok::kGlassPanel.data());
    const float pillLight = pixelvr::uicolor::luminance(tok::kGlassControl.data());
    bool secondary = true, pills = true;
    for (int style = 0; style < 3; ++style) {
        const float slab = tok::kGlassPanel[3] * opacity[style];
        off = off && pt::menuBacking(style, slab, 1.0f) == 0.0f;
        float lastB = 2.0f;
        for (int dim = 0; dim <= 90; dim += 10) {
            const float clear = static_cast<float>(dim) / 100.0f;
            const float b = pt::menuBacking(style, slab, clear);
            if (style == 0) {
                solid = solid && b == 0.0f;
                continue;
            }
            order = order && b >= 0.0f && b < 1.0f && b <= lastB;
            lastB = b;
            // A white wall at the camera picture's full brightness, seen through the panel.
            const float room = (1.0f - clear) * (1.0f - slab);
            const float bg = slabLight * slab + room * (1.0f - b);
            const float c = 1.05f / (bg + 0.05f);
            const float cs = (pixelvr::uicolor::luminance(second.data()) + 0.05f) / (bg + 0.05f);
            if (dim % 30 == 0) {
                std::printf("      %s, dimming %d %%: backing %.2f, white text %.1f:1 (without backing %.1f:1), secondary %.1f:1\n",
                            style == 1 ? "Frosted" : "Glass", dim, b, c, 1.05f / (slabLight * slab + room + 0.05f), cs);
            }
            readable = readable && c >= 4.5f;
            // The pills outside the slabs (dock tooltips, hint, gauge, time bubble): the renderer's glassControlT.
            const float pill = tok::kGlassControl[3] * (0.60f + 0.40f * opacity[style]);
            const float pillBack = pt::menuBacking(style, pill, clear);
            const float pillRoom = (1.0f - clear) * (1.0f - pill);
            const float cp = 1.05f / (pillLight * pill + pillRoom * (1.0f - pillBack) + 0.05f);
            if (dim % 30 == 0) {
                std::printf("        pills outside: backing %.2f, white text %.1f:1 (without backing %.1f:1)\n", pillBack, cp,
                            1.05f / (pillLight * pill + pillRoom + 0.05f));
            }
            pills = pills && cp >= 4.5f;
            secondary = secondary && cs >= 3.0f;
        }
    }
    check(off, "no backing while the background is solid (passthrough off, 180 / 360)");
    check(solid, "Solid menus are left alone");
    check(readable, "Frosted / Glass: white text keeps 4.5:1 before a white wall at every dimming");
    check(pills, "... also on the pills that float outside the dock");
    check(secondary, "... and secondary text 3:1");
    check(order, "the more dimming, the less backing");
}

std::string slurp(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}
std::string trim(std::string s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}
// The comma-separated arguments of the call whose "(" is at `open`.
std::vector<std::string> arguments(const std::string& s, std::size_t open) {
    std::vector<std::string> out;
    int depth = 0;
    std::string cur;
    for (std::size_t i = open; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '(' || c == '{' || c == '[') {
            if (depth++ == 0) continue;
        } else if (c == ')' || c == '}' || c == ']') {
            if (--depth == 0) break;
        } else if (c == ',' && depth == 1) {
            out.push_back(trim(cur));
            cur.clear();
            continue;
        }
        cur += c;
    }
    out.push_back(trim(cur));
    return out;
}
// The last component of every "outColor = vec4(...)" in a shader (comments skipped, and the PICTURE part of
// video_quad.frag: it is only in picture_quad.frag.spv, which is drawn blended, see below).
std::vector<std::string> writtenAlpha(const std::string& path) {
    std::string src;
    std::istringstream in(slurp(path));
    bool skip = false;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("#ifdef PICTURE", 0) == 0) skip = true;
        if (!skip) src += line.substr(0, line.find("//")) + "\n";
        if (line.rfind("#endif", 0) == 0) skip = false;
    }
    std::vector<std::string> out;
    for (std::size_t p = src.find("outColor = "); p != std::string::npos; p = src.find("outColor = ", p + 1)) {
        const std::size_t v = src.find("vec4(", p);
        if (v == std::string::npos || v > src.find(';', p)) {
            out.push_back("?");
            continue;
        }
        out.push_back(arguments(src, v + 4).back());
    }
    return out;
}

void shaderChecks(const std::string& root) {
    std::printf("Eye-pass shaders and pipelines (sources):\n");
    // Drawn without blending: their alpha lands in the eye picture as it is, so it has to be 1.
    bool one = true;
    for (const char* f : {"quad.frag", "video_quad.frag", "sphere.frag", "video_sphere.frag", "model.frag", "mask.frag", "resolve.frag"}) {
        const auto alpha = writtenAlpha(root + "/shaders/" + f);
        bool ok = !alpha.empty();
        for (const std::string& a : alpha) ok = ok && a == "1.0";
        if (!ok) std::printf("      %s writes another alpha than 1.0\n", f);
        one = one && ok;
    }
    check(one, "screens, 180 / 360 (also outside the picture), controllers and the lens mask write alpha 1");

    const std::string cpp = slurp(root + "/src/gfx/vulkan_renderer.cpp");
    const std::set<std::string> opaque = {"\"quad.frag.spv\"", "\"video_quad.frag.spv\"", "\"sphere.frag.spv\"",
                                          "\"video_sphere.frag.spv\"", "\"resolve.frag.spv\"",
                                          // The HDR to SDR twins (docs/HDR_TO_SDR.md): opaque like the above.
                                          "\"resolve_hdr.frag.spv\"", "\"resolve_hdr_nv12.frag.spv\"",
                                          "\"video_sphere_hdr.frag.spv\""};
    int blended = 0, plain = 0;
    bool right = true;
    std::set<std::string> blendedShaders;
    for (std::size_t p = cpp.find("buildPipeline(\""); p != std::string::npos; p = cpp.find("buildPipeline(\"", p + 1)) {
        const auto a = arguments(cpp, p + 13);
        if (a.size() < 4) { right = false; continue; }
        const std::string blend = a.size() > 4 ? a[4] : "false";
        if (blend == "true") {
            ++blended;
            blendedShaders.insert(a[1]);
            continue;
        }
        ++plain;
        // (The first two only ever run in the menu layer's own pass. The others are the two draws that make
        // the whole eye picture transparent while looking around, with their own blend states.)
        const bool layerOnly = a[3] == "uiPipelineLayerAlpha_" || a[3] == "uiPipelineLayerFade_" ||
                               a[3].rfind("lookVeilPipeline", 0) == 0 || a[3].rfind("lookUnderPipeline", 0) == 0;
        if (blend != "false" || (!layerOnly && opaque.count(a[1]) == 0)) {
            right = false;
            std::printf("      %s: blend %s\n", a[1].c_str(), blend.c_str());
        }
    }
    std::printf("      %d blended, %d unblended pipelines\n", blended, plain);
    check(right && blended >= 15 && plain >= 8, "every shader with a soft alpha is drawn blended, every unblended one writes alpha 1");
    check(blendedShaders.count("\"ambilight.frag.spv\"") && blendedShaders.count("\"ui.frag.spv\"") &&
              blendedShaders.count("\"text.frag.spv\"") && blendedShaders.count("\"thumb.frag.spv\"") &&
              blendedShaders.count("\"picture_quad.frag.spv\""),
          "glow, laser and cards, text and pictures are among the blended ones");
    check(cpp.find("srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;") != std::string::npos &&
              cpp.find("srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;") != std::string::npos &&
              cpp.find("dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;") != std::string::npos,
          "the blend state accumulates alpha as coverage (premultiplied result)");
}
}  // namespace

int main(int argc, char** argv) {
    std::string root = argc > 1 ? argv[1] : "";
#ifdef PVR_TEST_SOURCE_DIR
    if (root.empty()) root = PVR_TEST_SOURCE_DIR;
#endif
    helperChecks();
    openingChecks();
    refusalChecks();
    alphaChecks();
    lookChecks();
    lookStateChecks();
    menuChecks();
    shaderChecks(root.empty() ? "." : root);
    std::printf("%s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
