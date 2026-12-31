// Pure tests for the Watch Together sync decision (docs/WATCH_TOGETHER.md
// section 6): every row of the table, both sides of each limit, the cooldown,
// the give-up, the rate limit, report() and the user-action detection. Also the
// room-name word list (words.hpp): size, order and no homophone pairs, and the
// lines to the player (out.hpp) while it does not read.
// No network. Build: g++ -std=c++20 -Wall -Wextra -o /tmp/sync_test
// tools/watch_together_sync_test.cpp && /tmp/sync_test

#include "../plugins/watch-together/out.hpp"
#include "../plugins/watch-together/sync.hpp"
#include "../plugins/watch-together/words.hpp"

#include <cstdio>
#include <cmath>
#include <string>

using namespace watchtogether;

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++checks;                                                         \
        if (!(cond)) {                                                    \
            ++failures;                                                   \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
        }                                                                 \
    } while (0)

static RoomView room(double pos, bool paused, bool setByMe = false, bool alone = false) {
    RoomView r;
    r.known = true;
    r.position = pos;
    r.paused = paused;
    r.setByMe = setByMe;
    r.alone = alone;
    return r;
}

static PlayerView player(double pos, bool playing, double duration = 600) {
    PlayerView p;
    p.open = true;
    p.position = pos;
    p.playing = playing;
    p.duration = duration;
    return p;
}

static Memory syncedMemory() {
    Memory m;
    m.phase = Phase::Synced;
    m.roomKnown = true;
    m.roomPos = 100;
    m.roomAt = 0;
    m.roomPaused = false;
    m.fileSet = true;
    return m;
}

// ---------------------------------------------------------------- the table

static void row1() {
    Memory m = syncedMemory();
    RoomView r = room(100, false);
    r.known = false;
    CHECK(step(m, r, player(100, true), 1000).kind == Action::Kind::None);
    for (Phase p : {Phase::Idle, Phase::Settle, Phase::Hold, Phase::Away, Phase::Ended}) {
        Memory m2 = syncedMemory();
        m2.phase = p;
        CHECK(step(m2, room(100, false), player(100, true), 1000).kind == Action::Kind::None);
    }
    // no followed video: Idle, and a Wait is left with a play
    Memory m3 = syncedMemory();
    PlayerView none;
    CHECK(step(m3, room(100, false), none, 1000).kind == Action::Kind::None);
    CHECK(m3.phase == Phase::Idle);
    Memory m4 = syncedMemory();
    m4.phase = Phase::Wait;
    m4.waitStart = 0;
    m4.waitD = 5;
    Action a = step(m4, room(100, false), none, 1000);
    CHECK(a.kind == Action::Kind::Play);
}

static void row2() {
    Memory m = syncedMemory();
    PlayerView p = player(100, true);
    p.scrubbing = true;
    CHECK(step(m, room(100, false), p, 1000).kind == Action::Kind::None);
    Memory m2 = syncedMemory();
    m2.blockUntilSeen = true;
    CHECK(step(m2, room(100, false), player(100, true), 1000).kind == Action::Kind::None);
}

static void row3() {
    // room paused, player playing -> pause
    Memory m = syncedMemory();
    m.roomPaused = true;
    Action a = step(m, room(100, true), player(100, true), 1000);
    CHECK(a.kind == Action::Kind::Pause);
    CHECK(m.cmdKind == 2);
    // room playing, player paused -> play
    Memory m2 = syncedMemory();
    Action b = step(m2, room(100, false), player(100, false), 1000);
    CHECK(b.kind == Action::Kind::Play);
    CHECK(m2.cmdKind == 1);
    // agreeing -> none
    Memory m3 = syncedMemory();
    CHECK(step(m3, room(100, false), player(100, true), 1000).kind == Action::Kind::None);
    // room pause within 2 s of our end: the other side reached the end, play on
    Memory m4 = syncedMemory();
    m4.roomPaused = true;
    CHECK(step(m4, room(598, true), player(598.5, true), 1000).kind == Action::Kind::None);
    // in Wait row 3 does not fire
    Memory m5 = syncedMemory();
    m5.phase = Phase::Wait;
    m5.waitStart = 1000;
    m5.waitD = 100;
    m5.roomPaused = true;
    CHECK(step(m5, room(100, true), player(100, true), 1000).kind == Action::Kind::None);
}

static void row3a4() {
    // Row 3 comes first (first matching row wins): a play/pause difference is
    // answered even while a seek runs.
    Memory m0 = syncedMemory();
    m0.roomPaused = true;
    PlayerView p0 = player(100, true);
    p0.seeking = true;
    CHECK(step(m0, room(100, true), p0, 1000).kind == Action::Kind::Pause);

    // Row 3a: a seek running, or waiting for data, blocks the position rows.
    // (Play/pause agrees here, so row 3 does not fire; row 5 would seek.)
    Memory m = syncedMemory();
    m.roomPaused = true;
    PlayerView p = player(110, false);
    p.seeking = true;
    CHECK(step(m, room(100, true), p, 1000).kind == Action::Kind::None);
    Memory m2 = syncedMemory();
    m2.roomPaused = true;
    PlayerView p2 = player(110, false);
    p2.stalled = true;
    CHECK(step(m2, room(100, true), p2, 1000).kind == Action::Kind::None);
    // without seeking/stalled the same situation seeks (row 5)
    Memory m2b = syncedMemory();
    m2b.roomPaused = true;
    CHECK(step(m2b, room(100, true), player(110, false), 1000).kind == Action::Kind::Seek);

    // Row 4: room or our position within 5 s of the end -> none, both sides of
    // the limit. (Play/pause agrees, so row 3 does not fire.)
    Memory m3 = syncedMemory();
    m3.roomPaused = true;
    CHECK(step(m3, room(596, true), player(100, false), 1000).kind == Action::Kind::None);   // room near end
    Memory m3b = syncedMemory();
    m3b.roomPaused = true;
    CHECK(step(m3b, room(594.9, true), player(100, false), 1000).kind == Action::Kind::Seek);  // 5.1 s: row 5
    Memory m4 = syncedMemory();
    m4.phase = Phase::CatchUp;
    m4.lastSeekFinishedAt = 0;
    CHECK(step(m4, room(100, false), player(596, true), 5000).kind == Action::Kind::None);   // we near end
    Memory m4b = syncedMemory();
    m4b.phase = Phase::CatchUp;
    m4b.lastSeekFinishedAt = 0;
    CHECK(step(m4b, room(100, false), player(594.9, true), 5000).kind == Action::Kind::Seek);  // 5.1 s: row 7

    // Row 3 exception: a room pause while we are within 2 s of our own end is
    // the other side reaching the end -> play on, both sides of the limit.
    Memory m5 = syncedMemory();
    m5.roomPaused = true;
    CHECK(step(m5, room(598, true), player(598.1, true), 1000).kind == Action::Kind::None);   // 1.9 s: play on
    Memory m6 = syncedMemory();
    m6.roomPaused = true;
    CHECK(step(m6, room(598, true), player(597.9, true), 1000).kind == Action::Kind::Pause);  // 2.1 s: pause
    // not near our end: the room pause is answered with a pause
    Memory m7 = syncedMemory();
    m7.roomPaused = true;
    CHECK(step(m7, room(598, true), player(100, true), 1000).kind == Action::Kind::Pause);
}

static void row5() {
    // room paused, |d| > 0.5: seek once, then Synced and quiet
    Memory m = syncedMemory();
    m.roomPaused = true;
    m.phase = Phase::CatchUp;
    Action a = step(m, room(100, true), player(103, false), 1000);
    CHECK(a.kind == Action::Kind::Seek);
    CHECK(std::fabs(a.target - 100) < 1e-9);
    CHECK(m.pauseSeekDone);
    CHECK(m.phase == Phase::Synced);
    // the answering state consumes the command; next step is quiet
    m.cmdKind = 0;
    m.blockUntilSeen = false;
    CHECK(step(m, room(100, true), player(100, false), 2000).kind == Action::Kind::None);
    // |d| <= 0.5: Synced, no seek; the once-per-pause seek counts as done, so a
    // later small drift (frame steps while paused) is not sought back
    Memory m2 = syncedMemory();
    m2.roomPaused = true;
    m2.phase = Phase::CatchUp;
    CHECK(step(m2, room(100, true), player(100.4, false), 1000).kind == Action::Kind::None);
    CHECK(m2.phase == Phase::Synced);
    CHECK(m2.pauseSeekDone);
    // 45 frame steps forward (d grows past 0.5): still no seek back
    CHECK(step(m2, room(100, true), player(101.8, false), 2000).kind == Action::Kind::None);
    CHECK(m2.phase == Phase::Synced);
    // but real news (a skip by the other side) re-arms the once-per-pause seek
    RoomView rNews = room(60, true);
    rNews.fresh = true;
    rNews.news = true;
    rNews.newsSeek = true;
    onRoomNews(m2, rNews);
    CHECK(!m2.pauseSeekDone);
}

static void row6() {
    Memory m = syncedMemory();
    m.phase = Phase::CatchUp;
    CHECK(step(m, room(100, false), player(100.4, true), 1000).kind == Action::Kind::None);
    CHECK(m.phase == Phase::Synced);
    Memory m2 = syncedMemory();
    m2.phase = Phase::CatchUp;
    RoomView r = room(100, false, false, true);  // alone
    CHECK(step(m2, r, player(150, true), 1000).kind == Action::Kind::None);
    CHECK(m2.phase == Phase::Synced);
}

static void row7() {
    // CatchUp, behind: seek to room + seek time + 0.3, 1 s after the last seek
    Memory m = syncedMemory();
    m.phase = Phase::CatchUp;
    m.seekTime = 2.0;
    m.lastSeekFinishedAt = 0;
    Action a = step(m, room(100, false), player(90, true), 2000);
    CHECK(a.kind == Action::Kind::Seek);
    CHECK(std::fabs(a.target - 102.3) < 1e-9);
    CHECK(m.catchUpSeeks == 1);
    // too soon after the last seek: none
    m.cmdKind = 0;
    m.blockUntilSeen = false;
    m.lastSeekFinishedAt = 2000;
    CHECK(step(m, room(100, false), player(90, true), 2500).kind == Action::Kind::None);
    // a fresh skip seeks at once: no wait for the 1 s after the last seek finished
    Memory m4 = syncedMemory();
    m4.phase = Phase::CatchUp;
    m4.lastSeekFinishedAt = 2500;  // recent, but a fresh skip ignores it
    m4.lastSeekActionAt = 0;       // the rate limit is long past
    RoomView r4 = room(100, false);
    r4.fresh = true;
    r4.news = true;
    r4.newsSeek = true;
    CHECK(step(m4, r4, player(90, true), 2600).kind == Action::Kind::Seek);
    // ...but never faster than the rate limit (1 seek/s, design 1.5): a
    // flooding server must not cause an endless seek loop
    Memory m5 = syncedMemory();
    m5.phase = Phase::CatchUp;
    m5.lastSeekActionAt = 2000;
    m5.lastSeekFinishedAt = 0;
    RoomView r5 = room(100, false);
    r5.fresh = true;
    r5.news = true;
    r5.newsSeek = true;
    CHECK(step(m5, r5, player(90, true), 2600).kind == Action::Kind::None);   // 600 ms: refused
    CHECK(step(m5, r5, player(90, true), 3100).kind == Action::Kind::Seek);   // 1100 ms: allowed
    // ahead by more than 4 in CatchUp also seeks
    Memory m2 = syncedMemory();
    m2.phase = Phase::CatchUp;
    m2.lastSeekFinishedAt = 0;
    Action c = step(m2, room(100, false), player(105, true), 5000);
    CHECK(c.kind == Action::Kind::Seek);
    // give up after 3 seeks in one catch-up
    Memory m3 = syncedMemory();
    m3.phase = Phase::CatchUp;
    m3.catchUpSeeks = 3;
    m3.lastSeekFinishedAt = 0;
    Action d = step(m3, room(100, false), player(90, true), 9000);
    CHECK(d.kind == Action::Kind::None);
    CHECK(m3.phase == Phase::Synced);
    CHECK(m3.giveUpUntil == 9000 + 30000);
}

static void row8() {
    Memory m = syncedMemory();
    m.phase = Phase::CatchUp;
    Action a = step(m, room(100, false), player(102, true), 1000);
    CHECK(a.kind == Action::Kind::Pause);
    CHECK(m.phase == Phase::Wait);
    CHECK(std::fabs(m.waitD - 2.0) < 1e-9);
}

static void rows910() {
    // row 9: setByMe -> none, samples reset
    Memory m = syncedMemory();
    RoomView r = room(100, false, true);
    r.fresh = true;
    m.aheadSamples = 1;
    CHECK(step(m, r, player(102, true), 1000).kind == Action::Kind::None);
    CHECK(m.aheadSamples == 0);
    // row 10: two fresh samples ahead -> pause (Wait)
    Memory m2 = syncedMemory();
    m2.lastCorrectionAt = 0;
    RoomView r2 = room(100, false);
    r2.fresh = true;
    CHECK(step(m2, r2, player(102, true), 10000).kind == Action::Kind::None);  // sample 1
    CHECK(m2.aheadSamples == 1);
    Action a = step(m2, r2, player(102, true), 11000);  // sample 2
    CHECK(a.kind == Action::Kind::Pause);
    CHECK(m2.phase == Phase::Wait);
    // cooldown: within 3 s of a correction -> no pause
    Memory m3 = syncedMemory();
    m3.lastCorrectionAt = 10000;
    RoomView r3 = room(100, false);
    r3.fresh = true;
    step(m3, r3, player(102, true), 11000);
    CHECK(step(m3, r3, player(102, true), 11500).kind == Action::Kind::None);
    CHECK(m3.phase == Phase::Synced);
    // own skip: no correction for 1 s
    Memory m4 = syncedMemory();
    m4.lastCorrectionAt = 0;
    m4.ownSkipUntil = 12000;
    RoomView r4 = room(100, false);
    r4.fresh = true;
    step(m4, r4, player(102, true), 11000);
    CHECK(step(m4, r4, player(102, true), 11500).kind == Action::Kind::None);
    // not fresh: samples are not counted
    Memory m5 = syncedMemory();
    m5.lastCorrectionAt = 0;
    RoomView r5 = room(100, false);  // fresh = false
    CHECK(step(m5, r5, player(102, true), 11000).kind == Action::Kind::None);
    CHECK(m5.aheadSamples == 0);
}

static void row11() {
    Memory m = syncedMemory();
    m.lastCorrectionAt = 0;
    RoomView r = room(100, false);
    r.fresh = true;
    CHECK(step(m, r, player(110, true), 10000).kind == Action::Kind::None);  // sample 1
    CHECK(m.farSamples == 1);
    CHECK(step(m, r, player(110, true), 11000).kind == Action::Kind::None);  // sample 2 -> CatchUp
    CHECK(m.phase == Phase::CatchUp);
    // giveUpUntil blocks row 11
    Memory m2 = syncedMemory();
    m2.lastCorrectionAt = 0;
    m2.giveUpUntil = 20000;
    RoomView r2 = room(100, false);
    r2.fresh = true;
    step(m2, r2, player(110, true), 10000);
    CHECK(step(m2, r2, player(110, true), 11000).kind == Action::Kind::None);
    CHECK(m2.phase == Phase::Synced);
}

static void waitPhase() {
    // Wait lasts d seconds and then until d <= 0.2, at most 10 s
    Memory m = syncedMemory();
    m.phase = Phase::Wait;
    m.waitStart = 1000;
    m.waitD = 2.0;
    m.roomPaused = false;
    // d still large: wait
    CHECK(step(m, room(100, false), player(103, false), 2000).kind == Action::Kind::None);
    CHECK(m.phase == Phase::Wait);
    // waited >= d and d <= 0.2 -> Synced, then row 3 resumes play
    Action a = step(m, room(100, false), player(100.1, false), 3100);
    CHECK(m.phase == Phase::Synced);
    CHECK(a.kind == Action::Kind::Play);
    // at most 10 s
    Memory m2 = syncedMemory();
    m2.phase = Phase::Wait;
    m2.waitStart = 1000;
    m2.waitD = 100;
    m2.roomPaused = false;
    Action b = step(m2, room(100, false), player(150, false), 11500);
    CHECK(m2.phase == Phase::Synced);
    CHECK(b.kind == Action::Kind::Play);
    // a room pause ends the wait
    Memory m3 = syncedMemory();
    m3.phase = Phase::Wait;
    m3.waitStart = 1000;
    m3.waitD = 100;
    RoomView r = room(100, true);
    r.fresh = true;
    r.news = true;
    r.newsPause = true;
    CHECK(step(m3, r, player(150, false), 2000).kind == Action::Kind::None);
    CHECK(m3.phase == Phase::Synced);
    // a room skip ends it into CatchUp
    Memory m4 = syncedMemory();
    m4.phase = Phase::Wait;
    m4.waitStart = 1000;
    m4.waitD = 100;
    RoomView r4 = room(100, false);
    r4.fresh = true;
    r4.news = true;
    r4.newsSeek = true;
    step(m4, r4, player(150, true), 2000);
    CHECK(m4.phase == Phase::CatchUp);
}

static void rateLimit() {
    Memory m = syncedMemory();
    m.roomPaused = true;
    // two play/pause a second at most
    Action a1 = step(m, room(100, true), player(100, true), 1000);
    CHECK(a1.kind == Action::Kind::Pause);
    m.cmdKind = 0;
    m.blockUntilSeen = false;
    Action a2 = step(m, room(100, true), player(100, true), 1100);
    CHECK(a2.kind == Action::Kind::Pause);
    m.cmdKind = 0;
    m.blockUntilSeen = false;
    CHECK(step(m, room(100, true), player(100, true), 1200).kind == Action::Kind::None);  // 3rd refused
    // one seek a second
    Memory m2 = syncedMemory();
    m2.phase = Phase::CatchUp;
    m2.roomPaused = true;
    m2.lastSeekFinishedAt = 0;
    Action s1 = step(m2, room(100, true), player(110, false), 1000);
    CHECK(s1.kind == Action::Kind::Seek);
    m2.cmdKind = 0;
    m2.blockUntilSeen = false;
    m2.pauseSeekDone = false;
    m2.phase = Phase::CatchUp;
    m2.lastSeekFinishedAt = 0;
    CHECK(step(m2, room(100, true), player(110, false), 1500).kind == Action::Kind::None);  // refused
}

// ---------------------------------------------------------------- report

static void reportRules() {
    Memory m = syncedMemory();
    RoomView r = room(100, false);
    PlayerView p = player(105, true);
    // Synced: our own position
    Report rep = report(m, r, p, 1000);
    CHECK(rep.includePlaystate);
    CHECK(std::fabs(rep.position - 105) < 1e-9);
    CHECK(!rep.paused);
    // CatchUp: echo
    m.phase = Phase::CatchUp;
    rep = report(m, r, p, 1000);
    CHECK(std::fabs(rep.position - 100) < 1e-9);
    // Wait: our own position
    m.phase = Phase::Wait;
    rep = report(m, r, p, 1000);
    CHECK(std::fabs(rep.position - 105) < 1e-9);
    // no file set or no room state: no playstate (the joiner must not yank the room)
    Memory m2 = syncedMemory();
    m2.fileSet = false;
    CHECK(!report(m2, r, p, 1000).includePlaystate);
    Memory m3 = syncedMemory();
    m3.roomKnown = false;
    CHECK(!report(m3, r, p, 1000).includePlaystate);
    // stalled under 10 s, in step with a video open: the true position, so the
    // others wait (design 7)
    Memory m4 = syncedMemory();
    m4.stalledSince = 500;
    PlayerView p4 = player(105, true);
    p4.stalled = true;
    rep = report(m4, r, p4, 1000);
    CHECK(std::fabs(rep.position - 105) < 1e-9);
    // stalled over 10 s: echo again (main moves Synced to CatchUp at 10 s, and a
    // catching-up side echoes)
    Memory m4s = syncedMemory();
    m4s.phase = Phase::CatchUp;
    m4s.stalledSince = 500;
    rep = report(m4s, r, p4, 20000);
    CHECK(std::fabs(rep.position - 100) < 1e-9);
    // stalled outside Synced/Wait (CatchUp, Hold): echo, never the true position
    // (a catching-up or holding side must not yank the room to its own position)
    Memory m4b = syncedMemory();
    m4b.phase = Phase::CatchUp;
    m4b.stalledSince = 500;
    rep = report(m4b, r, p4, 1000);
    CHECK(std::fabs(rep.position - 100) < 1e-9);
    Memory m4c = syncedMemory();
    m4c.phase = Phase::Hold;
    m4c.stalledSince = 500;
    rep = report(m4c, r, p4, 1000);
    CHECK(std::fabs(rep.position - 100) < 1e-9);
    // stalled with no video open (a closed player reports position 0): echo
    Memory m4d = syncedMemory();
    m4d.stalledSince = 500;
    PlayerView p4d = player(0, false);
    p4d.open = false;
    p4d.stalled = true;
    rep = report(m4d, r, p4d, 1000);
    CHECK(std::fabs(rep.position - 100) < 1e-9);
    // our own seek still unanswered or loading: echo, not the pre-seek position
    // (the same-turn answer after a row-5 seek must not pull the room back)
    Memory m4e = syncedMemory();
    detail::recordOwnCommand(m4e, 3, 100, 900);
    rep = report(m4e, r, player(20, false), 1000);
    CHECK(std::fabs(rep.position - 100) < 1e-9);
    Memory m4f = syncedMemory();
    m4f.seekLoading = true;
    rep = report(m4f, r, player(20, false), 1000);
    CHECK(std::fabs(rep.position - 100) < 1e-9);
    // the user's own skip is not our command: the player shows the target at
    // once and it is reported as our position (design 6)
    Memory m4g = syncedMemory();
    rep = report(m4g, r, player(300, false), 1000);
    CHECK(std::fabs(rep.position - 300) < 1e-9);
    // paused is the room's value, never the player's
    Memory m5 = syncedMemory();
    m5.roomPaused = true;
    rep = report(m5, r, player(105, true), 1000);
    CHECK(rep.paused);
}

// ---------------------------------------------------------------- user actions

static PlayerSample sample(double pos, bool playing, long long clock) {
    PlayerSample s;
    s.position = pos;
    s.playing = playing;
    s.clock = clock;
    return s;
}

static void userActions() {
    // our own command's answer is used up: no user action
    Memory m = syncedMemory();
    detail::recordOwnCommand(m, 2, 0, 1000);
    CHECK(detectUserAction(m, sample(100, false, 1100), 1100, false, false) == UserAction::None);
    CHECK(m.cmdKind == 0);
    // a seek answer within 0.75 s of the target
    Memory m2 = syncedMemory();
    detail::recordOwnCommand(m2, 3, 300, 1000);
    CHECK(detectUserAction(m2, sample(300.5, true, 1100), 1100, false, false) == UserAction::None);
    CHECK(m2.cmdKind == 0);
    // a state that does not match and is before the deadline: still ours, quiet
    Memory m3 = syncedMemory();
    detail::recordOwnCommand(m3, 1, 0, 1000);
    CHECK(detectUserAction(m3, sample(100, false, 1100), 1100, false, false) == UserAction::None);
    CHECK(m3.cmdKind == 1);
    // deadline passed: forgotten, quiet, and play/pause backoff after two failures
    Memory m4 = syncedMemory();
    detail::recordOwnCommand(m4, 1, 0, 1000);
    CHECK(detectUserAction(m4, sample(100, false, 4000), 4000, false, false) == UserAction::None);
    CHECK(m4.cmdKind == 0);
    CHECK(m4.playFailCount == 1);
    detail::recordOwnCommand(m4, 1, 0, 5000);
    CHECK(detectUserAction(m4, sample(100, false, 8000), 8000, false, false) == UserAction::None);
    CHECK(m4.playBlockedUntil == 8000 + 15000);
    // playing changed: user pause / play
    Memory m5 = syncedMemory();
    detectUserAction(m5, sample(100, true, 1000), 1000, false, false);
    CHECK(detectUserAction(m5, sample(100, false, 1250), 1250, false, false) == UserAction::Pause);
    CHECK(detectUserAction(m5, sample(100, true, 1500), 1500, false, false) == UserAction::Play);
    // position jump: user seek (playing threshold 1 s, paused 0.5 s)
    Memory m6 = syncedMemory();
    detectUserAction(m6, sample(100, true, 1000), 1000, false, false);
    CHECK(detectUserAction(m6, sample(100.5, true, 1250), 1250, false, false) == UserAction::None);
    CHECK(detectUserAction(m6, sample(102.0, true, 1500), 1500, false, false) == UserAction::Seek);
    Memory m7 = syncedMemory();
    detectUserAction(m7, sample(100, false, 1000), 1000, false, false);
    CHECK(detectUserAction(m7, sample(100.4, false, 1250), 1250, false, false) == UserAction::None);
    CHECK(detectUserAction(m7, sample(101.0, false, 1500), 1500, false, false) == UserAction::Seek);
    // a small jump while playing (within the 0.3 s extrapolation + 1 s) is no seek
    Memory m8 = syncedMemory();
    detectUserAction(m8, sample(100, true, 1000), 1000, false, false);
    CHECK(detectUserAction(m8, sample(100.9, true, 1200), 1200, false, false) == UserAction::None);
    // Settle and Away: nothing counts
    Memory m9 = syncedMemory();
    m9.phase = Phase::Settle;
    detectUserAction(m9, sample(100, true, 1000), 1000, false, false);
    CHECK(detectUserAction(m9, sample(100, false, 1250), 1250, false, false) == UserAction::None);
    Memory m10 = syncedMemory();
    m10.phase = Phase::Away;
    detectUserAction(m10, sample(100, true, 1000), 1000, false, false);
    CHECK(detectUserAction(m10, sample(100, false, 1250), 1250, false, false) == UserAction::None);
    // 2 s after Away: still nothing
    Memory m11 = syncedMemory();
    m11.awayIgnoreUserUntil = 5000;
    detectUserAction(m11, sample(100, true, 1000), 1000, false, false);
    CHECK(detectUserAction(m11, sample(100, false, 4000), 4000, false, false) == UserAction::None);
    CHECK(detectUserAction(m11, sample(100, true, 6000), 6000, false, false) == UserAction::Play);
    // suppress (ended / loop): tracked but no action
    Memory m12 = syncedMemory();
    detectUserAction(m12, sample(100, true, 1000), 1000, false, false);
    CHECK(detectUserAction(m12, sample(100, false, 1250), 1250, false, true) == UserAction::None);
    CHECK(m12.lastPlaying == false);
    // scrubbing: wait for the end, then one comparison
    Memory m13 = syncedMemory();
    detectUserAction(m13, sample(100, true, 1000), 1000, false, false);
    PlayerSample scrub = sample(100, true, 1100);
    scrub.scrubbing = true;
    CHECK(detectUserAction(m13, scrub, 1100, false, false) == UserAction::None);
    PlayerSample scrub2 = sample(120, true, 1350);
    scrub2.scrubbing = true;
    CHECK(detectUserAction(m13, scrub2, 1350, false, false) == UserAction::None);
    CHECK(detectUserAction(m13, sample(120, true, 1600), 1600, false, false) == UserAction::Seek);
    // scrub that ends where it started: no action
    Memory m14 = syncedMemory();
    detectUserAction(m14, sample(100, true, 1000), 1000, false, false);
    PlayerSample s1 = sample(100, true, 1100);
    s1.scrubbing = true;
    detectUserAction(m14, s1, 1100, false, false);
    PlayerSample s2 = sample(105, true, 1350);
    s2.scrubbing = true;
    detectUserAction(m14, s2, 1350, false, false);
    CHECK(detectUserAction(m14, sample(100.2, true, 1600), 1600, false, false) == UserAction::None);

    // a seek from the end: the player goes not-playing -> playing AND the position
    // jumps. It is a seek, not a plain play (the skip must reach the room).
    Memory m15 = syncedMemory();
    m15.phase = Phase::Ended;
    detectUserAction(m15, sample(40, false, 1000), 1000, false, false);  // at the end
    CHECK(detectUserAction(m15, sample(10, true, 1500), 1500, false, false) == UserAction::Seek);
    // a plain play press (position continuous) is still a play
    Memory m16 = syncedMemory();
    detectUserAction(m16, sample(100, false, 1000), 1000, false, false);
    CHECK(detectUserAction(m16, sample(100, true, 1500), 1500, false, false) == UserAction::Play);
    // a pause whose sample arrives a little late (position past the 0.3 s
    // projection) is still a pause, not a seek
    Memory m17 = syncedMemory();
    detectUserAction(m17, sample(100, true, 1000), 1000, false, false);
    CHECK(detectUserAction(m17, sample(100.6, false, 1900), 1900, false, false) == UserAction::Pause);
    // a real seek while paused (both sides paused) keeps the 0.5 s threshold
    Memory m18 = syncedMemory();
    detectUserAction(m18, sample(100, false, 1000), 1000, false, false);
    CHECK(detectUserAction(m18, sample(100.4, false, 1500), 1500, false, false) == UserAction::None);
    CHECK(detectUserAction(m18, sample(101.0, false, 1600), 1600, false, false) == UserAction::Seek);
}

static void seekLoadingAndTime() {
    // apiMinor 0: right after our seek the position stands still: loading, not stall;
    // when it moves past the target the seek time is measured (a seek issued while
    // playing: whilePlaying=true)
    Memory m = syncedMemory();
    detail::recordOwnCommand(m, 3, 300, 1000, true);
    CHECK(m.seekLoading);
    // the answer (position at the target) is consumed
    CHECK(detectUserAction(m, sample(300, true, 1100), 1100, false, false) == UserAction::None);
    CHECK(m.cmdKind == 0);
    CHECK(m.seekLoading);  // still loading: position has not moved past the target
    // position moves past the target: seek finished, time measured
    CHECK(detectUserAction(m, sample(300.5, true, 3100), 3100, false, false) == UserAction::None);
    CHECK(!m.seekLoading);
    CHECK(std::fabs(m.seekTime - 2.1) < 0.01);
    CHECK(m.lastSeekFinishedAt == 3100);
    // apiMinor 1: seeking:false ends the loading
    Memory m2 = syncedMemory();
    detail::recordOwnCommand(m2, 3, 300, 1000, true);
    detectUserAction(m2, sample(300, true, 1100), 1100, true, false);
    PlayerSample done = sample(300, true, 2100);
    done.seeking = false;
    detectUserAction(m2, done, 2100, true, false);
    CHECK(!m2.seekLoading);
    CHECK(std::fabs(m2.seekTime - 1.1) < 0.01);
    // a seek issued while paused measures no seek time (its wait is the pause)
    Memory m3 = syncedMemory();
    m3.seekTime = 1.0;
    detail::recordOwnCommand(m3, 3, 300, 1000, false);
    detectUserAction(m3, sample(300, false, 1100), 1100, false, false);
    CHECK(m3.seekLoading);
    // the deadline ends the loading, still without measuring
    detectUserAction(m3, sample(300, false, 12000), 12000, false, false);
    CHECK(!m3.seekLoading);
    CHECK(std::fabs(m3.seekTime - 1.0) < 1e-9);
    // a play/pause command issued while the seek loads must not finish the load
    // early or falsify the measured time (the seek keeps its own fields)
    Memory m4 = syncedMemory();
    detail::recordOwnCommand(m4, 3, 300, 1000, true);
    detectUserAction(m4, sample(300, true, 1100), 1100, false, false);  // seek seen
    CHECK(m4.cmdKind == 0);
    detail::recordOwnCommand(m4, 1, 0, 1500);  // a play command meanwhile
    CHECK(m4.cmdTarget == 0 && m4.cmdSentAt == 1500);
    CHECK(m4.seekTarget == 300 && m4.seekSentAt == 1000);  // the seek is intact
    CHECK(m4.seekLoading);
    // the position standing still is still the seek loading, not a stall
    CHECK(detectUserAction(m4, sample(300, true, 2000), 2000, false, false) == UserAction::None);
    CHECK(m4.seekLoading);
    // position moves past the seek target: done, measured from the SEEK's start
    CHECK(detectUserAction(m4, sample(300.5, true, 3500), 3500, false, false) == UserAction::None);
    CHECK(!m4.seekLoading);
    CHECK(std::fabs(m4.seekTime - 2.5) < 0.01);
    // a failed play/pause does not kill the seek tracking either
    Memory m5 = syncedMemory();
    detail::recordOwnCommand(m5, 3, 300, 1000, true);
    detectUserAction(m5, sample(300, true, 1100), 1100, false, false);
    detail::recordOwnCommand(m5, 2, 0, 1500);
    commandFailed(m5, 1600);
    CHECK(m5.seekLoading);
    CHECK(m5.seekTarget == 300);
    // a pause during the load must not be measured as seek time (the wait is
    // the pause, not the seek; review finding): the room pauses while the seek
    // is still loading, a paused screen sends no samples, play resumes 20 s later
    Memory m6 = syncedMemory();
    m6.seekTime = 1.0;
    detail::recordOwnCommand(m6, 3, 300, 1000, true);
    detectUserAction(m6, sample(300, true, 1100), 1100, false, false);  // seek seen
    CHECK(m6.seekLoading);
    detectUserAction(m6, sample(300, true, 2000), 2000, false, false);  // still loading
    detectUserAction(m6, sample(300, false, 3000), 3000, false, false);  // paused mid-load
    CHECK(m6.seekLoading);
    CHECK(!m6.seekWhilePlaying);  // this seek measures nothing now
    // no samples while paused; play resumes and the position moves past the target
    detectUserAction(m6, sample(300, true, 23000), 23000, false, false);
    detectUserAction(m6, sample(300.5, true, 23200), 23200, false, false);
    CHECK(!m6.seekLoading);
    CHECK(std::fabs(m6.seekTime - 1.0) < 1e-9);  // the ~22 s were not measured
    // the same with a short pause, the load ending by the position moving past
    Memory m7 = syncedMemory();
    m7.seekTime = 1.0;
    detail::recordOwnCommand(m7, 3, 300, 1000, true);
    detectUserAction(m7, sample(300, true, 1100), 1100, false, false);
    detectUserAction(m7, sample(300, false, 2000), 2000, false, false);  // paused mid-load
    detectUserAction(m7, sample(300, true, 5000), 5000, false, false);   // play again
    detectUserAction(m7, sample(300.5, true, 5200), 5200, false, false);  // load ends
    CHECK(!m7.seekLoading);
    CHECK(std::fabs(m7.seekTime - 1.0) < 1e-9);  // 4.2 s incl. the pause: not measured
    // a seek that is never paused still measures (control)
    Memory m8 = syncedMemory();
    detail::recordOwnCommand(m8, 3, 300, 1000, true);
    detectUserAction(m8, sample(300, true, 1100), 1100, false, false);
    detectUserAction(m8, sample(300.5, true, 3100), 3100, false, false);
    CHECK(std::fabs(m8.seekTime - 2.1) < 0.01);
}

static void newsAndFailures() {
    // onRoomNews clears the pending block and restarts the once-per-pause seek
    Memory m = syncedMemory();
    m.blockUntilSeen = true;
    m.pauseSeekDone = true;
    m.catchUpSeeks = 2;
    RoomView r = room(100, false);
    r.news = true;
    r.newsSeek = true;
    onRoomNews(m, r);
    CHECK(!m.blockUntilSeen);
    CHECK(!m.pauseSeekDone);
    CHECK(m.catchUpSeeks == 0);
    CHECK(m.lastSeekFinishedAt == 0);
    // commandFailed: forget + backoff
    Memory m2 = syncedMemory();
    detail::recordOwnCommand(m2, 2, 0, 1000);
    commandFailed(m2, 1100);
    CHECK(m2.cmdKind == 0);
    CHECK(!m2.blockUntilSeen);
    CHECK(m2.playFailCount == 1);
    // leaveWait: a Wait is left with a play
    Memory m3 = syncedMemory();
    m3.phase = Phase::Wait;
    Action a = leaveWait(m3, 1000);
    CHECK(a.kind == Action::Kind::Play);
    CHECK(m3.phase == Phase::Idle);
    Memory m4 = syncedMemory();
    CHECK(leaveWait(m4, 1000).kind == Action::Kind::None);
}

// Catching up from our own end: the player ignores play there and our near-end
// position must not block the seek back (design 7), so rows 3 and 4 are skipped.
static void endedCatchUp() {
    // room playing, we ended at 40 of a 40 s video, the room skipped back to 20:
    // no play command (ignored at the end), no near-end block: row 7 seeks
    Memory m = syncedMemory();
    m.phase = Phase::CatchUp;
    m.roomPaused = false;
    PlayerView p = player(40, false, 40);
    p.ended = true;
    Action a = step(m, room(20, false), p, 1000);
    CHECK(a.kind == Action::Kind::Seek);
    CHECK(std::fabs(a.target - (20 + m.seekTime + 0.3)) < 1e-9);
    // room paused at 20: row 5 seeks back once
    Memory m2 = syncedMemory();
    m2.phase = Phase::CatchUp;
    m2.roomPaused = true;
    PlayerView p2 = player(40, false, 40);
    p2.ended = true;
    Action a2 = step(m2, room(20, true), p2, 1000);
    CHECK(a2.kind == Action::Kind::Seek);
    CHECK(std::fabs(a2.target - 20) < 1e-9);
    // not ended: the near-end block still applies (row 4; row 3 is quiet because
    // player and room both play)
    Memory m3 = syncedMemory();
    m3.phase = Phase::CatchUp;
    m3.roomPaused = false;
    PlayerView p3 = player(40, true, 40);
    CHECK(step(m3, room(20, false), p3, 1000).kind == Action::Kind::None);
    // ended but not catching up (Synced): rows still apply as before (row 3 plays)
    Memory m4 = syncedMemory();
    m4.phase = Phase::Synced;
    m4.roomPaused = false;
    PlayerView p4 = player(40, false, 40);
    p4.ended = true;
    CHECK(step(m4, room(20, false), p4, 1000).kind == Action::Kind::Play);
}

static void roomPosNowTest() {
    Memory m = syncedMemory();
    m.roomPos = 100;
    m.roomAt = 1000;
    m.roomPaused = false;
    m.roomDelay = 0.1;
    // playing: position + delay + time since it arrived
    CHECK(std::fabs(roomPosNow(m, 3000) - 102.1) < 1e-9);
    // paused: no movement
    m.roomPaused = true;
    CHECK(std::fabs(roomPosNow(m, 3000) - 100) < 1e-9);
    // unknown room: 0
    Memory m2;
    CHECK(roomPosNow(m2, 3000) == 0);
}

static void wordList() {
    // The room-name list (words.hpp): 1024 short lower-case words, sorted and
    // unique, and no two that sound the same — a name is read aloud and typed
    // as heard (review finding). The pairs below were checked against the CMU
    // pronouncing dictionary; one member of each is in the list, the other must
    // never be added while it is there.
    CHECK(sizeof(kWords) / sizeof(kWords[0]) == 1024);
    for (size_t i = 0; i < sizeof(kWords) / sizeof(kWords[0]); ++i) {
        const std::string w = kWords[i];
        CHECK(w.size() >= 3 && w.size() <= 5);
        bool lower = true;
        for (char c : w) {
            if (c < 'a' || c > 'z') lower = false;
        }
        CHECK(lower);
        if (i) CHECK(std::string(kWords[i - 1]) < w);  // sorted, no duplicates
    }
    static const char* const kHomophonePairs[][2] = {
        {"beat", "beet"},   {"break", "brake"}, {"cash", "cache"}, {"doe", "dough"},
        {"maze", "maize"},  {"mat", "matte"},   {"altar", "alter"}, {"ant", "aunt"},
        {"arc", "ark"},     {"ball", "bawl"},   {"base", "bass"},   {"beach", "beech"},
        {"birth", "berth"}, {"board", "bored"},  {"cord", "chord"},  {"creek", "creak"},
        {"eye", "aye"},     {"gate", "gait"},    {"heel", "heal"},   {"ink", "inc"},
        {"isle", "aisle"},  {"jam", "jamb"},     {"jeans", "genes"}, {"levee", "levy"},
        {"light", "lite"},  {"load", "lode"},    {"mold", "mould"},  {"pail", "pale"},
        {"plain", "plane"}, {"plum", "plumb"},   {"rest", "wrest"},  {"seed", "cede"},
        {"scene", "seen"},  {"skull", "scull"},  {"stake", "steak"}, {"style", "stile"},
        {"sum", "some"},    {"sun", "son"},      {"surge", "serge"}, {"tail", "tale"},
        {"tea", "tee"},     {"team", "teem"},    {"tide", "tied"},   {"tough", "tuff"},
        {"waist", "waste"}, {"wave", "waive"},   {"wet", "whet"},    {"wood", "would"},
    };
    for (const auto& pair : kHomophonePairs) {
        const bool first = allListWords(pair[0]);
        const bool second = allListWords(pair[1]);
        CHECK(!(first && second));  // both in the list: a name could be typed wrong
    }
}

// The player stops reading (headset off) while long lines come: every line it gets later is whole, the one it has
// the beginning of too. (A pipe takes lines up to 4 KiB whole or not at all: only longer ones are cut.)
static void linesWhileNobodyReads() {
    int fds[2];
    CHECK(pipe(fds) == 0);
    fcntl(fds[1], F_SETPIPE_SZ, 4096);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    Out out(fds[1]);
    const auto text = [](int i) { return std::to_string(i) + ":" + std::string(10000, static_cast<char>('a' + i % 26)); };
    std::string got;
    const auto read = [&] {
        char buf[3000];
        const ssize_t n = ::read(fds[0], buf, sizeof(buf));
        if (n > 0) got.append(buf, static_cast<size_t>(n));
        return n > 0;
    };
    out.line(text(0));
    CHECK(out.flush());  // the first 4 KiB of it are in the pipe
    for (int i = 1; i < 30; ++i) out.line(text(i));
    out.line(std::string(100000, 'x'));  // too long for the queue: left out, and nothing else goes for it
    do {
        CHECK(out.flush());
    } while (read());
    int lines = 0, last = -1;
    size_t at = 0;
    for (size_t nl; (nl = got.find('\n', at)) != std::string::npos; at = nl + 1, ++lines) {
        const std::string line = got.substr(at, nl - at);
        const int i = std::atoi(line.c_str());
        CHECK(line == text(i));
        CHECK(lines == 0 ? i == 0 : i > last);
        last = i;
    }
    CHECK(at == got.size());
    CHECK(last == 29);
    CHECK(lines >= 6 && lines <= 8);
    close(fds[0]);
    close(fds[1]);
}

int main() {
    linesWhileNobodyReads();
    row1();
    row2();
    row3();
    row3a4();
    row5();
    row6();
    row7();
    row8();
    rows910();
    row11();
    waitPhase();
    rateLimit();
    reportRules();
    userActions();
    seekLoadingAndTime();
    newsAndFailures();
    endedCatchUp();
    roomPosNowTest();
    wordList();
    std::printf("%s: %d checks, %d failures\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
