#pragma once
// The Syncplay wire protocol for Watch Together: one JSON object per line, ended
// by \r\n (docs/WATCH_TOGETHER.md section 1). Written from the public protocol
// description and checked against a local official server; no Syncplay code is
// copied. Everything read from the network is untrusted: every reader here is
// strict about types and ranges, and unknown keys and commands are ignored.

#include "../../browser/mini_json.hpp"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace watchtogether {
namespace sp {

// The name Syncplay itself uses when a client does not want to share file names.
// Others accept it as "same name" (syncplay's sameFilename), so the real name
// never has to leave the device.
inline const char* kHiddenName = "**Hidden filename**";

// ---------------------------------------------------------------- numbers

inline std::string num3(double v) {
    char b[40];
    std::snprintf(b, sizeof(b), "%.3f", v);
    return b;
}
inline std::string num6(double v) {
    char b[48];
    std::snprintf(b, sizeof(b), "%.6f", v);
    return b;
}

// ---------------------------------------------------------------- strict readers

// `paused` is a boolean or the number 0 / 1 (the official client with mpv sends 0.0).
inline bool readPaused(const pvrjson::Value* v, bool& out) {
    if (!v) return false;
    if (v->type == pvrjson::Value::Type::Bool) {
        out = v->boolean;
        return true;
    }
    if (v->type == pvrjson::Value::Type::Number && (v->number == 0.0 || v->number == 1.0)) {
        out = v->number == 1.0;
        return true;
    }
    return false;
}

// `doSeek` counts only as boolean true.
inline bool readDoSeek(const pvrjson::Value* v) {
    return v && v->type == pvrjson::Value::Type::Bool && v->boolean;
}

// Positions and durations: finite numbers, 0..1e6. Anything else is ignored.
inline bool readPos(const pvrjson::Value* v, double& out) {
    if (!v || v->type != pvrjson::Value::Type::Number) return false;
    if (!std::isfinite(v->number) || v->number < 0.0 || v->number > 1e6) return false;
    out = v->number;
    return true;
}

inline bool readInt(const pvrjson::Value* v, int& out) {
    if (!v || v->type != pvrjson::Value::Type::Number) return false;
    if (!std::isfinite(v->number) || v->number < 0.0 || v->number > 1e6) return false;
    out = static_cast<int>(v->number);
    return true;
}

// ---------------------------------------------------------------- incoming messages

struct Playstate {
    bool valid = false;  // position and paused both read strictly
    double position = 0;
    bool paused = true;
    bool doSeek = false;
    std::string setBy;  // empty when the server sent null
};

struct StateMsg {
    bool hasPlaystate = false;
    Playstate playstate;
    bool hasLatencyEcho = false;
    double latencyEcho = 0;
    bool hasClientLatency = false;
    double clientLatency = 0;  // our own timestamp, returned by the server
    double serverRtt = 0;
    bool hasIgServer = false;
    int igServer = 0;
    bool hasIgClient = false;
    int igClient = 0;
};

// Parses a {"State":{...}} line. Returns false when the line is not a State.
inline bool parseState(const pvrjson::Value& root, StateMsg& out) {
    const pvrjson::Value* st = root.get("State");
    if (!st || st->type != pvrjson::Value::Type::Object) return false;
    out = StateMsg{};
    if (const pvrjson::Value* ps = st->get("playstate"); ps && ps->type == pvrjson::Value::Type::Object) {
        out.hasPlaystate = true;
        double pos = 0;
        bool paused = true;
        if (readPos(ps->get("position"), pos) && readPaused(ps->get("paused"), paused)) {
            out.playstate.valid = true;
            out.playstate.position = pos;
            out.playstate.paused = paused;
        }
        out.playstate.doSeek = readDoSeek(ps->get("doSeek"));
        if (const pvrjson::Value* sb = ps->get("setBy"); sb && sb->type == pvrjson::Value::Type::String) {
            out.playstate.setBy = sb->str;
        }
    }
    if (const pvrjson::Value* ping = st->get("ping"); ping && ping->type == pvrjson::Value::Type::Object) {
        // latencyCalculation is a large epoch timestamp, so it is read directly, not through readPos.
        if (const pvrjson::Value* lc = ping->get("latencyCalculation");
            lc && lc->type == pvrjson::Value::Type::Number && std::isfinite(lc->number) && lc->number > 0.0) {
            out.hasLatencyEcho = true;
            out.latencyEcho = lc->number;
        }
        if (const pvrjson::Value* cl = ping->get("clientLatencyCalculation");
            cl && cl->type == pvrjson::Value::Type::Number && std::isfinite(cl->number) && cl->number >= 0.0) {
            out.hasClientLatency = true;
            out.clientLatency = cl->number;
        }
        if (const pvrjson::Value* rtt = ping->get("serverRtt");
            rtt && rtt->type == pvrjson::Value::Type::Number && std::isfinite(rtt->number)) {
            out.serverRtt = rtt->number;
        }
    }
    if (const pvrjson::Value* ig = st->get("ignoringOnTheFly"); ig && ig->type == pvrjson::Value::Type::Object) {
        int n = 0;
        if (readInt(ig->get("server"), n)) {
            out.hasIgServer = true;
            out.igServer = n;
        }
        if (readInt(ig->get("client"), n)) {
            out.hasIgClient = true;
            out.igClient = n;
        }
    }
    return true;
}

struct HelloReply {
    std::string username;
    std::string room;
    int maxUsername = 16;  // old servers may lack features: use these limits
    int maxRoom = 35;
};

// Parses the server's {"Hello":{...}} answer. The name and room are taken from the
// reply: the server cuts names to 16 characters and appends '_' to a taken name.
inline bool parseHelloReply(const pvrjson::Value& root, HelloReply& out) {
    const pvrjson::Value* h = root.get("Hello");
    if (!h || h->type != pvrjson::Value::Type::Object) return false;
    out = HelloReply{};
    out.username = h->getString("username");
    if (const pvrjson::Value* room = h->get("room"); room && room->type == pvrjson::Value::Type::Object) {
        out.room = room->getString("name");
    }
    if (const pvrjson::Value* f = h->get("features"); f && f->type == pvrjson::Value::Type::Object) {
        int n = 0;
        if (readInt(f->get("maxUsernameLength"), n) && n > 0 && n <= 64) out.maxUsername = n;
        if (readInt(f->get("maxRoomNameLength"), n) && n > 0 && n <= 128) out.maxRoom = n;
    }
    return !out.username.empty() && !out.room.empty();
}

struct ListUser {
    std::string name;
    bool hasFile = false;
    double duration = 0;
};

// Parses a {"List":{ROOM:{USER:{...}}}} answer, keeping only our own room and at
// most maxUsers users. Without isolateRooms the server reports every room: drop them.
inline bool parseList(const pvrjson::Value& root, const std::string& ourRoom, std::vector<ListUser>& out,
                      size_t maxUsers) {
    const pvrjson::Value* list = root.get("List");
    if (!list || list->type != pvrjson::Value::Type::Object) return false;
    out.clear();
    const pvrjson::Value* room = list->get(ourRoom);
    if (!room || room->type != pvrjson::Value::Type::Object) return true;  // our room not in the list
    for (const auto& kv : room->object) {
        if (out.size() >= maxUsers) break;
        if (kv.second.type != pvrjson::Value::Type::Object) continue;
        ListUser u;
        u.name = kv.first;
        if (const pvrjson::Value* f = kv.second.get("file"); f && f->type == pvrjson::Value::Type::Object) {
            double d = 0;
            if (readPos(f->get("duration"), d)) {
                u.hasFile = true;
                u.duration = d;
            }
        }
        out.push_back(std::move(u));
    }
    return true;
}

struct UserEvent {
    enum class Kind { None, Joined, Left, MovedAway, File };
    Kind kind = Kind::None;
    std::string user;
    std::string room;
    bool hasFile = false;
    double duration = 0;
};

// Parses {"Set":{"user":{U:{...}}}} lines (one user per line from the server).
// A room that is not ours, without an event, means the user moved away: as "left".
inline bool parseSetUser(const pvrjson::Value& root, const std::string& ourRoom, UserEvent& out) {
    const pvrjson::Value* set = root.get("Set");
    if (!set || set->type != pvrjson::Value::Type::Object) return false;
    const pvrjson::Value* users = set->get("user");
    if (!users || users->type != pvrjson::Value::Type::Object) return false;
    out = UserEvent{};
    for (const auto& kv : users->object) {
        if (kv.second.type != pvrjson::Value::Type::Object) continue;
        out.user = kv.first;
        std::string room;
        if (const pvrjson::Value* r = kv.second.get("room"); r && r->type == pvrjson::Value::Type::Object) {
            room = r->getString("name");
        }
        out.room = room;
        if (const pvrjson::Value* ev = kv.second.get("event"); ev && ev->type == pvrjson::Value::Type::Object) {
            if (const pvrjson::Value* j = ev->get("joined"); j && j->type == pvrjson::Value::Type::Bool && j->boolean) {
                out.kind = UserEvent::Kind::Joined;
            } else if (const pvrjson::Value* l = ev->get("left"); l && l->type == pvrjson::Value::Type::Bool && l->boolean) {
                out.kind = UserEvent::Kind::Left;
            }
        } else if (!room.empty() && room != ourRoom) {
            out.kind = UserEvent::Kind::MovedAway;
        }
        if (const pvrjson::Value* f = kv.second.get("file"); f && f->type == pvrjson::Value::Type::Object) {
            double d = 0;
            if (readPos(f->get("duration"), d)) {
                out.hasFile = true;
                out.duration = d;
                if (out.kind == UserEvent::Kind::None) out.kind = UserEvent::Kind::File;
            }
        }
        return true;  // one user per line
    }
    return false;
}

// {"Error":{"message":"..."}} — the text follows the server's language; we only
// look for the word startTLS (an old server without TLS) and show the rest cleaned.
inline bool parseError(const pvrjson::Value& root, std::string& message) {
    const pvrjson::Value* e = root.get("Error");
    if (!e || e->type != pvrjson::Value::Type::Object) return false;
    message = e->getString("message");
    return true;
}

// {"TLS":{"startTLS":"true"|"false"}} — returns 1 for true, 0 for false, -1 for other.
inline int parseTls(const pvrjson::Value& root) {
    const pvrjson::Value* t = root.get("TLS");
    if (!t || t->type != pvrjson::Value::Type::Object) return -1;
    const std::string answer = t->getString("startTLS");
    if (answer == "true") return 1;
    if (answer == "false") return 0;
    return -1;
}

// ---------------------------------------------------------------- outgoing messages

inline std::string tlsInquiry() { return "{\"TLS\":{\"startTLS\":\"send\"}}"; }

// The Hello. `passwordMd5` is empty when no password is set. "1.2.255" is for old
// servers, as the official client does; features are always sent (1.7.x fails without).
inline std::string hello(const std::string& username, const std::string& room, const std::string& passwordMd5) {
    std::string s = "{\"Hello\":{\"username\":" + pvrjson::quote(username);
    if (!passwordMd5.empty()) s += ",\"password\":" + pvrjson::quote(passwordMd5);
    s += ",\"room\":{\"name\":" + pvrjson::quote(room) + "}";
    s += ",\"version\":\"1.2.255\",\"realversion\":\"1.7.7\"";
    s += ",\"features\":{\"sharedPlaylists\":false,\"chat\":false,\"featureList\":true,\"readiness\":true,"
         "\"managedRooms\":false,\"persistentRooms\":false,\"uiMode\":\"CLI\"}}}";
    return s;
}

// Our file: always the hidden name marker, the duration, and size 0. The real file
// name never leaves the device.
inline std::string setFile(double duration) {
    return "{\"Set\":{\"file\":{\"name\":" + pvrjson::quote(kHiddenName) + ",\"duration\":" + num3(duration) +
           ",\"size\":0}}}";
}

inline std::string setReady(bool ready) {
    return std::string("{\"Set\":{\"ready\":{\"isReady\":") + (ready ? "true" : "false") +
           ",\"manuallyInitiated\":false}}}";
}

inline std::string listRequest() { return "{\"List\":null}"; }

struct OutState {
    bool hasLatencyEcho = false;
    double latencyEcho = 0;
    double clientLatency = 0;  // our monotonic clock in seconds
    double clientRtt = 0;
    bool includePlaystate = false;
    double position = 0;
    bool paused = true;
    bool doSeek = false;
    int igServer = 0;  // 0 = omit
    int igClient = 0;  // 0 = omit
};

inline std::string buildState(const OutState& s) {
    std::string out = "{\"State\":{";
    bool first = true;
    if (s.includePlaystate) {
        out += "\"playstate\":{\"position\":" + num3(s.position) + ",\"paused\":" + (s.paused ? "true" : "false");
        if (s.doSeek) out += ",\"doSeek\":true";
        out += "}";
        first = false;
    }
    {
        if (!first) out += ',';
        out += "\"ping\":{";
        if (s.hasLatencyEcho) out += "\"latencyCalculation\":" + num6(s.latencyEcho) + ",";
        out += "\"clientLatencyCalculation\":" + num6(s.clientLatency) + ",\"clientRtt\":" + num3(s.clientRtt) + "}";
        first = false;
    }
    if (s.igServer != 0 || s.igClient != 0) {
        out += ",\"ignoringOnTheFly\":{";
        bool firstIg = true;
        if (s.igServer != 0) {
            out += "\"server\":" + std::to_string(s.igServer);
            firstIg = false;
        }
        if (s.igClient != 0) {
            if (!firstIg) out += ',';
            out += "\"client\":" + std::to_string(s.igClient);
        }
        out += "}";
    }
    out += "}}";
    return out;
}

// ---------------------------------------------------------------- counters

// Two counters stop old news from undoing new news (design 1.4): S is the server's
// number, to confirm; C counts our unconfirmed actions. Both 0 at connect.
struct Counters {
    int server = 0;
    int client = 0;

    void reset() { server = client = 0; }

    // A State arrived. Returns true when its playstate may be accepted.
    bool onStateReceived(bool hasIgServer, int igServer, bool hasIgClient, int igClient) {
        if (hasIgServer) {
            server = igServer;
            client = 0;
        } else if (hasIgClient && igClient == client) {
            client = 0;
        }
        return client == 0;
    }

    // Whether an answer to a received State carries a playstate.
    bool answerCarriesPlaystate() const { return client == 0 || server != 0; }

    // Fills the ignoringOnTheFly part of the next message we send; S is cleared
    // (the message that returns it is already read), C stays until the server echoes it.
    void fillOutgoing(int& igServer, int& igClient) {
        igServer = server;
        server = 0;
        igClient = client;
    }

    void onUserAction() { ++client; }
};

// ---------------------------------------------------------------- ping

// The server returns our clientLatencyCalculation plus its handling time, so
// rtt = now - returned. Samples outside 0..5 s are dropped; the average is
// 0.85 old + 0.15 new and the one-way delay is half of it. The server adds its own
// delay estimate to what we send, so we add none ourselves.
struct PingService {
    double avrRtt = 0;
    double lastRtt = 0;
    bool have = false;

    void reset() { avrRtt = lastRtt = 0; have = false; }

    void receive(double returnedClientLatency, double nowMonoSeconds) {
        const double rtt = nowMonoSeconds - returnedClientLatency;
        if (!std::isfinite(rtt) || rtt < 0.0 || rtt > 5.0) return;
        lastRtt = rtt;
        if (!have) {
            avrRtt = rtt;
            have = true;
        } else {
            avrRtt = avrRtt * 0.85 + rtt * 0.15;
        }
    }

    double delay() const { return have ? avrRtt / 2.0 : 0.0; }
};

// ---------------------------------------------------------------- text cleaning

// Cuts to at most maxCodepoints UTF-8 codepoints. The server's name limits count
// characters, and a byte cut can split a character ("Not a utf-8 string").
inline std::string utf8Cut(const std::string& in, size_t maxCodepoints) {
    size_t i = 0, n = 0;
    while (i < in.size() && n < maxCodepoints) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        size_t len = 1;
        if (c >= 0xF0) len = 4;
        else if (c >= 0xE0) len = 3;
        else if (c >= 0xC0) len = 2;
        if (i + len > in.size()) break;
        i += len;
        ++n;
    }
    return in.substr(0, i);
}

// Strips control characters and bidi/direction marks and cuts to maxBytes on a
// UTF-8 codepoint boundary. For text from the network that is shown to the user.
inline std::string cleanText(const std::string& in, size_t maxBytes) {
    std::string out;
    for (size_t i = 0; i < in.size() && out.size() < maxBytes;) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        size_t len = 1;
        if (c >= 0xF0) len = 4;
        else if (c >= 0xE0) len = 3;
        else if (c >= 0xC0) len = 2;
        if (i + len > in.size()) break;
        bool drop = c < 0x20 || c == 0x7F;
        if (len == 3 && c == 0xE2) {
            const unsigned char c2 = static_cast<unsigned char>(in[i + 1]);
            const unsigned char c3 = static_cast<unsigned char>(in[i + 2]);
            if (c2 == 0x80 && ((c3 >= 0xAA && c3 <= 0xAE) || c3 == 0x8E || c3 == 0x8F)) drop = true;  // bidi
            if (c2 == 0x81 && c3 >= 0xA6 && c3 <= 0xA9) drop = true;                                   // isolates
        }
        if (len == 3 && c == 0xEF && static_cast<unsigned char>(in[i + 1]) == 0xBB &&
            static_cast<unsigned char>(in[i + 2]) == 0xBF) {
            drop = true;  // BOM / zero-width no-break space
        }
        if (!drop) {
            if (out.size() + len > maxBytes) break;
            out.append(in, i, len);
        }
        i += len;
    }
    return out;
}

}  // namespace sp
}  // namespace watchtogether
