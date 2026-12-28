#pragma once
// The sync decision for Watch Together (docs/WATCH_TOGETHER.md section 6): a pure
// function, no I/O, tested on its own (tools/watch_together_sync_test.cpp).
//
//   Action step(Memory&, const RoomView&, const PlayerView&, long long nowMs);
//
// The room is the slowest watcher's position (the server takes the minimum), so of
// two sides only the one ahead sees a difference; the slowest sees itself (setByMe)
// and does nothing. A side catching up echoes and is invisible to the others.
// We report the player's position only in Synced and Wait; in all other phases we
// echo the room's own position moved forward in time.

#include <cmath>
#include <cstdint>

namespace watchtogether {

enum class Phase { Idle, Settle, CatchUp, Synced, Wait, Hold, Away, Ended };

inline const char* phaseName(Phase p) {
    switch (p) {
        case Phase::Idle: return "Idle";
        case Phase::Settle: return "Settle";
        case Phase::CatchUp: return "CatchUp";
        case Phase::Synced: return "Synced";
        case Phase::Wait: return "Wait";
        case Phase::Hold: return "Hold";
        case Phase::Away: return "Away";
        case Phase::Ended: return "Ended";
    }
    return "?";
}

// A command for our own player. roomPause asks main to pause the room for
// everyone (the headset-off case, design 7): a user-action State, not a command.
struct Action {
    enum class Kind { None, Play, Pause, Seek };
    Kind kind = Kind::None;
    double target = 0;  // for Seek
    bool roomPause = false;
};

// What the room looks like. position is already moved to now by the caller:
// position + delay + time since it arrived while playing (design 1.4).
struct RoomView {
    bool known = false;      // an accepted playstate exists
    double position = 0;     // moved to now
    bool paused = true;
    bool setByMe = false;
    bool alone = true;       // no other user with a file in our room
    bool fresh = false;      // a new State was accepted since the last step() call
    bool news = false;       // the fresh State was forced: someone acted
    bool newsSeek = false;   // ... with doSeek
    bool newsPause = false;  // ... paused changed to true
    bool newsPlay = false;   // ... paused changed to false
};

// What our player looks like. position is already moved to now by the caller.
struct PlayerView {
    bool open = false;      // a shareable video is followed
    double position = 0;    // moved to now
    double duration = 0;
    bool playing = false;
    bool seeking = false;   // a seek is still being worked on
    bool stalled = false;   // waiting for data
    bool scrubbing = false;
    bool ended = false;
    bool away = false;      // headset off or silent
};

struct Memory {
    Phase phase = Phase::Idle;

    // Our copy of the room (updated at once on user actions, design 6).
    bool roomKnown = false;
    double roomPos = 0;      // as received
    long long roomAt = 0;    // when it arrived (mono ms)
    bool roomPaused = true;
    bool roomSetByMe = false;
    double roomDelay = 0;    // our one-way delay estimate (s)
    bool roomAlone = true;
    bool fileSet = false;    // we sent Set file at least once: always send playstate

    // Settle (design 4): after media.open and after (re)connect until List is in.
    // main ends Settle (the lead/follow decision needs the user list).
    long long settleUntil = 0;
    bool waitingList = false;

    // Corrections.
    long long lastCorrectionAt = 0;   // cooldown: 3 s after a correction in Synced
    int catchUpSeeks = 0;             // give up after 3 seeks in one catch-up
    long long giveUpUntil = 0;        // row 11 is off until then
    long long lastSeekFinishedAt = 0;
    double seekTime = 1.0;            // estimate, kept 0..30 s, no averaging
    long long ownSkipUntil = 0;       // no correction for 1 s after our own skip

    // Wait.
    long long waitStart = 0;
    double waitD = 0;

    // Samples for rows 10/11 (counted on fresh States only).
    int aheadSamples = 0;
    int farSamples = 0;

    // Row 5: seek once after each pause, skip or join.
    bool pauseSeekDone = false;

    // Our own command, for matching media.state (design 6 "What is a user action").
    int cmdKind = 0;          // 0 none, 1 play, 2 pause, 3 seek
    double cmdTarget = 0;
    long long cmdSentAt = 0;
    long long cmdDeadline = 0;
    bool blockUntilSeen = false;  // row 2: our command not yet seen (cleared by news)

    // Seek tracking, kept apart from cmdKind/cmdTarget/cmdSentAt: a play/pause
    // command issued while a seek is still loading must not overwrite the seek
    // being measured (design 6). Written only by recordOwnCommand kind 3.
    double seekTarget = 0;
    long long seekSentAt = 0;
    long long seekDeadline = 0;
    bool seekWhilePlaying = false;  // only a seek issued while playing measures a seek time
    int playFailCount = 0;
    long long playBlockedUntil = 0;

    // Rate limit (design 1.5): at most one seek and two play/pause a second.
    long long lastSeekActionAt = 0;
    long long playPauseActionAt[2] = {0, 0};
    int playPauseActionIndex = 0;

    // Seek loading / stall (main owns the stall clock; apiMinor 0 cannot say it).
    bool seekLoading = false;     // position stands still right after our own seek
    long long stalledSince = 0;   // 0 = not stalled; set by main

    // Away (design 7).
    long long awaySince = 0;
    bool awayPausedRoom = false;
    long long awayIgnoreUserUntil = 0;  // 2 s after Away: the player's own pause arrives late
    bool awayRoomWasPlaying = false;

    // Ended.
    long long endedAt = 0;

    // Hold (another user's video).
    int holdReason = 0;  // 0 none, 1 other user's video
    double holdTheirDuration = 0;

    // Last player sample, for jump detection.
    bool haveLast = false;
    double lastPos = 0;
    long long lastClock = 0;
    bool lastPlaying = false;
    bool wasScrubbing = false;
    double scrubStartPos = 0;
};

// The room position moved to now (echo). While playing: position + delay + time
// since it arrived. The server adds its own delay estimate to what we send, so
// we add none when sending our own position.
inline double roomPosNow(const Memory& m, long long nowMs) {
    if (!m.roomKnown) return 0;
    double p = m.roomPos;
    if (!m.roomPaused) p += m.roomDelay + static_cast<double>(nowMs - m.roomAt) / 1000.0;
    return p;
}

// What we report to the server right now (design 1.4, 6, 7).
struct Report {
    bool includePlaystate = false;
    double position = 0;
    bool paused = true;
};

inline Report report(const Memory& m, const RoomView& room, const PlayerView& player, long long nowMs) {
    Report r;
    // Once we have an accepted room state we always send a playstate (the server
    // would otherwise take us as standing still and pull everyone back). Before
    // the first one we send none: our own position would yank the room (a joiner
    // answering "paused, 0" stops it); a watcher without a position sorts last.
    r.includePlaystate = m.fileSet && m.roomKnown;
    if (!r.includePlaystate) return r;
    r.paused = m.roomPaused;  // the room's last accepted value or the user's new choice
    // We report the player's position only in Synced and Wait (design 6); in all
    // other phases we echo.
    const bool inStep = m.phase == Phase::Synced || m.phase == Phase::Wait;
    if (inStep && player.open && player.stalled && m.stalledSince != 0 && nowMs - m.stalledSince < 10000) {
        // Waiting for data: report the true position so the others wait (design 7).
        // Only in step and with a video open: a closed player (position 0) or a
        // holding one must echo, or it would yank the room to its own position.
        r.position = player.position;
        return r;
    }
    if (inStep && player.open && m.cmdKind != 3 && !m.seekLoading) {
        r.position = player.position;  // our own position (moved to now)
    } else {
        // Echo. Also while our own seek command is still unanswered or loading:
        // the player has not moved yet, and our old position would pull the room
        // back to it (the server takes the smallest). The user's own skip is not
        // a command of ours: the player shows its target at once, so it is
        // reported as our position, as design 6 wants.
        r.position = room.known ? room.position : player.position;
    }
    return r;
}

namespace detail {

// At most one seek and two play/pause a second (design 1.5). Checked BEFORE any
// side effect; when it refuses, the caller returns none and tries again next turn.
inline bool rateOk(Memory& m, Action::Kind kind, long long nowMs) {
    if (kind == Action::Kind::Seek) {
        if (nowMs - m.lastSeekActionAt < 1000) return false;
        m.lastSeekActionAt = nowMs;
        return true;
    }
    int recent = 0;
    for (long long t : m.playPauseActionAt) {
        if (nowMs - t < 1000) ++recent;
    }
    if (recent >= 2) return false;
    m.playPauseActionAt[m.playPauseActionIndex] = nowMs;
    m.playPauseActionIndex = (m.playPauseActionIndex + 1) % 2;
    return true;
}

// Records our own command so the answering media.state is not read as a user
// action. kind: 1 play, 2 pause, 3 seek. whilePlaying only matters for a seek:
// the seek time is measured only on a seek issued while playing (design 6).
inline void recordOwnCommand(Memory& m, int kind, double target, long long nowMs, bool whilePlaying = false) {
    m.cmdKind = kind;
    m.cmdTarget = target;
    m.cmdSentAt = nowMs;
    m.cmdDeadline = nowMs + (kind == 3 ? 10000 : 2000);
    m.blockUntilSeen = true;
    if (kind == 3) {
        // The seek's own tracking: a later play/pause command overwrites cmdKind,
        // cmdTarget, cmdSentAt and cmdDeadline, and must not disturb the seek
        // still being loaded and measured.
        m.seekTarget = target;
        m.seekSentAt = nowMs;
        m.seekDeadline = nowMs + 10000;
        m.seekWhilePlaying = whilePlaying;
        m.seekLoading = true;
    }
}

inline Action makeAction(Memory& m, Action::Kind kind, double target, long long nowMs, bool whilePlaying = false) {
    Action a;
    a.kind = kind;
    a.target = target;
    recordOwnCommand(m, kind == Action::Kind::Play ? 1 : kind == Action::Kind::Pause ? 2 : 3, target, nowMs,
                     whilePlaying);
    return a;
}

inline void enterWait(Memory& m, double d, long long nowMs) {
    m.phase = Phase::Wait;
    m.waitStart = nowMs;
    m.waitD = d > 0 ? d : 0;
    m.aheadSamples = 0;
    m.farSamples = 0;
}

inline double clampTarget(double target, double duration) {
    if (target < 0) target = 0;
    if (duration > 0 && target > duration) target = duration;
    if (target > 1e6) target = 1e6;
    return target;
}

inline bool nearEnd(double pos, double duration) { return duration > 0 && duration - pos <= 5.0; }

}  // namespace detail

// The decision table (design 6). First matching row wins. Pure: no I/O.
// Settle is ended by main (the lead/follow decision needs the user list).
inline Action step(Memory& m, const RoomView& room, const PlayerView& player, long long nowMs) {
    const double d = player.position - room.position;

    if (!player.open) {
        // No followed video. Our own wait must never stay behind (design 6).
        if (m.phase == Phase::Wait) {
            m.phase = Phase::Idle;
            if (!detail::rateOk(m, Action::Kind::Play, nowMs)) return Action{};
            return detail::makeAction(m, Action::Kind::Play, 0, nowMs);
        }
        m.phase = Phase::Idle;
        return Action{};
    }

    // Row 1: room unknown, or Idle, Settle, Hold, Away, Ended.
    if (!room.known) return Action{};
    if (m.phase == Phase::Idle || m.phase == Phase::Settle || m.phase == Phase::Hold || m.phase == Phase::Away ||
        m.phase == Phase::Ended) {
        return Action{};
    }

    // Wait: lasts d seconds and then until d <= 0.2, at most 10 s; a room pause or
    // skip ends it. Then Synced (row 3 below resumes play).
    if (m.phase == Phase::Wait) {
        if (room.fresh && (room.newsPause || room.newsSeek)) {
            m.phase = room.newsSeek ? Phase::CatchUp : Phase::Synced;
            m.catchUpSeeks = 0;
            m.pauseSeekDone = false;
            m.blockUntilSeen = false;
            return Action{};
        }
        const double waited = static_cast<double>(nowMs - m.waitStart) / 1000.0;
        if ((waited >= m.waitD && d <= 0.2) || waited >= 10.0) {
            m.phase = Phase::Synced;
            m.lastCorrectionAt = nowMs;
        } else {
            return Action{};
        }
    }

    // Row 2: user scrubbing, or our command not yet seen.
    if (player.scrubbing || m.blockUntilSeen) return Action{};

    // At our end the player ignores play, and our own near-end position must not
    // block the seek back (design 7: only a seek starts the player again): when
    // catching up from the end, rows 3 and 4 are skipped so row 5/7 can seek.
    const bool endedCatchUp = player.ended && m.phase == Phase::CatchUp;

    // Row 3: player's play/pause differs from the room's (not in Wait; not for a
    // room pause within 2 s of our end: the other side reached the end, play on).
    if (!endedCatchUp && m.phase != Phase::Wait && player.playing == room.paused && nowMs >= m.playBlockedUntil) {
        const bool roomPauseNearOurEnd = room.paused && player.duration > 0 && player.duration - player.position <= 2.0;
        if (!roomPauseNearOurEnd) {
            if (!detail::rateOk(m, room.paused ? Action::Kind::Pause : Action::Kind::Play, nowMs)) return Action{};
            return detail::makeAction(m, room.paused ? Action::Kind::Pause : Action::Kind::Play, 0, nowMs);
        }
    }

    // Row 3a: a seek running, or waiting for data.
    if (player.seeking || player.stalled) return Action{};

    // Row 4: room or our position within 5 s of the end.
    if (!endedCatchUp &&
        (detail::nearEnd(room.position, player.duration) || detail::nearEnd(player.position, player.duration))) {
        return Action{};
    }

    // Row 5: room paused. Seek once after each pause, skip or join; else Synced.
    if (room.paused) {
        if (std::fabs(d) > 0.5 && !m.pauseSeekDone) {
            if (!detail::rateOk(m, Action::Kind::Seek, nowMs)) return Action{};
            m.pauseSeekDone = true;
            m.phase = Phase::Synced;
            return detail::makeAction(m, Action::Kind::Seek, detail::clampTarget(room.position, player.duration),
                                      nowMs, player.playing);
        }
        // Already in step with the paused room: the once-per-pause seek is done,
        // so a small drift (frame steps while paused) is not sought back.
        m.pauseSeekDone = true;
        m.phase = Phase::Synced;
        m.aheadSamples = m.farSamples = 0;
        return Action{};
    }

    // Row 6: CatchUp, abs(d) <= 0.5, or alone -> Synced.
    if (m.phase == Phase::CatchUp && (std::fabs(d) <= 0.5 || room.alone)) {
        m.phase = Phase::Synced;
        m.catchUpSeeks = 0;
        m.aheadSamples = m.farSamples = 0;
        return Action{};
    }

    // Row 7: CatchUp, d < -0.5 or d > 4, 1 s after the last seek finished
    // (a new skip: at once). Seek to room + seek time + 0.3 so we land in step.
    if (m.phase == Phase::CatchUp && (d < -0.5 || d > 4.0)) {
        const bool freshSkip = room.fresh && room.newsSeek;
        if (freshSkip || nowMs - m.lastSeekFinishedAt >= 1000) {
            if (m.catchUpSeeks >= 3) {
                // Giving up: Synced anyway, row 11 is off for 30 s. We report the
                // truth, so the others wait for us.
                m.phase = Phase::Synced;
                m.giveUpUntil = nowMs + 30000;
                m.catchUpSeeks = 0;
                return Action{};
            }
            if (!detail::rateOk(m, Action::Kind::Seek, nowMs)) return Action{};
            ++m.catchUpSeeks;
            const double target = detail::clampTarget(room.position + m.seekTime + 0.3, player.duration);
            return detail::makeAction(m, Action::Kind::Seek, target, nowMs, player.playing);
        }
        return Action{};
    }

    // Row 8: CatchUp, 0.5 < d <= 4 -> pause (Wait).
    if (m.phase == Phase::CatchUp && d > 0.5 && d <= 4.0) {
        if (!detail::rateOk(m, Action::Kind::Pause, nowMs)) return Action{};
        detail::enterWait(m, d, nowMs);
        m.lastCorrectionAt = nowMs;
        return detail::makeAction(m, Action::Kind::Pause, 0, nowMs);
    }

    // Rows 9-11 only count samples on fresh States.
    if (m.phase == Phase::Synced && room.fresh) {
        // Row 9: Synced, setByMe (we are the slowest) -> none.
        if (room.setByMe) {
            m.aheadSamples = m.farSamples = 0;
            return Action{};
        }
        // Row 10: Synced, 0.5 < d <= 4, two samples in a row -> pause (Wait).
        if (d > 0.5 && d <= 4.0) {
            if (++m.aheadSamples >= 2 && nowMs - m.lastCorrectionAt >= 3000 && nowMs >= m.ownSkipUntil) {
                m.aheadSamples = 0;
                if (!detail::rateOk(m, Action::Kind::Pause, nowMs)) return Action{};
                detail::enterWait(m, d, nowMs);
                m.lastCorrectionAt = nowMs;
                return detail::makeAction(m, Action::Kind::Pause, 0, nowMs);
            }
            m.farSamples = 0;
            return Action{};
        }
        m.aheadSamples = 0;
        // Row 11: Synced, abs(d) > 4, two samples -> CatchUp (row 7 seeks).
        if (std::fabs(d) > 4.0 && nowMs >= m.giveUpUntil) {
            if (++m.farSamples >= 2 && nowMs - m.lastCorrectionAt >= 3000 && nowMs >= m.ownSkipUntil) {
                m.farSamples = 0;
                m.phase = Phase::CatchUp;
                m.catchUpSeeks = 0;
                m.lastCorrectionAt = nowMs;
                return Action{};
            }
            return Action{};
        }
        m.farSamples = 0;
    }

    // Row 12: else -> none.
    return Action{};
}

// ---------------------------------------------------------------- user actions

enum class UserAction { None, Play, Pause, Seek };

struct PlayerSample {
    double position = 0;
    bool playing = false;
    bool seeking = false;
    bool scrubbing = false;
    long long clock = 0;  // the media.state clock (CLOCK_MONOTONIC ms)
};

// Detects a user action from a new media.state of the followed video (design 6
// "What is a user action"). Pure; updates Memory's command tracking and last
// sample. main applies the result: update the room copy at once, send the State.
// `suppress` (ended / loop, decided by main with the duration) means: track, but
// report no user action.
inline UserAction detectUserAction(Memory& m, const PlayerSample& cur, long long nowMs, bool apiMinor1,
                                   bool suppress) {
    const UserAction none = UserAction::None;

    // Our own command answered?
    if (m.cmdKind != 0) {
        bool match = false;
        if (m.cmdKind == 1) match = cur.playing;
        else if (m.cmdKind == 2) match = !cur.playing;
        else if (m.cmdKind == 3) match = std::fabs(cur.position - m.cmdTarget) <= 0.75;
        if (match) {
            // Ours: use it up, send nothing (design 6).
            m.cmdKind = 0;
            m.blockUntilSeen = false;
            m.playFailCount = 0;
            m.haveLast = true;
            m.lastPos = cur.position;
            m.lastClock = cur.clock;
            m.lastPlaying = cur.playing;
            m.wasScrubbing = cur.scrubbing;
            return none;
        }
        if (nowMs > m.cmdDeadline) {
            // Deadline passed: forget the command and decide again, but back off
            // so a player that ignores us cannot cause an endless loop. This state
            // is ambiguous (our late command or a real action): send nothing.
            if (m.cmdKind == 3) {
                ++m.catchUpSeeks;
                m.lastSeekFinishedAt = nowMs;
                m.seekLoading = false;
            } else if (++m.playFailCount >= 2) {
                m.playBlockedUntil = nowMs + 15000;
                m.playFailCount = 0;
            }
            m.cmdKind = 0;
            m.blockUntilSeen = false;
            m.haveLast = true;
            m.lastPos = cur.position;
            m.lastClock = cur.clock;
            m.lastPlaying = cur.playing;
            m.wasScrubbing = cur.scrubbing;
            return none;
        }
    }

    // Seek loading (apiMinor 0 cannot say "seeking"): right after our own seek the
    // position stands still at the target; that is the seek loading, not a stall.
    // When the position moves past the target, the seek is finished: measure it.
    // The seek's own fields are used: a play/pause command issued meanwhile must
    // not finish the load early or falsify the measured time.
    if (m.seekLoading) {
        // A pause during the load pollutes the measured time (the wait is the
        // pause, not the seek): this seek measures nothing (design 6).
        if (!cur.playing) m.seekWhilePlaying = false;
        bool done = false;
        if (apiMinor1) {
            done = !cur.seeking;
        } else if (cur.playing && cur.position > m.seekTarget + 0.05) {
            done = true;
        }
        if (nowMs > m.seekDeadline) done = true;
        if (done) {
            m.seekLoading = false;
            m.lastSeekFinishedAt = nowMs;
            const double took = static_cast<double>(nowMs - m.seekSentAt) / 1000.0;
            // Only a seek issued while playing measures a seek time (design 6):
            // a paused seek's wait is the pause, not the seek.
            if (m.seekWhilePlaying && took >= 0.0 && took <= 30.0) m.seekTime = took;
        }
    }

    const bool hadLast = m.haveLast;
    const double lastPos = m.lastPos;
    const long long lastClock = m.lastClock;
    const bool lastPlaying = m.lastPlaying;

    m.haveLast = true;
    m.lastPos = cur.position;
    m.lastClock = cur.clock;
    m.lastPlaying = cur.playing;

    if (suppress) {
        m.wasScrubbing = cur.scrubbing;
        return none;
    }

    // Nothing counts as a user action in Settle or Away, or for 2 s after Away
    // (the player's own headset pause arrives just after worn:true).
    if (m.phase == Phase::Settle || m.phase == Phase::Away || nowMs < m.awayIgnoreUserUntil ||
        nowMs < m.settleUntil) {
        m.wasScrubbing = cur.scrubbing;
        return none;
    }

    // Scrubbing: wait for its end, then compare once.
    if (cur.scrubbing) {
        if (!m.wasScrubbing) m.scrubStartPos = lastPos;
        m.wasScrubbing = true;
        return none;
    }
    if (m.wasScrubbing) {
        // The scrub ended: compare with the position from before it started.
        // lastPos already follows the scrub samples, so it cannot be used here.
        m.wasScrubbing = false;
        const double threshold = cur.playing ? 1.0 : 0.5;
        if (hadLast && std::fabs(cur.position - m.scrubStartPos) > threshold) {
            return UserAction::Seek;
        }
        return none;
    }

    if (!hadLast) return none;

    // A position jump is a seek even when playing changed with it: a seek from
    // the end starts the player again (not-playing -> playing), and reading that
    // as a plain "play" would lose the skip (design 6, 7). The threshold is the
    // playing one when either side plays, so a late pause sample (position a
    // little past the projection) is still a pause, not a seek.
    double expected = lastPos;
    if (lastPlaying && m.stalledSince == 0) {
        double ahead = static_cast<double>(cur.clock - lastClock) / 1000.0;
        if (ahead < 0) ahead = 0;
        if (ahead > 0.3) ahead = 0.3;
        expected += ahead;
    }
    const double threshold = (cur.playing || lastPlaying) ? 1.0 : 0.5;
    if (std::fabs(cur.position - expected) > threshold && std::fabs(cur.position - lastPos) > threshold) {
        return UserAction::Seek;
    }

    // playing changed: user pause / play.
    if (cur.playing != lastPlaying) {
        return cur.playing ? UserAction::Play : UserAction::Pause;
    }

    return none;
}

// Called by main when a control result arrives: ok:false forgets the command.
inline void commandFailed(Memory& m, long long nowMs) {
    const int kind = m.cmdKind;
    if (kind == 3) {
        ++m.catchUpSeeks;
        m.lastSeekFinishedAt = nowMs;
        m.seekLoading = false;  // the refused seek is not loading
    } else if (kind != 0) {
        if (++m.playFailCount >= 2) {
            m.playBlockedUntil = nowMs + 15000;
            m.playFailCount = 0;
        }
    }
    m.cmdKind = 0;
    m.blockUntilSeen = false;
}

// Called by main when real news arrives: the pending block is cleared (real news
// is never delayed), and the once-per-pause seek and the catch-up count restart.
inline void onRoomNews(Memory& m, const RoomView& room) {
    m.blockUntilSeen = false;
    if (room.newsSeek || room.newsPause || room.newsPlay) {
        m.pauseSeekDone = false;
        m.catchUpSeeks = 0;
        m.playFailCount = 0;
        m.playBlockedUntil = 0;
    }
    if (room.newsSeek) {
        m.lastSeekFinishedAt = 0;  // a new skip seeks at once (row 7)
    }
}

// Our own wait must never stay behind: if we stop following while in Wait (Hold,
// Leave, connection lost), play again. Returns the action to send, if any.
inline Action leaveWait(Memory& m, long long nowMs) {
    if (m.phase != Phase::Wait) return Action{};
    m.phase = Phase::Idle;
    m.blockUntilSeen = false;
    if (!detail::rateOk(m, Action::Kind::Play, nowMs)) return Action{};
    return detail::makeAction(m, Action::Kind::Play, 0, nowMs);
}

}  // namespace watchtogether
