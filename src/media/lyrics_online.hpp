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
// GET /api/search (title + artist) ranked by lrclibMatchScore (title, artist, version words, length within
// +-2 s; lyrics plan 2026-12-21: a record of another song, a cover, a karaoke or live version never wins).
// The query sends the title without noise suffixes (remaster, feat. ...) and the primary artist; a second
// search with the full tag title runs only when the first finds nothing. syncedLyrics is preferred over
// plainLyrics; "instrumental" is its own answer. Found / instrumental / not-found answers are cached (a
// not-found one expires after kNotFoundTtlSec), network failures are not. One worker thread makes the
// lookups one at a time (each request ~5 s at most, cancelled when the track changes); nothing here blocks
// the caller. Logs never name a track: only "found / none / failed" and HTTP status codes.

#include "media/lyrics.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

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
    int64_t id = 0;                 // the LRCLIB record (0: unknown, e.g. a v1 cache entry)
    int nudgeMs = 0;                // the user's timing nudge for these lyrics (+ = the lines come later)
    bool recheck = false;           // cached by an older matcher: checked again when a network lookup is allowed
    std::vector<int64_t> rejected;  // records the user marked "wrong lyrics" for this query (never picked again)
    // ... and those of them whose id was not known (a v1 entry): onlineLyricsTextHash of their lyrics text.
    std::vector<uint64_t> rejectedText;
};

// One LRCLIB record as the matcher sees it.
struct LrclibRecordInfo {
    int64_t id = 0;
    std::string track, artist, album;
    double duration = -1.0;  // seconds; < 0: not given
    bool synced = false;     // has syncedLyrics
};
struct LrclibMatch {
    bool ok = false;
    double score = 0.0;
    double durationDiff = 0.0;  // |record - query| seconds (0 when the query's length is unknown)
    double titleSim = 0.0, artistSim = 0.0;
};

// ---- Pure helpers (headless-tested in music_test) ----

// Whether a track at `path` may ever be looked up online: not empty, not a vault track (`vaultTrack`, the
// App's VaultManager answer), not private (mediaPathPrivate: private folders, .pvrv, vault shares, web
// addresses).
bool onlineLyricsAllowed(const std::string& path, bool vaultTrack);
// Whether the query can be sent at all (a title is needed; LRCLIB's /api/get also needs the artist).
// Whether the query can be sent at all: a title and an artist (a title alone matches too many songs).
bool onlineLyricsQueryUsable(const OnlineLyricsQuery& q);

// ---- The matcher (lyrics plan 2026-12-21, section 2.1) ----
// Lowercased, accents folded (Latin-1 / Latin Extended-A), "&" -> "and", punctuation dropped, spaces collapsed.
std::string lyricsFoldText(const std::string& s);
// A title's words for matching: the folded main title plus the words of bracket / " - " parts that are not
// noise (remaster, feat., single / album version, a year ...). `versionWords` (optional) receives the version
// words of those parts (live, remix, karaoke, acoustic, edit, mix, ...).
std::string lyricsNormTitle(const std::string& s, std::vector<std::string>* versionWords = nullptr);
// The title to send: the tag's own text with the noise parts removed (its casing kept).
std::string lyricsCleanTitle(const std::string& s);
// The clean title also without parts whose version words are only edit / mix / version / extended
// ("Song (Radio Edit)" -> "Song"): the search sent when the clean title finds nothing.
std::string lyricsMainTitle(const std::string& s);
// The artist names of a credit, folded: split on feat. / ft. / featuring / & / , / ; / " x " / " and " /
// " with "; a leading "the " dropped.
std::vector<std::string> lyricsArtistNames(const std::string& s);
// The first (primary) artist of a credit, its own text (casing kept).
std::string lyricsPrimaryArtist(const std::string& s);
// 2 |A n B| / (|A| + |B|) over the words of two folded strings (1 when both are empty).
double lyricsTokenDice(const std::string& a, const std::string& b);
// Whether `rec` is this track, and how well: titleSim >= 0.75, artistSim >= 0.66, no version word on one side
// only (a query's edit / mix / version / extended part may match the plain record: compared without it), no
// karaoke / tribute artist, |length difference| <= 2 s (stricter 0.9 / 0.8 when the length is unknown).
// artistSim: 1 when a whole name of the credits is the same, else the credits' word overlap (a single
// shared word of two-word names is not enough). score = 3 titleSim + 2 artistSim - 0.6 d + 0.25 synced + 0.2 album match.
LrclibMatch lrclibMatchScore(const OnlineLyricsQuery& q, const LrclibRecordInfo& rec);

// "PixelVRPlayer/<version> (https://github.com/Pixelplanet/Pixel-VR-Player)".
std::string lrclibUserAgent();
// RFC 3986 percent-encoding of a query value (UTF-8 bytes; unreserved characters kept).
std::string lrclibUrlEncode(const std::string& s);
// https://lrclib.net/api/get?artist_name=..&track_name=..[&album_name=..][&duration=N]
std::string lrclibGetUrl(const OnlineLyricsQuery& q);
// https://lrclib.net/api/search?track_name=..[&artist_name=..]
std::string lrclibSearchUrl(const OnlineLyricsQuery& q);

// One /api/get answer body (a JSON record). NotFound when it carries no lyrics; Failed when it is not a
// record (malformed JSON). With a query: also NotFound when the matcher rejects the record or its id is
// in `exclude`.
OnlineLyricsResult parseLrclibRecord(const std::string& json);
OnlineLyricsResult parseLrclibRecord(const std::string& json, const OnlineLyricsQuery& q,
                                     const std::vector<int64_t>& exclude = {});
// One /api/search answer body (a JSON array): the best record by lrclibMatchScore (ties: the smaller length
// difference, then synced, then the lower id), records in `exclude` skipped. NotFound when none matches;
// Failed when the body is not an array. `ranked` (optional) receives the accepted ids, best first (<= 5).
OnlineLyricsResult parseLrclibSearch(const std::string& json, const OnlineLyricsQuery& q,
                                     const std::vector<int64_t>& exclude = {}, std::vector<int64_t>* ranked = nullptr);

// The cache file's base name: 16 hex digits of a 64-bit FNV-1a hash of the normalised query (trimmed,
// ASCII-lowercased artist / title / album, the duration rounded to whole seconds). Never readable.
std::string onlineLyricsCacheKey(const OnlineLyricsQuery& q);
constexpr int64_t kNotFoundTtlSec = 7 * 24 * 3600;   // "not found" is asked again after a week
constexpr int64_t kFoundTtlSec = 180 * 24 * 3600;    // found / instrumental: half a year
constexpr int kLyricsMatcherVersion = 2;              // entries of an older matcher are checked again once
constexpr int kLyricsNudgeMaxMs = 10000;              // the timing nudge's range (+-10 s)
// The cache file's text, and back. parseOnlineLyricsCache returns false for a broken, unknown or expired
// entry (`now` in Unix seconds), or a Failed / None result (never stored). Format "PVRLYRICS 2": status,
// time, synced, id, matcher, nudge, rejected headers, then "---" and the lyrics; "PVRLYRICS 1" entries are
// still read (recheck set for a found one).
std::string serializeOnlineLyricsCache(const OnlineLyricsResult& r, int64_t now);
// The hash a rejected record without an id is kept by ("rejectedtext" header): 64-bit FNV-1a of the
// lyrics text as cached (LRC for synced lyrics, else the plain text).
uint64_t onlineLyricsTextHash(const std::string& lyricsText);
bool parseOnlineLyricsCache(const std::string& text, int64_t now, OnlineLyricsResult& out);
// The nudge file name for a track's own lyrics: "nudge-<16 hex>.txt", a 64-bit FNV-1a hash of the path.
std::string ownLyricsNudgeFileName(const std::string& trackPath);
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
    // cached "not found" is ignored (the user pressed Search online). `another` ("Wrong lyrics" > Try
    // another match): the next best match is looked up and, once one is taken, the record shown is marked
    // rejected; with none (NotFound) or a failure the entry is left as it was. Non-blocking.
    void request(int channel, uint64_t token, const OnlineLyricsQuery& q, bool cacheOnly, bool force,
                 bool another = false);
    // Cache edits (a small second worker, no network, never blocks the caller):
    // the timing nudge of the cached online lyrics for `q` (kept in their entry);
    void saveOnlineNudge(const OnlineLyricsQuery& q, int nudgeMs);
    // "Wrong lyrics" > Remove: the entry becomes "not found" with its record rejected;
    void removeOnline(const OnlineLyricsQuery& q);
    // the timing nudge of a track's own lyrics (embedded / .lrc; the App never asks for private / vault
    // tracks): loaded for `channel` (takeOwnNudge), saved (0 removes the file).
    void loadOwnNudge(int channel, uint64_t token, const std::string& trackPath);
    void saveOwnNudge(const std::string& trackPath, int nudgeMs);
    bool takeOwnNudge(int channel, uint64_t& token, int& nudgeMs);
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
