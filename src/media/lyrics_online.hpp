#pragma once
// Online lyrics lookup through LRCLIB (https://lrclib.net, public, no key), owner request 2026-12-21.
//
// Opt-in only: the App asks for a lookup when Settings > Playback & Tracks > "Look Up Lyrics Online" is on
// (default off) or the user presses "Search online" in an empty Lyrics tab. A lookup sends the track's
// artist, title, album and length to lrclib.net and nothing else (the User-Agent names the app, its version
// and its project page, no personal data). It is never made for vault tracks or private paths
// (onlineLyricsAllowed; the App also refuses VaultManager paths), and lyrics of the track itself (embedded
// tags, a sidecar .lrc) always win: the App only shows these when the track has none of its own.
//
// Flow: the on-disk cache first (~/.cache/pixelvr/lyrics/<hash>.lrcache, the name a hash of the query, never
// the readable title), then GET /api/get (artist, track, album, duration; 404 = no exact match), then
// GET /api/search (title + artist) with the closest duration within +-2 s. syncedLyrics is preferred over
// plainLyrics; "instrumental" is its own answer. Found / instrumental / not-found answers are cached (a
// not-found one expires after kNotFoundTtlSec), network failures are not. One worker thread makes the
// lookups one at a time (each request ~5 s at most, cancelled when the track changes); nothing here blocks
// the caller. Logs never name a track: only "found / none / failed" and HTTP status codes.

#include "media/lyrics.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace pixelvr {

struct OnlineLyricsQuery {
    std::string artist;
    std::string title;
    std::string album;
    double duration = 0.0;  // seconds; <= 0: unknown
};

enum class OnlineLyricsStatus {
    None = 0,      // nothing known (a cache-only lookup missed, or the query was not usable)
    Found,         // lyrics (synced or plain) in `lyrics`
    Instrumental,  // LRCLIB lists the track as instrumental
    NotFound,      // LRCLIB has nothing for it
    Failed,        // network / server error, or rate limited (not cached)
};

struct OnlineLyricsResult {
    OnlineLyricsStatus status = OnlineLyricsStatus::None;
    LyricsData lyrics;
    bool fromCache = false;
};

// ---- Pure helpers (headless-tested in music_test) ----

// Whether a track at `path` may ever be looked up online: not empty, not a vault track (`vaultTrack`, the
// App's VaultManager answer), not private (mediaPathPrivate: private folders, .pvrv, vault shares, web
// addresses).
bool onlineLyricsAllowed(const std::string& path, bool vaultTrack);
// Whether the query can be sent at all (a title is needed; LRCLIB's /api/get also needs the artist).
bool onlineLyricsQueryUsable(const OnlineLyricsQuery& q);

// "PixelVRPlayer/<version> (https://github.com/Pixelplanet/Pixel-VR-Player)".
std::string lrclibUserAgent();
// RFC 3986 percent-encoding of a query value (UTF-8 bytes; unreserved characters kept).
std::string lrclibUrlEncode(const std::string& s);
// https://lrclib.net/api/get?artist_name=..&track_name=..[&album_name=..][&duration=N]
std::string lrclibGetUrl(const OnlineLyricsQuery& q);
// https://lrclib.net/api/search?track_name=..[&artist_name=..]
std::string lrclibSearchUrl(const OnlineLyricsQuery& q);

// One /api/get answer body (a JSON record). NotFound when it carries no lyrics; Failed when it is not a
// record (malformed JSON).
OnlineLyricsResult parseLrclibRecord(const std::string& json);
// One /api/search answer body (a JSON array): the record whose duration is closest to `duration` within
// +-2 s (a synced one before a plain one at the same distance; any duration when `duration` <= 0).
// NotFound when none matches; Failed when the body is not an array.
OnlineLyricsResult parseLrclibSearch(const std::string& json, double duration);

// The cache file's base name: 16 hex digits of a 64-bit FNV-1a hash of the normalised query (trimmed,
// ASCII-lowercased artist / title / album, the duration rounded to whole seconds). Never readable.
std::string onlineLyricsCacheKey(const OnlineLyricsQuery& q);
constexpr int64_t kNotFoundTtlSec = 7 * 24 * 3600;   // "not found" is asked again after a week
constexpr int64_t kFoundTtlSec = 180 * 24 * 3600;    // found / instrumental: half a year
// The cache file's text, and back. parseOnlineLyricsCache returns false for a broken, unknown or expired
// entry (`now` in Unix seconds), or a Failed / None result (never stored).
std::string serializeOnlineLyricsCache(const OnlineLyricsResult& r, int64_t now);
bool parseOnlineLyricsCache(const std::string& text, int64_t now, OnlineLyricsResult& out);
// ~/.cache/pixelvr/lyrics ($HOME based; empty without $HOME).
std::string defaultOnlineLyricsCacheDir();

// ---- The worker ----

class OnlineLyrics {
public:
    // GET `url`: the HTTP status (200, 404, ...), or -1 for a network error, -2 when `cancelled` stopped
    // it. `retryAfterSec` receives a 429's Retry-After (0 when none). Tests inject a fake (no network).
    using Fetcher = std::function<int(const std::string& url, std::string& body,
                                      const std::function<bool()>& cancelled, int& retryAfterSec)>;
    // The real one: libcurl, HTTPS only, certificates verified, no redirects, ~5 s, a 1 MiB body cap.
    static int curlFetch(const std::string& url, std::string& body, const std::function<bool()>& cancelled,
                         int& retryAfterSec);

    static constexpr int kChannels = 8;  // one per music view (screens + the side panel)

    explicit OnlineLyrics(std::string cacheDir);  // the real fetcher
    OnlineLyrics(std::string cacheDir, Fetcher fetcher);
    ~OnlineLyrics();
    OnlineLyrics(const OnlineLyrics&) = delete;
    OnlineLyrics& operator=(const OnlineLyrics&) = delete;

    // Starts a lookup for `channel` (replacing and cancelling that channel's earlier one). `token` comes
    // back with the result. `cacheOnly`: never goes to the network (status None on a miss). `force`: a
    // cached "not found" is ignored (the user pressed Search online). Non-blocking.
    void request(int channel, uint64_t token, const OnlineLyricsQuery& q, bool cacheOnly, bool force);
    // Drops the channel's pending / running lookup (its result never comes).
    void cancel(int channel);
    // The channel's finished result, once (true), with its token.
    bool take(int channel, uint64_t& token, OnlineLyricsResult& out);
    // Tests: wait until the worker is idle (no pending or running lookup); false on timeout.
    bool waitIdleForTest(int timeoutMs);
    // Tests: how many fetches were made.
    int fetchCountForTest();

private:
    struct Shared;  // shared with the detached worker: the App never waits on the network at exit
    std::shared_ptr<Shared> shared_;
};

}  // namespace pixelvr
