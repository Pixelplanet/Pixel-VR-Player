#include "app/music_index.hpp"

#include "app/music_queue.hpp"  // musicRemoteProbeShouldWait: the queue's own rule for tag reads on shares
#include "app/vault_manager.hpp"
#include "media/cover_art.hpp"
#include "media/folder_scan.hpp"
#include "media/media_engine.hpp"  // RemoteFolderLister
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"
#include "util/file_copy.hpp"
#include "util/logging.hpp"
#include "util/media_files.hpp"
#include "util/sdcard.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <thread>
#include <unordered_set>
#include <utility>

namespace pixelvr {
namespace fs = std::filesystem;

// ---- text -----------------------------------------------------------------------------------------------

namespace {

// Base letters of Latin letters with diacritics, one character per code point: a lower-case letter, '.' =
// left alone, or one of A (ae) O (oe) S (ss) T (th) I (ij). Made from the Unicode character names.
constexpr char kLatinC0[] =  // U+00C0 .. U+024F
    "aaaaaaAceeeeiiiidnooooo.ouuuuyTSaaaaaaAceeeeiiiidnooooo.ouuuuyTy"
    "aaaaaaccccccccddddeeeeeeeeeegggggggghhhhiiiiiiiiiiIIjjkkklllllll"
    "lllnnnnnnn..ooooooOOrrrrrrssssssssttttttuuuuuuuuuuuuwwyyyzzzzzzs"
    "bbbb...cc.ddd....ffg...ikkl..nnooo..pp.....ttttuu.vyyzz........."
    ".....d..l..n.aaiioouuuuuuuuuu.aaaaAAggggkkoooo..j.d.gg..nnaaAAoo"
    "aaaaeeeeiiiioooorrrruuuusstt..hhnd..zzaaeeooooooooyylnt...acclts"
    "z..b..eejj.qrryy";
constexpr char kLatin1E00[] =  // U+1E00 .. U+1EFF
    "aabbbbbbccddddddddddeeeeeeeeeeffgghhhhhhhhhhiiiikkkkkkllllllllmm"
    "mmmmnnnnnnnnoooooooopppprrrrrrrrssssssssssttttttttuuuuuuuuuuvvvv"
    "wwwwwwwwwwxxxxyyzzzzzzhtwyas..S.aaaaaaaaaaaaaaaaaaaaaaaaeeeeeeee"
    "eeeeeeeeiiiioooooooooooooooooooooooouuuuuuuuuuuuuuyyyyyyyy....yy";
static_assert(sizeof(kLatinC0) == 0x250 - 0xC0 + 1 && sizeof(kLatin1E00) == 0x100 + 1);

// The next code point at `i` (moved on); -1 for a byte that is not valid UTF-8 (one byte skipped).
int32_t nextCodePoint(std::string_view s, std::size_t& i) {
    const auto b = static_cast<unsigned char>(s[i]);
    const int n = b < 0x80 ? 0 : (b >= 0xC2 && b < 0xE0) ? 1 : (b & 0xF0) == 0xE0 ? 2 : (b >= 0xF0 && b < 0xF5) ? 3 : -1;
    ++i;
    if (n == 0) return b;
    if (n < 0 || i + static_cast<std::size_t>(n) > s.size()) return -1;
    int32_t cp = b & (0x3F >> n);
    for (int k = 0; k < n; ++k) {
        const auto c = static_cast<unsigned char>(s[i + static_cast<std::size_t>(k)]);
        if ((c & 0xC0) != 0x80) return -1;
        cp = (cp << 6) | (c & 0x3F);
    }
    if ((n == 2 && cp < 0x800) || (n == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp < 0xE000)) return -1;
    i += static_cast<std::size_t>(n);
    return cp;
}

void appendUtf8(std::string& out, int32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

bool combiningMark(int32_t cp) {
    return (cp >= 0x300 && cp < 0x370) || (cp >= 0x483 && cp < 0x488) || (cp >= 0x1AB0 && cp < 0x1B00) ||
           (cp >= 0x1DC0 && cp < 0x1E00) || (cp >= 0x20D0 && cp < 0x2100) || (cp >= 0xFE20 && cp < 0xFE30);
}

// Greek and Cyrillic: lower case, accents off.
int32_t foldGreekCyrillic(int32_t cp) {
    switch (cp) {
        case 0x386: case 0x3AC: return 0x3B1;
        case 0x388: case 0x3AD: return 0x3B5;
        case 0x389: case 0x3AE: return 0x3B7;
        case 0x38A: case 0x3AF: case 0x3AA: case 0x3CA: case 0x390: return 0x3B9;
        case 0x38C: case 0x3CC: return 0x3BF;
        case 0x38E: case 0x3CD: case 0x3AB: case 0x3CB: case 0x3B0: return 0x3C5;
        case 0x38F: case 0x3CE: return 0x3C9;
        case 0x3C2: return 0x3C3;  // final sigma
        default: break;
    }
    if (cp >= 0x391 && cp <= 0x3A9) return cp + 0x20;
    if (cp >= 0x400 && cp <= 0x40F) cp += 0x50;
    else if (cp >= 0x410 && cp <= 0x42F) cp += 0x20;
    else if (cp >= 0x460 && cp <= 0x52F && !(cp >= 0x482 && cp <= 0x489) && !(cp >= 0x4C0 && cp <= 0x4CF)) cp |= 1;
    switch (cp) {
        case 0x450: case 0x451: return 0x435;  // ѐ ё -> е
        case 0x439: case 0x45D: return 0x438;  // й ѝ -> и
        case 0x453: return 0x433;
        case 0x457: return 0x456;
        case 0x45C: return 0x43A;
        case 0x45E: return 0x443;
        default: return cp;
    }
}

}  // namespace

std::string musicFold(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const auto b = static_cast<unsigned char>(text[i]);
        if (b < 0x80) {
            ++i;
            out += b >= 'A' && b <= 'Z' ? static_cast<char>(b + 0x20) : (b < 0x20 || b == 0x7F) ? ' ' : static_cast<char>(b);
            continue;
        }
        int32_t cp = nextCodePoint(text, i);
        if (cp < 0) {
            out += '?';
            continue;
        }
        char base = '.';
        if (cp >= 0xC0 && cp < 0x250) base = kLatinC0[cp - 0xC0];
        else if (cp >= 0x1E00 && cp < 0x1F00) base = kLatin1E00[cp - 0x1E00];
        if (base != '.') {
            switch (base) {
                case 'A': out += "ae"; break;
                case 'O': out += "oe"; break;
                case 'S': out += "ss"; break;
                case 'T': out += "th"; break;
                case 'I': out += "ij"; break;
                default: out += base; break;
            }
            continue;
        }
        if (cp < 0xA0 || combiningMark(cp) || (cp >= 0x200B && cp <= 0x200F) || cp == 0xAD || cp == 0xFEFF) continue;
        if (cp >= 0xFF01 && cp <= 0xFF5E) {  // full-width ASCII
            const char c = static_cast<char>(cp - 0xFEE0);
            out += c >= 'A' && c <= 'Z' ? static_cast<char>(c + 0x20) : c;
            continue;
        }
        switch (cp) {
            case 0xA0: case 0x2002: case 0x2003: case 0x2009: case 0x202F: case 0x3000: out += ' '; continue;
            case 0x2018: case 0x2019: case 0x2BC: case 0xB4: out += '\''; continue;
            case 0x201C: case 0x201D: case 0x201E: out += '"'; continue;
            case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: out += '-'; continue;
            case 0x2026: out += "..."; continue;
            case 0x18F: cp = 0x259; break;  // Ə
            case 0x14A: cp = 0x14B; break;  // Ŋ
            default: break;
        }
        appendUtf8(out, cp >= 0x370 && cp < 0x530 ? foldGreekCyrillic(cp) : cp);
    }
    return out;
}

namespace {
// The natural-order key of an already folded text: a run of digits becomes '0', its length without
// leading zeros, its digits (so longer numbers sort later, whatever their size).
std::string naturalKey(std::string_view folded) {
    std::string out;
    out.reserve(folded.size() + 8);
    auto digit = [](char c) { return c >= '0' && c <= '9'; };
    for (std::size_t i = 0; i < folded.size();) {
        if (!digit(folded[i])) {
            out += folded[i++];
            continue;
        }
        while (i < folded.size() && folded[i] == '0') ++i;
        std::size_t e = i;
        while (e < folded.size() && digit(folded[e])) ++e;
        out += '0';
        out += static_cast<char>(std::min<std::size_t>(e - i, 255));
        out.append(folded, i, e - i);
        i = e;
    }
    return out;
}

// A tag or file name for display: valid UTF-8 (anything else is read as Latin-1, as old ID3v1 tags are),
// no control characters, trimmed, of a sane length.
std::string cleanText(std::string_view s) {
    constexpr std::size_t kMax = 512;
    bool valid = true;
    for (std::size_t i = 0; i < s.size() && valid;) valid = nextCodePoint(s, i) >= 0;
    std::string out;
    for (std::size_t i = 0; i < s.size() && out.size() < kMax;) {
        const int32_t cp = valid ? nextCodePoint(s, i) : static_cast<unsigned char>(s[i++]);
        appendUtf8(out, cp < 0x20 || (cp >= 0x7F && cp < 0xA0) ? ' ' : cp);
    }
    const std::size_t a = out.find_first_not_of(' ');
    if (a == std::string::npos) return {};
    return out.substr(a, out.find_last_not_of(' ') - a + 1);
}

uint64_t fnv64(std::string_view s) {
    uint64_t h = 1469598103934665603ull;
    for (const char c : s) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    return h;
}
}  // namespace

std::string musicSortKey(std::string_view text) { return naturalKey(musicFold(text)); }

// ---- library --------------------------------------------------------------------------------------------

namespace {

constexpr std::string_view kVarious = "Various Artists";

std::string_view folderPart(std::string_view path) {
    const std::size_t cut = path.find_last_of('/');
    return cut == std::string_view::npos ? std::string_view() : path.substr(0, cut);
}
std::string_view namePart(std::string_view path) {
    const std::size_t cut = path.find_last_of('/');
    return cut == std::string_view::npos ? path : path.substr(cut + 1);
}
std::string_view stemPart(std::string_view path) {
    const std::string_view name = namePart(path);
    const std::size_t dot = name.find_last_of('.');
    return dot == std::string_view::npos || dot == 0 ? name : name.substr(0, dot);
}

// "CD1", "Disc 02", "disk-3": the disc number of an album's sub-folder, 0 for any other name.
int discFolder(std::string_view name) {
    std::string s;
    for (const char c : name) s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::size_t i = 0;
    for (const std::string_view word : {"cd", "disc", "disk"}) {
        if (s.compare(0, word.size(), word) == 0) i = word.size();
    }
    if (i == 0) return 0;
    while (i < s.size() && std::strchr(" _-.#", s[i]) != nullptr) ++i;
    const std::size_t digits = i;
    int n = 0;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) n = n * 10 + (s[i] - '0');
    return i > digits && i - digits <= 2 && i == s.size() ? n : 0;
}

// The main artist of "A feat. B", "A ft. B", "A (featuring B)" and of a list "A; B".
std::string_view primaryArtist(std::string_view artist) {
    std::string low(artist);
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::size_t cut = low.size();
    for (const std::string_view mark : {";", " feat. ", " feat ", " ft. ", " ft ", " featuring ", "(feat", "(ft",
                                        "(with ", "[feat", "[ft"}) {
        const std::size_t p = low.find(mark);
        if (p != std::string::npos && p > 0) cut = std::min(cut, p);
    }
    std::string_view out = artist.substr(0, cut);
    while (!out.empty() && out.back() == ' ') out.remove_suffix(1);
    return out.empty() ? artist : out;
}

bool isVarious(std::string_view folded) {
    return folded == "various artists" || folded == "various" || folded == "va" || folded == "v.a." ||
           folded == "v/a" || folded == "various artist";
}

// The spelling used most ("The Beatles" / "the beatles"), the first one on a tie.
class Spelling {
public:
    void add(std::string_view s) {
        for (auto& [text, n] : seen_) {
            if (text == s) {
                ++n;
                return;
            }
        }
        if (seen_.size() < 16) seen_.emplace_back(s, 1);
    }
    std::string best() const {
        const auto it = std::max_element(seen_.begin(), seen_.end(),
                                         [](const auto& a, const auto& b) { return a.second < b.second; });
        return it == seen_.end() ? std::string() : std::string(it->first);
    }

private:
    std::vector<std::pair<std::string_view, int>> seen_;
};

template <class Key>
std::vector<uint32_t> sortedOrder(std::size_t n, const Key& less) {
    std::vector<uint32_t> order(n);
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), less);
    return order;
}

}  // namespace

void MusicLibrary::SearchText::add(std::initializer_list<std::string_view> fields) {
    start.push_back(static_cast<uint32_t>(text.size()));
    for (const std::string_view f : fields) {
        text += f;
        text += '\n';  // (a word never spans two fields)
    }
}

void MusicLibrary::SearchText::find(const std::vector<std::string>& words, std::size_t limit,
                                    std::vector<uint32_t>& out) const {
    // One pass over the whole text for the longest word, the other words only in the records it hits.
    const std::string& first = words.front();
    for (std::size_t at = 0; at < text.size() && (limit == 0 || out.size() < limit);) {
        const void* hit = ::memmem(text.data() + at, text.size() - at, first.data(), first.size());
        if (hit == nullptr) return;
        const auto pos = static_cast<std::size_t>(static_cast<const char*>(hit) - text.data());
        const auto next = std::upper_bound(start.begin(), start.end(), static_cast<uint32_t>(pos));
        const std::size_t begin = *(next - 1), end = next == start.end() ? text.size() : *next;
        const std::string_view record(text.data() + begin, end - begin);
        if (std::all_of(words.begin() + 1, words.end(),
                        [&](const std::string& w) { return record.find(w) != std::string_view::npos; })) {
            out.push_back(static_cast<uint32_t>(next - start.begin() - 1));
        }
        at = end;
    }
}

MusicSearchResult MusicLibrary::search(std::string_view query, std::size_t limit) const {
    MusicSearchResult r;
    std::vector<std::string> words;
    const std::string folded = musicFold(query);
    for (std::size_t i = 0; i < folded.size();) {
        const std::size_t e = std::min(folded.find(' ', i), folded.size());
        if (e > i) words.push_back(folded.substr(i, e - i));
        i = e + 1;
    }
    if (words.empty()) return r;
    std::stable_sort(words.begin(), words.end(),
                     [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    trackText_.find(words, limit, r.tracks);
    albumText_.find(words, limit, r.albums);
    artistText_.find(words, limit, r.artists);
    return r;
}

int MusicLibrary::find(std::string_view path) const {
    const auto it = byPath_.find(path);
    return it == byPath_.end() ? -1 : static_cast<int>(it->second);
}
int MusicLibrary::albumById(uint64_t id) const {
    for (std::size_t i = 0; i < albums_.size(); ++i) if (albums_[i].id == id) return static_cast<int>(i);
    return -1;
}
int MusicLibrary::artistById(uint64_t id) const {
    for (std::size_t i = 0; i < artists_.size(); ++i) if (artists_[i].id == id) return static_cast<int>(i);
    return -1;
}

std::shared_ptr<const MusicLibrary> MusicLibrary::build(std::vector<Item> items, const FolderCovers& covers) {
    auto lib = std::make_shared<MusicLibrary>();
    const std::size_t n = items.size();

    // All tracks by title. (Everything below works on the sorted table, so it does not depend on the
    // order the files were found in.)
    {
        std::vector<std::string> keys(n);
        for (std::size_t i = 0; i < n; ++i) keys[i] = musicSortKey(items[i].track->title);
        const auto order = sortedOrder(n, [&](uint32_t a, uint32_t b) {
            if (const int c = keys[a].compare(keys[b]); c != 0) return c < 0;
            return items[a].track->path < items[b].track->path;
        });
        lib->items_.reserve(n);
        for (const uint32_t i : order) lib->items_.push_back(std::move(items[i]));
    }
    const std::vector<Item>& all = lib->items_;
    lib->byPath_.reserve(n);
    for (std::size_t i = 0; i < n; ++i) lib->byPath_.emplace(all[i].track->path, static_cast<uint32_t>(i));

    // What each track says, folded; its folder (a "CD 1" folder counts as its parent, with a disc number).
    struct Info {
        std::string album, artist, albumArtist;  // folded; artist: the main one
        uint32_t folder = 0;
        int disc = 1;
        std::string key;  // the album it belongs to
    };
    struct Folder {
        std::string path;
        int disc = 0;
        std::string cover;  // the picture file
    };
    std::vector<Info> info(n);
    std::vector<Folder> folders;           // by its own path
    std::vector<uint32_t> folderGroup;     // folder -> index into groups
    std::vector<std::string> groups;       // album folder paths
    {
        std::unordered_map<std::string_view, uint32_t> folderIds;
        std::unordered_map<std::string, uint32_t> groupIds;
        auto coverIn = [&](const std::string& dir) {
            const auto it = covers.find(dir);
            return it == covers.end() ? std::string() : dir + "/" + it->second;
        };
        for (std::size_t i = 0; i < n; ++i) {
            const MusicTrack& t = *all[i].track;
            const std::string_view dir = folderPart(t.path);
            const auto [it, fresh] = folderIds.emplace(dir, static_cast<uint32_t>(folders.size()));
            if (fresh) {
                Folder f;
                f.path = std::string(dir);
                f.disc = discFolder(namePart(dir));
                const std::string group = f.disc > 0 ? std::string(folderPart(dir)) : f.path;
                f.cover = coverIn(f.path);
                if (f.cover.empty() && f.disc > 0) f.cover = coverIn(group);
                folders.push_back(std::move(f));
                const auto g = groupIds.emplace(group, static_cast<uint32_t>(groups.size()));
                if (g.second) groups.push_back(group);
                folderGroup.push_back(g.first->second);
            }
            Info& in = info[i];
            in.folder = it->second;
            in.album = musicFold(t.album);
            in.artist = musicFold(primaryArtist(t.artist));
            in.albumArtist = musicFold(t.albumArtist);
            in.disc = t.disc > 0 ? t.disc : std::max(1, folders[in.folder].disc);
        }
    }
    auto groupOf = [&](std::size_t i) { return folderGroup[info[i].folder]; };

    // The album of each track. With an album artist tag: (album artist, album), wherever the files lie.
    // Without: the tracks of one folder with the same album are judged together (below). Without an
    // album tag: the folder.
    auto artistKey = [](const std::string& artist, const std::string& album) {
        return "a\n" + (isVarious(artist) ? std::string("various artists") : artist) + "\n" + album;
    };
    std::map<std::pair<uint32_t, std::string_view>, std::vector<uint32_t>> loose;  // (folder, album) -> tracks
    std::map<std::pair<uint32_t, std::string_view>, std::set<std::string_view>> tagged;  // -> album artists
    for (std::size_t i = 0; i < n; ++i) {
        Info& in = info[i];
        if (in.album.empty()) {
            in.key = "f\n" + groups[groupOf(i)];
        } else if (!in.albumArtist.empty()) {
            in.key = artistKey(in.albumArtist, in.album);
            tagged[{groupOf(i), in.album}].insert(in.albumArtist);
        } else {
            loose[{groupOf(i), in.album}].push_back(static_cast<uint32_t>(i));
        }
    }
    for (const auto& [where, tracks] : loose) {
        std::string key;
        const auto known = tagged.find(where);
        if (known != tagged.end() && known->second.size() == 1) {
            key = artistKey(std::string(*known->second.begin()), std::string(where.second));  // (its neighbours say)
        } else {
            // One main artist on (nearly) all of them: that artist's album, guests included. Else, or when
            // tagged so, a compilation. No artist at all: an album of its folder.
            std::map<std::string_view, std::size_t> count;
            bool compilation = false;
            for (const uint32_t i : tracks) {
                ++count[info[i].artist];
                compilation = compilation || all[i].track->compilation;
            }
            const auto top = std::max_element(count.begin(), count.end(),
                                              [](const auto& a, const auto& b) { return a.second < b.second; });
            if (count.size() == 1 && top->first.empty()) key = "u\n";
            else if (compilation || top->first.empty() || top->second * 4 < tracks.size() * 3) key = "c\n";
            if (key.empty()) key = artistKey(std::string(top->first), std::string(where.second));
            else key += groups[where.first] + "\n" + std::string(where.second);
        }
        for (const uint32_t i : tracks) info[i].key = key;
    }

    std::unordered_map<std::string_view, uint32_t> albumIds;
    std::vector<std::vector<uint32_t>> albumTracks;
    std::vector<std::string> albumKeys;
    for (std::size_t i = 0; i < n; ++i) {
        const auto [it, fresh] = albumIds.emplace(info[i].key, static_cast<uint32_t>(albumTracks.size()));
        if (fresh) {
            albumTracks.emplace_back();
            albumKeys.push_back(info[i].key);
        }
        albumTracks[it->second].push_back(static_cast<uint32_t>(i));
    }
    // The same album twice (a FLAC and an MP3 folder): the same disc, number and title in two folders. One
    // album per folder then, instead of every track twice.
    for (std::size_t a = 0, count = albumTracks.size(); a < count; ++a) {
        std::map<uint32_t, std::vector<uint32_t>> byGroup;
        for (const uint32_t i : albumTracks[a]) byGroup[groupOf(i)].push_back(i);
        if (byGroup.size() < 2) continue;
        std::map<std::tuple<int, int, std::string>, uint32_t> seen;
        bool twice = false;
        for (const uint32_t i : albumTracks[a]) {
            const MusicTrack& t = *all[i].track;
            const auto [it, fresh] = seen.emplace(std::make_tuple(info[i].disc, t.track, musicFold(t.title)), groupOf(i));
            twice = twice || (!fresh && it->second != groupOf(i));
        }
        if (!twice) continue;
        const std::string base = albumKeys[a];
        bool first = true;
        for (auto& [group, tracks] : byGroup) {
            const std::string key = base + "\n" + groups[group];
            if (first) {
                albumTracks[a] = std::move(tracks);
                albumKeys[a] = key;
            } else {
                albumTracks.push_back(std::move(tracks));
                albumKeys.push_back(key);
            }
            first = false;
        }
    }

    // Album tables. A folder's picture stands for an album when the folder holds only that album.
    std::vector<std::set<uint32_t>> albumsIn(folders.size());
    for (std::size_t a = 0; a < albumTracks.size(); ++a) {
        for (const uint32_t i : albumTracks[a]) albumsIn[info[i].folder].insert(static_cast<uint32_t>(a));
    }
    std::vector<MusicAlbum> albums(albumTracks.size());
    std::vector<std::string> albumArtistKey(albums.size());  // folded; empty: unknown or various
    for (std::size_t a = 0; a < albums.size(); ++a) {
        MusicAlbum& al = albums[a];
        std::vector<uint32_t>& tracks = albumTracks[a];
        const std::string& key = albumKeys[a];
        al.id = fnv64(key);
        al.fromFolder = key[0] == 'f';
        Spelling title, artist;
        std::set<std::string_view> artists;
        std::map<int, int> years;
        for (const uint32_t i : tracks) {
            const MusicTrack& t = *all[i].track;
            title.add(t.album);
            artists.insert(info[i].artist);
            al.duration += t.duration;
            al.added = std::max(al.added, t.added);
            if (t.year > 0) ++years[t.year];
        }
        for (const auto& [year, count] : years) {
            if (al.year == 0 || count > years[al.year]) al.year = year;
        }
        if (al.fromFolder) {
            al.title = cleanText(namePart(groups[groupOf(tracks.front())]));
            if (artists.size() == 1) albumArtistKey[a] = info[tracks.front()].artist;
        } else {
            al.title = title.best();
            if (key[0] == 'a') albumArtistKey[a] = key.substr(2, key.find('\n', 2) - 2);
            al.compilation = key[0] == 'c' || isVarious(albumArtistKey[a]);
        }
        if (al.compilation) {
            al.artist = std::string(kVarious);
            albumArtistKey[a].clear();
        } else if (!albumArtistKey[a].empty()) {
            for (const uint32_t i : tracks) {
                const MusicTrack& t = *all[i].track;
                if (info[i].albumArtist == albumArtistKey[a]) artist.add(t.albumArtist);
                else if (info[i].artist == albumArtistKey[a]) artist.add(primaryArtist(t.artist));
            }
            al.artist = artist.best();
        }

        std::unordered_map<uint32_t, std::string> names;  // file names, for tracks without a number
        for (const uint32_t i : tracks) names[i] = musicSortKey(stemPart(all[i].track->path));
        std::sort(tracks.begin(), tracks.end(), [&](uint32_t x, uint32_t y) {
            const int nx = all[x].track->track, ny = all[y].track->track;
            if (info[x].disc != info[y].disc) return info[x].disc < info[y].disc;
            if ((nx == 0) != (ny == 0)) return ny == 0;  // (numbered ones first)
            if (nx != ny) return nx < ny;
            if (const int c = names[x].compare(names[y]); c != 0) return c < 0;
            return all[x].track->path < all[y].track->path;
        });

        std::string shared;  // a picture in a folder with other albums too: only when nothing else is there
        for (const uint32_t i : tracks) {
            const Folder& f = folders[info[i].folder];
            if (f.cover.empty()) continue;
            if (albumsIn[info[i].folder].size() == 1) {
                al.cover = f.cover;
                break;
            }
            if (shared.empty()) shared = f.cover;
        }
        for (std::size_t k = 0; al.cover.empty() && k < tracks.size(); ++k) {
            if (!all[tracks[k]].track->embeddedCover) continue;
            al.cover = all[tracks[k]].track->path;
            al.coverIsTrack = true;
        }
        if (al.cover.empty()) al.cover = shared;
        al.tracks = std::move(tracks);
    }

    // Albums by title.
    std::vector<std::string> albumTitle(albums.size()), albumArtist(albums.size());
    {
        std::vector<std::string> titleKey(albums.size()), artistKeys(albums.size());
        for (std::size_t a = 0; a < albums.size(); ++a) {
            titleKey[a] = musicSortKey(albums[a].title);
            artistKeys[a] = musicSortKey(albums[a].artist);
        }
        const auto order = sortedOrder(albums.size(), [&](uint32_t x, uint32_t y) {
            if (const int c = titleKey[x].compare(titleKey[y]); c != 0) return c < 0;
            if (const int c = artistKeys[x].compare(artistKeys[y]); c != 0) return c < 0;
            if (albums[x].year != albums[y].year) return albums[x].year < albums[y].year;
            return albums[x].tracks.front() < albums[y].tracks.front();
        });
        std::vector<std::string> keys(albums.size());
        lib->albums_.reserve(albums.size());
        for (std::size_t k = 0; k < order.size(); ++k) {
            lib->albums_.push_back(std::move(albums[order[k]]));
            keys[k] = std::move(albumArtistKey[order[k]]);
        }
        albumArtistKey = std::move(keys);
    }
    lib->albumOf_.assign(n, 0);
    for (std::size_t a = 0; a < lib->albums_.size(); ++a) {
        for (const uint32_t i : lib->albums_[a].tracks) lib->albumOf_[i] = static_cast<uint32_t>(a);
    }

    // Artists: album artists and main track artists.
    {
        struct Acc {
            Spelling name;
            std::vector<uint32_t> albums, tracks;
        };
        std::map<std::string, Acc> acc;  // by folded name
        for (std::size_t a = 0; a < lib->albums_.size(); ++a) {
            const MusicAlbum& al = lib->albums_[a];
            if (al.compilation) continue;
            // (A folder of several artists belongs to none of them, not to "no artist" either.)
            if (albumArtistKey[a].empty() &&
                !std::all_of(al.tracks.begin(), al.tracks.end(), [&](uint32_t i) { return info[i].artist.empty(); })) {
                continue;
            }
            Acc& x = acc[albumArtistKey[a]];
            x.albums.push_back(static_cast<uint32_t>(a));
            x.name.add(al.artist);
        }
        for (std::size_t i = 0; i < n; ++i) {
            const std::string& own = info[i].artist;
            const std::string& of = albumArtistKey[lib->albumOf_[i]];
            if (!isVarious(own)) {
                Acc& x = acc[own];
                x.tracks.push_back(static_cast<uint32_t>(i));
                x.name.add(primaryArtist(all[i].track->artist));
            }
            if (!of.empty() && of != own) acc[of].tracks.push_back(static_cast<uint32_t>(i));
        }
        std::vector<std::pair<std::string, const std::pair<const std::string, Acc>*>> order;
        for (const auto& kv : acc) order.emplace_back(naturalKey(kv.first), &kv);
        std::sort(order.begin(), order.end(), [](const auto& x, const auto& y) {
            if (x.second->first.empty() != y.second->first.empty()) return y.second->first.empty();
            if (x.first != y.first) return x.first < y.first;
            return x.second->first < y.second->first;
        });
        for (const auto& [key, kv] : order) {
            MusicArtist out;
            out.id = fnv64(kv->first);
            out.name = kv->first.empty() ? std::string() : kv->second.name.best();
            out.albums = kv->second.albums;
            out.tracks = kv->second.tracks;
            std::stable_sort(out.albums.begin(), out.albums.end(), [&](uint32_t x, uint32_t y) {
                const int a = lib->albums_[x].year, b = lib->albums_[y].year;
                return (a > 0 ? a : INT_MAX) < (b > 0 ? b : INT_MAX);
            });
            lib->artists_.push_back(std::move(out));
        }
    }

    lib->recentAlbums_ = sortedOrder(lib->albums_.size(), [&](uint32_t x, uint32_t y) {
        const int64_t a = lib->albums_[x].added, b = lib->albums_[y].added;
        return a != b ? a > b : x < y;
    });
    lib->recentTracks_ = sortedOrder(n, [&](uint32_t x, uint32_t y) {
        const int64_t a = all[x].track->added, b = all[y].track->added;
        return a != b ? a > b : x < y;
    });
    if (lib->recentTracks_.size() > kRecentTracks) lib->recentTracks_.resize(kRecentTracks);
    lib->recentTracks_.shrink_to_fit();

    std::vector<std::string> foldedTitle(lib->albums_.size()), foldedArtist(lib->albums_.size());
    for (std::size_t a = 0; a < lib->albums_.size(); ++a) {
        foldedTitle[a] = musicFold(lib->albums_[a].title);
        foldedArtist[a] = musicFold(lib->albums_[a].artist);
        lib->albumText_.add({foldedTitle[a], foldedArtist[a]});
    }
    for (std::size_t i = 0; i < n; ++i) {
        const uint32_t a = lib->albumOf_[i];
        lib->trackText_.add({musicFold(all[i].track->title), musicFold(all[i].track->artist), foldedArtist[a], foldedTitle[a]});
    }
    for (const MusicArtist& a : lib->artists_) lib->artistText_.add({musicFold(a.name)});
    lib->trackText_.text.shrink_to_fit();
    return lib;
}

// ---- library folders ------------------------------------------------------------------------------------

namespace {

bool inside(std::string_view path, std::string_view dir) {
    if (dir == "/") return !path.empty() && path[0] == '/';
    return path.size() >= dir.size() && path.compare(0, dir.size(), dir) == 0 &&
           (path.size() == dir.size() || path[dir.size()] == '/');
}

// Vault files and folders (this vault, one on another card, vault shares), web addresses.
bool privatePath(const std::string& path) {
    if (VaultManager::isPrivatePath(path) || mediaPathPrivate(path)) return true;
    return path.find("/.pixelvr_vault") != std::string::npos || path.find(".pvrv") != std::string::npos;
}

// A login or a token in an address (never stored).
bool hasLogin(const std::string& uri) {
    const std::size_t scheme = uri.find("://");
    if (scheme == std::string::npos) return false;
    return uri.substr(scheme + 3, uri.find('/', scheme + 3) - (scheme + 3)).find('@') != std::string::npos;
}

// Folders servers and systems keep for themselves; hidden ones are skipped as everywhere in the player.
bool skippedFolder(std::string_view name) {
    return name.empty() || name[0] == '.' || name == "@eaDir" || name == "#recycle" || name == "$RECYCLE.BIN" ||
           name == "System Volume Information" || name == "lost+found";
}

// `path` is the library folder `root` or something its scan gets to (no skipped folder on the way).
bool reachedFrom(std::string_view path, std::string_view root) {
    if (!inside(path, root)) return false;
    for (std::size_t i = root.size(); i < path.size();) {
        const std::size_t e = std::min(path.find('/', i + 1), path.size());
        if (skippedFolder(path.substr(i + 1, e - i - 1))) return false;
        i = e;
    }
    return true;
}

// The names media/folder_cover.cpp looks for, best first (-1: not one of them).
int coverRank(std::string_view name) {
    static constexpr std::string_view kNames[] = {"cover.jpg", "folder.jpg", "front.jpg", "cover.png", "album.jpg"};
    for (int i = 0; i < static_cast<int>(std::size(kNames)); ++i) {
        if (name.size() == kNames[i].size() &&
            std::equal(name.begin(), name.end(), kNames[i].begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == b;
            })) {
            return i;
        }
    }
    return -1;
}

// ---- files ----------------------------------------------------------------------------------------------
// Both files are lines of tab-separated fields, the last one a checksum of the rest: a damaged line is
// left out, the others still count.

constexpr const char* kCacheHeader = "pixelvr-music-index 1";
constexpr const char* kHistoryHeader = "pixelvr-music-history 1";
constexpr std::uintmax_t kMaxFileBytes = 256u << 20;

std::string escaped(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default: out += c;
        }
    }
    return out;
}

std::string unescaped(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 == s.size()) {
            out += s[i];
            continue;
        }
        const char c = s[++i];
        out += c == 't' ? '\t' : c == 'n' ? '\n' : c == 'r' ? '\r' : c;
    }
    return out;
}

std::string checksum(std::string_view body) {
    const uint64_t h = fnv64(body);
    char buf[16];
    std::snprintf(buf, sizeof buf, "%08x", static_cast<unsigned>(h ^ (h >> 32)));
    return buf;
}

class LineWriter {
public:
    LineWriter& field(std::string_view s) {
        if (!line_.empty()) line_ += '\t';
        line_ += escaped(s);
        return *this;
    }
    LineWriter& field(int64_t v) { return field(std::string_view(std::to_string(v))); }
    void end(std::string& out) {
        out += line_;
        out += '\t';
        out += checksum(line_);
        out += '\n';
        line_.clear();
    }

private:
    std::string line_;
};

// The unescaped fields of a line without its checksum; empty when the line is damaged.
std::vector<std::string> readLine(const std::string& line) {
    const std::size_t cut = line.rfind('\t');
    if (cut == std::string::npos || line.compare(cut + 1, std::string::npos, checksum({line.data(), cut})) != 0) return {};
    std::vector<std::string> out;
    for (std::size_t i = 0; i <= cut;) {
        const std::size_t e = std::min(line.find('\t', i), cut);
        out.push_back(unescaped({line.data() + i, e - i}));
        i = e + 1;
    }
    return out;
}

int64_t toInt(const std::string& s) { return std::strtoll(s.c_str(), nullptr, 10); }

// Calls `use` for every line after the header; false when the file is missing, not ours or of another version.
bool readLines(const std::string& file, const char* header, const std::function<void(const std::string&)>& use) {
    std::error_code ec;
    if (!fs::is_regular_file(file, ec) || fs::file_size(file, ec) > kMaxFileBytes || ec) return false;
    std::ifstream in(file, std::ios::binary);
    std::string line;
    if (!std::getline(in, line) || line != header) return false;
    while (std::getline(in, line)) use(line);
    return true;
}

// Replaces `file` in one step, readable for the user only.
bool writeFile(const std::string& file, const std::string& content) {
    std::error_code ec;
    fs::create_directories(fs::path(file).parent_path(), ec);
    std::string temp;
    const int fd = filecopy::openUniqueTemp(file, temp, 0600);
    if (fd < 0) return false;
    bool ok = true;
    for (std::size_t at = 0; ok && at < content.size();) {
        const ssize_t put = ::write(fd, content.data() + at, content.size() - at);
        if (put < 0 && errno == EINTR) continue;
        ok = put > 0;
        if (ok) at += static_cast<std::size_t>(put);
    }
    ok = ::fsync(fd) == 0 && ok;
    ok = ::close(fd) == 0 && ok;
    ok = ok && ::rename(temp.c_str(), file.c_str()) == 0;
    if (!ok) ::unlink(temp.c_str());
    return ok;
}

}  // namespace

MusicRootCheck checkMusicRoot(const std::string& path, std::string* normalized) {
    if (path.empty() || path.find_first_of("\r\n") != std::string::npos) return MusicRootCheck::Invalid;
    std::string p;
    if (path[0] == '/') {
        p = fs::path(path).lexically_normal().string();
        while (p.size() > 1 && p.back() == '/') p.pop_back();
        for (const char* system : {"/proc", "/sys", "/dev"}) if (inside(p, system)) return MusicRootCheck::Invalid;
        if (p == "/") return MusicRootCheck::Invalid;
    } else {
        if (!isRemotePath(path)) return MusicRootCheck::Invalid;
        if (hasLogin(path)) return MusicRootCheck::HasLogin;
        p = path;
        while (!p.empty() && p.back() == '/') p.pop_back();
        const std::size_t host = p.find("://") + 3;
        if (host >= p.size() || p[host] == '/') return MusicRootCheck::Invalid;
        const std::size_t folder = p.find('/', host);
        // (WebDAV: the server's top folder is what it shares. An SMB server alone is a list of shares, and
        // an SFTP one without a folder is its whole disk.)
        if (folder == std::string::npos && !hasPrefix(p, "dav")) return MusicRootCheck::Invalid;
        if ((p + "/").find("/../") != std::string::npos) return MusicRootCheck::Invalid;
    }
    if (privatePath(p)) return MusicRootCheck::Private;
    if (normalized) *normalized = p;
    return MusicRootCheck::Ok;
}

// ---- index: shared state and worker ---------------------------------------------------------------------

struct MusicIndex::Shared {
    struct Command {
        enum class Kind { Rescan, Cancel, AddRoot, RemoveRoot, Played, ClearHistory, Forget, Purge } kind;
        std::string path, title, artist;
        std::vector<std::string> paths;
    };
    Options options;

    std::mutex mutex;  // commands, quit, idle, exited
    std::condition_variable cv;
    std::deque<Command> commands;
    std::atomic<bool> interrupt{false};  // a command or the end waits: a share request in progress stops
    bool started = false, quit = false, idle = false, exited = false;

    // (The worker runs at a low priority: it takes a lock the frame thread also takes only when there is
    // something to hand over, never once per file, so it is hardly ever preempted while holding one.)
    mutable std::mutex viewMutex;  // snapshot; only ever held to copy or swap it
    std::shared_ptr<const MusicSnapshot> snapshot;
    std::atomic<uint64_t> revision{0};
    std::atomic<bool> scanning{false}, waiting{false};  // MusicScanProgress
    std::atomic<int> folders{0}, found{0}, toRead{0}, read{0}, unreadable{0};

    void send(Command c) {
        {
            std::lock_guard<std::mutex> lk(mutex);
            commands.push_back(std::move(c));
            idle = false;
            interrupt.store(true);
        }
        cv.notify_all();
    }
};

class MusicIndex::Worker {
public:
    explicit Worker(std::shared_ptr<Shared> shared) : s_(std::move(shared)), opt_(s_->options) {}
    void run();

private:
    using Clock = std::chrono::steady_clock;
    using Command = Shared::Command;

    struct Entry {
        std::shared_ptr<const MusicTrack> track;  // null: could not be read (kept, so it is not opened again)
        int64_t size = 0, mtime = 0;              // local mtime in ns, a share's as it says
        int tries = 0;                            // failed reads of a share file
        uint32_t seen = 0;                        // the last walk that met it
    };
    struct Cover {
        std::string name;
        uint32_t seen = 0;
    };
    struct Root {
        std::string path;
        std::string mount;  // local: the mount point it was on (a drive that is not there now)
        bool scanned = false;  // read completely once: files that turn up later are "added" now
        bool effective = true;  // has a scan of its own (else it is read with the folder around it)
        MusicRootState state = MusicRootState::Pending;
    };
    // The listings above a share folder: a link back to one of them shows the same listing again.
    struct Above {
        uint64_t hash;
        std::shared_ptr<const Above> up;
    };
    struct Dir {
        std::string path;
        int depth = 0;
        std::shared_ptr<const Above> above;
    };
    struct Todo {
        std::string path;
        int64_t size = 0, mtime = 0;
    };
    // The scan of one library folder, in small steps (one folder listed or one file read each).
    struct Job {
        std::string root;
        bool remote = false, started = false, again = false;
        bool draining = false;  // reading what the walk has collected so far
        bool walked = false;
        bool partial = false;   // not everything was listed: nothing is removed at the end
        uint32_t gen = 0;
        int folders = 0;
        std::vector<Dir> dirs, links;        // still to list; links after everything that is really there
        std::vector<std::string> fileLinks;
        std::set<std::pair<uint64_t, uint64_t>> dirsSeen, filesSeen;  // device, inode
        std::vector<std::string> otherRoots;                          // the other library folders, resolved
        std::set<std::pair<uint64_t, uint64_t>> otherRootIds;
        std::vector<std::string> unlisted;                            // folders that could not be listed
        std::unordered_map<std::string, std::set<std::string>> expected;  // share: what the index has where
        std::deque<Todo> todo;
        std::unique_ptr<RemoteFolderLister> lister;
        Clock::time_point retryAfter{}, checked{};
    };
    static constexpr int kMaxDepth = 32;
    static constexpr int kMaxFolders = 50000;      // per library folder
    static constexpr std::size_t kShareBatch = 200;  // share files read before the walk goes on
    static constexpr int kShareTries = 3;
    static constexpr auto kYield = std::chrono::milliseconds(300);

    std::shared_ptr<Shared> s_;
    const Options& opt_;
    std::string rootsFile_, cacheFile_, historyFile_;
    std::vector<Root> roots_;
    std::unordered_map<std::string, Entry> entries_;
    std::unordered_map<std::string, Cover> covers_;
    std::vector<MusicPlayed> played_;
    std::vector<std::unique_ptr<Job>> jobs_;
    MusicScanProgress progress_;
    std::shared_ptr<const MusicLibrary> library_ = std::make_shared<MusicLibrary>();
    std::vector<std::shared_ptr<const MusicSnapshot>> retired_;  // freed here, never on the caller's thread
    bool libraryDirty_ = true, viewDirty_ = true, cacheDirty_ = false, usedSftp_ = false;
    Clock::time_point published_{}, saved_ = Clock::now();
    Clock::duration buildTime_{};
    uint32_t gen_ = 0;
    int skippedOverLimit_ = 0;

    int64_t now() const {
        if (opt_.now) return opt_.now();
        return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }
    bool mustWait(const std::string& uri) const {
        return opt_.mustWait ? opt_.mustWait(uri) : musicRemoteProbeShouldWait(uri);
    }
    std::function<bool()> shareCancel(const std::string& uri) const {
        return [this, uri] { return s_->interrupt.load() || mustWait(uri); };
    }

    // roots
    const Root* owner(const std::string& path) const;
    void updateRoots();
    void loadRoots();
    void saveRoots() const;

    // files
    void loadCache();
    void saveCache();
    void loadHistory();
    void saveHistory() const;

    // commands
    void handle(Command& c);
    void dropPath(const std::string& p);
    void purge();

    // scan
    void startScan();
    void step(Job& job);
    bool rootPresent(Job& job, Root& root);
    void listLocal(Job& job, const Dir& dir, bool isRoot);
    void takeFileLinks(Job& job);
    void listShare(Job& job, Dir dir);
    bool shareListing(Job& job, const std::string& uri, std::vector<RemoteEntry>& out);
    void shareGone(Job& job);
    void found(Job& job, const std::string& path, int64_t size, int64_t mtime);
    void setCover(Job& job, const std::string& dir, const std::string& name);
    void readOne(Job& job);
    void store(const Todo& t, const AudioTags& tags, const Root& root);
    void endWalk(Job& job);
    void finish(Job& job, MusicRootState state);
    Root* rootOf(const Job& job);

    void publish();
    void setProgress();
};

// The library folder whose scan finds `path`: the innermost one with a scan of its own. Null: in none.
const MusicIndex::Worker::Root* MusicIndex::Worker::owner(const std::string& path) const {
    const Root* best = nullptr;
    for (const Root& r : roots_) {
        if (r.effective && reachedFrom(path, r.path) && (best == nullptr || r.path.size() > best->path.size())) best = &r;
    }
    return best;
}

// After every change of the list. A library folder inside another one is read with it, unless the outer
// walk would not go there.
void MusicIndex::Worker::updateRoots() {
    for (Root& r : roots_) {
        r.effective = std::none_of(roots_.begin(), roots_.end(), [&](const Root& outer) {
            return &outer != &r && reachedFrom(r.path, outer.path);
        });
    }
}

void MusicIndex::Worker::loadRoots() {
    std::vector<std::string> paths = opt_.defaultRoots;
    std::error_code ec;
    if (fs::is_regular_file(rootsFile_, ec) && fs::file_size(rootsFile_, ec) < (1u << 20)) {
        paths.clear();
        std::ifstream in(rootsFile_);
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line[0] != '#') paths.push_back(line);
        }
    }
    for (const std::string& p : paths) {
        std::string norm;
        if (checkMusicRoot(p, &norm) != MusicRootCheck::Ok) continue;
        if (std::any_of(roots_.begin(), roots_.end(), [&](const Root& r) { return r.path == norm; })) continue;
        Root r;
        r.path = norm;
        roots_.push_back(std::move(r));
    }
    updateRoots();
}

void MusicIndex::Worker::saveRoots() const {
    std::string out = "# Music library folders, one per line (written by the player)\n";
    for (const Root& r : roots_) out += r.path + "\n";
    if (!writeFile(rootsFile_, out)) PIXELVR_LOG_WARN("Music index: the list of library folders could not be saved");
}

// R <folder> <mount point> <scanned once>
// C <folder> <cover file name>
// T <path> <size> <mtime> <added> <tries> <track> <disc> <year> <ms> <flags> <title> <artist> <album artist> <album>
//   flags: 1 embedded cover, 2 compilation, 4 not readable
void MusicIndex::Worker::loadCache() {
    int damaged = 0;
    const bool ours = readLines(cacheFile_, kCacheHeader, [&](const std::string& line) {
        const std::vector<std::string> f = readLine(line);
        if (f.empty()) {
            ++damaged;
            return;
        }
        if (f[0] == "R" && f.size() == 4) {
            for (Root& r : roots_) {
                if (r.path != f[1]) continue;
                r.mount = f[2];
                r.scanned = f[3] == "1";
            }
        } else if (f[0] == "C" && f.size() == 3) {
            if (owner(f[1]) != nullptr) covers_[f[1]].name = f[2];
        } else if (f[0] == "T" && f.size() == 15) {
            if (!isAudioFile(f[1]) || owner(f[1]) == nullptr || entries_.size() >= opt_.maxTracks) return;
            Entry e;
            e.size = toInt(f[2]);
            e.mtime = toInt(f[3]);
            e.tries = static_cast<int>(toInt(f[5]));
            const int64_t flags = toInt(f[10]);
            if ((flags & 4) == 0) {
                auto t = std::make_shared<MusicTrack>();
                t->path = f[1];
                t->added = toInt(f[4]);
                t->track = static_cast<int>(toInt(f[6]));
                t->disc = static_cast<int>(toInt(f[7]));
                t->year = static_cast<int>(toInt(f[8]));
                t->duration = static_cast<double>(toInt(f[9])) / 1000.0;
                t->embeddedCover = (flags & 1) != 0;
                t->compilation = (flags & 2) != 0;
                t->title = f[11];
                t->artist = f[12];
                t->albumArtist = f[13];
                t->album = f[14];
                e.track = std::move(t);
            }
            entries_[f[1]] = std::move(e);
        }
    });
    if (damaged > 0) {
        cacheDirty_ = true;
        PIXELVR_LOG_WARN("Music index: %d damaged lines left out of the cache", damaged);
    }
    PIXELVR_LOG_INFO("Music index: %d files known from the last session%s", static_cast<int>(entries_.size()),
                     ours ? "" : " (no usable cache)");
}

void MusicIndex::Worker::saveCache() {
    purge();
    std::string out = std::string(kCacheHeader) + "\n";
    out.reserve(entries_.size() * 256 + 1024);
    LineWriter w;
    for (const Root& r : roots_) w.field("R").field(r.path).field(r.mount).field(int64_t{r.scanned}).end(out);
    for (const auto& [dir, cover] : covers_) w.field("C").field(dir).field(cover.name).end(out);
    static const MusicTrack kNone;
    for (const auto& [path, e] : entries_) {
        const MusicTrack& t = e.track ? *e.track : kNone;
        const int64_t flags = (t.embeddedCover ? 1 : 0) | (t.compilation ? 2 : 0) | (e.track ? 0 : 4);
        w.field("T").field(path).field(e.size).field(e.mtime).field(t.added).field(int64_t{e.tries});
        w.field(int64_t{t.track}).field(int64_t{t.disc}).field(int64_t{t.year});
        w.field(static_cast<int64_t>(t.duration * 1000.0 + 0.5)).field(flags);
        w.field(t.title).field(t.artist).field(t.albumArtist).field(t.album).end(out);
    }
    if (!writeFile(cacheFile_, out)) PIXELVR_LOG_WARN("Music index: the cache could not be saved");
    cacheDirty_ = false;
    saved_ = Clock::now();
}

void MusicIndex::Worker::loadHistory() {
    readLines(historyFile_, kHistoryHeader, [&](const std::string& line) {
        const std::vector<std::string> f = readLine(line);
        if (f.size() != 4 || played_.size() >= kMaxPlayed || privatePath(f[1]) || hasLogin(f[1])) return;
        MusicPlayed p;
        p.playedAt = toInt(f[0]);
        p.path = f[1];
        p.title = f[2];
        p.artist = f[3];
        played_.push_back(std::move(p));
    });
}

void MusicIndex::Worker::saveHistory() const {
    std::string out = std::string(kHistoryHeader) + "\n";
    LineWriter w;
    for (const MusicPlayed& p : played_) w.field(p.playedAt).field(p.path).field(p.title).field(p.artist).end(out);
    if (!writeFile(historyFile_, out)) PIXELVR_LOG_WARN("Music index: the history could not be saved");
}

// ---- commands -------------------------------------------------------------------------------------------

void MusicIndex::Worker::dropPath(const std::string& p) {
    if (std::erase_if(entries_, [&](const auto& kv) { return inside(kv.first, p); }) > 0) libraryDirty_ = cacheDirty_ = true;
    if (std::erase_if(covers_, [&](const auto& kv) { return inside(kv.first, p) || kv.first + "/" + kv.second.name == p; }) > 0) {
        libraryDirty_ = cacheDirty_ = true;
    }
    for (auto& job : jobs_) {
        progress_.toRead -= static_cast<int>(std::erase_if(job->todo, [&](const Todo& t) { return inside(t.path, p); }));
        std::erase_if(job->dirs, [&](const Dir& d) { return inside(d.path, p); });
        std::erase_if(job->links, [&](const Dir& d) { return inside(d.path, p); });
        std::erase_if(job->fileLinks, [&](const std::string& f) { return inside(f, p); });
    }
}

// Whatever is private by now (a share became a vault share, the vault moved) leaves everything. Asked
// before every publish and save, so nothing private can get out even when nobody said so.
void MusicIndex::Worker::purge() {
    const auto before = entries_.size() + covers_.size();
    std::erase_if(entries_, [](const auto& kv) { return privatePath(kv.first); });
    std::erase_if(covers_, [](const auto& kv) { return privatePath(kv.first); });
    if (entries_.size() + covers_.size() != before) libraryDirty_ = cacheDirty_ = true;
    if (std::erase_if(played_, [](const MusicPlayed& p) { return privatePath(p.path); }) > 0) {
        saveHistory();
        viewDirty_ = true;
    }
    if (std::any_of(roots_.begin(), roots_.end(), [](const Root& r) { return privatePath(r.path); })) {
        std::erase_if(jobs_, [](const auto& j) { return privatePath(j->root); });
        std::erase_if(roots_, [](const Root& r) { return privatePath(r.path); });
        updateRoots();
        saveRoots();
        libraryDirty_ = cacheDirty_ = true;
    }
}

void MusicIndex::Worker::handle(Command& c) {
    switch (c.kind) {
        case Command::Kind::Rescan:
            startScan();
            break;
        case Command::Kind::Cancel:
            jobs_.clear();
            break;
        case Command::Kind::AddRoot: {
            if (std::any_of(roots_.begin(), roots_.end(), [&](const Root& r) { return r.path == c.path; })) break;
            Root r;
            r.path = c.path;
            roots_.push_back(std::move(r));
            updateRoots();
            saveRoots();
            libraryDirty_ = cacheDirty_ = true;
            startScan();
            break;
        }
        case Command::Kind::RemoveRoot: {
            if (std::erase_if(roots_, [&](const Root& r) { return r.path == c.path; }) == 0) break;
            updateRoots();
            saveRoots();
            std::erase_if(jobs_, [&](const auto& j) { return j->root == c.path; });
            std::erase_if(entries_, [&](const auto& kv) { return owner(kv.first) == nullptr; });
            std::erase_if(covers_, [&](const auto& kv) { return owner(kv.first) == nullptr; });
            libraryDirty_ = cacheDirty_ = true;
            // (A library folder that was read with the removed one is on its own now.)
            if (std::any_of(roots_.begin(), roots_.end(), [&](const Root& r) { return inside(r.path, c.path); })) startScan();
            break;
        }
        case Command::Kind::Played: {
            if (c.path.empty() || privatePath(c.path) || hasLogin(c.path) || (c.path[0] != '/' && !isRemotePath(c.path))) break;
            MusicPlayed p;
            p.path = c.path;
            p.title = cleanText(c.title);
            if (p.title.empty()) p.title = cleanText(stemPart(c.path));
            p.artist = cleanText(c.artist);
            p.playedAt = now();
            std::erase_if(played_, [&](const MusicPlayed& x) { return x.path == c.path; });
            played_.insert(played_.begin(), std::move(p));
            if (played_.size() > kMaxPlayed) played_.resize(kMaxPlayed);
            saveHistory();
            viewDirty_ = true;
            break;
        }
        case Command::Kind::ClearHistory:
            played_.clear();
            saveHistory();
            viewDirty_ = true;
            break;
        case Command::Kind::Forget: {
            bool history = false, roots = false;
            for (std::string p : c.paths) {
                while (p.size() > 1 && p.back() == '/') p.pop_back();
                if (p.empty()) continue;
                dropPath(p);
                history = std::erase_if(played_, [&](const MusicPlayed& x) { return inside(x.path, p); }) > 0 || history;
                std::erase_if(jobs_, [&](const auto& j) { return inside(j->root, p); });
                roots = std::erase_if(roots_, [&](const Root& r) { return inside(r.path, p); }) > 0 || roots;
            }
            if (history) saveHistory();
            if (roots) updateRoots();
            if (roots) saveRoots();
            if (roots) libraryDirty_ = cacheDirty_ = true;
            viewDirty_ = viewDirty_ || history;
            if (cacheDirty_) saveCache();  // (now, not at the next checkpoint)
            break;
        }
        case Command::Kind::Purge:
            purge();
            if (cacheDirty_) saveCache();
            break;
    }
}

// ---- scan -----------------------------------------------------------------------------------------------

MusicIndex::Worker::Root* MusicIndex::Worker::rootOf(const Job& job) {
    for (Root& r : roots_) if (r.path == job.root) return &r;
    return nullptr;
}

void MusicIndex::Worker::startScan() {
    if (jobs_.empty()) {
        progress_ = {};
        skippedOverLimit_ = 0;
    }
    std::erase_if(jobs_, [&](const auto& j) {  // (its folder is read with another one now)
        for (std::size_t i = 0; i < roots_.size(); ++i) if (roots_[i].path == j->root) return !roots_[i].effective;
        return true;
    });
    for (std::size_t i = 0; i < roots_.size(); ++i) {
        if (!roots_[i].effective) continue;
        const auto running = std::find_if(jobs_.begin(), jobs_.end(), [&](const auto& j) { return j->root == roots_[i].path; });
        if (running != jobs_.end()) {
            (*running)->again = (*running)->started;  // (once more when it is done; one not begun sees everything)
            continue;
        }
        auto job = std::make_unique<Job>();
        job->root = roots_[i].path;
        job->remote = isRemotePath(job->root);
        job->gen = ++gen_;
        job->dirs.push_back({job->root, 0, nullptr});
        jobs_.push_back(std::move(job));
    }
}

void MusicIndex::Worker::finish(Job& job, MusicRootState state) {
    if (Root* r = rootOf(job)) {
        if (r->state != state) viewDirty_ = true;
        r->state = state;
        if (state == MusicRootState::Ready && !r->scanned && !job.partial) {
            r->scanned = true;
            cacheDirty_ = true;
        }
    }
    progress_.toRead -= static_cast<int>(job.todo.size());
    const bool again = job.again;
    std::erase_if(jobs_, [&](const auto& j) { return j.get() == &job; });
    if (again) startScan();
}

// One step. (The job may be gone afterwards: finish() ends it.)
void MusicIndex::Worker::step(Job& job) {
    Root* root = rootOf(job);
    if (root == nullptr) return finish(job, MusicRootState::Pending);
    if (job.remote) {
        if (SmbCredentialsManager::instance().loginBlocked(job.root)) return finish(job, MusicRootState::NeedsLogin);
        if (mustWait(job.root)) {
            job.retryAfter = Clock::now() + kYield;
            return;
        }
        if (hasPrefix(job.root, "sftp://")) usedSftp_ = true;
    }
    if (!job.started) {
        job.started = true;
        if (job.remote) {
            // What the index has in each folder: a listing that lacks some of it is asked for twice.
            for (const auto& [path, e] : entries_) {
                if (owner(path) != root) continue;
                for (std::string_view p = path; p.size() > job.root.size(); p = folderPart(p)) {
                    if (!job.expected[std::string(folderPart(p))].insert(std::string(namePart(p))).second) break;
                }
            }
        } else {
            if (!rootPresent(job, *root)) return finish(job, MusicRootState::Unavailable);
            for (std::size_t i = 0; i < roots_.size(); ++i) {
                if (roots_[i].path == job.root || roots_[i].path[0] != '/' || !roots_[i].effective) continue;
                char real[PATH_MAX];
                struct stat st {};
                if (::realpath(roots_[i].path.c_str(), real) == nullptr || ::stat(real, &st) != 0) continue;
                job.otherRoots.emplace_back(real);
                job.otherRootIds.emplace(st.st_dev, st.st_ino);
            }
        }
    }
    const bool more = !job.dirs.empty() || !job.links.empty() || !job.fileLinks.empty();
    if (job.todo.empty()) job.draining = false;
    else if (!more || (job.remote && job.todo.size() >= kShareBatch)) job.draining = true;
    if (job.draining) return readOne(job);
    if (!job.dirs.empty() || !job.links.empty()) {
        std::vector<Dir>& from = job.dirs.empty() ? job.links : job.dirs;
        Dir dir = std::move(from.back());
        from.pop_back();
        if (job.folders >= kMaxFolders) {
            job.partial = true;
            return;
        }
        ++job.folders;
        ++progress_.folders;
        if (job.remote) return listShare(job, std::move(dir));
        return listLocal(job, dir, dir.path == job.root);
    }
    if (!job.fileLinks.empty()) return takeFileLinks(job);
    if (!job.walked) {
        endWalk(job);
        return;
    }
    finish(job, MusicRootState::Ready);
}

// The folder is there, on the drive it was on before (an SD card or a network mount that is not mounted
// leaves an empty folder: that is not "all files deleted").
bool MusicIndex::Worker::rootPresent(Job& job, Root& root) {
    char real[PATH_MAX];
    struct stat st {};
    if (::stat(job.root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || ::realpath(job.root.c_str(), real) == nullptr) return false;
    if (privatePath(real)) return false;
    const std::string mount = mountPointOf(real, true);
    if (removableMissing(real, true)) return false;
    if (!root.mount.empty() && mount != root.mount && mount.size() < root.mount.size() && inside(root.mount, mount)) return false;
    if (root.mount != mount) cacheDirty_ = true;
    root.mount = mount;
    return true;
}

void MusicIndex::Worker::listLocal(Job& job, const Dir& dir, bool isRoot) {
    if (privatePath(dir.path)) return;
    DIR* d = ::opendir(dir.path.c_str());
    if (d == nullptr) {
        if (isRoot) return finish(job, MusicRootState::Unavailable);
        if (errno != ENOENT) job.unlisted.push_back(dir.path);
        return;
    }
    struct stat st {};
    if (::fstat(::dirfd(d), &st) == 0) {
        const std::pair<uint64_t, uint64_t> id(st.st_dev, st.st_ino);
        // Here already (a link back into the folder), or another library folder, met through a link.
        if (!job.dirsSeen.insert(id).second || (!isRoot && job.otherRootIds.contains(id))) {
            ::closedir(d);
            return;
        }
    }
    struct File {
        std::string name;
        int64_t size, mtime;
        std::pair<uint64_t, uint64_t> id;
    };
    std::vector<std::string> subdirs, dirLinks, fileLinks;
    std::vector<File> files;
    std::string cover;
    bool vault = false;
    for (;;) {
        errno = 0;
        const dirent* e = ::readdir(d);
        if (e == nullptr) {
            if (errno != 0) job.unlisted.push_back(dir.path);
            break;
        }
        const std::string name = e->d_name;
        vault = vault || name == ".pixelvr_vault_id";
        if (name[0] == '.') continue;
        unsigned char type = e->d_type;
        const bool audio = isAudioFile(name);
        const int rank = coverRank(name);
        if (type == DT_REG && !audio && rank < 0) continue;
        if (type == DT_UNKNOWN || (type == DT_REG && audio)) {
            if (::fstatat(::dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
            type = S_ISDIR(st.st_mode) ? DT_DIR : S_ISREG(st.st_mode) ? DT_REG : S_ISLNK(st.st_mode) ? DT_LNK : DT_FIFO;
        }
        if (type == DT_LNK && ::fstatat(::dirfd(d), e->d_name, &st, 0) == 0) {
            if (S_ISDIR(st.st_mode)) dirLinks.push_back(name);
            else if (S_ISREG(st.st_mode) && audio) fileLinks.push_back(name);
        } else if (type == DT_DIR) {
            subdirs.push_back(name);
        } else if (type == DT_REG && audio) {
            files.push_back({name, st.st_size, st.st_mtim.tv_sec * int64_t{1000000000} + st.st_mtim.tv_nsec,
                             {st.st_dev, st.st_ino}});
        }
        if (rank >= 0 && type != DT_DIR && (cover.empty() || rank < coverRank(cover))) cover = name;
    }
    ::closedir(d);
    if (vault) return;  // (a vault folder of another card or an older install)
    setCover(job, dir.path, cover);
    std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.name < b.name; });
    for (const File& f : files) {
        job.filesSeen.insert(f.id);
        found(job, dir.path + "/" + f.name, f.size, f.mtime);
    }
    for (const std::string& name : fileLinks) job.fileLinks.push_back(dir.path + "/" + name);
    if (dir.depth + 1 >= kMaxDepth) {
        job.partial = job.partial || !subdirs.empty() || !dirLinks.empty();
        return;
    }
    std::sort(subdirs.rbegin(), subdirs.rend());  // (taken from the back)
    for (const std::string& name : subdirs) {
        if (!skippedFolder(name)) job.dirs.push_back({dir.path + "/" + name, dir.depth + 1, nullptr});
    }
    std::sort(dirLinks.begin(), dirLinks.end());
    for (const std::string& name : dirLinks) {
        const std::string path = dir.path + "/" + name;
        char real[PATH_MAX];
        if (skippedFolder(name) || ::realpath(path.c_str(), real) == nullptr || privatePath(real)) continue;
        // (Another library folder has it.)
        if (std::any_of(job.otherRoots.begin(), job.otherRoots.end(), [&](const std::string& r) { return inside(real, r); })) continue;
        job.links.insert(job.links.begin(), {path, dir.depth + 1, nullptr});
    }
}

// Links to audio files: only those whose file was not found itself.
void MusicIndex::Worker::takeFileLinks(Job& job) {
    std::vector<std::string> links = std::exchange(job.fileLinks, {});
    std::sort(links.begin(), links.end());
    for (const std::string& path : links) {
        char real[PATH_MAX];
        struct stat st {};
        if (::realpath(path.c_str(), real) == nullptr || privatePath(real) || ::stat(path.c_str(), &st) != 0) continue;
        if (std::any_of(job.otherRoots.begin(), job.otherRoots.end(), [&](const std::string& r) { return inside(real, r); })) continue;
        if (!S_ISREG(st.st_mode) || !job.filesSeen.emplace(st.st_dev, st.st_ino).second) continue;
        found(job, path, st.st_size, st.st_mtim.tv_sec * int64_t{1000000000} + st.st_mtim.tv_nsec);
    }
}

bool MusicIndex::Worker::shareListing(Job& job, const std::string& uri, std::vector<RemoteEntry>& out) {
    std::string err;
    out.clear();
    const auto cancelled = shareCancel(uri);
    if (opt_.listShare) return opt_.listShare(uri, out, err, cancelled);
    if (!job.lister) job.lister = std::make_unique<RemoteFolderLister>();
    return job.lister->list(uri, out, err, cancelled);
}

// The share does not answer (any more), or wants a login: everything the index has of it stays.
void MusicIndex::Worker::shareGone(Job& job) {
    finish(job, SmbCredentialsManager::instance().loginBlocked(job.root) ? MusicRootState::NeedsLogin
                                                                         : MusicRootState::Unavailable);
}

void MusicIndex::Worker::listShare(Job& job, Dir dir) {
    if (privatePath(dir.path)) return;
    auto later = [&] {  // interrupted: the same folder again in a moment
        --job.folders;
        --progress_.folders;
        job.dirs.push_back(dir);
        job.retryAfter = Clock::now() + kYield;
    };
    std::vector<RemoteEntry> rows;
    bool ok = shareListing(job, dir.path, rows);
    if (!ok && shareCancel(dir.path)()) return later();
    const auto want = job.expected.find(dir.path);
    if (ok && want != job.expected.end()) {
        // Something the index has is missing. A connection that breaks can cut a listing short without an
        // error, so it only counts as gone when a second listing does not have it either.
        std::set<std::string> names;
        for (const RemoteEntry& e : rows) names.insert(e.name);
        if (!std::includes(names.begin(), names.end(), want->second.begin(), want->second.end())) {
            std::vector<RemoteEntry> second;
            ok = shareListing(job, dir.path, second);
            if (!ok && shareCancel(dir.path)()) return later();
            for (RemoteEntry& e : second) if (names.insert(e.name).second) rows.push_back(std::move(e));
        }
        // A share that is suddenly empty: a disk that is not mounted on the server, not a deleted library.
        if (ok && rows.empty() && dir.path == job.root) return shareGone(job);
    }
    if (!ok) {
        if (dir.path == job.root) return shareGone(job);
        // This folder only, or the whole share?
        std::vector<RemoteEntry> top;
        if (!shareListing(job, job.root, top)) return shareCancel(job.root)() ? later() : shareGone(job);
        job.unlisted.push_back(dir.path);
        return;
    }

    std::sort(rows.begin(), rows.end(), [](const RemoteEntry& a, const RemoteEntry& b) { return a.name < b.name; });
    std::string sum;
    bool subdirs = false;
    for (const RemoteEntry& e : rows) {
        subdirs = subdirs || e.dir;
        sum += e.name + "\n" + std::to_string(e.dir ? 0 : e.size) + "\n" + std::to_string(e.mtime) + "\n";
        if (e.name == ".pixelvr_vault_id") return;
    }
    const auto here = std::make_shared<const Above>(Above{fnv64(sum), dir.above});
    if (subdirs) {
        for (const Above* a = dir.above.get(); a != nullptr; a = a->up.get()) if (a->hash == here->hash) return;  // a loop
    }

    std::string cover;
    for (const RemoteEntry& e : rows) {
        if (e.dir || e.hidden || e.name.empty() || e.name[0] == '.' || e.name.find('/') != std::string::npos) continue;
        const int rank = coverRank(e.name);
        if (rank >= 0 && (cover.empty() || rank < coverRank(cover))) cover = e.name;
        if (isAudioFile(e.name)) found(job, dir.path + "/" + e.name, static_cast<int64_t>(e.size), e.mtime);
    }
    setCover(job, dir.path, cover);
    if (dir.depth + 1 >= kMaxDepth) {
        job.partial = job.partial || subdirs;
        return;
    }
    for (auto e = rows.rbegin(); e != rows.rend(); ++e) {
        if (!e->dir || e->hidden || skippedFolder(e->name) || e->name.find('/') != std::string::npos) continue;
        job.dirs.push_back({dir.path + "/" + e->name, dir.depth + 1, here});
    }
}

void MusicIndex::Worker::setCover(Job& job, const std::string& dir, const std::string& name) {
    const auto it = covers_.find(dir);
    if (name.empty()) {
        if (it != covers_.end()) {
            covers_.erase(it);
            libraryDirty_ = cacheDirty_ = true;
        }
        return;
    }
    Cover& c = covers_[dir];
    c.seen = job.gen;
    if (c.name != name) {
        c.name = name;
        libraryDirty_ = cacheDirty_ = true;
    }
}

// An audio file the walk met: nothing to do when it is known and unchanged.
void MusicIndex::Worker::found(Job& job, const std::string& path, int64_t size, int64_t mtime) {
    if (privatePath(path)) return;
    ++progress_.found;
    const auto it = entries_.find(path);
    if (it != entries_.end()) {
        Entry& e = it->second;
        e.seen = job.gen;
        const bool same = e.size == size && e.mtime == mtime;
        if (same && (e.track || !job.remote || e.tries >= kShareTries)) return;
    } else if (entries_.size() + job.todo.size() >= opt_.maxTracks) {
        ++skippedOverLimit_;
        return;
    }
    job.todo.push_back({path, size, mtime});
    ++progress_.toRead;
}

// Everything was listed: what was not met is gone (except where a folder could not be listed).
void MusicIndex::Worker::endWalk(Job& job) {
    job.walked = true;
    Root* root = rootOf(job);
    if (!job.remote && !rootPresent(job, *root)) return finish(job, MusicRootState::Unavailable);
    if (job.partial) return;
    // (Its own entries only: a library folder in a hidden folder below this one has its own scan.)
    auto gone = [&](const std::string& path, uint32_t seen) {
        return seen != job.gen && owner(path) == root &&
               std::none_of(job.unlisted.begin(), job.unlisted.end(), [&](const std::string& d) { return inside(path, d); });
    };
    const auto a = std::erase_if(entries_, [&](const auto& kv) { return gone(kv.first, kv.second.seen); });
    const auto b = std::erase_if(covers_, [&](const auto& kv) { return gone(kv.first, kv.second.seen); });
    if (a + b > 0) libraryDirty_ = cacheDirty_ = true;
}

void MusicIndex::Worker::readOne(Job& job) {
    Todo t = std::move(job.todo.front());
    job.todo.pop_front();
    if (!job.remote) {
        // The file as it is now (a pipe named .mp3 would block the open).
        struct stat st {};
        if (::stat(t.path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            if (!rootPresent(job, *rootOf(job))) {
                ++progress_.read;
                return finish(job, MusicRootState::Unavailable);
            }
            ++progress_.read;
            if (entries_.erase(t.path) > 0) libraryDirty_ = cacheDirty_ = true;
            return;
        }
        t.size = st.st_size;
        t.mtime = st.st_mtim.tv_sec * int64_t{1000000000} + st.st_mtim.tv_nsec;
    }
    AudioTags tags;
    bool ok = false, interrupted = false;
    const std::function<bool()> cancelled = job.remote ? shareCancel(t.path) : [this] { return s_->interrupt.load(); };
    if (opt_.readTags) ok = opt_.readTags(t.path, tags, cancelled, &interrupted);
    else if (job.remote) ok = probeRemoteAudioTags(t.path, tags, cancelled, &interrupted);
    else ok = probeAudioTags(t.path, tags);
    if (!ok && interrupted) {
        job.todo.push_front(std::move(t));
        if (job.remote) job.retryAfter = Clock::now() + kYield;
        return;
    }
    if (ok) {
        ++progress_.read;
        store(t, tags, *rootOf(job));
        return;
    }
    Entry fresh;
    fresh.size = t.size;
    fresh.mtime = t.mtime;
    fresh.seen = job.gen;
    const auto old = entries_.find(t.path);
    if (job.remote) {
        // The file, or the share? (Asked at most every few seconds.)
        if (Clock::now() - job.checked > std::chrono::seconds(10)) {
            std::vector<RemoteEntry> top;
            if (!shareListing(job, job.root, top)) {
                if (!shareCancel(job.root)()) return shareGone(job);
                job.todo.push_front(std::move(t));
                job.retryAfter = Clock::now() + kYield;
                return;
            }
            job.checked = Clock::now();
        }
        fresh.tries = (old != entries_.end() ? old->second.tries : 0) + 1;
        if (old != entries_.end() && old->second.track && fresh.tries < kShareTries) {
            old->second.tries = fresh.tries;  // (its old tags stay for now; read again with the next scan)
            cacheDirty_ = true;
            ++progress_.read;
            return;
        }
    } else if (::access(t.path.c_str(), R_OK) != 0) {
        ++progress_.read;
        ++progress_.unreadable;  // (no permission: not remembered, it may change without a new date)
        return;
    }
    ++progress_.read;
    ++progress_.unreadable;
    entries_[t.path] = std::move(fresh);
    libraryDirty_ = cacheDirty_ = true;
}

void MusicIndex::Worker::store(const Todo& t, const AudioTags& tags, const Root& root) {
    auto track = std::make_shared<MusicTrack>();
    track->path = t.path;
    track->title = cleanText(tags.title);
    if (track->title.empty()) track->title = cleanText(stemPart(t.path));
    track->artist = cleanText(tags.artist);
    track->albumArtist = cleanText(tags.albumArtist);
    track->album = cleanText(tags.album);
    track->track = tags.track;
    track->disc = tags.disc;
    track->year = tags.year;
    track->duration = tags.duration > 0.0 && tags.duration < 1e7 ? tags.duration : 0.0;
    track->compilation = tags.compilation;
    track->embeddedCover = tags.embeddedCover;
    // The first scan of a folder takes the file's date (else the whole library would be "recently added").
    const int64_t fileDate = t.path[0] == '/' ? t.mtime / 1000000000 : t.mtime;
    Entry& e = entries_[t.path];
    track->added = e.track ? e.track->added : (root.scanned || fileDate <= 0) ? now() : std::min(now(), fileDate);
    e.track = std::move(track);
    e.size = t.size;
    e.mtime = t.mtime;
    e.tries = 0;
    for (const auto& job : jobs_) if (job->root == root.path) e.seen = job->gen;
    libraryDirty_ = cacheDirty_ = true;
}

// ---- results --------------------------------------------------------------------------------------------

void MusicIndex::Worker::publish() {
    const auto start = Clock::now();
    purge();
    if (libraryDirty_) {
        std::vector<MusicLibrary::Item> items;
        items.reserve(entries_.size());
        for (const auto& [path, e] : entries_) {
            const Root* r = e.track ? owner(path) : nullptr;
            if (r != nullptr) items.push_back({e.track, static_cast<uint32_t>(r - roots_.data())});
        }
        MusicLibrary::FolderCovers covers;
        for (const auto& [dir, c] : covers_) covers.emplace(dir, c.name);
        library_ = MusicLibrary::build(std::move(items), covers);
        libraryDirty_ = false;
        buildTime_ = Clock::now() - start;
    }
    viewDirty_ = false;
    auto snap = std::make_shared<MusicSnapshot>();
    snap->loaded = true;
    snap->library = library_;
    snap->played = played_;
    for (MusicPlayed& p : snap->played) p.track = library_->find(p.path);
    std::vector<int> counts(roots_.size(), 0);
    for (uint32_t i = 0; i < library_->size(); ++i) ++counts[library_->rootOf(i)];
    for (std::size_t i = 0; i < roots_.size(); ++i) {
        MusicRoot r;
        r.path = roots_[i].path;
        r.state = owner(roots_[i].path)->state;
        r.tracks = counts[i];
        snap->roots.push_back(std::move(r));
    }
    std::shared_ptr<const MusicSnapshot> old;
    {
        std::lock_guard<std::mutex> lk(s_->viewMutex);
        snap->revision = s_->revision.load() + 1;
        old = std::exchange(s_->snapshot, std::move(snap));
        s_->revision.store(s_->snapshot->revision);
    }
    retired_.push_back(std::move(old));
    published_ = Clock::now();
}

void MusicIndex::Worker::setProgress() {
    progress_.scanning = !jobs_.empty();
    const auto now = Clock::now();
    progress_.waiting = progress_.scanning && std::all_of(jobs_.begin(), jobs_.end(), [&](const auto& j) {
        return j->remote && j->retryAfter > now && mustWait(j->root);
    });
    s_->scanning = progress_.scanning;
    s_->waiting = progress_.waiting;
    s_->folders = progress_.folders;
    s_->found = progress_.found;
    s_->toRead = progress_.toRead;
    s_->read = progress_.read;
    s_->unreadable = progress_.unreadable;
}

void MusicIndex::Worker::run() {
    // (Below the frame, decode and audio threads, as the thumbnail worker.)
    ::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), 10);
    rootsFile_ = opt_.configDir + "/music-roots.txt";
    historyFile_ = opt_.configDir + "/music_history.tsv";
    cacheFile_ = opt_.cacheDir + "/music_index.tsv";
    loadRoots();
    loadCache();
    loadHistory();
    publish();
    startScan();

    bool scanning = true;
    for (;;) {
        std::deque<Command> commands;
        bool quit = false;
        if (s_->interrupt.load()) {
            std::lock_guard<std::mutex> lk(s_->mutex);
            commands.swap(s_->commands);
            s_->interrupt.store(s_->quit);
            quit = s_->quit;
        }
        for (Command& c : commands) handle(c);
        if (quit) break;

        // Local folders first, then the shares that do not have to wait: one busy or slow share never keeps
        // the others from being read.
        const auto now = Clock::now();
        Job* next = nullptr;
        for (const auto& j : jobs_) {
            if (j->retryAfter > now) continue;
            if (next == nullptr || (next->remote && !j->remote)) next = j.get();
        }
        if (next != nullptr) step(*next);
        setProgress();

        if (scanning && jobs_.empty()) {
            PIXELVR_LOG_INFO("Music index: scan ended, %d files in %d folders, %d read (%d without readable tags), %d over the limit",
                             progress_.found, progress_.folders, progress_.read, progress_.unreadable, skippedOverLimit_);
            if (std::exchange(usedSftp_, false)) remoteDropIdleConns();
        }
        scanning = !jobs_.empty();

        // Results now and then while a scan runs, at once when it is done or only waits.
        const auto pause = next == nullptr ? Clock::duration::zero()
                                           : std::max<Clock::duration>(std::chrono::seconds(2), buildTime_ * 20);
        if ((libraryDirty_ && (jobs_.empty() || Clock::now() - published_ > pause)) || viewDirty_) publish();
        if (cacheDirty_ && (jobs_.empty() || Clock::now() - saved_ > std::chrono::seconds(30))) saveCache();
        std::erase_if(retired_, [](const auto& p) { return p.use_count() == 1; });

        if (next != nullptr) continue;
        std::unique_lock<std::mutex> lk(s_->mutex);
        auto woken = [&] { return s_->quit || !s_->commands.empty(); };
        if (woken()) continue;
        if (jobs_.empty()) {
            s_->idle = true;
            s_->cv.notify_all();
            // (An old snapshot somebody still holds is looked at again now and then.)
            if (retired_.empty()) s_->cv.wait(lk, woken);
            else s_->cv.wait_for(lk, std::chrono::seconds(1), woken);
        } else {
            s_->cv.wait_for(lk, std::chrono::milliseconds(100), woken);
        }
    }
    if (cacheDirty_) saveCache();
}

// ---- MusicIndex -----------------------------------------------------------------------------------------

MusicIndex::MusicIndex() : MusicIndex(Options{}) {}

MusicIndex::MusicIndex(Options options) : shared_(std::make_shared<Shared>()) {
    const char* h = std::getenv("HOME");
    const std::string home = h ? h : ".";
    if (options.configDir.empty()) options.configDir = home + "/.config/pixelvr";
    if (options.cacheDir.empty()) options.cacheDir = home + "/.cache/pixelvr";
    if (options.defaultRoots.empty()) options.defaultRoots = {home + "/Music"};
    shared_->options = std::move(options);
    auto empty = std::make_shared<MusicSnapshot>();
    empty->library = std::make_shared<MusicLibrary>();
    shared_->snapshot = std::move(empty);
}

MusicIndex::~MusicIndex() {
    std::unique_lock<std::mutex> lk(shared_->mutex);
    shared_->quit = true;
    shared_->interrupt.store(true);
    shared_->cv.notify_all();
    // (Long enough to write the cache. The thread is detached and owns what it uses, so a server that does
    // not answer cannot hold up the player's exit.)
    if (shared_->started) shared_->cv.wait_for(lk, std::chrono::milliseconds(750), [&] { return shared_->exited; });
}

void MusicIndex::start() {
    std::lock_guard<std::mutex> lk(shared_->mutex);
    if (std::exchange(shared_->started, true)) return;
    std::thread([s = shared_] {
        Worker(s).run();
        std::lock_guard<std::mutex> done(s->mutex);
        s->exited = true;
        s->cv.notify_all();
    }).detach();
}

void MusicIndex::rescan() { shared_->send({Shared::Command::Kind::Rescan, {}, {}, {}, {}}); }
void MusicIndex::cancelScan() { shared_->send({Shared::Command::Kind::Cancel, {}, {}, {}, {}}); }

std::shared_ptr<const MusicSnapshot> MusicIndex::snapshot() const {
    std::lock_guard<std::mutex> lk(shared_->viewMutex);
    return shared_->snapshot;
}
uint64_t MusicIndex::revision() const { return shared_->revision.load(); }
MusicScanProgress MusicIndex::progress() const {
    MusicScanProgress p;
    p.scanning = shared_->scanning;
    p.waiting = shared_->waiting;
    p.folders = shared_->folders;
    p.found = shared_->found;
    p.toRead = shared_->toRead;
    p.read = shared_->read;
    p.unreadable = shared_->unreadable;
    return p;
}

MusicRootCheck MusicIndex::addRoot(const std::string& path) {
    std::string norm;
    const MusicRootCheck check = checkMusicRoot(path, &norm);
    if (check == MusicRootCheck::Ok) shared_->send({Shared::Command::Kind::AddRoot, norm, {}, {}, {}});
    return check;
}
void MusicIndex::removeRoot(const std::string& path) {
    std::string norm;
    if (checkMusicRoot(path, &norm) != MusicRootCheck::Ok) norm = path;
    shared_->send({Shared::Command::Kind::RemoveRoot, norm, {}, {}, {}});
}
void MusicIndex::notePlayed(const std::string& path, const std::string& title, const std::string& artist) {
    shared_->send({Shared::Command::Kind::Played, path, title, artist, {}});
}
void MusicIndex::clearHistory() { shared_->send({Shared::Command::Kind::ClearHistory, {}, {}, {}, {}}); }
void MusicIndex::forget(const std::vector<std::string>& paths) {
    shared_->send({Shared::Command::Kind::Forget, {}, {}, {}, paths});
}
void MusicIndex::purgePrivate() { shared_->send({Shared::Command::Kind::Purge, {}, {}, {}, {}}); }

bool MusicIndex::waitIdleForTest(std::chrono::milliseconds timeout) const {
    std::unique_lock<std::mutex> lk(shared_->mutex);
    return shared_->cv.wait_for(lk, timeout, [&] { return shared_->idle && shared_->commands.empty(); });
}

}  // namespace pixelvr
