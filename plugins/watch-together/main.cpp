// Watch Together: keeps the same video in step on several devices over the public
// Syncplay protocol, so friends can watch together (docs/WATCH_TOGETHER.md).
// A plugin is a normal program: the player writes JSON lines to stdin and reads
// JSON lines from stdout. One thread, one poll: the player's stdin, the server
// socket and the DNS pipe are always read, also during DNS, connect and TLS.
//
// Privacy: file names, titles, paths, server addresses, room names, user names and
// passwords never go to the log or to stderr, and the file name is never sent to
// the server (Syncplay's hidden name marker, the duration and size 0 are sent).
// Nothing is sent about vault items, private items, music, pictures or web pages,
// and nothing at all before the user joins a room.

#include "../sdk/pvr_plugin.hpp"

#include "net.hpp"
#include "sync.hpp"
#include "syncplay.hpp"
#include "words.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace {

using namespace watchtogether;
using pvrjson::Value;

// ---------------------------------------------------------------- output

// Lines to the player, written non-blocking. With the headset off the player may
// stop reading; a full pipe must never block this program (the server would drop
// us). Status lines are sent only when they change.
class Out {
public:
    Out() {
        const int flags = fcntl(STDOUT_FILENO, F_GETFL, 0);
        if (flags >= 0) fcntl(STDOUT_FILENO, F_SETFL, flags | O_NONBLOCK);
    }

    void line(const std::string& json) {
        std::string l = json;
        l += '\n';
        while (!q_.empty() && bytes_ + l.size() > kCap) {
            bytes_ -= q_.front().size();
            q_.pop_front();
        }
        if (l.size() > kCap) return;
        q_.push_back(std::move(l));
        bytes_ += q_.back().size();
    }

    void status(const std::string& text, const char* level = "ok") {
        if (text == lastStatus_ && level == lastLevel_) return;
        lastStatus_ = text;
        lastLevel_ = level;
        line("{\"type\":\"status\",\"text\":" + pvrjson::quote(text) + ",\"level\":\"" + level + "\"}");
    }

    void notice(const std::string& text) { line("{\"type\":\"notice\",\"text\":" + pvrjson::quote(text) + "}"); }
    void log(const std::string& text) {
        line("{\"type\":\"log\",\"level\":\"info\",\"text\":" + pvrjson::quote(text) + "}");
    }
    void setSetting(const std::string& key, const std::string& value) {
        line("{\"type\":\"settings.set\",\"key\":" + pvrjson::quote(key) + ",\"value\":" + pvrjson::quote(value) + "}");
    }

    // Writes what it can. Returns false when the player is gone.
    bool flush() {
        while (!q_.empty()) {
            const std::string& front = q_.front();
            const ssize_t n = ::write(STDOUT_FILENO, front.data(), front.size());
            if (n > 0) {
                if (static_cast<size_t>(n) < front.size()) {
                    q_.front() = front.substr(static_cast<size_t>(n));
                    bytes_ -= static_cast<size_t>(n);
                    return true;
                }
                bytes_ -= front.size();
                q_.pop_front();
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
            return false;  // EPIPE: the player is gone
        }
        return true;
    }

    // Best effort for the last line before exit (the play that ends our wait).
    void flushUntil(long long deadlineMs) {
        while (!q_.empty() && pvrplugin::monoMs() < deadlineMs) {
            pollfd pfd{STDOUT_FILENO, POLLOUT, 0};
            if (poll(&pfd, 1, 50) <= 0) continue;
            if (!flush()) return;
        }
    }

private:
    static constexpr size_t kCap = 64u * 1024;
    std::deque<std::string> q_;
    size_t bytes_ = 0;
    std::string lastStatus_;
    std::string lastLevel_;
};

// ---------------------------------------------------------------- player model

struct ScreenState {
    std::string media;  // "" = nothing open
    bool open = false;
    bool isPrivate = false;
    bool vault = false;
    std::string content;  // apiMinor 1: "video" | "music" | "clip"
    std::string fileName; // device only: never sent, never logged
    std::string source;
    double duration = 0;
    bool playing = false;
    bool buffering = false;
    bool scrubbing = false;
    bool seeking = false;
    bool ended = false;
    double position = 0;
    double rate = 1;
    long long clock = 0;
    long long receivedAt = 0;
    bool shareable = false;
};

struct UserInfo {
    bool hasFile = false;
    double duration = 0;
    double lastDuration = 0;   // their previous file's duration (hold detection)
    bool hadFile = false;
    long long changedAt = 0;   // when they last changed file
    double newDuration = 0;
    bool warned = false;       // duration-mismatch warning shown
};

// Audio and picture extensions: on apiMinor 0 these are not videos.
bool extensionIsAudioOrPicture(const std::string& fileName) {
    const size_t dot = fileName.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = fileName.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    static const char* const kAudio[] = {"mp3", "flac", "ogg", "oga", "opus", "wav", "m4a", "aac", "wma", "alac",
                                         "aiff", "aif", "ape", "mpc", "wv", "mka", "weba", "amr", "au", "mid",
                                         "midi", "dsf", "dff", "mp2"};
    static const char* const kPicture[] = {"jpg", "jpeg", "png", "gif", "bmp", "webp", "tif", "tiff", "svg",
                                           "avif", "heic", "heif", "jxl", "ico", "psd", "raw"};
    for (const char* e : kAudio) {
        if (ext == e) return true;
    }
    for (const char* e : kPicture) {
        if (ext == e) return true;
    }
    return false;
}

// ---------------------------------------------------------------- the plugin

class Plugin {
public:
    Plugin() {
        strict_ = getenv("WATCH_TOGETHER_STRICT") != nullptr;  // test hook: only tightens
        out_.line("{\"type\":\"hello\",\"api\":1,\"name\":\"Watch Together\",\"version\":\"0.1.2\"}");
    }

    int run() {
        for (;;) {
            const long long now = pvrplugin::monoMs();
            std::vector<pollfd> extra;
            int sockIdx = -1, dnsIdx = -1;
            if (conn_.fd() >= 0) {
                sockIdx = static_cast<int>(extra.size());
                extra.push_back(pollfd{conn_.fd(), conn_.events(), 0});
            }
            if (conn_.dnsFd() >= 0) {
                dnsIdx = static_cast<int>(extra.size());
                extra.push_back(pollfd{conn_.dnsFd(), POLLIN, 0});
            }
            const bool alive = io_.pump(50, &extra);
            const short sockRev = sockIdx >= 0 ? extra[sockIdx].revents : 0;
            const short dnsRev = dnsIdx >= 0 ? extra[dnsIdx].revents : 0;
            conn_.poll(sockRev, dnsRev, now);
            // Home is decided by the CONNECTED address too (design 2), not only
            // by the typed text: the connection tightens home_ at the DNS answer
            // and on connect, and every accept/refuse decision must see that.
            home_ = conn_.home();
            readServerLines(now);
            Value m;
            while (io_.next(m)) handlePlayerMessage(m, now);
            periodic(now);
            if (!out_.flush()) break;
            if (!alive && io_.closed()) {
                finish();
                return 0;
            }
        }
        finish();
        return 0;
    }

private:
    enum class Proto { None, Connecting, WaitTls, WaitHello, Ready };
    enum class SettleReason { None, Join, NewVideo, Reconnect };

    // ------------------------------------------------------------ player messages

    void handlePlayerMessage(const Value& m, long long now) {
        const std::string type = m.getString("type");
        if (type == "hello") {
            apiMinor_ = static_cast<int>(m.getNumber("apiMinor", 0));
            if (const Value* g = m.get("granted"); g && g->type == Value::Type::Array) {
                for (const auto& e : g->array) {
                    if (e.type != Value::Type::String) continue;
                    if (e.str == "network") grantedNetwork_ = true;
                    if (e.str == "control") grantedControl_ = true;
                    if (e.str == "playback") grantedPlayback_ = true;
                    if (e.str == "ui") grantedUi_ = true;
                }
            }
            if (const Value* s = m.get("settings")) {
                readSettings(*s);
                rememberPlayerSettings(*s);
            }
            helloDone_ = true;
            sendSettingsList();
            if (!grantedNetwork_ || !grantedControl_ || !grantedPlayback_) {
                lastError_ = "Watch Together needs the network, control and playback permissions.";
                lastErrorLevel_ = "error";
            }
            updateStatus(now);
        } else if (type == "settings") {
            if (const Value* s = m.get("settings")) {
                // A field counts as a user change only when the player's value
                // changed against the last one it told us AND differs from the
                // value in use. An answer to our own settings.set echoes ALL text
                // settings (plugin_host.cpp sendSettings), so without this an
                // echo of a value we just chose — or one not saved yet — looks
                // like a user change and leaves the room (design 3).
                std::string v;
                bool changed = false;
                auto field = [&](const char* key, std::string& inUse, std::string& lastPlayer) {
                    if (!settingText(*s, key, v)) return;
                    if (v != lastPlayer && v != inUse) {
                        inUse = v;
                        changed = true;
                    }
                    lastPlayer = v;
                };
                field("room", setRoom_, lastPlayerRoom_);
                field("name", setName_, lastPlayerName_);
                field("server", setServer_, lastPlayerServer_);
                field("password", setPassword_, lastPlayerPassword_);
                if (changed && joined_) {
                    out_.log("settings changed while joined: leaving");
                    doLeave(now);
                }
            }
        } else if (type == "action") {
            const std::string a = m.getString("action");
            if (a == "join") doJoin(now);
            else if (a == "leave") doLeave(now);
            else if (a == "newroom") doNewRoom(now);
        } else if (type == "screens") {
            selectedScreen_ = -1;
            if (const Value* arr = m.get("screens"); arr && arr->type == Value::Type::Array) {
                for (const auto& s : arr->array) {
                    const int i = static_cast<int>(s.getNumber("screen", -1));
                    const Value* sel = s.get("selected");
                    if (sel && sel->type == Value::Type::Bool && sel->boolean) selectedScreen_ = i;
                    if (i >= 0 && i < 8 && static_cast<size_t>(i) >= screens_.size()) screens_.resize(i + 1);
                }
            }
        } else if (type == "shutdown") {
            exiting_ = true;  // (switched off, updated, the player closes: it waits for us)
        } else if (type == "app.state") {
            const Value* w = m.get("worn");
            if (w && w->type == Value::Type::Bool) appWorn_ = w->boolean;
            const Value* e = m.get("exiting");
            if (e && e->type == Value::Type::Bool && e->boolean) exiting_ = true;
        } else if (type == "media.open") {
            onMediaOpen(m, now);
        } else if (type == "media.state") {
            onMediaState(m, now);
        } else if (type == "media.close") {
            onMediaClose(m, now);
        } else if (type == "result") {
            const Value* ok = m.get("ok");
            if (ok && ok->type == Value::Type::Bool && !ok->boolean) {
                // A command the player refused: forget it and decide again.
                commandFailed(m_, now);
            }
        }
    }

    void readSettings(const Value& s) {
        if (s.type != Value::Type::Object) return;
        if (const Value* v = s.get("room"); v && v->type == Value::Type::String) setRoom_ = v->str;
        if (const Value* v = s.get("name"); v && v->type == Value::Type::String) setName_ = v->str;
        if (const Value* v = s.get("server"); v && v->type == Value::Type::String) setServer_ = v->str;
        if (const Value* v = s.get("password"); v && v->type == Value::Type::String) setPassword_ = v->str;
    }

    static bool settingText(const Value& s, const char* key, std::string& out) {
        if (s.type != Value::Type::Object) return false;
        const Value* v = s.get(key);
        if (!v || v->type != Value::Type::String) return false;
        out = v->str;
        return true;
    }

    // Remembers the values the player last told us (see the settings handler).
    void rememberPlayerSettings(const Value& s) {
        std::string v;
        if (settingText(s, "room", v)) lastPlayerRoom_ = v;
        if (settingText(s, "name", v)) lastPlayerName_ = v;
        if (settingText(s, "server", v)) lastPlayerServer_ = v;
        if (settingText(s, "password", v)) lastPlayerPassword_ = v;
    }

    static bool shareable(const ScreenState& s, int apiMinor) {
        if (s.isPrivate || s.vault) return false;
        if (s.source == "http") return false;  // a web page, not a video file (design 3)
        if (apiMinor >= 1 && !s.content.empty()) return s.content == "video";
        if (extensionIsAudioOrPicture(s.fileName)) return false;
        return s.duration >= 30.0;
    }

    void onMediaOpen(const Value& m, long long now) {
        const int screen = static_cast<int>(m.getNumber("screen", -1));
        if (screen < 0 || screen >= 8) return;
        if (screens_.size() <= static_cast<size_t>(screen)) screens_.resize(screen + 1);
        ScreenState& s = screens_[screen];
        const std::string media = m.getString("media");
        if (media.empty()) return;
        const bool wasOpen = s.open && s.media == media;
        s.media = media;
        s.open = true;
        const Value* priv = m.get("private");
        s.isPrivate = priv && priv->type == Value::Type::Bool && priv->boolean;
        const Value* vault = m.get("vault");
        s.vault = vault && vault->type == Value::Type::Bool && vault->boolean;
        s.content = m.getString("content");
        s.fileName = m.getString("fileName");
        s.source = m.getString("source");
        s.duration = m.getNumber("duration", 0);
        if (!std::isfinite(s.duration) || s.duration < 0 || s.duration > 1e6) s.duration = 0;
        s.shareable = shareable(s, apiMinor_);
        s.playing = false;
        s.position = 0;
        s.clock = now;
        s.receivedAt = now;
        s.ended = false;
        s.seeking = false;
        s.buffering = false;
        s.scrubbing = false;
        if (wasOpen) {
            // A re-announce (vault grant): not a new video. If the followed video
            // became private or vault (or the reverse), follow it anew: nothing
            // about a non-shareable item is ever sent (privacy, design 8).
            if (screen == followScreen_ && media == followMedia_ && s.shareable != followShareable_) {
                startFollowing(screen, media, now);
            }
            return;  // a re-announce (vault grant): not a new video
        }

        if (!joined_) return;
        // Which video do we follow? (design 4)
        if (reopenScreen_ == screen) {
            // The followed screen moved to the next video: the host sends
            // media.close "replaced" immediately before every new media.open on
            // the same screen (plugin_host.cpp update()), so the branch below
            // never sees it. Follow the new video whatever is selected now.
            reopenScreen_ = -1;
            if (s.shareable) {
                startFollowing(screen, media, now);
                return;
            }
        }
        if (followScreen_ == screen && followMedia_ != media) {
            startFollowing(screen, media, now);  // our followed screen opened a new video
        } else if (followScreen_ < 0 && s.shareable && (screen == selectedScreen_ || noShareableOpen(screen))) {
            startFollowing(screen, media, now);  // the next video opened (selected screen first)
        } else if (!s.shareable && (screen == selectedScreen_ || followScreen_ < 0)) {
            pushNotice("This is not a video: nothing is shared", false);
        }
    }

    // No other screen has a shareable video open. The screen that just opened is
    // excluded: it counts itself otherwise and a video on a not-yet-selected
    // screen would never be followed (the host sends `screens` after media.open).
    bool noShareableOpen(int exceptScreen) const {
        for (size_t i = 0; i < screens_.size(); ++i) {
            if (static_cast<int>(i) == exceptScreen) continue;
            if (screens_[i].open && screens_[i].shareable) return false;
        }
        return true;
    }

    void onMediaState(const Value& m, long long now) {
        const int screen = static_cast<int>(m.getNumber("screen", -1));
        if (screen < 0 || screen >= static_cast<int>(screens_.size())) return;
        ScreenState& s = screens_[screen];
        if (!s.open || s.media != m.getString("media")) return;
        const Value* p = m.get("playing");
        if (p && p->type == Value::Type::Bool) s.playing = p->boolean;
        const Value* b = m.get("buffering");
        if (b && b->type == Value::Type::Bool) s.buffering = b->boolean;
        const Value* sc = m.get("scrubbing");
        if (sc && sc->type == Value::Type::Bool) s.scrubbing = sc->boolean;
        const Value* sk = m.get("seeking");
        if (sk && sk->type == Value::Type::Bool) s.seeking = sk->boolean;
        const Value* en = m.get("ended");
        if (en && en->type == Value::Type::Bool) s.ended = en->boolean;
        const double pos = m.getNumber("position", s.position);
        if (std::isfinite(pos) && pos >= 0 && pos <= 1e6) s.position = pos;
        const double rate = m.getNumber("rate", 1.0);
        if (std::isfinite(rate) && rate > 0 && rate <= 4) s.rate = rate;
        s.clock = static_cast<long long>(m.getNumber("clock", static_cast<double>(now)));
        s.receivedAt = now;
        if (screen != followScreen_ || s.media != followMedia_) return;
        onFollowedState(s, now);
    }

    void onMediaClose(const Value& m, long long now) {
        const int screen = static_cast<int>(m.getNumber("screen", -1));
        if (screen < 0 || screen >= static_cast<int>(screens_.size())) return;
        ScreenState& s = screens_[screen];
        if (!s.open || s.media != m.getString("media")) return;
        s.open = false;
        s.media.clear();
        s.playing = false;
        if (screen != followScreen_) return;
        // The host sends close "replaced" immediately before the next
        // media.open on this screen (a new video replaces the old one):
        // remember the screen so that open is followed (design 4). "eof" and
        // "stop" mean the screen went to something that is not a video.
        if (m.getString("reason") == "replaced") reopenScreen_ = screen;
        // The followed video closed (design 7): Idle, echo, ready false. A closed
        // player is not stalled and has no command pending: clear the tracking so
        // a stale stall cannot report the closed player's position 0 (which would
        // yank the room to 0).
        rememberPreviousFollow();
        followScreen_ = -1;
        followMedia_.clear();
        followShareable_ = false;
        m_.stalledSince = 0;
        m_.seekLoading = false;
        m_.cmdKind = 0;
        m_.blockUntilSeen = false;
        if (m_.phase == Phase::Wait) applyAction(leaveWait(m_, now), now);
        m_.phase = Phase::Idle;
        m_.haveLast = false;
        updateReady(now);
    }

    // The player's position moved to now (design 1.4: at most 0.3 s ahead).
    double playerPosNow(const ScreenState& s, long long now) const {
        double p = s.position;
        if (s.playing && !s.buffering) {
            double ahead = static_cast<double>(now - s.clock) / 1000.0 * s.rate;
            if (ahead < 0) ahead = 0;
            if (ahead > 0.3) ahead = 0.3;
            p += ahead;
        }
        if (p < 0) p = 0;
        if (p > 1e6) p = 1e6;
        return p;
    }

    double playerPosNow(int screen, long long now) const {
        if (screen < 0 || screen >= static_cast<int>(screens_.size())) return 0;
        return playerPosNow(screens_[screen], now);
    }

    // ------------------------------------------------------------ followed video

    void rememberPreviousFollow() {
        if (followScreen_ >= 0 && !followMedia_.empty()) {
            prevFileName_ = followFileName_;
            havePrevFollow_ = true;
            prevFollowOpenedAt_ = followOpenedAt_;
        }
    }

    void startFollowing(int screen, const std::string& media, long long now) {
        rememberPreviousFollow();
        ScreenState& s = screens_[screen];
        followScreen_ = screen;
        followMedia_ = media;
        followShareable_ = s.shareable;
        followDuration_ = s.duration;
        followFileName_ = s.fileName;
        followOpenedAt_ = now;
        m_.haveLast = false;
        m_.wasScrubbing = false;
        m_.stalledSince = 0;
        m_.seekLoading = false;
        m_.cmdKind = 0;
        m_.blockUntilSeen = false;
        lastPosMoveAt_ = now;
        lastSamplePos_ = s.position;
        if (joined_ && proto_ == Proto::Ready) {
            m_.phase = Phase::Settle;
            m_.settleUntil = now + 2000;
            m_.waitingList = false;
            m_.pauseSeekDone = false;
            m_.catchUpSeeks = 0;
            m_.aheadSamples = m_.farSamples = 0;
            settleReason_ = SettleReason::NewVideo;
            if (followShareable_) {
                sendSetFile(followDuration_);
                m_.fileSet = true;
            }
            updateReady(now);
        }
    }

    // One media.state of the followed video: stall tracking, user actions, ended.
    void onFollowedState(ScreenState& s, long long now) {
        // Nothing about a non-shareable item is sent (privacy, design 8): no stall
        // tracking, no user actions, no ended. The room echo keeps us from
        // anchoring the room at a stale position.
        if (!followShareable_) return;
        // Stall tracking (design 7). apiMinor 1 says buffering; apiMinor 0 cannot,
        // so: playing with an unchanged position for 0.5 s (not right after our own
        // seek: that is the seek loading).
        const bool moved = std::fabs(s.position - lastSamplePos_) >= 0.05;
        if (moved) lastPosMoveAt_ = now;
        lastSamplePos_ = s.position;
        bool stalled = false;
        if (apiMinor_ >= 1) {
            stalled = s.buffering;
        } else if (s.playing && !s.scrubbing && !m_.seekLoading) {
            stalled = now - lastPosMoveAt_ >= 500 && now - s.receivedAt < 1000;
        }
        if (stalled && m_.stalledSince == 0) m_.stalledSince = now;
        if (!stalled) m_.stalledSince = 0;

        // Ended (design 7): apiMinor 1 says it; on apiMinor 0 a pause within 2 s of
        // the end looks like the end. A jump to the start with play, after the end
        // or in the last 3 s, is a loop: not a user action either.
        const bool endedNow = apiMinor_ >= 1 ? s.ended
                                             : (!s.playing && s.duration > 0 && s.duration - s.position <= 2.0);
        const bool loopNow = s.playing && m_.haveLast && s.position <= 3.0 && m_.lastPos > 3.0 &&
                             (m_.phase == Phase::Ended || (followDuration_ > 0 && followDuration_ - m_.lastPos <= 3.0));

        PlayerSample sample;
        sample.position = s.position;
        sample.playing = s.playing;
        sample.seeking = s.seeking;
        sample.scrubbing = s.scrubbing;
        sample.clock = s.clock;
        const UserAction ua = detectUserAction(m_, sample, now, apiMinor_ >= 1, endedNow || loopNow);

        if (endedNow && followShareable_ && m_.phase != Phase::Ended && m_.phase != Phase::Hold &&
            m_.phase != Phase::Away && m_.phase != Phase::Idle && m_.phase != Phase::Settle) {
            m_.phase = Phase::Ended;
            m_.endedAt = now;
            out_.log("ended");
        }
        if (loopNow && m_.phase == Phase::Ended) {
            m_.phase = Phase::CatchUp;  // our own repeat: catch up to the room
            m_.catchUpSeeks = 0;
        }
        if (ua != UserAction::None && joined_ && proto_ == Proto::Ready) applyUserAction(ua, s, now);
    }

    void applyUserAction(UserAction ua, const ScreenState& s, long long now) {
        if (!followShareable_) return;  // privacy: nothing about a non-shareable item
        if (m_.phase == Phase::Hold) return;  // in Hold our actions stay local (design 4)
        const double pos = playerPosNow(s, now);
        if (ua == UserAction::Play || ua == UserAction::Pause) {
            const bool paused = ua == UserAction::Pause;
            if (m_.phase == Phase::Wait && !paused) {
                // In Wait the picture is paused, so the button means play: it only
                // ends the wait and sends nothing (design 6).
                m_.phase = Phase::Synced;
                m_.lastCorrectionAt = now;
                return;
            }
            // Our copy of the room changes at once, or row 5 would undo it. The
            // echo must be computed BEFORE the copy is overwritten: outside
            // Synced/Wait we send the room's own position moved forward, not our
            // own (a catching-up side reports our position and pulls the room
            // back to it). Outside Synced/Wait the copy keeps the echo too.
            const bool inStep = m_.phase == Phase::Synced || m_.phase == Phase::Wait;
            const double echo = roomPosNow(m_, now);
            m_.roomKnown = true;
            m_.roomPos = inStep ? pos : echo;
            m_.roomAt = now;
            m_.roomPaused = paused;
            m_.roomSetByMe = true;
            sendUserState(inStep ? pos : echo, paused, false, now);
            out_.log(paused ? "user pause" : "user play");
        } else if (ua == UserAction::Seek) {
            // We skipped: Synced, report our target (also while loading), no
            // correction for 1 s. The others come to us.
            m_.phase = Phase::Synced;
            m_.ownSkipUntil = now + 1000;
            m_.lastCorrectionAt = now;
            m_.roomKnown = true;
            m_.roomPos = s.position;
            m_.roomAt = now;
            m_.roomSetByMe = true;
            sendUserState(s.position, m_.roomPaused, true, now);
            out_.log("user seek");
        }
    }

    // ------------------------------------------------------------ join / leave

    void doNewRoom(long long now) {
        const std::string room = newRoomName();
        // A new room name while joined leaves first (design 3: changing the room
        // while joined leaves). Setting setRoom_ before the player's answer would
        // otherwise make the answer show no change, and we would stay in the old
        // room while the notice names the new one.
        if (joined_) doLeave(now);
        setRoom_ = room;
        out_.setSetting("room", room);
        pushNotice("Room name: " + room, false);
        updateStatus(now);
    }

    // Typed text made only of list words is tidied (lower case, spaces become -).
    std::string tidyRoom(const std::string& typed) const {
        std::string room = typed;
        for (char& c : room) {
            if (c == ' ') c = '-';
            c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        }
        if (allListWords(room)) return room;
        return typed;  // used as typed
    }

    void doJoin(long long now) {
        if (joined_) return;
        if (!grantedNetwork_ || !grantedControl_ || !grantedPlayback_) {
            lastError_ = "Watch Together needs the network, control and playback permissions.";
            lastErrorLevel_ = "error";
            updateStatus(now);
            return;
        }
        lastError_.clear();
        std::string room = setRoom_;
        if (room.empty()) {
            room = newRoomName();
            setRoom_ = room;
            out_.setSetting("room", room);
            pushNotice("Room name: " + room, false);
        } else {
            room = tidyRoom(room);
            if (room != setRoom_) {
                setRoom_ = room;
                out_.setSetting("room", room);
            }
        }
        if (room.size() < 12) pushNotice("This room name is easy to guess", false);
        if (!room.empty() && room[0] == '+') {
            pushNotice("Only the room leader may be able to play and pause here.", false);
        }
        std::string name = setName_;
        if (name.empty()) {
            char b[32];
            std::snprintf(b, sizeof(b), "Guest-%d", 100 + std::rand() % 900);
            name = b;
            setName_ = name;
            out_.setSetting("name", name);
        }
        std::string host, port;
        if (!net::splitHostPort(setServer_, host, port)) {
            lastError_ = "This server address is not valid.";
            lastErrorLevel_ = "error";
            updateStatus(now);
            return;
        }
        // On Join: the selected screen's video (design 4).
        followScreen_ = -1;
        reopenScreen_ = -1;
        followMedia_.clear();
        followShareable_ = false;
        havePrevFollow_ = false;
        firstVideoSinceJoin_ = true;
        versionMedia_.clear();
        versions_.clear();
        seenUsers_.clear();
        if (selectedScreen_ >= 0 && selectedScreen_ < static_cast<int>(screens_.size())) {
            ScreenState& s = screens_[selectedScreen_];
            if (s.open && s.shareable) {
                startFollowing(selectedScreen_, s.media, now);
            } else if (s.open) {
                pushNotice("This is not a video: nothing is shared", false);
            }
        }
        joined_ = true;
        sessionEstablished_ = false;
        home_ = net::hostLooksHome(host) && !strict_;  // the test hook only tightens
        homePlain_ = homeUnverified_ = false;
        users_.clear();
        ourName_.clear();
        ourRoom_ = room;
        counters_.reset();
        ping_.reset();
        m_ = Memory{};
        m_.phase = Phase::Idle;
        proto_ = Proto::Connecting;
        conn_.start(host, port, home_, strict_, now);
        backoffIndex_ = 0;
        reconnectAt_ = 0;
        reconnectNoticeDone_ = false;
        sendSettingsList();
        out_.log("join");
        updateStatus(now);
        updateReady(now);
    }

    void doLeave(long long now) {
        if (!joined_ && proto_ == Proto::None) return;
        if (m_.phase == Phase::Wait) applyAction(leaveWait(m_, now), now);
        joined_ = false;
        sessionEstablished_ = false;
        proto_ = Proto::None;
        conn_.close();
        counters_.reset();
        ping_.reset();
        users_.clear();
        ourName_.clear();
        m_ = Memory{};
        followScreen_ = -1;
        reopenScreen_ = -1;
        followMedia_.clear();
        followShareable_ = false;
        holdUser_.clear();
        reconnectAt_ = 0;
        sendSettingsList();
        out_.log("leave");
        updateStatus(now);
        updateReady(now);
    }

    // ------------------------------------------------------------ settings list

    // The rows, in a fixed order; row 0 swaps between Join and Leave. An open
    // keyboard writes back by row number, so rows and order never change.
    void sendSettingsList() {
        if (!grantedUi_) return;
        std::string s = "{\"type\":\"ui.settings\",\"settings\":[";
        s += "{\"key\":\"" + std::string(joined_ ? "leave" : "join") + "\",\"type\":\"action\",\"label\":\"" +
             (joined_ ? "Leave room" : "Join room") + "\"},";
        s += "{\"key\":\"room\",\"type\":\"text\",\"label\":\"Room (tell your friends)\"},";
        s += "{\"key\":\"newroom\",\"type\":\"action\",\"label\":\"Make a new room name\"},";
        s += "{\"key\":\"name\",\"type\":\"text\",\"label\":\"Your name (up to 16 letters)\"},";
        s += "{\"key\":\"server\",\"type\":\"text\",\"label\":\"Server (the same for all friends)\",\"default\":\"syncplay.pl:8999\"},";
        s += "{\"key\":\"password\",\"type\":\"text\",\"label\":\"Server password (own server only)\"}";
        s += "]}";
        out_.line(s);
    }

    // ------------------------------------------------------------ server lines

    void readServerLines(long long now) {
        for (int i = 0; i < net::kMaxLinesPerTurn; ++i) {
            std::string line;
            const int r = conn_.nextLine(line, now);
            if (r == 0) return;
            if (r < 0) {
                onConnectionLost(now);
                return;
            }
            Value root;
            if (!pvrjson::parse(line, root) || root.type != Value::Type::Object) {
                // Bad JSON from the server: drop the connection (untrusted input).
                conn_.fail("bad json");
                onConnectionLost(now);
                return;
            }
            handleServerMessage(root, now);
            if (conn_.state() == net::Conn::State::Failed || conn_.state() == net::Conn::State::Idle) return;
        }
    }

    void handleServerMessage(const Value& root, long long now) {
        // TLS answer (before Hello)
        if (proto_ == Proto::WaitTls) {
            const int tls = sp::parseTls(root);
            if (tls == 1) {
                if (conn_.bufferedInput() > 0) {
                    // Bytes behind the "true" line were not protected: close.
                    conn_.fail("bytes behind startTLS");
                    onConnectionLost(now);
                    return;
                }
                if (!conn_.startTls()) {
                    conn_.fail("tls");
                    onConnectionLost(now);
                    return;
                }
                conn_.setStageDeadline(now);
                proto_ = Proto::Connecting;  // handshake running; Hello after it
                return;
            }
            if (tls == 0) {
                if (!home_) {
                    failJoin("This server has no encryption. Not connected.", now);
                    return;
                }
                homePlain_ = true;
                conn_.usePlain();
                pushNotice("Not encrypted (home network)", false);
                sendHello(now);
                return;
            }
            std::string message;
            if (sp::parseError(root, message)) {
                std::string lower = message;
                for (char& c : lower) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
                if (lower.find("starttls") != std::string::npos) {
                    // An old server without TLS (design 2).
                    if (!home_) {
                        failJoin("This server has no encryption. Not connected.", now);
                        return;
                    }
                    homePlain_ = true;
                    conn_.usePlain();
                    pushNotice("Not encrypted (home network)", false);
                    sendHello(now);
                    return;
                }
                failJoin("The server says: " + sp::cleanText(message, 80), now);
                return;
            }
            return;  // anything else before the TLS answer: ignore
        }

        if (proto_ == Proto::WaitHello || proto_ == Proto::Ready) {
            sp::HelloReply hello;
            if (sp::parseHelloReply(root, hello)) {
                onHelloReply(hello, now);
                return;
            }
        }
        if (proto_ != Proto::Ready) {
            // Before the Hello reply only Errors matter.
            std::string message;
            if (sp::parseError(root, message) && proto_ == Proto::WaitHello) {
                failJoin("The server says: " + sp::cleanText(message, 80), now);
            }
            return;
        }

        sp::StateMsg st;
        if (sp::parseState(root, st)) {
            onServerState(st, now);
            return;
        }
        std::vector<sp::ListUser> list;
        if (sp::parseList(root, ourRoom_, list, net::kMaxUsers)) {
            onList(list, now);
            return;
        }
        sp::UserEvent ev;
        if (sp::parseSetUser(root, ourRoom_, ev)) {
            onUserEvent(ev, now);
            return;
        }
        std::string message;
        if (sp::parseError(root, message)) {
            // After Hello: reconnect (design 1.3).
            out_.log("server error after hello");
            conn_.fail("server error");
            onConnectionLost(now);
            return;
        }
        // Chat, Set ready, playlist..., features: ignored (design 1.3).
    }

    void sendHello(long long now) {
        // The server's limits count characters: cut on a codepoint boundary, or
        // a name with ü/é and the like can be split and refused as not UTF-8.
        const std::string name = sp::utf8Cut(setName_, 16);
        const std::string room = sp::utf8Cut(ourRoom_, 35);
        const std::string md5 = setPassword_.empty() ? "" : net::md5Hex(setPassword_);
        conn_.sendLine(sp::hello(name, room, md5));
        proto_ = Proto::WaitHello;
        helloSentAt_ = now;
    }

    void onHelloReply(const sp::HelloReply& hello, long long now) {
        // Cut on a codepoint boundary: a malicious Hello must not store huge
        // names (design 1.5). Real servers cut to 16 / 35 characters anyway.
        ourName_ = sp::utf8Cut(hello.username, 64);
        ourRoom_ = sp::utf8Cut(hello.room, 64);
        proto_ = Proto::Ready;
        sessionEstablished_ = true;
        connectedSince_ = now;
        counters_.reset();
        ping_.reset();
        lastStateReceivedAt_ = now;
        lastStateSentAt_ = now;
        m_.roomKnown = false;
        m_.fileSet = false;
        m_.phase = Phase::Settle;
        m_.settleUntil = now + 2000;
        m_.waitingList = true;
        m_.haveLast = false;
        settleReason_ = (firstVideoSinceJoin_ && followShareable_) ? SettleReason::Join : SettleReason::Reconnect;
        if (reconnectNoticeDone_) pushNotice("Connected again", false);
        reconnectNoticeDone_ = true;
        // After Hello: ready false, Set file (if a video is followed), List.
        conn_.sendLine(sp::setReady(false));
        readySent_ = false;
        if (followShareable_ && followScreen_ >= 0) {
            sendSetFile(followDuration_);
            m_.fileSet = true;
        }
        conn_.sendLine(sp::listRequest());
        out_.log("hello done");
        updateStatus(now);
        updateReady(now);
    }

    void sendSetFile(double duration) {
        if (proto_ != Proto::Ready) return;
        if (duration < 0 || duration > 1e6 || !std::isfinite(duration)) duration = 0;
        conn_.sendLine(sp::setFile(duration));
    }

    void onList(const std::vector<sp::ListUser>& list, long long now) {
        std::map<std::string, UserInfo> next;
        for (const auto& u : list) {
            if (u.name == ourName_) continue;
            UserInfo info;
            auto it = users_.find(u.name);
            if (it != users_.end()) info = it->second;  // keep history (hold detection)
            info.hasFile = u.hasFile;
            info.duration = u.duration;
            if (u.hasFile && !info.hadFile) info.lastDuration = u.duration;
            info.hadFile = info.hadFile || u.hasFile;
            next[u.name] = info;
        }
        users_.swap(next);
        if (m_.waitingList) {
            // The first List after (re)connect decides lead vs follow: whoever was
            // here when we joined keeps the room; we joiners adapt to it. (At
            // settle end a friend who joined meanwhile would otherwise make us
            // both follow a fresh room that is paused at 0: nobody leads.)
            leadAtJoin_ = noOtherWithFile();
        }
        m_.waitingList = false;
        m_.roomAlone = noOtherWithFile();
        updateStatus(now);
    }

    void onUserEvent(const sp::UserEvent& ev, long long now) {
        if (ev.user.empty() || ev.user == ourName_) return;
        // A name over 64 bytes is ignored: a server sending new long names must
        // not grow the users map without bound (design 1.5).
        if (ev.user.size() > 64) return;
        // Without isolateRooms the server reports other rooms too (design 1.3):
        // ignore users who are not in our room and not known to us.
        const bool known = users_.find(ev.user) != users_.end();
        const bool otherRoom = !ev.room.empty() && ev.room != ourRoom_;
        if (otherRoom && !known) return;
        // At most 32 users (design 1.5): refuse NEW entries at the cap; known
        // users are still updated and removed.
        if (!known && users_.size() >= net::kMaxUsers) return;
        if (ev.kind == sp::UserEvent::Kind::Joined && otherRoom) {
            if (known) {  // a known user joined another room: as "left"
                pushNotice(sp::cleanText(ev.user, 16) + " left", false);
                users_.erase(ev.user);
                endHoldIfGone(ev.user, now);
                m_.roomAlone = noOtherWithFile();
                updateStatus(now);
            }
            return;
        }
        UserInfo& info = users_[ev.user];
        switch (ev.kind) {
            case sp::UserEvent::Kind::Joined:
                pushNotice(sp::cleanText(ev.user, 16) + " joined", false);
                break;
            case sp::UserEvent::Kind::Left:
            case sp::UserEvent::Kind::MovedAway:
                pushNotice(sp::cleanText(ev.user, 16) + " left", false);
                users_.erase(ev.user);
                endHoldIfGone(ev.user, now);
                break;
            case sp::UserEvent::Kind::File: {
                const double newDur = ev.duration;
                const bool changed = info.hadFile && std::fabs(newDur - info.lastDuration) > 0.5;
                if (changed) {
                    info.changedAt = now;
                    info.newDuration = newDur;
                }
                if (ev.hasFile && !info.hadFile) {
                    // Another user's first file: warn once when the length differs.
                    warnMismatch(ev.user, newDur, now);
                    // (Not one who only comes back after a lost connection.)
                    if (followShareable_ && m_.phase != Phase::Hold && seenUsers_.count(ev.user) == 0) {
                        acceptVersion(ev.user, newDur);
                    }
                }
                info.hasFile = ev.hasFile;
                info.duration = newDur;
                if (info.hadFile && changed) onOtherUserChangedFile(ev.user, newDur, now);
                info.lastDuration = newDur;
                info.hadFile = true;
                break;
            }
            case sp::UserEvent::Kind::None:
                if (ev.hasFile) {
                    info.hasFile = true;
                    info.duration = ev.duration;
                    info.lastDuration = ev.duration;
                    info.hadFile = true;
                }
                break;
        }
        m_.roomAlone = noOtherWithFile();
        updateStatus(now);
    }

    void warnMismatch(const std::string& user, double theirDuration, long long now) {
        UserInfo& info = users_[user];
        if (info.warned || !followShareable_) return;
        if (std::fabs(theirDuration - followDuration_) <= 2.5) return;
        info.warned = true;
        pushNotice(sp::cleanText(user, 16) + "'s video has another length. It may be another version.", true);
        (void)now;
    }

    // Another user opened another video (design 4): hold. In Hold their return to
    // our video ends the hold (then follow), and a further change of theirs moves
    // the length we wait for.
    void onOtherUserChangedFile(const std::string& user, double newDur, long long now) {
        if (!followShareable_ || m_.phase == Phase::Settle) return;
        if (m_.phase == Phase::Hold) {
            if (std::fabs(newDur - followDuration_) <= 0.5) {
                m_.holdReason = 0;
                holdUser_.clear();
                followRoom(now);
                out_.log("hold end: back on our video");
            } else if (std::fabs(newDur - m_.holdTheirDuration) > 0.5) {
                m_.holdTheirDuration = newDur;
                holdUser_ = user;
            }
            updateStatus(now);
            return;
        }
        if (std::fabs(newDur - followDuration_) <= 0.5) return;  // they moved to our video
        const bool wasWait = m_.phase == Phase::Wait;
        m_.phase = Phase::Hold;
        m_.holdReason = 1;
        m_.holdTheirDuration = newDur;
        holdUser_ = user;
        if (wasWait) applyAction(leaveWait(m_, now), now);  // our wait must not stay behind
        pushNotice(sp::cleanText(user, 16) + " opened another video", true);
        out_.log("hold: other video");
        updateReady(now);
        updateStatus(now);
    }

    // The user we hold for left our room: the hold is over (design 4).
    void endHoldIfGone(const std::string& user, long long now) {
        if (m_.phase == Phase::Hold && user == holdUser_) {
            m_.holdReason = 0;
            holdUser_.clear();
            followRoom(now);
            out_.log("hold end: they left");
        }
    }

    bool noOtherWithFile() const {
        for (const auto& kv : users_) {
            if (kv.second.hasFile) return false;
        }
        return true;
    }

    // ------------------------------------------------------------ State: the heart

    RoomView makeRoomView(long long now) const {
        RoomView r;
        r.known = m_.roomKnown;
        r.position = roomPosNow(m_, now);
        r.paused = m_.roomPaused;
        r.setByMe = m_.roomSetByMe;
        r.alone = m_.roomAlone;
        return r;
    }

    PlayerView makePlayerView(long long now) const {
        PlayerView p;
        p.open = followShareable_ && followScreen_ >= 0 && followScreen_ < static_cast<int>(screens_.size()) &&
                 screens_[followScreen_].open && screens_[followScreen_].media == followMedia_;
        if (p.open) {
            const ScreenState& s = screens_[followScreen_];
            p.position = playerPosNow(s, now);
            p.duration = followDuration_;
            p.playing = s.playing;
            // apiMinor 0 cannot say "seeking": our own seek still loading counts
            // as seeking while playing, or the load would look arrived (row 6
            // would send the target as if we were there) and restart (row 7).
            p.seeking = s.seeking || (apiMinor_ < 1 && m_.seekLoading && s.playing);
            p.scrubbing = s.scrubbing;
            // apiMinor 0 cannot say "ended" either: a pause within 2 s of the end
            // looks like the end (the same reading as onFollowedState).
            p.ended = apiMinor_ >= 1 ? s.ended
                                     : (!s.playing && s.duration > 0 && s.duration - s.position <= 2.0);
        }
        p.stalled = m_.stalledSince != 0;
        p.away = m_.phase == Phase::Away;
        return p;
    }

    void onServerState(const sp::StateMsg& st, long long now) {
        lastStateReceivedAt_ = now;
        if (st.hasClientLatency) {
            ping_.receive(st.clientLatency, static_cast<double>(now) / 1000.0);
            m_.roomDelay = ping_.delay();
        }
        const bool accept = counters_.onStateReceived(st.hasIgServer, st.igServer, st.hasIgClient, st.igClient);
        const bool carryPlaystate = counters_.answerCarriesPlaystate();

        RoomView room = makeRoomView(now);
        const bool wasPaused = m_.roomPaused;
        room.fresh = accept && st.hasPlaystate && st.playstate.valid;
        if (room.fresh) {
            // Accept the playstate into our copy of the room.
            m_.roomKnown = true;
            m_.roomPos = st.playstate.position;
            m_.roomAt = now;
            m_.roomPaused = st.playstate.paused;
            m_.roomSetByMe = !st.playstate.setBy.empty() && st.playstate.setBy == ourName_;
            m_.roomDelay = ping_.delay();
            room = makeRoomView(now);
            room.fresh = true;
            const bool forced = st.hasIgServer;
            // Our own forced State (setBy = us) is not news (design 1.4):
            // reacting to it would drop a fresh own skip back into CatchUp and
            // echo while it loads, instead of reporting our target.
            const bool news = forced && !m_.roomSetByMe;
            room.news = news;
            room.newsSeek = news && st.playstate.doSeek;
            room.newsPause = news && st.playstate.paused && !wasPaused;
            room.newsPlay = news && !st.playstate.paused && wasPaused;
            // First act on the news (room, phase), then write the answer.
            if (room.news) onRoomNews(m_, room);
            if (room.newsSeek || room.newsPlay) {
                if (m_.phase == Phase::Ended) {
                    m_.phase = Phase::CatchUp;  // a later skip or play goes to CatchUp
                    m_.catchUpSeeks = 0;
                } else if (room.newsSeek && (m_.phase == Phase::Synced || m_.phase == Phase::Wait ||
                                             m_.phase == Phase::CatchUp)) {
                    m_.phase = Phase::CatchUp;  // somebody else skipped: seek at once
                    m_.catchUpSeeks = 0;
                }
            }
            if (room.news && !st.playstate.setBy.empty() && st.playstate.setBy != ourName_) {
                const std::string who = sp::cleanText(st.playstate.setBy, 16);
                if (room.newsSeek) pushNotice(who + " skipped to " + hms(st.playstate.position), false);
                else if (room.newsPause) pushNotice(who + " paused", false);
                else if (room.newsPlay) pushNotice(who + " pressed play", false);
            }
        }

        // The sync decision, then the answer.
        const PlayerView player = makePlayerView(now);
        applyAction(step(m_, room, player, now), now);
        sendStateAnswer(st, carryPlaystate, room, player, now);
    }

    static std::string hms(double pos) {
        if (!std::isfinite(pos) || pos < 0) pos = 0;
        const long long t = static_cast<long long>(pos);
        char b[32];
        if (t >= 3600) std::snprintf(b, sizeof(b), "%lld:%02lld:%02lld", t / 3600, (t / 60) % 60, t % 60);
        else std::snprintf(b, sizeof(b), "%lld:%02lld", t / 60, t % 60);
        return b;
    }

    void sendStateAnswer(const sp::StateMsg& st, bool carryPlaystate, const RoomView& room, const PlayerView& player,
                         long long now) {
        if (proto_ != Proto::Ready) return;
        const Report r = report(m_, room, player, now);
        sp::OutState o;
        o.hasLatencyEcho = st.hasLatencyEcho;
        o.latencyEcho = st.latencyEcho;
        o.clientLatency = static_cast<double>(now) / 1000.0;
        o.clientRtt = ping_.lastRtt;
        o.includePlaystate = carryPlaystate && r.includePlaystate;
        o.position = r.position;
        o.paused = r.paused;
        o.doSeek = false;
        counters_.fillOutgoing(o.igServer, o.igClient);
        conn_.sendLine(sp::buildState(o));
        lastStateSentAt_ = now;
    }

    // A user action: always carries a playstate, doSeek for a seek (design 1.4).
    void sendUserState(double position, bool paused, bool doSeek, long long now) {
        if (proto_ != Proto::Ready) return;
        counters_.onUserAction();
        sp::OutState o;
        o.includePlaystate = true;
        o.position = position;
        o.paused = paused;
        o.doSeek = doSeek;
        o.clientLatency = static_cast<double>(now) / 1000.0;
        o.clientRtt = ping_.lastRtt;
        counters_.fillOutgoing(o.igServer, o.igClient);
        conn_.sendLine(sp::buildState(o));
        lastStateSentAt_ = now;
    }

    // ------------------------------------------------------------ commands

    void applyAction(const Action& a, long long now) {
        if (a.kind == Action::Kind::None) return;
        if (followScreen_ < 0 || followScreen_ >= static_cast<int>(screens_.size())) return;
        const ScreenState& s = screens_[followScreen_];
        if (!s.open || s.media != followMedia_) return;
        const char* what = a.kind == Action::Kind::Play ? "play" : a.kind == Action::Kind::Pause ? "pause" : "seek";
        char b[256];
        std::snprintf(b, sizeof(b),
                      "{\"type\":\"control\",\"id\":%d,\"screen\":%d,\"media\":%s,\"do\":\"%s\",\"position\":%.3f}",
                      ++controlId_, followScreen_, pvrjson::quote(s.media).c_str(), what,
                      a.kind == Action::Kind::Seek ? a.target : 0.0);
        out_.line(b);
        out_.log(what);
        (void)now;
    }

    // ------------------------------------------------------------ connection lost

    void onConnectionLost(long long now) {
        if (proto_ == Proto::None && conn_.state() == net::Conn::State::Idle) return;
        const bool wasReady = proto_ == Proto::Ready;
        proto_ = Proto::None;
        const std::string connErr = conn_.error();  // close() clears it; keep it for the text
        conn_.close();
        if (!joined_) {
            updateStatus(now);
            return;
        }
        if (m_.phase == Phase::Wait) applyAction(leaveWait(m_, now), now);
        m_.phase = Phase::Idle;
        m_.roomKnown = false;
        m_.fileSet = false;
        m_.cmdKind = 0;
        m_.blockUntilSeen = false;
        m_.seekLoading = false;
        m_.stalledSince = 0;
        counters_.reset();
        ping_.reset();
        if (wasReady || sessionEstablished_) {
            // Connection lost: retry with growing pauses while joined (design 7).
            static const int kBackoff[] = {1, 2, 4, 8, 16, 30};
            const int delay = kBackoff[backoffIndex_ < 6 ? backoffIndex_ : 5];
            if (backoffIndex_ < 6) ++backoffIndex_;
            reconnectAt_ = now + static_cast<long long>(delay) * 1000;
            pushNotice("Connection lost. Trying again.", false);
            out_.log("connection lost, retry in " + std::to_string(delay) + "s");
            updateStatus(now);
            updateReady(now);
        } else {
            // The join attempt itself failed: show it and leave, no retry.
            failJoinNow(now, connErr);
        }
    }

    // Maps a transport failure to the user text (design 3) and leaves.
    void failJoinNow(long long now, const std::string& connErr = "") {
        const std::string err = connErr.empty() ? conn_.error() : connErr;
        std::string text;
        if (err == "dns") text = "Server not found. Check the address.";
        else if (err == "tls" && !home_) text = "Cannot check that the server is real (certificate). Not connected.";
        else text = "The server does not answer. Check address and internet.";
        failJoin(text, now);
    }

    void failJoin(const std::string& text, long long now) {
        lastError_ = text;
        lastErrorLevel_ = "error";
        const bool wasJoined = joined_;
        joined_ = false;
        sessionEstablished_ = false;
        proto_ = Proto::None;
        conn_.close();
        counters_.reset();
        ping_.reset();
        users_.clear();
        m_ = Memory{};
        followScreen_ = -1;
        reopenScreen_ = -1;
        followMedia_.clear();
        followShareable_ = false;
        reconnectAt_ = 0;
        if (wasJoined) sendSettingsList();
        out_.log("join failed");
        updateStatus(now);
        updateReady(now);
    }

    // ------------------------------------------------------------ periodic work

    void periodic(long long now) {
        // A command the player never answered: forget it here too (design 6:
        // "deadline passed: forget the command and decide again"), not only on
        // the next media.state — a pending command would otherwise swallow the
        // user's next action. The late answer re-baselines (haveLast=false); it
        // is ambiguous, so it is not read as an action.
        if (m_.cmdKind != 0 && now > m_.cmdDeadline) {
            commandFailed(m_, now);
            m_.haveLast = false;
        }
        // TLS handshake finished?
        if (proto_ == Proto::Connecting && conn_.state() == net::Conn::State::Open) {
            if (conn_.tlsActive() && !conn_.certVerified()) {
                if (!home_) {
                    failJoin("Cannot check that the server is real (certificate). Not connected.", now);
                    return;
                }
                homeUnverified_ = true;
                pushNotice("Server not verified (home network)", false);
            }
            sendHello(now);
            updateStatus(now);
        }
        if (proto_ == Proto::Connecting && conn_.state() == net::Conn::State::WaitTlsAnswer) {
            proto_ = Proto::WaitTls;
        }
        // A failed connection is noticed at once, also when Ready: fail("closed")
        // empties the input buffer, so nextLine returns 0 and the loss would
        // otherwise only show at the 12.5 s State timeout.
        if (conn_.state() == net::Conn::State::Failed &&
            (proto_ == Proto::Connecting || proto_ == Proto::WaitTls || proto_ == Proto::WaitHello ||
             proto_ == Proto::Ready)) {
            onConnectionLost(now);
        }
        // Hello reply timeout: 10 s (design 1.5).
        if (proto_ == Proto::WaitHello && now - helloSentAt_ > 10000) {
            conn_.fail("timeout");
            onConnectionLost(now);
        }
        // Reconnect backoff.
        if (joined_ && proto_ == Proto::None && reconnectAt_ != 0 && now >= reconnectAt_) {
            reconnectAt_ = 0;
            std::string host, port;
            if (net::splitHostPort(setServer_, host, port)) {
                proto_ = Proto::Connecting;
                home_ = net::hostLooksHome(host) && !strict_;
                homePlain_ = homeUnverified_ = false;
                conn_.start(host, port, home_, strict_, now);
                out_.log("reconnecting");
            }
        }
        // Reset the backoff after 30 s connected.
        if (proto_ == Proto::Ready && connectedSince_ != 0 && now - connectedSince_ > 30000 && backoffIndex_ != 0) {
            backoffIndex_ = 0;
        }
        // 12.5 s without a State: reconnect (the server would drop us anyway).
        if (proto_ == Proto::Ready && now - lastStateReceivedAt_ > 12500) {
            out_.log("no state for 12.5s");
            conn_.fail("timeout");
            onConnectionLost(now);
        }
        // Our own wait ends when it is over, not with the server's next State (one a second): it lasted up to
        // a second too long, and we were behind then.
        if (proto_ == Proto::Ready && m_.phase == Phase::Wait) {
            applyAction(step(m_, makeRoomView(now), makePlayerView(now), now), now);
        }
        // Heartbeat: never go quiet for long (the server drops silent clients).
        if (proto_ == Proto::Ready && now - lastStateSentAt_ > 4000) {
            const RoomView room = makeRoomView(now);
            const PlayerView player = makePlayerView(now);
            const sp::StateMsg empty;
            sendStateAnswer(empty, true, room, player, now);
        }
        // Settle end: the lead/follow decision (design 4).
        if (joined_ && proto_ == Proto::Ready && m_.phase == Phase::Settle && now >= m_.settleUntil &&
            !m_.waitingList) {
            endSettle(now);
        }
        // Away (design 7).
        updateAway(now);
        // A stall longer than 10 s: CatchUp, the others go on (design 7).
        if (m_.stalledSince != 0 && now - m_.stalledSince >= 10000 && m_.phase == Phase::Synced) {
            m_.phase = Phase::CatchUp;
            m_.catchUpSeeks = 0;
        }
        // Notices: the player drops notices closer than 3 s; keep one waiting.
        if (!noticeQ_.empty() && now - lastNoticeAt_ >= 3100) {
            out_.notice(noticeQ_.front().text);
            noticeQ_.pop_front();
            lastNoticeAt_ = now;
        }
        if (exiting_) {
            finish();
            _exit(0);
        }
        updateStatus(now);
        updateReady(now);
    }

    // Another version of our video (design 5): a length somebody had when we joined them, or when they
    // came with their first video. After a reconnect it is not taken for another video; a length
    // somebody changed to later is one.
    void acceptVersion(const std::string& user, double duration) {
        if (versionMedia_ != followMedia_) versions_.clear();
        versionMedia_ = followMedia_;
        if (versions_.size() < 64) versions_.push_back(duration);
        if (seenUsers_.size() < 256) seenUsers_.insert(user);
    }

    void acceptVersions() {
        for (const auto& kv : users_) {
            if (kv.second.hasFile) acceptVersion(kv.first, kv.second.duration);
        }
    }

    bool otherVersion(double duration) const {
        if (versionMedia_.empty() || versionMedia_ != followMedia_) return false;
        for (double d : versions_) {
            if (std::fabs(d - duration) <= 0.5) return true;
        }
        return false;
    }

    void endSettle(long long now) {
        const SettleReason reason = settleReason_;
        settleReason_ = SettleReason::None;
        if (!followShareable_ || followScreen_ < 0) {
            m_.phase = Phase::Idle;
            updateReady(now);
            return;
        }
        const bool othersHaveFiles = !noOtherWithFile();
        if (reason == SettleReason::Join || reason == SettleReason::Reconnect) {
            if (reason == SettleReason::Reconnect && othersHaveFiles) {
                // After a reconnect, follow only a room that has our video
                // (design 5: within 2.5 s is the same video). With everyone else
                // on another video, following the fresh room would seek us to its
                // start (0:00 after a server restart) and leading would yank
                // them: hold instead, for whoever is there (design 4).
                bool anySame = false;
                for (const auto& kv : users_) {
                    if (kv.second.hasFile && (std::fabs(kv.second.duration - followDuration_) <= 2.5 ||
                                              otherVersion(kv.second.duration))) {
                        anySame = true;
                        break;
                    }
                }
                if (!anySame) {
                    // Prefer the one we held for, else the first user with a
                    // file; othersHaveFiles guarantees one exists.
                    auto it = users_.find(holdUser_);
                    if (holdUser_.empty() || it == users_.end() || !it->second.hasFile) {
                        it = users_.end();
                        for (auto kv = users_.begin(); kv != users_.end(); ++kv) {
                            if (kv->second.hasFile) {
                                it = kv;
                                break;
                            }
                        }
                    }
                    if (it != users_.end()) {
                        m_.phase = Phase::Hold;
                        m_.holdReason = 1;
                        m_.holdTheirDuration = it->second.duration;
                        holdUser_ = it->first;
                        firstVideoSinceJoin_ = false;
                        updateStatus(now);
                        updateReady(now);
                        return;
                    }
                }
            }
            if (reason == SettleReason::Reconnect && m_.holdReason == 1) {
                // We were holding when the connection dropped (design 4). The
                // rule above did not fire: nobody has a file, or somebody is on
                // our video again — the hold is over.
                m_.holdReason = 0;
                holdUser_.clear();
            }
            // Lead only if nobody had a file when our List arrived (design 4/7).
            if (reason == SettleReason::Join) acceptVersions();
            if (!leadAtJoin_) {
                followRoom(now);
                for (auto& kv : users_) {
                    if (kv.second.hasFile) warnMismatch(kv.first, kv.second.duration, now);
                }
            } else {
                leadActive(now);
            }
            firstVideoSinceJoin_ = false;
            updateStatus(now);
            return;
        }
        // A new video opened while connected (design 4, cases 1-4).
        if (m_.holdReason == 1) {
            // We were holding. Judge by the user we hold for AS THEY ARE NOW:
            // their changes and their leaving while our video was closed or in
            // the settle are only handled in phase Hold, so holdTheirDuration
            // alone can be stale.
            auto it = users_.find(holdUser_);
            if (it == users_.end() || !it->second.hasFile) {
                // They are gone or closed their video: the hold is over; decide
                // like any new video below.
                m_.holdReason = 0;
                holdUser_.clear();
            } else if (std::fabs(it->second.duration - followDuration_) <= 2.5) {
                // Our new video has their length: they returned to ours, or we
                // opened theirs. Follow.
                m_.holdReason = 0;
                holdUser_.clear();
                followRoom(now);
                firstVideoSinceJoin_ = false;
                updateStatus(now);
                return;
            } else {
                // Still another video: keep holding, for their current one.
                m_.phase = Phase::Hold;
                m_.holdTheirDuration = it->second.duration;
                firstVideoSinceJoin_ = false;
                updateStatus(now);
                return;
            }
        }
        if (firstVideoSinceJoin_) {
            acceptVersions();
            if (othersHaveFiles) followRoom(now);
            else leadActive(now);
        } else if (havePrevFollow_ && !followFileName_.empty() && followFileName_ == prevFileName_) {
            followRoom(now);  // the same file as before
        } else if (anotherUserChangedToThisLength()) {
            followRoom(now);  // they moved first
        } else if (othersHaveFiles) {
            leadPaused(now);
        } else {
            leadActive(now);  // alone: lead, but do not pause our own video
        }
        firstVideoSinceJoin_ = false;
        updateStatus(now);
        updateReady(now);
    }

    // Design 4 case 3: since our previous video started, another user changed to
    // one of this length -> follow: they moved first. "They moved first" means
    // their change reached us BEFORE we opened this video: when both devices
    // auto-advance to the next episode together, each would otherwise see the
    // other's change and both would follow (nobody leads, and the room still
    // holds the old episode's end position). Whoever opened first leads.
    bool anotherUserChangedToThisLength() const {
        for (const auto& kv : users_) {
            const UserInfo& info = kv.second;
            if (!info.hadFile || info.changedAt == 0) continue;
            if (info.changedAt <= prevFollowOpenedAt_) continue;  // not since our previous video
            if (info.changedAt >= followOpenedAt_) continue;      // we opened first: we lead
            if (std::fabs(info.newDuration - followDuration_) <= 2.5) return true;
        }
        return false;
    }

    void followRoom(long long now) {
        m_.phase = Phase::CatchUp;
        m_.catchUpSeeks = 0;
        m_.pauseSeekDone = false;
        m_.aheadSamples = m_.farSamples = 0;
        m_.lastCorrectionAt = now;
        out_.log("follow");
        updateReady(now);
    }

    // Lead: send our position and play/pause as a user seek (design 4).
    void leadActive(long long now) {
        m_.phase = Phase::Synced;
        m_.catchUpSeeks = 0;
        const double pos = playerPosNow(followScreen_, now);
        const bool playing = followScreen_ >= 0 && followScreen_ < static_cast<int>(screens_.size()) &&
                             screens_[followScreen_].playing;
        m_.roomKnown = true;
        m_.roomPos = pos;
        m_.roomAt = now;
        m_.roomPaused = !playing;
        m_.roomSetByMe = true;
        sendUserState(pos, !playing, true, now);
        out_.log("lead");
        updateReady(now);
    }

    // Lead paused: pause, send our position with paused and doSeek (design 4).
    void leadPaused(long long now) {
        m_.phase = Phase::Synced;
        m_.catchUpSeeks = 0;
        const double pos = playerPosNow(followScreen_, now);
        m_.roomKnown = true;
        m_.roomPos = pos;
        m_.roomAt = now;
        m_.roomPaused = true;
        m_.roomSetByMe = true;
        // Only command (and record) a pause when the player is actually playing:
        // a pause command on an already-paused player gets no answering state,
        // stays pending until its deadline and would swallow the user's next
        // play (design 6: a command is matched against the answering state).
        const bool playing = followScreen_ >= 0 && followScreen_ < static_cast<int>(screens_.size()) &&
                             screens_[followScreen_].open && screens_[followScreen_].playing;
        if (playing && detail::rateOk(m_, Action::Kind::Pause, now)) {
            detail::recordOwnCommand(m_, 2, 0, now);
            Action a;
            a.kind = Action::Kind::Pause;
            applyAction(a, now);
        }
        sendUserState(pos, true, true, now);
        pushNotice("Paused for everyone. Press play to start.", false);
        out_.log("lead paused");
        updateReady(now);
    }

    // ------------------------------------------------------------ away

    void updateAway(long long now) {
        if (!joined_ || proto_ != Proto::Ready || followScreen_ < 0 ||
            followScreen_ >= static_cast<int>(screens_.size())) {
            return;
        }
        const ScreenState& s = screens_[followScreen_];
        if (!s.open || s.media != followMedia_ || !followShareable_) return;
        const bool silent = s.playing && now - s.receivedAt > 1500;
        const bool wantAway = !appWorn_ || silent;
        const bool canAway = m_.phase == Phase::Synced || m_.phase == Phase::Wait || m_.phase == Phase::CatchUp;
        if (wantAway && canAway) {
            m_.phase = Phase::Away;
            m_.awaySince = now;
            m_.awayPausedRoom = false;
            m_.awayRoomWasPlaying = m_.roomKnown && !m_.roomPaused;
            m_.cmdKind = 0;
            m_.blockUntilSeen = false;
            out_.log("away");
            updateStatus(now);
            return;
        }
        if (m_.phase != Phase::Away) return;
        // Headset on again (worn:true AND ticking again): follow the room
        // (CatchUp), no play of our own, and nothing is a user action for 2 s
        // (design 7). While the player is still silent the frame loop has simply
        // stopped (no worn:false came): stay Away, or Away would flap and the
        // room would never be paused.
        if (appWorn_ && !silent) {
            m_.phase = Phase::CatchUp;
            m_.catchUpSeeks = 0;
            m_.awayIgnoreUserUntil = now + 2000;
            m_.stalledSince = 0;
            out_.log("away end");
            updateStatus(now);
            return;
        }
        if (now - m_.awaySince < 5000 || m_.awayPausedRoom) return;
        // After 5 s: if we were following a playing room and our player has paused
        // or gone silent, pause for everyone, once (design 7).
        if (m_.awayRoomWasPlaying && (!s.playing || silent)) {
            const double pos = playerPosNow(s, now);
            m_.roomKnown = true;
            m_.roomPos = pos;
            m_.roomAt = now;
            m_.roomPaused = true;
            m_.roomSetByMe = true;
            sendUserState(pos, true, false, now);
            m_.awayPausedRoom = true;
            out_.log("away: paused the room");
            updateStatus(now);
        } else if (s.playing && !silent) {
            // Still playing and ticking ("Pause Playback" is off): carry on.
            m_.phase = Phase::CatchUp;
            m_.catchUpSeeks = 0;
            m_.awayIgnoreUserUntil = now + 2000;
            out_.log("away: still playing");
            updateStatus(now);
        }
    }

    // ------------------------------------------------------------ ready, status, notices

    void updateReady(long long now) {
        if (proto_ != Proto::Ready) return;
        const bool want = joined_ && followShareable_ && followScreen_ >= 0 && m_.phase != Phase::Settle &&
                          m_.phase != Phase::Hold && m_.phase != Phase::Idle;
        if (want == readySent_) return;
        readySent_ = want;
        conn_.sendLine(sp::setReady(want));
        (void)now;
    }

    std::string withNames() const {
        std::string out;
        int n = 0;
        for (const auto& kv : users_) {
            if (n >= 3) break;
            if (!out.empty()) out += ", ";
            out += sp::cleanText(kv.first, 16);
            ++n;
        }
        return out.empty() ? "" : "With " + out;
    }

    void updateStatus(long long now) {
        std::string text;
        const char* level = "ok";
        if (!lastError_.empty()) {
            text = lastError_;
            level = lastErrorLevel_.c_str();
        } else if (!joined_) {
            text = "Not connected. Press Join room. Nothing is sent before that.";
        } else if (proto_ == Proto::None) {
            if (reconnectAt_ > now) {
                const long long s = (reconnectAt_ - now + 999) / 1000;
                text = "Connection lost. Trying again in " + std::to_string(s) + " s.";
            } else {
                text = "Connecting...";
            }
        } else if (proto_ != Proto::Ready) {
            text = "Connecting...";
        } else {
            const std::string with = withNames();
            const bool screenOpen = followScreen_ >= 0 && followScreen_ < static_cast<int>(screens_.size()) &&
                                    screens_[followScreen_].open && screens_[followScreen_].media == followMedia_;
            const bool videoOpen = followShareable_ && screenOpen;
            if (screenOpen && !followShareable_) {
                text = "Not shared: music, pictures and web pages. Open a video.";
            } else if (!videoOpen) {
                text = noOtherWithFile() ? "Waiting for friends. Room: " + ourRoom_
                                         : "In the room. Open a video. " + with;
            } else {
                switch (m_.phase) {
                    case Phase::Settle: text = "Getting your video ready..."; break;
                    case Phase::CatchUp: text = "Catching up..."; break;
                    case Phase::Wait: text = "Waiting for the others..."; break;
                    case Phase::Hold:
                        text = sp::cleanText(holdUser_, 16) +
                               " opened another video. Open the same one, or leave and join again.";
                        break;
                    case Phase::Away:
                        text = m_.awayPausedRoom ? "Headset off: paused for everyone." : "Headset off.";
                        break;
                    case Phase::Ended: text = "End of the video."; break;
                    case Phase::Synced:
                        text = m_.roomPaused ? "Paused for everyone. " + with : "Watching together. " + with;
                        break;
                    default: text = "In the room. " + with; break;
                }
            }
            while (!text.empty() && text.back() == ' ') text.pop_back();  // (nobody else is there yet)
            if (homePlain_) text += " Not encrypted (home network).";
            else if (homeUnverified_) text += " Server not verified (home network).";
        }
        // The host clips status text to 120 bytes; cut earlier on a codepoint
        // boundary (cleanText) so a name with ü/é is never split mid-character.
        if (text.size() > 120) text = sp::cleanText(text, 120);
        out_.status(text, level);
        (void)now;
    }

    struct Notice {
        std::string text;
        bool keep;  // errors and "another video" are not replaced by join/skip
    };

    void pushNotice(const std::string& text, bool keep) {
        std::string t = text;
        if (t.size() > 110) t = t.substr(0, 110);
        if (keep) {
            noticeQ_.push_back({t, true});
        } else if (!noticeQ_.empty() && !noticeQ_.back().keep) {
            noticeQ_.back() = {t, false};  // newest wins
        } else {
            noticeQ_.push_back({t, false});
        }
        while (noticeQ_.size() > 4) noticeQ_.pop_front();
    }

    // ------------------------------------------------------------ exit

    // The player closed stdin (or is exiting): our own wait must never stay behind.
    void finish() {
        if (m_.phase == Phase::Wait && followScreen_ >= 0 && followScreen_ < static_cast<int>(screens_.size())) {
            Action a;
            a.kind = Action::Kind::Play;
            detail::recordOwnCommand(m_, 1, 0, pvrplugin::monoMs());
            applyAction(a, pvrplugin::monoMs());
        }
        out_.flushUntil(pvrplugin::monoMs() + 300);
    }

    // ------------------------------------------------------------ members

    pvrplugin::Io io_;
    Out out_;
    net::Conn conn_;
    sp::Counters counters_;
    sp::PingService ping_;
    Memory m_;

    int apiMinor_ = 0;
    bool helloDone_ = false;
    bool grantedNetwork_ = false, grantedControl_ = false, grantedPlayback_ = false, grantedUi_ = false;
    bool strict_ = false;

    std::vector<ScreenState> screens_;
    int selectedScreen_ = -1;
    bool appWorn_ = true;
    bool exiting_ = false;

    // Settings (text settings the player saves for us).
    std::string setRoom_, setName_, setServer_ = "syncplay.pl:8999", setPassword_;
    // The values the player last told us (an answer to our settings.set echoes
    // all text settings; only a change against these is a user change).
    std::string lastPlayerRoom_, lastPlayerName_, lastPlayerServer_, lastPlayerPassword_;

    bool joined_ = false;
    bool sessionEstablished_ = false;
    Proto proto_ = Proto::None;
    bool home_ = false, homePlain_ = false, homeUnverified_ = false;
    std::string ourName_, ourRoom_;
    std::map<std::string, UserInfo> users_;

    // Followed video.
    int followScreen_ = -1;
    std::string versionMedia_;           // for this video of ours ...
    std::vector<double> versions_;       // ... the others' lengths taken as versions of it (acceptVersion)
    std::set<std::string> seenUsers_;    // who has had a video since we joined
    int reopenScreen_ = -1;  // followed screen that closed "replaced": follow its next open
    std::string followMedia_, followFileName_;
    bool followShareable_ = false;
    double followDuration_ = 0;
    long long followOpenedAt_ = 0;
    std::string prevFileName_;
    bool havePrevFollow_ = false;
    long long prevFollowOpenedAt_ = 0;
    bool firstVideoSinceJoin_ = true;
    std::string holdUser_;

    SettleReason settleReason_ = SettleReason::None;
    bool leadAtJoin_ = false;  // nobody had a file when our first List arrived
    long long helloSentAt_ = 0;
    long long lastStateReceivedAt_ = 0, lastStateSentAt_ = 0;
    long long connectedSince_ = 0;
    long long reconnectAt_ = 0;
    int backoffIndex_ = 0;
    bool reconnectNoticeDone_ = false;
    bool readySent_ = false;
    int controlId_ = 0;

    // Stall tracking (apiMinor 0).
    long long lastPosMoveAt_ = 0;
    double lastSamplePos_ = 0;

    std::string lastError_, lastErrorLevel_ = "error";
    std::deque<Notice> noticeQ_;
    long long lastNoticeAt_ = 0;
};

}  // namespace

int main() {
    std::srand(static_cast<unsigned>(pvrplugin::monoMs() ^ getpid()));
    Plugin p;
    return p.run();
}
