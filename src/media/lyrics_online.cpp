#include "media/lyrics_online.hpp"

#include "../../browser/mini_json.hpp"
#include "media/folder_scan.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#ifdef PIXELVR_HAVE_CURL
#include <curl/curl.h>
#endif

#ifndef PIXELVR_VERSION_STRING
#define PIXELVR_VERSION_STRING "dev"
#endif

namespace pixelvr {
namespace fs = std::filesystem;

namespace {

constexpr const char* kLrclibBase = "https://lrclib.net/api/";
constexpr const char* kProjectPage = "https://github.com/Pixelplanet/Pixel-VR-Player";
constexpr double kDurationTolerance = 2.0;  // LRCLIB's own +-2 s rule
constexpr double kArtistSimMin = 0.66;      // the credits' word overlap (2 of 3 words: "Calvin Harris" / "Calvin Harris Dua")
constexpr std::size_t kMaxBody = 1u << 20;  // an answer is a few KiB; a search of 20 records well under this

std::string trim(const std::string& s) {
    std::size_t a = 0, b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= ' ') ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
    return s.substr(a, b - a);
}

std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// Plain text: CR / CRLF normalised, a BOM and blank lines at both ends removed.
std::string cleanPlain(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0;
    if (in.size() >= 3 && static_cast<unsigned char>(in[0]) == 0xEF && static_cast<unsigned char>(in[1]) == 0xBB &&
        static_cast<unsigned char>(in[2]) == 0xBF) {
        i = 3;
    }
    for (; i < in.size(); ++i) {
        if (in[i] == '\r') {
            out += '\n';
            if (i + 1 < in.size() && in[i + 1] == '\n') ++i;
        } else {
            out += in[i];
        }
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ' || out.back() == '\t')) out.pop_back();
    std::size_t lead = 0;
    while (lead < out.size() && out[lead] == '\n') ++lead;
    return out.substr(lead);
}

LyricsData plainData(const std::string& text) {
    LyricsData d;
    d.plain = cleanPlain(text);
    d.available = !d.plain.empty();
    return d;
}

const pvrjson::Value* field(const pvrjson::Value& rec, const char* key) { return rec.get(key); }

std::string stringField(const pvrjson::Value& rec, const char* key) {
    const pvrjson::Value* v = field(rec, key);
    return v && v->type == pvrjson::Value::Type::String ? v->str : std::string();
}

bool boolField(const pvrjson::Value& rec, const char* key) {
    const pvrjson::Value* v = field(rec, key);
    return v && v->type == pvrjson::Value::Type::Bool && v->boolean;
}

// One LRCLIB record -> a result (synced first, then plain; instrumental; else not found).
OnlineLyricsResult fromRecord(const pvrjson::Value& rec) {
    OnlineLyricsResult r;
    if (rec.type != pvrjson::Value::Type::Object) {
        r.status = OnlineLyricsStatus::Failed;
        return r;
    }
    if (const pvrjson::Value* id = rec.get("id"); id && id->type == pvrjson::Value::Type::Number) {
        r.id = static_cast<int64_t>(id->number);
    }
    const std::string synced = stringField(rec, "syncedLyrics");
    if (!trim(synced).empty()) {
        LyricsData d = parseLrc(synced);
        if (d.available && d.synced) {
            r.status = OnlineLyricsStatus::Found;
            r.lyrics = std::move(d);
            return r;
        }
    }
    const std::string plain = stringField(rec, "plainLyrics");
    if (!trim(plain).empty()) {
        r.lyrics = plainData(plain);
        if (r.lyrics.available) {
            r.status = OnlineLyricsStatus::Found;
            return r;
        }
    }
    if (boolField(rec, "instrumental")) {
        r.lyrics = {};
        r.status = OnlineLyricsStatus::Instrumental;
        return r;
    }
    r.lyrics = {};
    r.status = OnlineLyricsStatus::NotFound;
    return r;
}

// Rebuilds the LRC text of synced lines (the cache stores what is shown, not LRCLIB's raw text).
std::string toLrc(const LyricsData& d) {
    std::string out;
    char stamp[32];
    for (const LyricLine& l : d.lines) {
        const double t = std::max(0.0, l.time);
        const int cs = static_cast<int>(std::lround(t * 100.0));
        std::snprintf(stamp, sizeof(stamp), "[%02d:%02d.%02d]", cs / 6000, (cs / 100) % 60, cs % 100);
        out += stamp;
        out += l.text;
        out += '\n';
    }
    return out;
}

int64_t unixNow() { return static_cast<int64_t>(std::time(nullptr)); }

uint64_t fnv1a(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

std::string hex16(uint64_t h) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

// ---- matcher text helpers ----

// The ASCII letters a Latin-1 Supplement / Latin Extended-A letter folds to ("" = a separator).
const char* foldLatin(unsigned cp) {
    if (cp >= 0xC0 && cp <= 0xFF) {
        static const char* const t[64] = {
            "a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i",   // C0-CF
            "d", "n", "o", "o", "o", "o", "o", "", "o", "u", "u", "u", "u", "y", "th", "ss",   // D0-DF
            "a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i",   // E0-EF
            "d", "n", "o", "o", "o", "o", "o", "", "o", "u", "u", "u", "u", "y", "th", "y"};   // F0-FF
        return t[cp - 0xC0];
    }
    struct R {
        unsigned lo, hi;
        const char* s;
    };
    static const R ranges[] = {{0x100, 0x105, "a"},  {0x106, 0x10D, "c"}, {0x10E, 0x111, "d"}, {0x112, 0x11B, "e"},
                               {0x11C, 0x123, "g"},  {0x124, 0x127, "h"}, {0x128, 0x131, "i"}, {0x132, 0x133, "ij"},
                               {0x134, 0x135, "j"},  {0x136, 0x138, "k"}, {0x139, 0x142, "l"}, {0x143, 0x14B, "n"},
                               {0x14C, 0x151, "o"},  {0x152, 0x153, "oe"}, {0x154, 0x159, "r"}, {0x15A, 0x161, "s"},
                               {0x162, 0x167, "t"},  {0x168, 0x173, "u"}, {0x174, 0x175, "w"}, {0x176, 0x178, "y"},
                               {0x179, 0x17E, "z"},  {0x17F, 0x17F, "s"}};
    for (const R& r : ranges) {
        if (cp >= r.lo && cp <= r.hi) return r.s;
    }
    return nullptr;  // not folded: kept as a word character
}

std::vector<std::string> words(const std::string& folded) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < folded.size()) {
        while (i < folded.size() && folded[i] == ' ') ++i;
        std::size_t j = i;
        while (j < folded.size() && folded[j] != ' ') ++j;
        if (j > i) out.push_back(folded.substr(i, j - i));
        i = j;
    }
    return out;
}

bool hasWord(const std::vector<std::string>& w, const char* x) { return std::find(w.begin(), w.end(), x) != w.end(); }

// The parts of a title: the main text and its "extras" (bracketed parts, and what follows " - ").
struct TitlePart {
    std::string text;  // the original text
    bool extra = false;
};

std::vector<TitlePart> splitTitle(const std::string& s) {
    std::vector<TitlePart> parts;
    std::string main;
    auto flushMain = [&] {
        if (!trim(main).empty()) parts.push_back({main, false});
        main.clear();
    };
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (c == '(' || c == '[') {
            const char close = c == '(' ? ')' : ']';
            const std::size_t e = s.find(close, i + 1);
            if (e != std::string::npos) {
                flushMain();
                parts.push_back({s.substr(i + 1, e - i - 1), true});
                i = e + 1;
                continue;
            }
        }
        // " - " (or an en / em dash between spaces): the rest is an extra (its own brackets split again).
        std::size_t dashLen = 0;
        if (c == ' ' && i + 2 < s.size() && s[i + 1] == '-' && s[i + 2] == ' ') dashLen = 3;
        if (c == ' ' && i + 4 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0xE2 &&
            static_cast<unsigned char>(s[i + 2]) == 0x80 &&
            (static_cast<unsigned char>(s[i + 3]) == 0x93 || static_cast<unsigned char>(s[i + 3]) == 0x94) &&
            s[i + 4] == ' ') {
            dashLen = 5;
        }
        if (dashLen > 0 && !trim(main).empty()) {
            flushMain();
            std::string rest = s.substr(i + dashLen);
            for (TitlePart& p : splitTitle(rest)) {
                p.extra = true;
                parts.push_back(std::move(p));
            }
            return parts;
        }
        main += c;
        ++i;
    }
    flushMain();
    return parts;
}

// Words that make a different recording (its timing differs): kept and compared.
bool versionWord(const std::string& w) {
    static const char* const k[] = {"live",     "acoustic",  "remix",  "mix",     "edit",   "demo",   "instrumental",
                                    "karaoke",  "cover",     "version", "unplugged", "orchestral", "sped", "slowed",
                                    "nightcore", "reprise",  "rework", "extended", "acapella", "cappella", "remixed",
                                    "session",  "sessions", "rehearsal", "piano"};
    for (const char* x : k) {
        if (w == x) return true;
    }
    return false;
}

// An extra that says nothing about the recording (remaster, feat., single / album version, a year, ...).
bool noiseExtra(const std::vector<std::string>& w) {
    if (w.empty()) return true;
    for (const std::string& x : w) {
        if (x.rfind("remaster", 0) == 0 || x == "remastered" || x == "remasterizado" || x == "remasterizada") return true;
    }
    const std::string& f = w[0];
    if (f == "feat" || f == "ft" || f == "featuring" || f == "with" || f == "from" || f == "bonus" || f == "deluxe" ||
        f == "explicit" || f == "clean" || f == "mono" || f == "stereo" || f == "digitally" || f == "prod") {
        return true;
    }
    bool allDigits = true;
    for (const std::string& x : w) {
        for (char c : x) allDigits = allDigits && c >= '0' && c <= '9';
    }
    if (allDigits) return true;  // "(2009)"
    if (w.size() == 2 && w[1] == "version" &&
        (f == "single" || f == "album" || f == "original" || f == "lp" || f == "explicit" || f == "clean")) {
        return true;
    }
    if (w.size() == 2 && f == "original" && w[1] == "mix") return true;
    return false;
}

// Artist names that are never the original performer.
bool karaokeArtist(const std::string& folded) {
    const std::vector<std::string> w = words(folded);
    if (hasWord(w, "karaoke") || hasWord(w, "tribute") || hasWord(w, "cover") || hasWord(w, "covers")) return true;
    return folded.find("made famous") != std::string::npos || folded.find("in the style of") != std::string::npos ||
           folded.find("originally performed") != std::string::npos;
}

// The first name of a credit and the separators between names (folded text, padded with spaces).
std::vector<std::string> splitArtists(const std::string& folded) {
    std::string s = " " + folded + " ";
    static const char* const seps[] = {" featuring ", " feat ", " ft ", " and ", " with ", " x ", " vs "};
    for (const char* sep : seps) {
        std::size_t p;
        const std::size_t n = std::strlen(sep);
        while ((p = s.find(sep)) != std::string::npos) s.replace(p, n, " \x1f ");
    }
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i <= s.size()) {
        const std::size_t j = s.find('\x1f', i);
        std::string name = trim(s.substr(i, j == std::string::npos ? std::string::npos : j - i));
        if (name.rfind("the ", 0) == 0) name.erase(0, 4);
        if (!name.empty()) out.push_back(name);
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return out;
}

LrclibRecordInfo recordInfo(const pvrjson::Value& rec) {
    LrclibRecordInfo info;
    const pvrjson::Value* id = rec.get("id");
    if (id && id->type == pvrjson::Value::Type::Number) info.id = static_cast<int64_t>(id->number);
    info.track = stringField(rec, "trackName");
    info.artist = stringField(rec, "artistName");
    info.album = stringField(rec, "albumName");
    const pvrjson::Value* d = rec.get("duration");
    if (d && d->type == pvrjson::Value::Type::Number) info.duration = d->number;
    info.synced = !trim(stringField(rec, "syncedLyrics")).empty();
    return info;
}

bool excluded(const std::vector<int64_t>& exclude, int64_t id) {
    return id != 0 && std::find(exclude.begin(), exclude.end(), id) != exclude.end();
}

}  // namespace

// ---------------------------------------------------------------- pure --

bool onlineLyricsAllowed(const std::string& path, bool vaultTrack) {
    if (vaultTrack || path.empty()) return false;
    return !mediaPathPrivate(path);
}

bool onlineLyricsQueryUsable(const OnlineLyricsQuery& q) { return !trim(q.title).empty() && !trim(q.artist).empty(); }

std::string lyricsFoldText(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    auto space = [&] {
        if (!out.empty() && out.back() != ' ') out += ' ';
    };
    for (std::size_t i = 0; i < in.size();) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        if (c < 0x80) {
            ++i;
            if (c >= 'A' && c <= 'Z') out += static_cast<char>(c - 'A' + 'a');
            else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += static_cast<char>(c);
            else if (c == '&' || c == '+') {
                space();
                out += "and ";
            } else if (c == '\'' || c == '`') {
                // (dropped: "don't" -> "dont")
            } else {
                space();
            }
            continue;
        }
        // A UTF-8 sequence: decode its code point.
        unsigned cp = 0;
        std::size_t n = 1;
        if ((c & 0xE0) == 0xC0) cp = c & 0x1F, n = 2;
        else if ((c & 0xF0) == 0xE0) cp = c & 0x0F, n = 3;
        else if ((c & 0xF8) == 0xF0) cp = c & 0x07, n = 4;
        if (i + n > in.size()) n = in.size() - i;
        for (std::size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(in[i + k]) & 0x3F);
        if (cp == 0x2019 || cp == 0x2018 || cp == 0xB4) {
            // a typographic apostrophe: dropped like '
        } else if (cp < 0xC0 || (cp >= 0x2000 && cp <= 0x206F) || cp == 0xD7 || cp == 0xF7) {
            space();  // Latin-1 punctuation / symbols, general punctuation (dashes, quotes, ...)
        } else if (const char* f = foldLatin(cp)) {
            if (*f) out += f;
            else space();
        } else {
            out.append(in, i, n);  // another script: kept as it is (a word character)
        }
        i += n;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

namespace {
// A version word that may still be the same timing ("Radio Edit", "Extended Mix", "Album Version"): a tag
// with it may match the plain record (lrclibMatchScore).
bool lenientVersionWord(const std::string& w) { return w == "edit" || w == "mix" || w == "version" || w == "extended"; }

// An extra whose version words are all lenient ones (at least one): "Radio Edit", "Extended Mix".
bool lenientExtra(const std::vector<std::string>& w) {
    bool any = false;
    for (const std::string& x : w) {
        if (!versionWord(x)) continue;
        if (!lenientVersionWord(x)) return false;
        any = true;
    }
    return any;
}

std::string normTitle(const std::string& s, std::vector<std::string>* versionWords, bool dropLenient) {
    std::string out;
    for (const TitlePart& p : splitTitle(s)) {
        const std::string f = lyricsFoldText(p.text);
        const std::vector<std::string> w = words(f);
        if (p.extra) {
            if (noiseExtra(w)) continue;
            if (dropLenient && lenientExtra(w)) continue;
            if (versionWords) {
                for (const std::string& x : w) {
                    if (versionWord(x)) versionWords->push_back(x);
                }
            }
        }
        if (f.empty()) continue;
        if (!out.empty()) out += ' ';
        out += f;
    }
    return out;
}

std::string cleanTitle(const std::string& s, bool dropLenient) {
    std::string out;
    for (const TitlePart& p : splitTitle(s)) {
        if (p.extra) {
            const std::vector<std::string> w = words(lyricsFoldText(p.text));
            if (noiseExtra(w) || (dropLenient && lenientExtra(w))) continue;
        }
        const std::string t = trim(p.text);
        if (t.empty()) continue;
        if (!out.empty()) out += ' ';
        if (p.extra) {
            // A kept extra goes back in brackets (a " - Live" part reads as "(Live)": the same words).
            out += "(" + t + ")";
        } else {
            out += t;
        }
    }
    return out.empty() ? trim(s) : out;
}
}  // namespace

std::string lyricsNormTitle(const std::string& s, std::vector<std::string>* versionWords) {
    return normTitle(s, versionWords, false);
}

std::string lyricsCleanTitle(const std::string& s) { return cleanTitle(s, false); }

std::string lyricsMainTitle(const std::string& s) { return cleanTitle(s, true); }

std::vector<std::string> lyricsArtistNames(const std::string& s) {
    // "," and ";" separate names too (folding would make them spaces: "Calvin Harris, Dua Lipa").
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i <= s.size()) {
        std::size_t j = s.find_first_of(",;", i);
        const std::string part = s.substr(i, j == std::string::npos ? std::string::npos : j - i);
        for (std::string& n : splitArtists(lyricsFoldText(part))) {
            if (std::find(out.begin(), out.end(), n) == out.end()) out.push_back(std::move(n));
        }
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return out;
}

std::string lyricsPrimaryArtist(const std::string& s) {
    // The separators in the tag's own text (case-insensitive), the first one wins.
    const std::string low = " " + lowerAscii(s) + " ";
    std::size_t cut = std::string::npos;
    static const char* const seps[] = {" feat. ", " feat ", " ft. ", " ft ", " featuring ", " & ", ", ", "; ",
                                       " / ", " x ", " and ", " with ", " vs. ", " vs "};
    for (const char* sep : seps) {
        const std::size_t p = low.find(sep);
        if (p != std::string::npos && p > 0) cut = std::min(cut, p);  // (p - 1 in s: low has a leading space)
    }
    // (low has a leading space: a separator at low[p] starts at s[p - 1].)
    std::string first = cut == std::string::npos ? s : s.substr(0, cut - 1);
    first = trim(first);
    return first.empty() ? trim(s) : first;
}

double lyricsTokenDice(const std::string& a, const std::string& b) {
    std::vector<std::string> A = words(a), B = words(b);
    if (A.empty() && B.empty()) return 1.0;
    if (A.empty() || B.empty()) return 0.0;
    std::sort(A.begin(), A.end());
    std::sort(B.begin(), B.end());
    std::size_t i = 0, j = 0, both = 0;
    while (i < A.size() && j < B.size()) {
        if (A[i] == B[j]) {
            ++both;
            ++i;
            ++j;
        } else if (A[i] < B[j]) {
            ++i;
        } else {
            ++j;
        }
    }
    return 2.0 * static_cast<double>(both) / static_cast<double>(A.size() + B.size());
}

LrclibMatch lrclibMatchScore(const OnlineLyricsQuery& q, const LrclibRecordInfo& rec) {
    LrclibMatch m;
    std::vector<std::string> qv, rv;
    const std::string qt = lyricsNormTitle(q.title, &qv);
    const std::string rt = lyricsNormTitle(rec.track, &rv);
    if (qt.empty() || rt.empty()) return m;
    // A version word on one side only: another recording (karaoke / live / remix / ... always; an edit or
    // a mix only when the record has it and the query does not: a "Radio Edit" tag may match the plain one).
    for (const std::string& w : rv) {
        if (!hasWord(qv, w.c_str())) return m;
    }
    bool lenientOnly = false;  // the query has a lenient version part the record lacks
    for (const std::string& w : qv) {
        if (hasWord(rv, w.c_str())) continue;
        if (!lenientVersionWord(w)) return m;
        lenientOnly = true;
    }
    m.titleSim = lyricsTokenDice(qt, rt);
    // ("Song (Radio Edit)" against "Song": compared without that part, else its words alone sink a short title.)
    if (lenientOnly) m.titleSim = std::max(m.titleSim, lyricsTokenDice(normTitle(q.title, nullptr, true), rt));
    // The artist: the primary name equals one of the record's, or a whole name of the credit does, else
    // the word overlap of the whole credits. One shared word of two names is not enough ("Paul Simon" /
    // "Paul McCartney", "Fire" / "Arcade Fire"): a name's partial overlap counts only between names of
    // three words or more.
    const std::string qaFold = lyricsFoldText(q.artist);
    const std::string raFold = lyricsFoldText(rec.artist);
    if (raFold.empty()) return m;
    if (karaokeArtist(raFold) && !karaokeArtist(qaFold)) return m;
    const std::vector<std::string> qa = lyricsArtistNames(q.artist);
    const std::vector<std::string> ra = lyricsArtistNames(rec.artist);
    if (!qa.empty() && std::find(ra.begin(), ra.end(), qa[0]) != ra.end()) {
        m.artistSim = 1.0;
    } else {
        m.artistSim = lyricsTokenDice(qaFold, raFold);
        for (const std::string& a : qa) {
            for (const std::string& b : ra) {
                if (a == b) {
                    m.artistSim = 1.0;
                } else if (words(a).size() > 2 && words(b).size() > 2) {
                    m.artistSim = std::max(m.artistSim, lyricsTokenDice(a, b));
                }
            }
        }
    }
    const bool knownLength = q.duration > 0.0;
    if (knownLength) {
        if (rec.duration < 0.0) return m;
        m.durationDiff = std::fabs(rec.duration - q.duration);
        if (m.durationDiff > kDurationTolerance) return m;
        if (m.titleSim < 0.75 || m.artistSim < kArtistSimMin) return m;
    } else if (m.titleSim < 0.9 || m.artistSim < 0.8) {
        return m;
    }
    const std::string qal = lyricsNormTitle(q.album), ral = lyricsNormTitle(rec.album);
    const bool albumMatch = !qal.empty() && !ral.empty() && lyricsTokenDice(qal, ral) >= 0.75;
    m.score = 3.0 * m.titleSim + 2.0 * m.artistSim - 0.6 * m.durationDiff + (rec.synced ? 0.25 : 0.0) +
              (albumMatch ? 0.2 : 0.0);
    m.ok = true;
    return m;
}

std::string lrclibUserAgent() {
    std::string v = PIXELVR_VERSION_STRING;
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(0, 1);
    // A version string is a tag or a short hash: keep it to safe characters.
    std::string safe;
    for (char c : v) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-' ||
            c == '_' || c == '+') {
            safe += c;
        }
    }
    if (safe.empty()) safe = "dev";
    return "PixelVRPlayer/" + safe + " (" + kProjectPage + ")";
}

std::string lrclibUrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string lrclibGetUrl(const OnlineLyricsQuery& q) {
    std::string url = std::string(kLrclibBase) + "get?artist_name=" + lrclibUrlEncode(trim(q.artist)) +
                      "&track_name=" + lrclibUrlEncode(trim(q.title));
    const std::string album = trim(q.album);
    if (!album.empty()) url += "&album_name=" + lrclibUrlEncode(album);
    const long secs = std::lround(q.duration);
    if (secs >= 1 && secs <= 3600) url += "&duration=" + std::to_string(secs);
    return url;
}

std::string lrclibSearchUrl(const OnlineLyricsQuery& q) {
    std::string url = std::string(kLrclibBase) + "search?track_name=" + lrclibUrlEncode(trim(q.title));
    const std::string artist = trim(q.artist);
    if (!artist.empty()) url += "&artist_name=" + lrclibUrlEncode(artist);
    return url;
}

OnlineLyricsResult parseLrclibRecord(const std::string& json) {
    pvrjson::Value v;
    if (!pvrjson::parse(json, v) || v.type != pvrjson::Value::Type::Object) {
        OnlineLyricsResult r;
        r.status = OnlineLyricsStatus::Failed;
        return r;
    }
    return fromRecord(v);
}

OnlineLyricsResult parseLrclibRecord(const std::string& json, const OnlineLyricsQuery& q,
                                     const std::vector<int64_t>& exclude) {
    pvrjson::Value v;
    if (!pvrjson::parse(json, v) || v.type != pvrjson::Value::Type::Object) {
        OnlineLyricsResult r;
        r.status = OnlineLyricsStatus::Failed;
        return r;
    }
    OnlineLyricsResult r = fromRecord(v);
    if (r.status != OnlineLyricsStatus::Found && r.status != OnlineLyricsStatus::Instrumental) return r;
    const LrclibRecordInfo info = recordInfo(v);
    if (excluded(exclude, info.id) || !lrclibMatchScore(q, info).ok) {
        OnlineLyricsResult none;
        none.status = OnlineLyricsStatus::NotFound;
        return none;
    }
    return r;
}

OnlineLyricsResult parseLrclibSearch(const std::string& json, const OnlineLyricsQuery& q,
                                     const std::vector<int64_t>& exclude, std::vector<int64_t>* ranked) {
    OnlineLyricsResult r;
    pvrjson::Value v;
    if (!pvrjson::parse(json, v) || v.type != pvrjson::Value::Type::Array) {
        r.status = OnlineLyricsStatus::Failed;
        return r;
    }
    struct Cand {
        std::size_t index;
        LrclibRecordInfo info;
        LrclibMatch m;
    };
    std::vector<Cand> cands;
    for (std::size_t i = 0; i < v.array.size(); ++i) {
        const pvrjson::Value& rec = v.array[i];
        if (rec.type != pvrjson::Value::Type::Object) continue;
        const OnlineLyricsResult one = fromRecord(rec);
        if (one.status != OnlineLyricsStatus::Found && one.status != OnlineLyricsStatus::Instrumental) continue;
        LrclibRecordInfo info = recordInfo(rec);
        info.synced = one.status == OnlineLyricsStatus::Found && one.lyrics.synced;
        if (excluded(exclude, info.id)) continue;
        const LrclibMatch m = lrclibMatchScore(q, info);
        if (!m.ok) continue;
        cands.push_back({i, std::move(info), m});
    }
    // The best score; ties: the smaller length difference (exact, not rounded), synced, the lower id.
    std::stable_sort(cands.begin(), cands.end(), [](const Cand& x, const Cand& y) {
        if (std::fabs(x.m.score - y.m.score) > 1e-9) return x.m.score > y.m.score;
        if (std::fabs(x.m.durationDiff - y.m.durationDiff) > 1e-9) return x.m.durationDiff < y.m.durationDiff;
        if (x.info.synced != y.info.synced) return x.info.synced;
        return x.info.id < y.info.id;
    });
    if (ranked) {
        ranked->clear();
        for (std::size_t i = 0; i < cands.size() && i < 5; ++i) ranked->push_back(cands[i].info.id);
    }
    if (cands.empty()) {
        r.status = OnlineLyricsStatus::NotFound;
        return r;
    }
    return fromRecord(v.array[cands[0].index]);
}

uint64_t onlineLyricsTextHash(const std::string& lyricsText) { return fnv1a(lyricsText); }

std::string ownLyricsNudgeFileName(const std::string& trackPath) { return "nudge-" + hex16(fnv1a(trackPath)) + ".txt"; }

std::string onlineLyricsCacheKey(const OnlineLyricsQuery& q) {
    const long secs = q.duration > 0.0 ? std::lround(q.duration) : 0;
    const std::string norm = lowerAscii(trim(q.artist)) + '\x1f' + lowerAscii(trim(q.title)) + '\x1f' +
                             lowerAscii(trim(q.album)) + '\x1f' + std::to_string(secs);
    return hex16(fnv1a(norm));
}

std::string serializeOnlineLyricsCache(const OnlineLyricsResult& r, int64_t now) {
    const char* status = nullptr;
    switch (r.status) {
        case OnlineLyricsStatus::Found: status = "found"; break;
        case OnlineLyricsStatus::Instrumental: status = "instrumental"; break;
        case OnlineLyricsStatus::NotFound: status = "notfound"; break;
        default: return {};
    }
    const bool synced = r.status == OnlineLyricsStatus::Found && r.lyrics.synced;
    std::string out = "PVRLYRICS 2\nstatus ";
    out += status;
    out += "\ntime " + std::to_string(now) + "\nsynced " + (synced ? "1" : "0") + "\nmatcher " +
           std::to_string(r.recheck ? 1 : kLyricsMatcherVersion) + "\n";
    if (r.id > 0) out += "id " + std::to_string(r.id) + "\n";
    if (r.nudgeMs != 0) out += "nudge " + std::to_string(std::clamp(r.nudgeMs, -kLyricsNudgeMaxMs, kLyricsNudgeMaxMs)) + "\n";
    if (!r.rejected.empty()) {
        out += "rejected ";
        for (std::size_t i = 0; i < r.rejected.size() && i < 64; ++i) {
            if (i) out += ',';
            out += std::to_string(r.rejected[i]);
        }
        out += "\n";
    }
    if (!r.rejectedText.empty()) {
        out += "rejectedtext ";
        for (std::size_t i = 0; i < r.rejectedText.size() && i < 16; ++i) {
            if (i) out += ',';
            out += hex16(r.rejectedText[i]);
        }
        out += "\n";
    }
    out += "---\n";
    if (r.status == OnlineLyricsStatus::Found) out += synced ? toLrc(r.lyrics) : r.lyrics.plain;
    return out;
}

bool parseOnlineLyricsCache(const std::string& text, int64_t now, OnlineLyricsResult& out) {
    std::istringstream in(text);
    std::string line;
    if (!std::getline(in, line) || (line != "PVRLYRICS 1" && line != "PVRLYRICS 2")) return false;
    const bool v1 = line == "PVRLYRICS 1";
    std::string status;
    int64_t time = -1;
    int synced = -1;
    int matcher = v1 ? 1 : 0;
    int64_t id = 0;
    int nudge = 0;
    std::vector<int64_t> rejected;
    std::vector<uint64_t> rejectedText;
    bool body = false;
    while (std::getline(in, line)) {
        if (line == "---") {
            body = true;
            break;
        }
        if (line.rfind("status ", 0) == 0) status = line.substr(7);
        else if (line.rfind("time ", 0) == 0) time = std::strtoll(line.c_str() + 5, nullptr, 10);
        else if (line.rfind("synced ", 0) == 0) synced = line.substr(7) == "1" ? 1 : 0;
        else if (line.rfind("matcher ", 0) == 0) matcher = std::atoi(line.c_str() + 8);
        else if (line.rfind("id ", 0) == 0) id = std::strtoll(line.c_str() + 3, nullptr, 10);
        else if (line.rfind("nudge ", 0) == 0) {
            nudge = std::clamp(std::atoi(line.c_str() + 6), -kLyricsNudgeMaxMs, kLyricsNudgeMaxMs);
        } else if (line.rfind("rejected ", 0) == 0) {
            const char* p = line.c_str() + 9;
            while (*p) {
                char* end = nullptr;
                const long long v = std::strtoll(p, &end, 10);
                if (end == p) break;
                if (v > 0) rejected.push_back(v);
                p = end;
                while (*p == ',' || *p == ' ') ++p;
            }
        } else if (line.rfind("rejectedtext ", 0) == 0) {
            const char* p = line.c_str() + 13;
            while (*p) {
                char* end = nullptr;
                const unsigned long long v = std::strtoull(p, &end, 16);
                if (end == p) break;
                if (v != 0) rejectedText.push_back(static_cast<uint64_t>(v));
                p = end;
                while (*p == ',' || *p == ' ') ++p;
            }
        }
    }
    if (!body || time < 0 || synced < 0) return false;
    const std::size_t cut = text.find("\n---\n");
    const std::string rest = cut == std::string::npos ? std::string() : text.substr(cut + 5);
    OnlineLyricsResult r;
    r.fromCache = true;
    r.id = id;
    r.nudgeMs = nudge;
    r.rejected = std::move(rejected);
    r.rejectedText = std::move(rejectedText);
    int64_t ttl = 0;
    if (status == "found") {
        r.status = OnlineLyricsStatus::Found;
        r.lyrics = synced ? parseLrc(rest) : plainData(rest);
        if (!r.lyrics.available || (synced != 0) != r.lyrics.synced) return false;
        ttl = kFoundTtlSec;
        r.recheck = matcher < kLyricsMatcherVersion;  // an older matcher picked it: checked again once
    } else if (status == "instrumental") {
        r.status = OnlineLyricsStatus::Instrumental;
        ttl = kFoundTtlSec;
    } else if (status == "notfound") {
        r.status = OnlineLyricsStatus::NotFound;
        ttl = kNotFoundTtlSec;
    } else {
        return false;
    }
    // A stamp from the future (a clock set back) counts as fresh only up to a day ahead.
    if (now - time > ttl || time - now > 24 * 3600) return false;
    out = std::move(r);
    return true;
}

std::string defaultOnlineLyricsCacheDir() {
    const char* home = std::getenv("HOME");
    if (!home || !*home) return {};
    return std::string(home) + "/.cache/pixelvr/lyrics";
}

// ---------------------------------------------------------------- HTTP --

#ifdef PIXELVR_HAVE_CURL
namespace {
struct CurlSink {
    std::string* body = nullptr;
    bool overflow = false;
};
size_t curlWrite(char* p, size_t s, size_t n, void* user) {
    auto* sink = static_cast<CurlSink*>(user);
    if (sink->body->size() + s * n > kMaxBody) {
        sink->overflow = true;
        return 0;  // aborts the transfer
    }
    sink->body->append(p, s * n);
    return s * n;
}
int curlProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* cancelled = static_cast<const std::function<bool()>*>(user);
    return (*cancelled && (*cancelled)()) ? 1 : 0;  // non-zero aborts
}
void curlInitOnce() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}
}  // namespace
#endif

int OnlineLyrics::curlFetch(const std::string& url, std::string& body, const std::function<bool()>& cancelled,
                            int& retryAfterSec) {
    retryAfterSec = 0;
    body.clear();
#ifdef PIXELVR_HAVE_CURL
    curlInitOnce();
    CURL* c = curl_easy_init();
    if (!c) return -1;
    CurlSink sink;
    sink.body = &body;
    const std::string ua = lrclibUserAgent();
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
#endif
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, ua.c_str());
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);  // a worker thread: no SIGALRM for DNS timeouts
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 4000L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 5000L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");  // gzip if offered
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curlWrite);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curlProgress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &cancelled);
    struct curl_slist* headers = curl_slist_append(nullptr, "Accept: application/json");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    const CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
#if LIBCURL_VERSION_NUM >= 0x074200
    if (status == 429) {
        curl_off_t ra = 0;
        if (curl_easy_getinfo(c, CURLINFO_RETRY_AFTER, &ra) == CURLE_OK && ra > 0) {
            retryAfterSec = static_cast<int>(std::min<curl_off_t>(ra, 3600));
        }
    }
#endif
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    if (rc == CURLE_ABORTED_BY_CALLBACK || (cancelled && cancelled())) return -2;
    if (rc != CURLE_OK || sink.overflow) return -1;
    return static_cast<int>(status);
#else
    (void)url;
    (void)cancelled;
    return -1;
#endif
}

// ---------------------------------------------------------------- worker --

struct OnlineLyrics::Shared {
    struct Job {
        bool pending = false;
        uint64_t token = 0;
        uint64_t gen = 0;
        OnlineLyricsQuery query;
        bool cacheOnly = false;
        bool force = false;
        bool another = false;
    };
    struct Done {
        bool ready = false;
        uint64_t token = 0;
        OnlineLyricsResult result;
    };
    // Cache edits (no network) on their own small worker, so a running lookup never delays them.
    struct Op {
        enum class Kind { OnlineNudge, Remove, LoadOwnNudge, SaveOwnNudge } kind = Kind::OnlineNudge;
        OnlineLyricsQuery query;
        std::string path;
        int channel = -1;
        uint64_t token = 0;
        int nudgeMs = 0;
    };
    struct NudgeDone {
        bool ready = false;
        uint64_t token = 0;
        int nudgeMs = 0;
    };
    std::string cacheDir;
    Fetcher fetcher;
    std::mutex mutex;
    std::condition_variable cv;
    Job jobs[kChannels];
    Done done[kChannels];
    std::atomic<uint64_t> gen[kChannels];
    std::atomic<bool> stop{false};  // (stored under the lock, read lock-free by the cancel check)
    bool running = false;
    std::vector<Op> ops;
    bool opsRunning = false;
    NudgeDone nudgeDone[kChannels];
    std::mutex cacheMutex;  // an entry's read-modify-write (the lookup and the cache edits)
    int fetches = 0;
    int writes = 0;
    std::chrono::steady_clock::time_point lastFetch{};
    std::chrono::steady_clock::time_point retryUntil{};

    static void run(const std::shared_ptr<Shared>& self);
    static void runOps(const std::shared_ptr<Shared>& self);
    void pushOp(Op op);
    void doOp(const Op& op);
    OnlineLyricsResult lookup(const Job& job, const std::function<bool()>& cancelled);
    bool readCache(const std::string& key, OnlineLyricsResult& out);
    // The entry's id, nudge and rejected records, whatever its status or age (false: no entry).
    bool readCacheMeta(const std::string& key, OnlineLyricsResult& meta, std::string* lyricsText = nullptr);
    void writeCache(const std::string& key, const OnlineLyricsResult& r);
    void pruneCache();
    int fetch(const std::string& url, std::string& body, const std::function<bool()>& cancelled);
};

OnlineLyrics::OnlineLyrics(std::string cacheDir) : OnlineLyrics(std::move(cacheDir), &OnlineLyrics::curlFetch) {}

OnlineLyrics::OnlineLyrics(std::string cacheDir, Fetcher fetcher) : shared_(std::make_shared<Shared>()) {
    shared_->cacheDir = std::move(cacheDir);
    shared_->fetcher = std::move(fetcher);
    std::thread([s = shared_] { Shared::run(s); }).detach();
    std::thread([s = shared_] { Shared::runOps(s); }).detach();
}

OnlineLyrics::~OnlineLyrics() {
    {
        std::lock_guard<std::mutex> lk(shared_->mutex);
        shared_->stop.store(true);
        for (int i = 0; i < kChannels; ++i) shared_->gen[i].fetch_add(1);
    }
    shared_->cv.notify_all();
    // The worker is detached, but no TLS transfer may still run while the process tears down (static
    // destructors, OpenSSL's atexit handler, the logger): a running lookup sees `stop` within about a
    // second (curl's progress callback, the pacing sleep), so wait for it that long at most.
    std::unique_lock<std::mutex> lk(shared_->mutex);
    shared_->cv.wait_for(lk, std::chrono::milliseconds(1500),
                         [&] { return !shared_->running && !shared_->opsRunning && shared_->ops.empty(); });
}

void OnlineLyrics::request(int channel, uint64_t token, const OnlineLyricsQuery& q, bool cacheOnly, bool force,
                           bool another) {
    if (channel < 0 || channel >= kChannels) return;
    Shared& s = *shared_;
    {
        std::lock_guard<std::mutex> lk(s.mutex);
        Shared::Job& j = s.jobs[channel];
        j.pending = true;
        j.token = token;
        j.gen = s.gen[channel].fetch_add(1) + 1;  // cancels a running lookup of this channel
        j.query = q;
        j.cacheOnly = cacheOnly && !another;
        j.force = force || another;
        j.another = another;
        s.done[channel].ready = false;
    }
    s.cv.notify_all();
}

void OnlineLyrics::Shared::pushOp(Op op) {
    {
        std::lock_guard<std::mutex> lk(mutex);
        // A newer nudge for the same entry replaces a queued one (a few quick presses: one write).
        if (op.kind == Op::Kind::OnlineNudge || op.kind == Op::Kind::SaveOwnNudge) {
            for (Op& o : ops) {
                if (o.kind == op.kind && o.path == op.path &&
                    onlineLyricsCacheKey(o.query) == onlineLyricsCacheKey(op.query)) {
                    o.nudgeMs = op.nudgeMs;
                    return;
                }
            }
        }
        ops.push_back(std::move(op));
    }
    cv.notify_all();
}

void OnlineLyrics::saveOnlineNudge(const OnlineLyricsQuery& q, int nudgeMs) {
    if (!onlineLyricsQueryUsable(q)) return;
    Shared::Op op;
    op.kind = Shared::Op::Kind::OnlineNudge;
    op.query = q;
    op.nudgeMs = std::clamp(nudgeMs, -kLyricsNudgeMaxMs, kLyricsNudgeMaxMs);
    shared_->pushOp(std::move(op));
}

void OnlineLyrics::removeOnline(const OnlineLyricsQuery& q) {
    if (!onlineLyricsQueryUsable(q)) return;
    Shared::Op op;
    op.kind = Shared::Op::Kind::Remove;
    op.query = q;
    shared_->pushOp(std::move(op));
}

void OnlineLyrics::loadOwnNudge(int channel, uint64_t token, const std::string& trackPath) {
    if (channel < 0 || channel >= kChannels || trackPath.empty()) return;
    {
        std::lock_guard<std::mutex> lk(shared_->mutex);
        shared_->nudgeDone[channel].ready = false;
    }
    Shared::Op op;
    op.kind = Shared::Op::Kind::LoadOwnNudge;
    op.path = trackPath;
    op.channel = channel;
    op.token = token;
    shared_->pushOp(std::move(op));
}

void OnlineLyrics::saveOwnNudge(const std::string& trackPath, int nudgeMs) {
    if (trackPath.empty()) return;
    Shared::Op op;
    op.kind = Shared::Op::Kind::SaveOwnNudge;
    op.path = trackPath;
    op.nudgeMs = std::clamp(nudgeMs, -kLyricsNudgeMaxMs, kLyricsNudgeMaxMs);
    shared_->pushOp(std::move(op));
}

bool OnlineLyrics::takeOwnNudge(int channel, uint64_t& token, int& nudgeMs) {
    if (channel < 0 || channel >= kChannels) return false;
    std::lock_guard<std::mutex> lk(shared_->mutex);
    Shared::NudgeDone& d = shared_->nudgeDone[channel];
    if (!d.ready) return false;
    d.ready = false;
    token = d.token;
    nudgeMs = d.nudgeMs;
    return true;
}

void OnlineLyrics::cancel(int channel) {
    if (channel < 0 || channel >= kChannels) return;
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    s.jobs[channel].pending = false;
    s.gen[channel].fetch_add(1);
    s.done[channel].ready = false;
}

bool OnlineLyrics::take(int channel, uint64_t& token, OnlineLyricsResult& out) {
    if (channel < 0 || channel >= kChannels) return false;
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    Shared::Done& d = s.done[channel];
    if (!d.ready) return false;
    d.ready = false;
    token = d.token;
    out = std::move(d.result);
    return true;
}

bool OnlineLyrics::waitIdleForTest(int timeoutMs) {
    Shared& s = *shared_;
    std::unique_lock<std::mutex> lk(s.mutex);
    return s.cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] {
        if (s.running || s.opsRunning || !s.ops.empty()) return false;
        for (const Shared::Job& j : s.jobs) {
            if (j.pending) return false;
        }
        return true;
    });
}

int OnlineLyrics::fetchCountForTest() {
    std::lock_guard<std::mutex> lk(shared_->mutex);
    return shared_->fetches;
}

void OnlineLyrics::Shared::run(const std::shared_ptr<Shared>& self) {
    Shared& s = *self;
    int next = 0;  // round robin over the channels
    for (;;) {
        Job job;
        int channel = -1;
        {
            std::unique_lock<std::mutex> lk(s.mutex);
            s.cv.wait(lk, [&] {
                if (s.stop.load()) return true;
                for (const Job& j : s.jobs) {
                    if (j.pending) return true;
                }
                return false;
            });
            if (s.stop.load()) return;
            for (int k = 0; k < kChannels; ++k) {
                const int c = (next + k) % kChannels;
                if (s.jobs[c].pending) {
                    channel = c;
                    break;
                }
            }
            if (channel < 0) continue;
            next = (channel + 1) % kChannels;
            job = s.jobs[channel];
            s.jobs[channel].pending = false;
            s.running = true;
        }
        const uint64_t myGen = job.gen;
        const std::shared_ptr<Shared> keep = self;
        const std::function<bool()> cancelled = [keep, channel, myGen] {
            return keep->stop.load() || keep->gen[channel].load() != myGen;
        };
        OnlineLyricsResult r = s.lookup(job, cancelled);
        {
            std::lock_guard<std::mutex> lk(s.mutex);
            s.running = false;
            if (!s.stop.load() && s.gen[channel].load() == myGen) {
                s.done[channel].ready = true;
                s.done[channel].token = job.token;
                s.done[channel].result = std::move(r);
            }
        }
        s.cv.notify_all();
    }
}

int OnlineLyrics::Shared::fetch(const std::string& url, std::string& body, const std::function<bool()>& cancelled) {
    // Sequential and paced (LRCLIB asks for 200-500 ms between requests), and a 429's Retry-After (plus
    // up to 30 % jitter) is respected: nothing is sent before it has passed.
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(mutex);
        if (now < retryUntil) return 429;
    }
    const auto gap = std::chrono::milliseconds(400);
    if (lastFetch.time_since_epoch().count() != 0 && now - lastFetch < gap) {
        const auto until = lastFetch + gap;
        while (std::chrono::steady_clock::now() < until) {
            if (cancelled()) return -2;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    if (cancelled()) return -2;
    lastFetch = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(mutex);
        ++fetches;
    }
    int retryAfter = 0;
    const int status = fetcher ? fetcher(url, body, cancelled, retryAfter) : -1;
    if (status == 429) {
        const int base = std::max(retryAfter, 30);
        const int jitter = static_cast<int>(static_cast<unsigned>(std::rand()) % static_cast<unsigned>(base * 3 / 10 + 1));
        std::lock_guard<std::mutex> lk(mutex);
        retryUntil = std::chrono::steady_clock::now() + std::chrono::seconds(base + jitter);
    }
    return status;
}

namespace {
// What the cache stores as an entry's lyrics (compared to tell a record without an id apart).
std::string bodyText(const OnlineLyricsResult& r) {
    if (r.status != OnlineLyricsStatus::Found) return {};
    return r.lyrics.synced ? toLrc(r.lyrics) : r.lyrics.plain;
}
}  // namespace

OnlineLyricsResult OnlineLyrics::Shared::lookup(const Job& job, const std::function<bool()>& cancelled) {
    OnlineLyricsResult r;
    if (!onlineLyricsQueryUsable(job.query)) return r;  // None (a title and an artist are needed)
    const std::string key = onlineLyricsCacheKey(job.query);
    OnlineLyricsResult cached;
    if (!job.another && readCache(key, cached)) {
        const bool askAgain = (job.force && cached.status == OnlineLyricsStatus::NotFound) ||
                              (cached.recheck && !job.cacheOnly);  // an older matcher's pick: checked once
        if (!askAgain) return cached;
    }
    if (job.cacheOnly || cancelled()) return r;  // None: nothing cached, nothing sent

    // Never picked: the records rejected before ("Wrong lyrics"; those without an id by their text), and
    // with Try another match the one shown now (an entry without an id: its lyrics text stands for it).
    OnlineLyricsResult meta;
    std::string shownText;
    const bool haveMeta = readCacheMeta(key, meta, &shownText);
    std::vector<int64_t> exclude = haveMeta ? meta.rejected : std::vector<int64_t>{};
    std::vector<uint64_t> excludeHashes = haveMeta ? meta.rejectedText : std::vector<uint64_t>{};
    std::string excludeText;
    const bool replacing = job.another && haveMeta && meta.status == OnlineLyricsStatus::Found;
    if (replacing) {
        if (meta.id > 0) exclude.push_back(meta.id);
        else excludeText = shownText;
    }
    const std::string shownNoId = excludeText;  // (kept as a rejected text once a replacement is taken)
    auto isRejectedText = [&](const OnlineLyricsResult& x) {
        if (x.status != OnlineLyricsStatus::Found) return false;
        const std::string t = bodyText(x);
        if (!excludeText.empty() && t == excludeText) return true;
        return !excludeHashes.empty() &&
               std::find(excludeHashes.begin(), excludeHashes.end(), onlineLyricsTextHash(t)) != excludeHashes.end();
    };
    // The exact lookup (/api/get) gets the tag's own artist and title (LRCLIB's signature match: a
    // duo's "Simon & Garfunkel" is one act there); the search gets the title without noise parts
    // (remaster, feat. ...) and the primary artist, then the variants below while nothing is found.
    OnlineLyricsQuery getQ = job.query;
    getQ.title = trim(job.query.title);
    getQ.artist = trim(job.query.artist);
    OnlineLyricsQuery sendQ = job.query;
    sendQ.title = lyricsCleanTitle(job.query.title);
    sendQ.artist = lyricsPrimaryArtist(job.query.artist);
    const char* via = "search";
    auto finish = [&](OnlineLyricsResult res) {
        std::lock_guard<std::mutex> lk(cacheMutex);
        OnlineLyricsResult now;
        std::string nowText;
        const bool haveNow = readCacheMeta(key, now, &nowText);
        res.rejected = exclude;
        res.rejectedText = excludeHashes;
        if (!shownNoId.empty()) {
            const uint64_t h = onlineLyricsTextHash(shownNoId);
            if (std::find(res.rejectedText.begin(), res.rejectedText.end(), h) == res.rejectedText.end()) {
                res.rejectedText.push_back(h);
            }
        }
        if (haveNow) {
            for (int64_t id : now.rejected) {
                if (std::find(res.rejected.begin(), res.rejected.end(), id) == res.rejected.end()) res.rejected.push_back(id);
            }
            for (uint64_t h : now.rejectedText) {
                if (std::find(res.rejectedText.begin(), res.rejectedText.end(), h) == res.rejectedText.end()) {
                    res.rejectedText.push_back(h);
                }
            }
            // The same record again (a recheck): its timing nudge stays.
            const bool same = now.status == OnlineLyricsStatus::Found && res.status == OnlineLyricsStatus::Found &&
                              ((res.id > 0 && now.id == res.id) || (now.id == 0 && bodyText(res) == nowText));
            if (same && !job.another) res.nudgeMs = now.nudgeMs;
        }
        res.recheck = false;
        PIXELVR_LOG_INFO("Lyrics online: %s", res.status == OnlineLyricsStatus::NotFound ? "none found"
                                              : res.status == OnlineLyricsStatus::Instrumental ? "found (instrumental)"
                                              : res.lyrics.synced ? (std::string(via) == "get" ? "found (synced, exact)" : "found (synced)")
                                                                  : "found (plain)");
        writeCache(key, res);
        return res;
    };
    // Try another match and nothing else: the entry stays as it was (the lyrics shown, nothing marked
    // rejected): the App puts those lyrics back. The rejection is kept only with a replacement.
    auto noOther = [&](OnlineLyricsResult res) {
        PIXELVR_LOG_INFO("Lyrics online: no other match");
        return res;
    };

    std::string body;
    // 1. The exact match.
    int st = fetch(lrclibGetUrl(getQ), body, cancelled);
    if (st == -2) return {};
    if (st == 200) {
        // (Checked by the matcher too: an exact answer for another version is not taken.)
        r = parseLrclibRecord(body, job.query, exclude);
        if (r.status == OnlineLyricsStatus::Found || r.status == OnlineLyricsStatus::Instrumental) {
            if (!isRejectedText(r)) {
                via = "get";
                return finish(std::move(r));
            }
            if (r.id > 0) exclude.push_back(r.id);
        }
    } else if (st != 404 && st != 400) {  // (not found or not accepted: the search below may still find it)
        PIXELVR_LOG_INFO("Lyrics online: lookup failed (%s %d)", st < 0 ? "network" : "HTTP", st);
        r = {};
        r.status = OnlineLyricsStatus::Failed;
        return r;
    }
    // 2. The search, ranked by the matcher. While it finds nothing: the title without its edit / mix /
    // version parts ("Song (Radio Edit)" -> "Song"), the full tag title, the full artist credit.
    auto search = [&](const OnlineLyricsQuery& sq, OnlineLyricsResult& out) {
        body.clear();
        const int code = fetch(lrclibSearchUrl(sq), body, cancelled);
        if (code != 200) return code;
        out = parseLrclibSearch(body, job.query, exclude);
        for (int k = 0; k < 4 && isRejectedText(out) && out.id > 0; ++k) {
            exclude.push_back(out.id);
            out = parseLrclibSearch(body, job.query, exclude);
        }
        return 200;
    };
    if (cancelled()) return {};
    st = search(sendQ, r);
    if (st == -2) return {};
    if (st != 200) {
        PIXELVR_LOG_INFO("Lyrics online: search failed (%s %d)", st < 0 ? "network" : "HTTP", st);
        r = {};
        r.status = OnlineLyricsStatus::Failed;
        return r;
    }
    if (r.status == OnlineLyricsStatus::Failed) {
        PIXELVR_LOG_INFO("Lyrics online: search answer not understood");
        return r;
    }
    std::vector<OnlineLyricsQuery> more;
    const auto addVariant = [&](OnlineLyricsQuery v) {
        if (v.title.empty() || v.artist.empty()) return;
        if (v.title == sendQ.title && v.artist == sendQ.artist) return;
        for (const OnlineLyricsQuery& m : more) {
            if (m.title == v.title && m.artist == v.artist) return;
        }
        more.push_back(std::move(v));
    };
    OnlineLyricsQuery v = sendQ;
    v.title = lyricsMainTitle(job.query.title);
    addVariant(v);
    v.title = trim(job.query.title);
    addVariant(v);
    v = sendQ;
    v.artist = trim(job.query.artist);
    addVariant(v);
    for (const OnlineLyricsQuery& mq : more) {
        if (r.status != OnlineLyricsStatus::NotFound) break;
        if (cancelled()) return {};
        OnlineLyricsResult r2;
        const int st2 = search(mq, r2);
        if (st2 == -2) return {};
        if (st2 == 200 && r2.status != OnlineLyricsStatus::Failed) r = std::move(r2);
        else break;  // (a failed request: what was found so far stands)
    }
    if (replacing && r.status == OnlineLyricsStatus::NotFound) return noOther(std::move(r));
    return finish(std::move(r));
}

void OnlineLyrics::Shared::runOps(const std::shared_ptr<Shared>& self) {
    Shared& s = *self;
    for (;;) {
        Op op;
        {
            std::unique_lock<std::mutex> lk(s.mutex);
            s.cv.wait(lk, [&] { return s.stop.load() || !s.ops.empty(); });
            if (s.ops.empty()) return;  // (stopped; queued edits are still written first: they are quick)
            op = std::move(s.ops.front());
            s.ops.erase(s.ops.begin());
            s.opsRunning = true;
        }
        s.doOp(op);
        {
            std::lock_guard<std::mutex> lk(s.mutex);
            s.opsRunning = false;
        }
        s.cv.notify_all();
    }
}

void OnlineLyrics::Shared::doOp(const Op& op) {
    if (cacheDir.empty()) {
        if (op.kind == Op::Kind::LoadOwnNudge) {
            std::lock_guard<std::mutex> lk(mutex);
            nudgeDone[op.channel] = {true, op.token, 0};
        }
        return;
    }
    std::error_code ec;
    switch (op.kind) {
        case Op::Kind::OnlineNudge: {
            const std::string key = onlineLyricsCacheKey(op.query);
            std::lock_guard<std::mutex> lk(cacheMutex);
            OnlineLyricsResult r;
            if (!readCache(key, r) || r.status != OnlineLyricsStatus::Found) return;
            r.nudgeMs = op.nudgeMs;
            writeCache(key, r);
            return;
        }
        case Op::Kind::Remove: {
            const std::string key = onlineLyricsCacheKey(op.query);
            std::lock_guard<std::mutex> lk(cacheMutex);
            OnlineLyricsResult meta;
            OnlineLyricsResult r;
            std::string shownText;
            r.status = OnlineLyricsStatus::NotFound;
            if (readCacheMeta(key, meta, &shownText)) {
                r.rejected = meta.rejected;
                r.rejectedText = meta.rejectedText;
                if (meta.status == OnlineLyricsStatus::Found && meta.id > 0 &&
                    std::find(r.rejected.begin(), r.rejected.end(), meta.id) == r.rejected.end()) {
                    r.rejected.push_back(meta.id);
                } else if (meta.status == OnlineLyricsStatus::Found && meta.id <= 0 && !shownText.empty()) {
                    // (A v1 entry has no id: its lyrics text is kept as rejected instead.)
                    const uint64_t h = onlineLyricsTextHash(shownText);
                    if (std::find(r.rejectedText.begin(), r.rejectedText.end(), h) == r.rejectedText.end()) {
                        r.rejectedText.push_back(h);
                    }
                }
            }
            PIXELVR_LOG_INFO("Lyrics online: lyrics removed by the user");
            writeCache(key, r);
            return;
        }
        case Op::Kind::LoadOwnNudge: {
            int ms = 0;
            std::ifstream f(cacheDir + "/" + ownLyricsNudgeFileName(op.path), std::ios::binary);
            std::string head;
            if (f && std::getline(f, head) && head == "PVRNUDGE 1") {
                std::string v;
                if (std::getline(f, v)) ms = std::clamp(std::atoi(v.c_str()), -kLyricsNudgeMaxMs, kLyricsNudgeMaxMs);
            }
            std::lock_guard<std::mutex> lk(mutex);
            if (op.channel >= 0 && op.channel < kChannels) nudgeDone[op.channel] = {true, op.token, ms};
            return;
        }
        case Op::Kind::SaveOwnNudge: {
            const std::string path = cacheDir + "/" + ownLyricsNudgeFileName(op.path);
            if (op.nudgeMs == 0) {
                fs::remove(path, ec);
                return;
            }
            fs::create_directories(cacheDir, ec);
            const std::string tmp = path + ".tmp";
            {
                std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
                if (!f) return;
                f << "PVRNUDGE 1\n" << op.nudgeMs << "\n";
            }
            fs::rename(tmp, path, ec);
            if (ec) fs::remove(tmp, ec);
            return;
        }
    }
}

bool OnlineLyrics::Shared::readCacheMeta(const std::string& key, OnlineLyricsResult& meta, std::string* lyricsText) {
    if (cacheDir.empty()) return false;
    std::ifstream f(cacheDir + "/" + key + ".lrcache", std::ios::binary);
    if (!f) return false;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (text.size() > kMaxBody) return false;
    // Read at the entry's own time: its age does not matter here.
    const std::size_t t = text.find("\ntime ");
    if (t == std::string::npos) return false;
    const int64_t time = std::strtoll(text.c_str() + t + 6, nullptr, 10);
    if (!parseOnlineLyricsCache(text, time, meta)) return false;
    if (lyricsText) {
        const std::size_t cut = text.find("\n---\n");
        *lyricsText = cut == std::string::npos ? std::string() : text.substr(cut + 5);
    }
    return true;
}

bool OnlineLyrics::Shared::readCache(const std::string& key, OnlineLyricsResult& out) {
    if (cacheDir.empty()) return false;
    std::ifstream f(cacheDir + "/" + key + ".lrcache", std::ios::binary);
    if (!f) return false;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (text.size() > kMaxBody) return false;
    return parseOnlineLyricsCache(text, unixNow(), out);
}

void OnlineLyrics::Shared::writeCache(const std::string& key, const OnlineLyricsResult& r) {
    if (cacheDir.empty()) return;
    const std::string text = serializeOnlineLyricsCache(r, unixNow());
    if (text.empty()) return;
    std::error_code ec;
    fs::create_directories(cacheDir, ec);
    const std::string path = cacheDir + "/" + key + ".lrcache";
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f << text;
        if (!f) {
            f.close();
            fs::remove(tmp, ec);
            return;
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) fs::remove(tmp, ec);
    if (++writes % 50 == 1) pruneCache();
}

// Keeps the folder small: at most 3000 entries, the oldest go first.
void OnlineLyrics::Shared::pruneCache() {
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    for (const auto& e : fs::directory_iterator(cacheDir, ec)) {
        if (e.path().extension() != ".lrcache") continue;
        std::error_code ec2;
        files.emplace_back(e.last_write_time(ec2), e.path());
    }
    constexpr std::size_t kMax = 3000;
    if (files.size() <= kMax) return;
    std::sort(files.begin(), files.end());
    for (std::size_t i = 0; i + kMax < files.size(); ++i) fs::remove(files[i].second, ec);
}

}  // namespace pixelvr
