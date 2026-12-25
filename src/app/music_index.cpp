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
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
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

// The disc number of a folder that holds one disc of an album, 0 for any other name: "CD1", "Disc 02",
// "disk-3" (the album is the folder above), "Album (CD 1)", "Album - Disc 2" (its other discs lie next to
// it). `album` gets the name in front of the disc, empty for the first kind.
int discFolder(std::string_view name, std::string_view& album) {
    album = {};
    std::string s;
    for (const char c : name) s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::size_t e = s.size();
    if (e > 0 && (s[e - 1] == ')' || s[e - 1] == ']')) --e;
    std::size_t i = e;
    while (i > 0 && s[i - 1] >= '0' && s[i - 1] <= '9') --i;
    if (i == e || e - i > 2) return 0;
    const int n = std::atoi(s.substr(i, e - i).c_str());
    while (i > 0 && std::strchr(" _-.#", s[i - 1]) != nullptr) --i;
    std::size_t word = 0;
    for (const std::string_view w : {"cd", "disc", "disk"}) {
        if (i >= w.size() && s.compare(i - w.size(), w.size(), w) == 0) word = w.size();
    }
    if (word == 0) return 0;
    i -= word;
    if (i == 0) return e == s.size() ? n : 0;
    if (std::strchr(" _-.([,", s[i - 1]) == nullptr) return 0;  // (a word that only ends like that)
    while (i > 0 && std::strchr(" _-.([,", s[i - 1]) != nullptr) --i;
    album = name.substr(0, i);
    return album.empty() ? 0 : n;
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
        uint64_t stamp = 0;
    };
    std::vector<Info> info(n);
    std::vector<Folder> folders;           // by its own path
    std::vector<uint32_t> folderGroup;     // folder -> index into groups
    std::vector<std::string> groups;       // album folder paths
    {
        std::unordered_map<std::string_view, uint32_t> folderIds;
        std::unordered_map<std::string, uint32_t> groupIds;
        auto coverIn = [&](Folder& f, const std::string& dir) {
            const auto it = covers.find(dir);
            if (it == covers.end()) return;
            f.cover = dir + "/" + it->second.name;
            f.stamp = it->second.stamp;
        };
        for (std::size_t i = 0; i < n; ++i) {
            const MusicTrack& t = *all[i].track;
            const std::string_view dir = folderPart(t.path);
            const auto [it, fresh] = folderIds.emplace(dir, static_cast<uint32_t>(folders.size()));
            if (fresh) {
                Folder f;
                f.path = std::string(dir);
                std::string_view name;
                f.disc = discFolder(namePart(dir), name);
                std::string group = f.disc > 0 ? std::string(folderPart(dir)) : f.path;
                if (!name.empty()) group += "/" + std::string(name);  // ("Album (CD 1)": its discs share "Album")
                coverIn(f, f.path);
                if (f.cover.empty() && f.disc > 0) coverIn(f, group);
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
    // Two folders that both have a track 1 of the same disc: the same album twice (FLAC and MP3), or two
    // albums of one name (a band's two self-titled ones). One album per folder then, never both mixed.
    // (Tracks without a number: only when the title is the same too.)
    for (std::size_t a = 0, count = albumTracks.size(); a < count; ++a) {
        std::map<uint32_t, std::vector<uint32_t>> byGroup;
        for (const uint32_t i : albumTracks[a]) byGroup[groupOf(i)].push_back(i);
        if (byGroup.size() < 2) continue;
        std::map<std::tuple<int, int, std::string>, uint32_t> seen;
        bool twice = false;
        for (const uint32_t i : albumTracks[a]) {
            const MusicTrack& t = *all[i].track;
            const auto [it, fresh] = seen.emplace(
                std::make_tuple(info[i].disc, t.track, t.track > 0 ? std::string() : musicFold(t.title)), groupOf(i));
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
        uint64_t sharedStamp = 0;
        for (const uint32_t i : tracks) {
            const Folder& f = folders[info[i].folder];
            if (f.cover.empty()) continue;
            if (albumsIn[info[i].folder].size() == 1) {
                al.cover = f.cover;
                al.coverStamp = f.stamp;
                break;
            }
            if (shared.empty()) {
                shared = f.cover;
                sharedStamp = f.stamp;
            }
        }
        for (std::size_t k = 0; al.cover.empty() && k < tracks.size(); ++k) {
            if (!all[tracks[k]].track->embeddedCover) continue;
            al.cover = all[tracks[k]].track->path;
            al.coverStamp = all[tracks[k]].stamp;
            al.coverIsTrack = true;
        }
        if (al.cover.empty()) {
            al.cover = shared;
            al.coverStamp = sharedStamp;
        }
        for (const uint32_t i : tracks) {
            const auto at = std::lower_bound(al.roots.begin(), al.roots.end(), all[i].root);
            if (at == al.roots.end() || *at != all[i].root) al.roots.insert(at, all[i].root);
        }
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
        std::vector<std::string> keys(albums.size()), byArtist(albums.size());
        lib->albums_.reserve(albums.size());
        for (std::size_t k = 0; k < order.size(); ++k) {
            lib->albums_.push_back(std::move(albums[order[k]]));
            keys[k] = std::move(albumArtistKey[order[k]]);
            byArtist[k] = std::move(artistKeys[order[k]]);
        }
        albumArtistKey = std::move(keys);
        auto last = [&](uint32_t a) { return lib->albums_[a].artist.empty() ? 2 : lib->albums_[a].compilation ? 1 : 0; };
        lib->albumsByArtist_ = sortedOrder(lib->albums_.size(), [&](uint32_t x, uint32_t y) {
            if (last(x) != last(y)) return last(x) < last(y);
            if (const int c = byArtist[x].compare(byArtist[y]); c != 0) return c < 0;
            const int a = lib->albums_[x].year, b = lib->albums_[y].year;
            if (a != b) return (a > 0 ? a : INT_MAX) < (b > 0 ? b : INT_MAX);
            return x < y;  // (by title)
        });
    }
    lib->disc_.resize(n);
    for (std::size_t i = 0; i < n; ++i) lib->disc_[i] = info[i].disc;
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
                return lib->albums_[x].year > lib->albums_[y].year;  // (unknown is 0)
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

// What must never get into the index: vault files and folders (this vault, one on another card, vault
// shares), other private folders, web addresses. The rules of VaultManager::isPrivatePath() and
// mediaPathPrivate() with a copy of the places, taken once for many paths: both take locks the frame
// thread needs too.
class PrivatePlaces {
public:
    // True when they are not the same as before.
    bool refresh() {
        const uint64_t shares = SmbCredentialsManager::vaultSharesRevision();
        std::vector<std::string> dirs = log::private_roots();
        if (std::string vault = VaultManager::instance().vaultDir(); !vault.empty()) dirs.push_back(std::move(vault));
        if (inShare_ && shares == shares_ && dirs == dirs_) return false;
        shares_ = shares;
        dirs_ = std::move(dirs);
        inShare_ = SmbCredentialsManager::vaultShareTest();
        return true;
    }
    bool contains(const std::string& path) const {
        if (path.empty() || hasPrefix(path, "http://") || hasPrefix(path, "https://")) return true;
        if (path.find("/.pixelvr_vault") != std::string::npos || path.find(".pvrv") != std::string::npos) return true;
        if (std::any_of(dirs_.begin(), dirs_.end(), [&](const std::string& d) { return inside(path, d); })) return true;
        return path[0] != '/' && inShare_ && inShare_(path);
    }

private:
    std::vector<std::string> dirs_;
    std::function<bool(const std::string&)> inShare_;
    uint64_t shares_ = 0;
};

// A login or a token in an address (never stored).
bool hasLogin(const std::string& uri) {
    const std::size_t scheme = uri.find("://");
    if (scheme == std::string::npos) return false;
    return uri.substr(scheme + 3, uri.find('/', scheme + 3) - (scheme + 3)).find('@') != std::string::npos;
}

// Folders servers and systems keep for themselves; hidden ones are skipped as everywhere in the player.
bool skippedFolder(std::string_view name) {
    return name.empty() || name[0] == '.' || name == "@eaDir" || name == "#recycle" || name == "$RECYCLE.BIN" ||
           name == "System Volume Information" || name == "lost+found" ||
           name == "dosdevices";  // (Wine's drive letters: links to "/" and to every other drive)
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

std::string hex(uint64_t v) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "%llx", static_cast<unsigned long long>(v));
    return buf;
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
    PrivatePlaces places;
    places.refresh();
    if (places.contains(p)) return MusicRootCheck::Private;
    if (normalized) *normalized = p;
    return MusicRootCheck::Ok;
}

// ---- index: shared state and the share thread -------------------------------------------------------------

struct MusicIndex::Shared {
    struct Command {
        enum class Kind { Rescan, Cancel, AddRoot, RemoveRoot, Played, RenamePlaylist, ClearHistory, Forget, Purge } kind;
        std::string path, title, artist;
        std::vector<std::string> paths;  // (RenamePlaylist: from, to)
        MusicSource source;
    };
    Options options;

    std::mutex mutex;  // commands, roots, and the flags up to `sharesRunning`
    std::condition_variable cv;
    std::deque<Command> commands;
    std::vector<std::string> roots;  // the library folders, for addRoot() and rootCovering()
    bool rootsKnown = false;
    bool started = false, quit = false, idle = false, exited = false;
    bool urgent = false;         // a change that has to reach the disk is on its way
    bool answered = false;       // a share request is done
    bool sharesRunning = false;  // the share thread is there
    std::atomic<bool> interrupt{false};  // a command or the end waits
    std::atomic<bool> quitting{false};
    std::atomic<bool> abandoned{false};  // the player did not wait any longer: nothing global may be touched

    // (The worker runs at a low priority: it takes a lock the frame thread also takes only when there is
    // something to hand over, never once per file, so it is hardly ever preempted while holding one.)
    mutable std::mutex viewMutex;  // snapshot, rootProgress; only ever held to copy or swap them
    std::shared_ptr<const MusicSnapshot> snapshot;
    std::shared_ptr<const std::vector<MusicRootProgress>> rootProgress;
    std::atomic<uint64_t> revision{0};
    std::atomic<bool> scanning{false}, waiting{false};  // MusicScanProgress
    std::atomic<int> folders{0}, found{0}, toRead{0}, read{0}, unreadable{0};

    void enqueue(Command c) {  // (mutex is held)
        urgent = urgent || (c.kind != Command::Kind::Rescan && c.kind != Command::Kind::Cancel);
        commands.push_back(std::move(c));
        idle = false;
        interrupt.store(true);
    }
    void send(Command c) {
        {
            std::lock_guard<std::mutex> lk(mutex);
            enqueue(std::move(c));
        }
        cv.notify_all();
    }

    // Share requests: everything that may wait for a server happens on a thread of its own. The worker
    // asks, goes on, and takes the answer when it is there; one nobody wants any more is only told to stop.
    struct Reply {
        std::atomic<bool> stop{false};
        std::atomic<bool> done{false};  // (the rest belongs to the share thread until then)
        bool ok = false;
        bool yielded = false;  // stopped (playback needs the network): says nothing about the share
        std::vector<RemoteEntry> rows;
        AudioTags tags;
    };
    struct Request {
        enum class Kind { List, Read, Close, DropIdle } kind;
        std::string uri;
        std::shared_ptr<RemoteFolderLister> lister;  // (made and used and closed there)
        std::shared_ptr<Reply> reply;
    };
    std::mutex sharesMutex;
    std::condition_variable sharesCv;
    std::deque<Request> requests;
    bool sharesQuit = false;

    void ask(const std::shared_ptr<Shared>& self, Request r);
    void run(Request& r);
    void runShares();
};

void MusicIndex::Shared::ask(const std::shared_ptr<Shared>& self, Request r) {
    {
        std::lock_guard<std::mutex> lk(mutex);
        if (!sharesRunning) {
            if (quit) return;
            sharesRunning = true;
            std::thread([self] {
                ::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), 10);
                self->runShares();
            }).detach();
        }
    }
    {
        std::lock_guard<std::mutex> lk(sharesMutex);
        requests.push_back(std::move(r));
    }
    sharesCv.notify_all();
}

void MusicIndex::Shared::runShares() {
    for (;;) {
        Request r;
        {
            std::unique_lock<std::mutex> lk(sharesMutex);
            sharesCv.wait(lk, [&] { return sharesQuit || !requests.empty(); });
            if (requests.empty() || sharesQuit) break;
            r = std::move(requests.front());
            requests.pop_front();
        }
        run(r);
        if (r.reply) {
            r.reply->done.store(true);
            std::lock_guard<std::mutex> lk(mutex);
            answered = true;
        }
        cv.notify_all();
    }
    {
        std::deque<Request> rest;
        std::lock_guard<std::mutex> lk(sharesMutex);
        rest.swap(requests);
    }
    std::lock_guard<std::mutex> lk(mutex);
    sharesRunning = false;
    cv.notify_all();
}

void MusicIndex::Shared::run(Request& r) {
    if (r.kind == Request::Kind::Close) {
        r.lister.reset();
        return;
    }
    if (r.kind == Request::Kind::DropIdle) {
        if (!quitting) remoteDropIdleConns();
        return;
    }
    Reply& reply = *r.reply;
    bool stopped = false;
    const std::function<bool()> cancelled = [&] {
        const bool now = reply.stop || quitting || (options.mustWait ? options.mustWait(r.uri) : musicRemoteProbeShouldWait(r.uri, netplay::busy(), netplay::openStreams()));
        stopped = stopped || now;
        return now;
    };
    if (!cancelled()) {
        if (r.kind == Request::Kind::List) {
            std::string err;
            reply.ok = options.listShare ? options.listShare(r.uri, reply.rows, err, cancelled)
                                         : r.lister->list(r.uri, reply.rows, err, cancelled);
        } else if (options.readTags) {
            const MusicRead got = options.readTags(r.uri, reply.tags, cancelled);
            reply.ok = got == MusicRead::Ok;
            stopped = stopped || got == MusicRead::Interrupted;
        } else {
            bool interrupted = false;
            reply.ok = probeRemoteAudioTags(r.uri, reply.tags, cancelled, &interrupted);
            stopped = stopped || interrupted;
        }
    }
    reply.yielded = !reply.ok && stopped;
}

// ---- worker -----------------------------------------------------------------------------------------------

class MusicIndex::Worker {
public:
    explicit Worker(std::shared_ptr<Shared> shared) : s_(std::move(shared)), opt_(s_->options) {}
    ~Worker() {
        if (lock_ >= 0) ::close(lock_);
    }
    void run();

private:
    using Clock = std::chrono::steady_clock;
    using Command = Shared::Command;
    using Ask = Shared::Request::Kind;
    using Counter = int MusicScanCounts::*;

    struct Entry {
        std::shared_ptr<const MusicTrack> track;  // null: could not be read (kept, so it is not opened again)
        int64_t size = 0, mtime = 0;              // local mtime in ns, a share's as it says
        int tries = 0;                            // scans that found nothing to play in it
        uint32_t seen = 0;                        // the last walk that met it
    };
    struct Cover {
        std::string name;
        uint64_t stamp = 0;  // of its size and date
        uint32_t seen = 0;
    };
    // A folder (or file) below a library folder that really lies elsewhere: a link, or another drive
    // mounted there. By the path the library uses.
    struct Link {
        std::string real, mount;  // where it leads; the mount point that holds it
        uint32_t seen = 0;
    };
    // A share folder that is suddenly empty (a disk that is not mounted on the server?): believed late.
    struct Suspect {
        int scans = 0;
        int64_t since = 0;
        uint32_t seen = 0;
    };
    struct Root {
        std::string path;
        std::string real;   // local: resolved, once it has been there
        std::string mount;  // local: the mount point it was on (a drive that is not there now)
        bool scanned = false;  // read completely once: files that turn up later are "added" now
        bool effective = true;  // has a scan of its own (else it is read with the folder around it)
        MusicRootState state = MusicRootState::Pending;
        int64_t lastChecked = 0, savedChecked = 0;
        MusicScanCounts counts;  // of the last scan
    };
    struct Played {
        MusicPlayed item;
        std::string real;  // the resolved path, when it is another one
    };
    struct PlayedList {
        MusicPlayedList item;
        std::string real;              // of the playlist file
        std::string track, trackReal;  // the track it was started with (what an album is privacy-checked by)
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
        uint64_t dev = 0;  // local: the device of the folder it is in
        bool link = false;
    };
    struct Todo {
        std::string path;
        int64_t size = 0, mtime = 0;
    };
    // The scan of one library folder, in small steps (one folder listed or one file read each). A step on
    // a share runs up to its first question that has no answer yet, and again from its start when the
    // answer is there, so it changes nothing before it has them all.
    struct Job {
        explicit Job(std::shared_ptr<Shared> s) : shared(std::move(s)) {}
        ~Job() {
            forgetAnswers();
            if (lister) shared->ask(shared, {Ask::Close, {}, std::move(lister), nullptr});
        }
        std::shared_ptr<Shared> shared;
        std::string root;
        bool remote = false, started = false, again = false;
        bool waiting = false;   // for playback that uses the network
        bool draining = false;  // reading what the walk has collected so far
        bool walked = false;
        bool partial = false;   // not everything was listed: nothing is removed at the end
        uint32_t gen = 0;
        MusicScanCounts counts;
        std::vector<Dir> dirs, links;        // still to list; links after everything that is really there
        std::vector<std::string> fileLinks;
        std::set<std::pair<uint64_t, uint64_t>> dirsSeen, filesSeen;  // device, inode
        std::vector<std::string> otherRoots;                          // the other library folders, resolved
        std::set<std::pair<uint64_t, uint64_t>> otherRootIds;
        std::vector<std::string> unlisted;                            // what could not be listed: kept
        std::unordered_map<std::string, std::set<std::string>> expected;  // share: what the index has where
        std::deque<Todo> todo;
        std::shared_ptr<RemoteFolderLister> lister;
        Clock::time_point retryAfter{}, checked{}, loginChecked{};

        struct Question {
            Ask kind;
            std::string uri;
            std::shared_ptr<Shared::Reply> reply;
        };
        std::string subject;  // what the questions are about
        std::vector<Question> asked;
        std::size_t next = 0;

        bool pending() const { return !asked.empty() && !asked.back().reply->done; }
        void forgetAnswers() {
            for (const Question& q : asked) q.reply->stop = true;
            asked.clear();
            next = 0;
            subject.clear();
        }
        void about(const std::string& what) {  // the start of a step
            if (subject != what) forgetAnswers();
            subject = what;
            next = 0;
        }
        // The answer to the step's next question; null: not there yet, leave the step.
        Shared::Reply* ask(Ask kind, const std::string& uri) {
            if (next < asked.size() && (asked[next].kind != kind || asked[next].uri != uri)) {
                const std::string keep = subject;
                forgetAnswers();
                subject = keep;
            }
            if (next < asked.size()) {
                Shared::Reply* r = asked[next].reply.get();
                if (!r->done) return nullptr;
                ++next;
                return r;
            }
            if (!lister && !shared->options.listShare) lister = std::make_shared<RemoteFolderLister>();
            asked.push_back({kind, uri, std::make_shared<Shared::Reply>()});
            shared->ask(shared, {kind, uri, lister, asked.back().reply});
            return nullptr;
        }
    };
    static constexpr int kMaxDepth = 32;
    static constexpr int kMaxFolders = 50000;      // per library folder
    static constexpr std::size_t kShareBatch = 200;  // share files read before the walk goes on
    static constexpr int kTries = 3;                 // scans that open a file with nothing to play in it
    static constexpr int kEmptyScans = 3;            // a share folder is believed to be empty after so many
    static constexpr int64_t kEmptySeconds = 3600;   // scans and so much time
    static constexpr int64_t kCheckedSeconds = 3600;  // the time of the last check on disk is at most this old
    static constexpr auto kYield = std::chrono::milliseconds(300);

    std::shared_ptr<Shared> s_;
    const Options& opt_;
    std::string rootsFile_, cacheFile_, historyFile_;
    PrivatePlaces places_;
    bool placesChanged_ = true;
    Clock::time_point placesRead_{};
    std::vector<Root> roots_;
    std::unordered_map<std::string, Entry> entries_;
    std::unordered_map<std::string, Cover> covers_;
    std::unordered_map<std::string, Link> links_;
    std::unordered_map<std::string, Suspect> suspects_;
    std::vector<std::string> offline_;  // the links whose drive is not there, sorted
    std::vector<Played> played_;
    std::vector<PlayedList> lists_;
    std::vector<std::unique_ptr<Job>> jobs_;
    MusicScanCounts counts_;
    std::shared_ptr<const MusicLibrary> library_ = std::make_shared<MusicLibrary>();
    std::vector<std::shared_ptr<const MusicSnapshot>> retired_;  // freed here, never on the caller's thread
    bool libraryDirty_ = true, viewDirty_ = true;
    bool publishNow_ = false;    // something was forgotten: it leaves the views at once
    bool rootsChanged_ = false;  // Shared::roots is behind
    bool usedSftp_ = false;
    std::shared_ptr<const std::vector<MusicRootProgress>> shownProgress_;
    std::size_t shownJobs_ = 0;
    Clock::time_point shownAt_{};
    Clock::time_point published_{}, saved_ = Clock::now();
    Clock::duration buildTime_{};
    uint32_t gen_ = 0;
    int skippedOverLimit_ = 0;

    // One file on disk: what it still lacks. `hide`: it holds something that must not be there any more.
    struct Pending {
        bool dirty = false, hide = false;
    };
    Pending rootsSave_, cacheSave_, historySave_;
    Clock::time_point saveRetry_{};
    Clock::duration saveTime_{};
    int lock_ = -1;        // the lock file: held by the player that writes
    bool writer_ = false;
    Clock::time_point lockTried_{};
    std::vector<Command> replay_;  // changes made while another player held the lock

    int64_t now() const {
        if (opt_.now) return opt_.now();
        return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }
    bool mustWait(const std::string& uri) const {
        return opt_.mustWait ? opt_.mustWait(uri) : musicRemoteProbeShouldWait(uri, netplay::busy(), netplay::openStreams());
    }
    std::string mountOf(const std::string& real, const sdcard_detail::Mounts& mounts) const {
        return opt_.mountOf ? opt_.mountOf(real) : mountPointIn(mounts, real);
    }
    void changed() { libraryDirty_ = cacheSave_.dirty = true; }
    void count(Job& job, Counter c, int n = 1) {
        counts_.*c += n;
        job.counts.*c += n;
    }

    // roots
    const Root* owner(const std::string& path) const;
    void updateRoots();
    void loadRoots();
    std::string rootsText() const;

    // files
    void loadCache();
    std::string cacheText();
    void loadHistory();
    std::string historyText() const;
    void load();
    bool save(const std::string& file, const std::string& text, Pending& state);
    void saveAll(bool final);
    bool takeLock();
    void takeOver();

    // commands
    void handle(Command& c);
    void notePlayed(const Command& c);
    void renamePlaylist(const std::string& from, const std::string& to);
    std::string realOf(const std::string& path) const;
    using Hit = std::function<bool(const std::string& path, const std::string& real)>;
    void drop(const Hit& hit);
    void dropLists(const Hit& hit);
    void readPlaces();
    void purge(bool resolveAgain = false);

    // scan
    void startScan(const std::string& only = {});
    void scanLinksInto(const std::string& real, const std::string& except);
    void step(Job& job);
    bool begin(Job& job, Root& root);
    bool rootPresent(Root& root);
    void checkLinks();
    bool offline(const std::string& path) const;
    void noteLink(Job& job, const std::string& path, const std::string& real);
    void listLocal(Job& job, const Dir& dir, bool isRoot);
    void takeFileLinks(Job& job);
    void later(Job& job);
    bool keepForNow(Job& job, const std::string& path);
    void listShare(Job& job);
    void shareGone(Job& job);
    void found(Job& job, const std::string& path, int64_t size, int64_t mtime);
    void setCover(Job& job, const std::string& dir, const std::string& name, uint64_t stamp);
    void readLocal(Job& job);
    void readShare(Job& job);
    void noAudio(Job& job, const Todo& t);
    void store(const Todo& t, const AudioTags& tags, const Root& root);
    void endWalk(Job& job);
    void finish(Job& job, MusicRootState state);
    Root* rootOf(const Job& job);

    void publish();
    void setProgress();
};

// ---- worker: library folders and files --------------------------------------------------------------------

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
    rootsChanged_ = true;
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

std::string MusicIndex::Worker::rootsText() const {
    std::string out = "# Music library folders, one per line (written by the player)\n";
    for (const Root& r : roots_) out += r.path + "\n";
    return out;
}

// R <folder> <mount point> <scanned once> <last checked>
// C <folder> <cover file name> <stamp>
// L <path> <where it really is> <mount point>
// E <share folder> <scans it was empty in> <since>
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
        if (f[0] == "R" && f.size() == 5) {
            for (Root& r : roots_) {
                if (r.path != f[1]) continue;
                r.mount = f[2];
                r.scanned = f[3] == "1";
                r.lastChecked = r.savedChecked = toInt(f[4]);
            }
        } else if (f[0] == "C" && f.size() == 4) {
            if (owner(f[1]) == nullptr) return;
            covers_[f[1]].name = f[2];
            covers_[f[1]].stamp = std::strtoull(f[3].c_str(), nullptr, 16);
        } else if (f[0] == "L" && f.size() == 4) {
            if (owner(f[1]) == nullptr) return;
            links_[f[1]].real = f[2];
            links_[f[1]].mount = f[3];
        } else if (f[0] == "E" && f.size() == 4) {
            if (owner(f[1]) == nullptr) return;
            suspects_[f[1]].scans = static_cast<int>(toInt(f[2]));
            suspects_[f[1]].since = toInt(f[3]);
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
        cacheSave_.dirty = true;
        PIXELVR_LOG_WARN("Music index: %d damaged lines left out of the cache", damaged);
    }
    PIXELVR_LOG_INFO("Music index: %d files known from the last session%s", static_cast<int>(entries_.size()),
                     ours ? "" : " (no usable cache)");
}

std::string MusicIndex::Worker::cacheText() {
    std::string out = std::string(kCacheHeader) + "\n";
    out.reserve(entries_.size() * 256 + 1024);
    LineWriter w;
    for (Root& r : roots_) {
        w.field("R").field(r.path).field(r.mount).field(int64_t{r.scanned}).field(r.lastChecked).end(out);
        r.savedChecked = r.lastChecked;
    }
    for (const auto& [dir, cover] : covers_) w.field("C").field(dir).field(cover.name).field(hex(cover.stamp)).end(out);
    for (const auto& [path, link] : links_) w.field("L").field(path).field(link.real).field(link.mount).end(out);
    for (const auto& [path, s] : suspects_) w.field("E").field(path).field(int64_t{s.scans}).field(s.since).end(out);
    static const MusicTrack kNone;
    for (const auto& [path, e] : entries_) {
        const MusicTrack& t = e.track ? *e.track : kNone;
        const int64_t flags = (t.embeddedCover ? 1 : 0) | (t.compilation ? 2 : 0) | (e.track ? 0 : 4);
        w.field("T").field(path).field(e.size).field(e.mtime).field(t.added).field(int64_t{e.tries});
        w.field(int64_t{t.track}).field(int64_t{t.disc}).field(int64_t{t.year});
        w.field(static_cast<int64_t>(t.duration * 1000.0 + 0.5)).field(flags);
        w.field(t.title).field(t.artist).field(t.albumArtist).field(t.album).end(out);
    }
    return out;
}

// P <time> <path> <real path> <title> <artist> <source kind> <album id> <playlist> <source title>
// S <time> <kind> <album id> <playlist> <its real path> <title> <artist> <first track> <its real path>
void MusicIndex::Worker::loadHistory() {
    auto source = [](const std::string& kind, const std::string& album, const std::string& playlist, const std::string& title) {
        MusicSource s;
        s.kind = kind == "1" ? MusicSource::Kind::Album : kind == "2" ? MusicSource::Kind::Playlist : MusicSource::Kind::None;
        s.album = std::strtoull(album.c_str(), nullptr, 16);
        s.playlist = playlist;
        s.title = title;
        return s;
    };
    readLines(historyFile_, kHistoryHeader, [&](const std::string& line) {
        const std::vector<std::string> f = readLine(line);
        if (f.size() != 10) return;
        if (f[0] == "P" && played_.size() < kMaxPlayed && !hasLogin(f[2])) {
            Played p;
            p.item.playedAt = toInt(f[1]);
            p.item.path = f[2];
            p.real = f[3];
            p.item.title = f[4];
            p.item.artist = f[5];
            p.item.source = source(f[6], f[7], f[8], f[9]);
            played_.push_back(std::move(p));
        } else if (f[0] == "S" && lists_.size() < kMaxPlayedLists && !hasLogin(f[4])) {
            PlayedList p;
            p.item.playedAt = toInt(f[1]);
            p.item.source = source(f[2], f[3], f[4], f[6]);
            p.real = f[5];
            p.item.artist = f[7];
            p.track = f[8];
            p.trackReal = f[9];
            if (p.item.source.kind != MusicSource::Kind::None) lists_.push_back(std::move(p));
        }
    });
}

std::string MusicIndex::Worker::historyText() const {
    std::string out = std::string(kHistoryHeader) + "\n";
    LineWriter w;
    for (const Played& p : played_) {
        const MusicSource& s = p.item.source;
        w.field("P").field(p.item.playedAt).field(p.item.path).field(p.real).field(p.item.title).field(p.item.artist);
        w.field(int64_t(s.kind)).field(hex(s.album)).field(s.playlist).field(s.title).end(out);
    }
    for (const PlayedList& p : lists_) {
        const MusicSource& s = p.item.source;
        w.field("S").field(p.item.playedAt).field(int64_t(s.kind)).field(hex(s.album)).field(s.playlist).field(p.real);
        w.field(s.title).field(p.item.artist).field(p.track).field(p.trackReal).end(out);
    }
    return out;
}

void MusicIndex::Worker::load() {
    loadRoots();
    loadCache();
    loadHistory();
    placesChanged_ = true;  // (all of it is checked before it is shown)
}

// False: not on disk, `state` says what is missing (tried again later). When the old file holds
// something private, it does not stay either: better a library that is read again.
bool MusicIndex::Worker::save(const std::string& file, const std::string& text, Pending& state) {
    bool ok = writeFile(file, text);
    if (!ok && state.hide) {
        ::unlink(file.c_str());
        ok = writeFile(file, text);  // (a full disk has room now)
        state.hide = false;
    }
    if (ok) {
        state = {};
        return true;
    }
    if (saveRetry_ <= Clock::now()) PIXELVR_LOG_WARN("Music index: a file could not be saved, trying again later");
    saveRetry_ = Clock::now() + std::chrono::seconds(30);
    return false;
}

// `final`: the player ends.
void MusicIndex::Worker::saveAll(bool final) {
    if (!writer_) return;
    const auto start = Clock::now();
    const bool wait = !final && start < saveRetry_;
    auto due = [&](const Pending& p) { return p.dirty && (!wait || p.hide); };
    auto cacheDue = [&] {
        if (!due(cacheSave_)) return false;
        if (cacheSave_.hide) return true;
        if (!final) return jobs_.empty() || start - saved_ > std::chrono::seconds(30);
        // At the end only what is done before the player stops waiting: half a file helps nobody, and the
        // last checkpoint is there.
        const Clock::duration guess = entries_.size() * std::chrono::microseconds(20);
        return (saveTime_ > Clock::duration::zero() ? saveTime_ : guess) < std::chrono::milliseconds(400);
    };
    if (!due(rootsSave_) && !due(historySave_) && !cacheDue()) return;
    purge();
    if (due(rootsSave_)) save(rootsFile_, rootsText(), rootsSave_);
    if (due(historySave_)) save(historyFile_, historyText(), historySave_);
    if (!cacheDue()) return;
    const auto from = Clock::now();
    if (save(cacheFile_, cacheText(), cacheSave_)) saveTime_ = Clock::now() - from;
    saved_ = Clock::now();
}

// The player that holds the lock writes the files; it goes with its process, however that ends.
bool MusicIndex::Worker::takeLock() {
    lockTried_ = Clock::now();
    std::error_code ec;
    fs::create_directories(opt_.configDir, ec);
    if (lock_ < 0) lock_ = ::open((opt_.configDir + "/music_library.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    // (No lock file, or a file system without locks: as if this were the only player.)
    writer_ = lock_ < 0 || ::flock(lock_, LOCK_EX | LOCK_NB) == 0 || errno != EWOULDBLOCK;
    if (!writer_) return false;
    // Half-written files of a player that was killed, with names in them. (Nobody else writes now.)
    for (const std::string& file : {rootsFile_, historyFile_, cacheFile_}) {
        const fs::path p(file);
        const std::string start = "." + p.filename().string() + ".";
        for (auto it = fs::directory_iterator(p.parent_path(), ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            const std::string name = it->path().filename().string();
            if (hasPrefix(name, start.c_str()) && name.ends_with(".pvtmp")) ::unlink(it->path().c_str());
        }
        ec.clear();
    }
    return true;
}

// The other player has ended: its files are the current ones, with this player's own changes made again.
void MusicIndex::Worker::takeOver() {
    {
        std::lock_guard<std::mutex> lk(s_->mutex);
        s_->idle = false;
    }
    jobs_.clear();
    roots_.clear();
    entries_.clear();
    covers_.clear();
    links_.clear();
    suspects_.clear();
    played_.clear();
    lists_.clear();
    rootsSave_ = cacheSave_ = historySave_ = {};
    load();
    std::vector<Command> own = std::exchange(replay_, {});
    for (Command& c : own) handle(c);
    libraryDirty_ = viewDirty_ = true;
    startScan();
}

// ---- worker: commands ---------------------------------------------------------------------------------------

namespace {
// Where `path` really lies. The file itself may be gone (moved away), so what exists above it is resolved.
std::string resolved(const std::string& path) {
    if (path.empty() || path[0] != '/') return path;
    char real[PATH_MAX];
    for (std::string_view dir = folderPart(path);; dir = folderPart(dir)) {
        const std::string there = dir.empty() ? "/" : std::string(dir);
        if (::realpath(there.c_str(), real) != nullptr) {
            const std::string rest = path.substr(dir.size());
            return std::string(real) == "/" ? rest : real + rest;
        }
        if (dir.empty()) return path;
    }
}
}  // namespace

// The real place of a path of the index: the link nearest to it says.
std::string MusicIndex::Worker::realOf(const std::string& path) const {
    if (links_.empty() || path.empty() || path[0] != '/') return path;
    for (std::string_view p = path; !p.empty(); p = folderPart(p)) {
        const auto it = links_.find(std::string(p));
        if (it != links_.end()) return it->second.real + path.substr(p.size());
    }
    return path;
}

// Everything `hit` says yes to leaves the index, the history and the running scans, now and on disk.
void MusicIndex::Worker::drop(const Hit& hit) {
    auto gone = [&](const std::string& path) { return hit(path, realOf(path)); };
    std::size_t n = std::erase_if(entries_, [&](const auto& kv) { return gone(kv.first); });
    n += std::erase_if(covers_, [&](const auto& kv) { return gone(kv.first) || gone(kv.first + "/" + kv.second.name); });
    n += std::erase_if(suspects_, [&](const auto& kv) { return gone(kv.first); });
    const std::size_t jobs = jobs_.size();
    std::erase_if(jobs_, [&](const auto& j) { return gone(j->root); });
    if (jobs != jobs_.size()) publishNow_ = true;
    for (auto& job : jobs_) {
        job->forgetAnswers();  // (a listing from before may still name it)
        const int todo = static_cast<int>(std::erase_if(job->todo, [&](const Todo& t) { return gone(t.path); }));
        count(*job, &MusicScanCounts::toRead, -todo);
        std::erase_if(job->dirs, [&](const Dir& d) { return gone(d.path); });
        std::erase_if(job->links, [&](const Dir& d) { return gone(d.path); });
        std::erase_if(job->fileLinks, [&](const std::string& f) { return gone(f); });
    }
    if (std::erase_if(roots_, [&](const Root& r) { return gone(r.path); }) > 0) {
        updateRoots();
        rootsSave_ = {true, true};
        ++n;
    }
    n += std::erase_if(links_, [&](const auto& kv) { return hit(kv.first, kv.second.real); });  // (last: realOf needs them)
    if (n > 0) {
        changed();
        cacheSave_.hide = publishNow_ = true;
    }
    if (std::erase_if(played_, [&](const Played& p) { return hit(p.item.path, p.real.empty() ? p.item.path : p.real); }) > 0) {
        historySave_ = {true, true};
        viewDirty_ = publishNow_ = true;
    }
    dropLists(hit);
}

// The albums and playlists of the history. An album goes when the track it was started with does and none
// of its others is left.
void MusicIndex::Worker::dropLists(const Hit& hit) {
    auto at = [&](const std::string& path, const std::string& real) { return !path.empty() && hit(path, real.empty() ? path : real); };
    std::vector<MusicSource> gone;
    std::erase_if(lists_, [&](PlayedList& p) {
        const bool playlist = p.item.source.kind == MusicSource::Kind::Playlist;
        if (playlist ? !at(p.item.source.playlist, p.real) : !at(p.track, p.trackReal)) return false;
        const int album = playlist ? -1 : library_->albumById(p.item.source.album);
        if (album >= 0) {
            for (const uint32_t i : library_->albums()[static_cast<std::size_t>(album)].tracks) {
                const std::string& other = library_->track(i).path;
                if (!entries_.contains(other)) continue;
                p.track = other;
                p.trackReal = realOf(other);
                historySave_ = {true, true};
                return false;
            }
        }
        gone.push_back(p.item.source);
        return true;
    });
    for (Played& p : played_) {
        MusicSource& s = p.item.source;
        if (std::any_of(gone.begin(), gone.end(), [&](const MusicSource& g) {
                return g.kind == s.kind && g.album == s.album && g.playlist == s.playlist;
            }) || (s.kind == MusicSource::Kind::Playlist && at(s.playlist, {}))) {
            s = {};
            historySave_ = {true, true};
        }
    }
    if (!gone.empty()) {
        historySave_ = {true, true};
        viewDirty_ = publishNow_ = true;
    }
}

void MusicIndex::Worker::readPlaces() {
    placesRead_ = Clock::now();
    if (!s_->abandoned && places_.refresh()) placesChanged_ = true;
}

// Whatever is private by now (a share became a vault share, the vault moved) leaves everything. Asked
// before every publish and save, so nothing private can get out even when nobody said so; what comes in
// between is checked as it comes, so all of it is looked at again only when the private places changed.
void MusicIndex::Worker::purge(bool resolveAgain) {
    readPlaces();
    if (resolveAgain) {
        for (Played& p : played_) p.real = resolved(p.item.path);
        for (PlayedList& p : lists_) {
            p.real = resolved(p.item.source.playlist);
            p.trackReal = resolved(p.track);
        }
    } else if (!placesChanged_) {
        return;
    }
    placesChanged_ = false;
    drop([&](const std::string& path, const std::string& real) { return places_.contains(path) || (real != path && places_.contains(real)); });
}

void MusicIndex::Worker::notePlayed(const Command& c) {
    auto usable = [&](const std::string& path) {
        return !path.empty() && !places_.contains(path) && !hasLogin(path) && (path[0] == '/' || isRemotePath(path));
    };
    // (What a link leads to counts as much as its name.)
    auto realPath = [](const std::string& path) {
        char real[PATH_MAX];
        return path[0] == '/' && ::realpath(path.c_str(), real) != nullptr ? std::string(real) : resolved(path);
    };
    readPlaces();
    if (!usable(c.path)) return;
    Played p;
    p.real = realPath(c.path);
    if (places_.contains(p.real)) return;
    p.item.path = c.path;
    p.item.title = cleanText(c.title);
    if (p.item.title.empty()) p.item.title = cleanText(stemPart(c.path));
    p.item.artist = cleanText(c.artist);
    p.item.playedAt = now();

    PlayedList list;
    MusicSource& source = list.item.source;
    if (c.source.kind == MusicSource::Kind::Album) {
        const int album = library_->albumById(c.source.album);
        source.title = cleanText(c.source.title);
        if (album >= 0) {
            const MusicAlbum& a = library_->albums()[static_cast<std::size_t>(album)];
            if (source.title.empty()) source.title = a.title;
            list.item.artist = a.artist;
        }
        source.kind = album >= 0 || !source.title.empty() ? MusicSource::Kind::Album : MusicSource::Kind::None;
        source.album = c.source.album;
    } else if (c.source.kind == MusicSource::Kind::Playlist && usable(c.source.playlist)) {
        list.real = realPath(c.source.playlist);
        if (!places_.contains(list.real)) {
            source.kind = MusicSource::Kind::Playlist;
            source.playlist = c.source.playlist;
            source.title = cleanText(c.source.title);
            if (source.title.empty()) source.title = cleanText(stemPart(source.playlist));
        }
    }
    p.item.source = source;
    if (source.kind != MusicSource::Kind::None) {
        list.item.playedAt = p.item.playedAt;
        list.track = p.item.path;
        list.trackReal = p.real;
        std::erase_if(lists_, [&](const PlayedList& x) {
            const MusicSource& s = x.item.source;
            return s.kind == source.kind && s.album == source.album && s.playlist == source.playlist;
        });
        lists_.insert(lists_.begin(), std::move(list));
        if (lists_.size() > kMaxPlayedLists) lists_.resize(kMaxPlayedLists);
    }
    std::erase_if(played_, [&](const Played& x) { return x.item.path == c.path; });
    played_.insert(played_.begin(), std::move(p));
    if (played_.size() > kMaxPlayed) played_.resize(kMaxPlayed);
    historySave_.dirty = viewDirty_ = true;
}

void MusicIndex::Worker::renamePlaylist(const std::string& from, const std::string& to) {
    readPlaces();
    const std::string real = resolved(to), fromReal = resolved(from);
    if (from.empty() || to.empty() || from == to || places_.contains(to) || places_.contains(real) || hasLogin(to)) return;
    const auto is = [&](const MusicSource& s, const std::string& path) { return s.kind == MusicSource::Kind::Playlist && s.playlist == path; };
    const auto was = [&](const MusicSource& s) {  // (by whatever path the history knows it)
        return is(s, from) || (s.kind == MusicSource::Kind::Playlist && from[0] == '/' && resolved(s.playlist) == fromReal);
    };
    const auto move = [&](MusicSource& s) {
        s.playlist = to;
        s.title = cleanText(stemPart(to));
    };
    bool any = false;
    for (std::size_t i = 0; i < lists_.size(); ++i) {
        if (!was(lists_[i].item.source)) continue;
        move(lists_[i].item.source);
        lists_[i].real = real;
        any = true;
    }
    if (any) {  // (one entry a playlist: the latest)
        bool seen = false;
        std::erase_if(lists_, [&](const PlayedList& p) { return is(p.item.source, to) && std::exchange(seen, true); });
    }
    for (Played& p : played_) {
        if (!was(p.item.source)) continue;
        move(p.item.source);
        any = true;
    }
    if (any) historySave_.dirty = viewDirty_ = publishNow_ = true;
}

void MusicIndex::Worker::handle(Command& c) {
    if (!writer_ && c.kind != Command::Kind::Rescan && c.kind != Command::Kind::Cancel) {
        replay_.push_back(c);
        if (replay_.size() > 1000) {  // (the oldest tracks played; everything else counts)
            const auto old = std::find_if(replay_.begin(), replay_.end(), [](const Command& x) { return x.kind == Command::Kind::Played; });
            if (old != replay_.end()) replay_.erase(old);
        }
    }
    switch (c.kind) {
        case Command::Kind::Rescan:
            if (c.path.empty()) startScan();
            else if (const Root* r = owner(c.path)) startScan(std::string(r->path));
            break;
        case Command::Kind::Cancel:
            jobs_.clear();
            break;
        case Command::Kind::AddRoot: {
            rootsChanged_ = true;
            if (std::any_of(roots_.begin(), roots_.end(), [&](const Root& r) { return reachedFrom(c.path, r.path); })) break;
            Root r;
            r.path = c.path;
            roots_.push_back(std::move(r));
            updateRoots();
            rootsSave_.dirty = true;
            changed();
            startScan(c.path);
            scanLinksInto(resolved(c.path), c.path);  // (what they had through a link is found here now)
            break;
        }
        case Command::Kind::RemoveRoot: {
            rootsChanged_ = true;
            if (std::erase_if(roots_, [&](const Root& r) { return r.path == c.path; }) == 0) break;
            updateRoots();
            rootsSave_.dirty = true;
            std::erase_if(jobs_, [&](const auto& j) { return j->root == c.path; });
            auto nobodys = [&](const auto& kv) { return owner(kv.first) == nullptr; };
            std::erase_if(entries_, nobodys);
            std::erase_if(covers_, nobodys);
            std::erase_if(links_, nobodys);
            std::erase_if(suspects_, nobodys);
            changed();
            cacheSave_.hide = publishNow_ = true;
            // (A library folder that was read with the removed one is on its own now.)
            std::vector<std::string> own;
            for (const Root& r : roots_) if (r.effective && inside(r.path, c.path)) own.push_back(r.path);
            for (const std::string& r : own) startScan(r);
            scanLinksInto(resolved(c.path), c.path);
            break;
        }
        case Command::Kind::Played:
            notePlayed(c);
            break;
        case Command::Kind::RenamePlaylist:
            if (c.paths.size() == 2) renamePlaylist(c.paths[0], c.paths[1]);
            break;
        case Command::Kind::ClearHistory:
            played_.clear();
            lists_.clear();
            historySave_ = {true, true};
            viewDirty_ = publishNow_ = true;
            break;
        case Command::Kind::Forget:
            for (std::string p : c.paths) {
                while (p.size() > 1 && p.back() == '/') p.pop_back();
                if (p.empty() || p == "/") continue;
                const std::string there = resolved(p);
                drop([&](const std::string& path, const std::string& real) {
                    return inside(path, p) || (real[0] == '/' && (inside(real, there) || inside(real, p)));
                });
            }
            // (A scan may have dropped it before: whatever is not on disk yet goes there now.)
            if (cacheSave_.dirty) cacheSave_.hide = true;
            break;
        case Command::Kind::Purge:
            purge(true);
            break;
    }
}

// ---- worker: scan -------------------------------------------------------------------------------------------

MusicIndex::Worker::Root* MusicIndex::Worker::rootOf(const Job& job) {
    for (Root& r : roots_) if (r.path == job.root) return &r;
    return nullptr;
}

// Every library folder, or `only` one of them.
void MusicIndex::Worker::startScan(const std::string& only) {
    if (jobs_.empty()) {
        counts_ = {};
        skippedOverLimit_ = 0;
    }
    std::erase_if(jobs_, [&](const auto& j) {  // (its folder is read with another one now)
        const Root* r = rootOf(*j);
        return r == nullptr || !r->effective;
    });
    for (const Root& r : roots_) {
        if (!r.effective || (!only.empty() && r.path != only)) continue;
        const auto running = std::find_if(jobs_.begin(), jobs_.end(), [&](const auto& j) { return j->root == r.path; });
        if (running != jobs_.end()) {
            (*running)->again = (*running)->started;  // (once more when it is done; one not begun sees everything)
            continue;
        }
        auto job = std::make_unique<Job>(s_);
        job->root = r.path;
        job->remote = isRemotePath(job->root);
        job->gen = ++gen_;
        job->dirs.push_back({job->root, 0, nullptr});
        jobs_.push_back(std::move(job));
    }
}

// The library folders with a link to `real`, to something in it or to a folder around it.
void MusicIndex::Worker::scanLinksInto(const std::string& real, const std::string& except) {
    if (real.empty() || real[0] != '/') return;
    std::set<std::string> roots;
    for (const auto& [path, link] : links_) {
        if (!inside(link.real, real) && !inside(real, link.real)) continue;
        if (const Root* r = owner(path); r != nullptr && r->path != except) roots.insert(r->path);
    }
    for (const std::string& r : roots) startScan(r);
}

void MusicIndex::Worker::finish(Job& job, MusicRootState state) {
    if (Root* r = rootOf(job)) {
        if (r->state != state) viewDirty_ = true;
        r->state = state;
        r->counts = job.counts;
        if (state == MusicRootState::Ready) {
            r->lastChecked = now();
            if (r->lastChecked - r->savedChecked > kCheckedSeconds) cacheSave_.dirty = true;
            if (!r->scanned && !job.partial) {
                r->scanned = true;
                cacheSave_.dirty = true;
            }
        }
    }
    counts_.toRead -= static_cast<int>(job.todo.size());
    const std::string again = job.again ? job.root : std::string();
    std::erase_if(jobs_, [&](const auto& j) { return j.get() == &job; });
    if (!again.empty()) startScan(again);
}

// One step. (The job may be gone afterwards: finish() ends it.)
void MusicIndex::Worker::step(Job& job) {
    Root* root = rootOf(job);
    if (root == nullptr) return finish(job, MusicRootState::Pending);
    if (job.remote) {
        job.waiting = mustWait(job.root);
        if (job.waiting) {
            job.retryAfter = Clock::now() + kYield;
            return;
        }
        if (Clock::now() - job.loginChecked > std::chrono::seconds(1)) {
            if (SmbCredentialsManager::instance().loginBlocked(job.root)) return finish(job, MusicRootState::NeedsLogin);
            job.loginChecked = Clock::now();
        }
        if (hasPrefix(job.root, "sftp://")) usedSftp_ = true;
    }
    if (!job.started && !begin(job, *root)) return finish(job, MusicRootState::Unavailable);
    const bool more = !job.dirs.empty() || !job.links.empty() || !job.fileLinks.empty();
    if (job.todo.empty()) job.draining = false;
    else if (!more || (job.remote && job.todo.size() >= kShareBatch)) job.draining = true;
    if (job.draining) return job.remote ? readShare(job) : readLocal(job);
    if (!job.dirs.empty() || !job.links.empty()) {
        if (job.counts.folders >= kMaxFolders) {
            job.partial = true;
            job.dirs.clear();
            job.links.clear();
            return;
        }
        if (job.remote) return listShare(job);
        std::vector<Dir>& from = job.dirs.empty() ? job.links : job.dirs;
        const Dir dir = std::move(from.back());
        from.pop_back();
        count(job, &MusicScanCounts::folders);
        return listLocal(job, dir, dir.path == job.root);
    }
    if (!job.fileLinks.empty()) return takeFileLinks(job);
    if (!job.walked) return endWalk(job);
    finish(job, MusicRootState::Ready);
}

// False: the folder is not there.
bool MusicIndex::Worker::begin(Job& job, Root& root) {
    job.started = true;
    if (job.remote) {
        // What the index has in each folder: a listing that lacks some of it is asked for twice.
        for (const auto& [path, e] : entries_) {
            if (owner(path) != &root) continue;
            for (std::string_view p = path; p.size() > job.root.size(); p = folderPart(p)) {
                if (!job.expected[std::string(folderPart(p))].insert(std::string(namePart(p))).second) break;
            }
        }
        return true;
    }
    if (!rootPresent(root)) return false;
    if (root.real != root.path) noteLink(job, root.path, root.real);
    else links_.erase(root.path);
    checkLinks();
    for (const Root& r : roots_) {
        if (&r == &root || r.path[0] != '/' || !r.effective) continue;
        char real[PATH_MAX];
        struct stat st {};
        if (::realpath(r.path.c_str(), real) == nullptr || ::stat(real, &st) != 0) continue;
        job.otherRoots.emplace_back(real);
        job.otherRootIds.emplace(st.st_dev, st.st_ino);
    }
    return true;
}

namespace {
// It was on a drive of its own at `mount`, and that is not mounted now (which leaves nothing, or an
// empty folder: not "all files deleted").
bool driveGone(const std::string& mount, const std::string& now) {
    return !mount.empty() && now != mount && now.size() < mount.size() && inside(mount, now);
}

// /proc, /sys and their like, wherever they are mounted.
bool systemFolder(int fd) {
    struct statfs fs {};
    if (::fstatfs(fd, &fs) != 0) return false;
    switch (static_cast<uint32_t>(fs.f_type)) {
        case 0x9fa0: case 0x62656572: case 0x1cd1: case 0x27e0eb: case 0x63677270: case 0x64626720: case 0x74726163:
        case 0x73636673: case 0xcafe4a11: case 0x6165676c: case 0xde5e81e4: case 0x62656570: case 0x19800202: case 0x958458f6:
        case 0xf97cff8c: case 0x42494e4d: case 0x65735543:
            return true;  // proc sys devpts cgroup(2) debugfs tracefs securityfs bpf pstore efivars configfs
        default:          // mqueue hugetlbfs selinux binfmt_misc fusectl
            return false;
    }
}

uint64_t fileStamp(int64_t size, int64_t mtime) {
    const uint64_t h = fnv64(std::to_string(size) + " " + std::to_string(mtime));
    return h != 0 ? h : 1;
}
int64_t mtimeNs(const struct stat& st) { return st.st_mtim.tv_sec * int64_t{1000000000} + st.st_mtim.tv_nsec; }
}  // namespace

// The folder is there, on the drive it was on before.
bool MusicIndex::Worker::rootPresent(Root& root) {
    char real[PATH_MAX];
    struct stat st {};
    if (::stat(root.path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || ::realpath(root.path.c_str(), real) == nullptr) return false;
    if (places_.contains(real)) return false;
    const std::string mount = mountOf(real, sdcard_detail::mounts(true));
    if (hasPrefix(real, "/run/media/") && !hasPrefix(mount, "/run/media/")) return false;
    if (driveGone(root.mount, mount)) return false;
    if (root.mount != mount) cacheSave_.dirty = true;
    root.mount = mount;
    root.real = real;
    return true;
}

// Which links lead to a drive that is not there now: `offline_`.
void MusicIndex::Worker::checkLinks() {
    std::vector<std::string> gone;
    if (!links_.empty()) {
        const sdcard_detail::Mounts mounts = sdcard_detail::mounts(true);
        for (const auto& [path, link] : links_) {
            if (!driveGone(link.mount, mountOf(link.real, mounts))) continue;
            // (Not when the link was removed, or leads somewhere else now.)
            char real[PATH_MAX];
            struct stat st {};
            if (::realpath(path.c_str(), real) != nullptr ? link.real != real
                                                          : link.real != path && ::lstat(path.c_str(), &st) != 0 && errno == ENOENT &&
                                                                ::stat(std::string(folderPart(path)).c_str(), &st) == 0) {
                continue;
            }
            gone.push_back(path);
        }
        std::sort(gone.begin(), gone.end());
    }
    if (gone == offline_) return;
    offline_ = std::move(gone);
    viewDirty_ = true;
}

bool MusicIndex::Worker::offline(const std::string& path) const {
    return std::any_of(offline_.begin(), offline_.end(), [&](const std::string& o) { return inside(path, o); });
}

void MusicIndex::Worker::noteLink(Job& job, const std::string& path, const std::string& real) {
    const std::string mount = mountOf(real, sdcard_detail::mounts());
    Link& l = links_[path];
    if (l.real != real || l.mount != mount) cacheSave_.dirty = true;
    l.real = real;
    l.mount = mount;
    l.seen = job.gen;
}

void MusicIndex::Worker::listLocal(Job& job, const Dir& dir, bool isRoot) {
    if (places_.contains(dir.path) || offline(dir.path)) return;
    DIR* d = ::opendir(dir.path.c_str());
    if (d == nullptr) {
        if (isRoot) return finish(job, MusicRootState::Unavailable);
        if (errno != ENOENT) job.unlisted.push_back(dir.path);
        return;
    }
    struct stat st {};
    uint64_t dev = 0;
    if (::fstat(::dirfd(d), &st) == 0) {
        dev = st.st_dev;
        const std::pair<uint64_t, uint64_t> id(st.st_dev, st.st_ino);
        // Here already (a link back into the folder), or another library folder, met through a link.
        if (!job.dirsSeen.insert(id).second || (!isRoot && job.otherRootIds.contains(id))) {
            ::closedir(d);
            return;
        }
        if (!isRoot && (dir.link || dev != dir.dev)) {
            if (systemFolder(::dirfd(d))) {
                ::closedir(d);
                return;
            }
            char real[PATH_MAX];  // (another drive is mounted here)
            if (!dir.link && ::realpath(dir.path.c_str(), real) != nullptr) noteLink(job, dir.path, real);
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
        bool linkedCover = false;
        if (type == DT_LNK) {
            if (::fstatat(::dirfd(d), e->d_name, &st, 0) == 0) {
                if (S_ISDIR(st.st_mode)) dirLinks.push_back(name);
                else if (S_ISREG(st.st_mode) && audio) fileLinks.push_back(name);
                linkedCover = S_ISREG(st.st_mode) && rank >= 0;
            } else if (errno != ENOENT && errno != ENOTDIR && errno != ELOOP) {
                job.unlisted.push_back(dir.path + "/" + name);  // (a drive that fails; one that is not there: endWalk)
            }
        } else if (type == DT_DIR) {
            subdirs.push_back(name);
        } else if (type == DT_REG && audio) {
            files.push_back({name, st.st_size, mtimeNs(st), {st.st_dev, st.st_ino}});
        }
        if (linkedCover) {
            char real[PATH_MAX];
            linkedCover = ::realpath((dir.path + "/" + name).c_str(), real) != nullptr && !places_.contains(real);
        }
        if (rank >= 0 && (type == DT_REG || linkedCover) && (cover.empty() || rank < coverRank(cover))) cover = name;
    }
    uint64_t coverStamp = 0;
    if (!cover.empty() && ::fstatat(::dirfd(d), cover.c_str(), &st, 0) == 0) coverStamp = fileStamp(st.st_size, mtimeNs(st));
    ::closedir(d);
    if (vault) return;  // (a vault folder of another card or an older install)
    setCover(job, dir.path, cover, coverStamp);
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
        if (!skippedFolder(name)) job.dirs.push_back({dir.path + "/" + name, dir.depth + 1, nullptr, dev});
    }
    std::sort(dirLinks.begin(), dirLinks.end());
    const Root* root = rootOf(job);
    for (const std::string& name : dirLinks) {
        const std::string path = dir.path + "/" + name;
        char real[PATH_MAX];
        if (skippedFolder(name) || offline(path)) continue;
        if (::realpath(path.c_str(), real) == nullptr) {
            job.unlisted.push_back(path);
            continue;
        }
        // Nowhere a library folder may not be either ("/", as Wine's "z:"), and not to a folder around this one.
        if (places_.contains(real) || checkMusicRoot(real) != MusicRootCheck::Ok || inside(root->real, real)) continue;
        noteLink(job, path, real);
        // (Another library folder has it.)
        if (std::any_of(job.otherRoots.begin(), job.otherRoots.end(), [&](const std::string& r) { return inside(real, r); })) continue;
        job.links.insert(job.links.begin(), {path, dir.depth + 1, nullptr, dev, true});
    }
}

// Links to audio files: only those whose file was not found itself.
void MusicIndex::Worker::takeFileLinks(Job& job) {
    std::vector<std::string> links = std::exchange(job.fileLinks, {});
    std::sort(links.begin(), links.end());
    for (const std::string& path : links) {
        char real[PATH_MAX];
        struct stat st {};
        if (offline(path) || ::realpath(path.c_str(), real) == nullptr || places_.contains(real) || ::stat(path.c_str(), &st) != 0) continue;
        if (!S_ISREG(st.st_mode)) continue;
        noteLink(job, path, real);
        if (std::any_of(job.otherRoots.begin(), job.otherRoots.end(), [&](const std::string& r) { return inside(real, r); })) continue;
        if (!job.filesSeen.emplace(st.st_dev, st.st_ino).second) continue;
        found(job, path, st.st_size, mtimeNs(st));
    }
}

// The step was stopped by playback: the same one again in a moment.
void MusicIndex::Worker::later(Job& job) {
    job.forgetAnswers();
    job.retryAfter = Clock::now() + kYield;
}

// The share does not answer (any more), or wants a login: everything the index has of it stays.
void MusicIndex::Worker::shareGone(Job& job) {
    finish(job, SmbCredentialsManager::instance().loginBlocked(job.root) ? MusicRootState::NeedsLogin
                                                                         : MusicRootState::Unavailable);
}

// `path` on a share looks as if everything in it were gone. True: not believed yet, its entries stay.
bool MusicIndex::Worker::keepForNow(Job& job, const std::string& path) {
    Suspect& s = suspects_[path];
    if (s.seen != job.gen) {
        s.seen = job.gen;
        if (s.scans == 0) s.since = now();
        if (s.scans < kEmptyScans) {
            ++s.scans;
            cacheSave_.dirty = true;
        }
    }
    if (s.scans >= kEmptyScans && now() - s.since >= kEmptySeconds) return false;
    job.unlisted.push_back(path);
    return true;
}

void MusicIndex::Worker::listShare(Job& job) {
    std::vector<Dir>& from = job.dirs.empty() ? job.links : job.dirs;
    const Dir dir = from.back();
    auto done = [&] {  // (the questions are answered: now it counts)
        job.forgetAnswers();
        from.pop_back();
        count(job, &MusicScanCounts::folders);
    };
    if (places_.contains(dir.path)) return done();
    job.about("list " + dir.path);
    const Shared::Reply* first = job.ask(Ask::List, dir.path);
    if (first == nullptr) return;
    if (first->yielded) return later(job);
    bool ok = first->ok;
    std::vector<RemoteEntry> rows = first->rows;
    const auto want = job.expected.find(dir.path);
    if (ok && want != job.expected.end()) {
        // Something the index has is missing. A connection that breaks can cut a listing short without an
        // error, so it only counts as gone when a second listing does not have it either.
        std::set<std::string> names;
        for (const RemoteEntry& e : rows) names.insert(e.name);
        if (!std::includes(names.begin(), names.end(), want->second.begin(), want->second.end())) {
            const Shared::Reply* second = job.ask(Ask::List, dir.path);
            if (second == nullptr) return;
            if (second->yielded) return later(job);
            ok = second->ok;
            for (const RemoteEntry& e : second->rows) if (names.insert(e.name).second) rows.push_back(e);
        }
        // A share that is suddenly empty: a disk that is not mounted on the server, not a deleted library.
        if (ok && rows.empty() && dir.path == job.root) return shareGone(job);
    }
    if (!ok) {
        if (dir.path == job.root) return shareGone(job);
        // This folder only, or the whole share?
        const Shared::Reply* top = job.ask(Ask::List, job.root);
        if (top == nullptr) return;
        if (top->yielded) return later(job);
        if (!top->ok) return shareGone(job);
        job.unlisted.push_back(dir.path);
        return done();
    }
    done();
    // (The same for a folder in it: its disk may be one of its own.)
    if (rows.empty() && want != job.expected.end() && keepForNow(job, dir.path)) return;

    std::sort(rows.begin(), rows.end(), [](const RemoteEntry& a, const RemoteEntry& b) { return a.name < b.name; });
    std::string sum;
    int subdirs = 0;
    for (const RemoteEntry& e : rows) {
        subdirs += e.dir;
        sum += e.name + "\n" + std::to_string(e.dir ? 0 : e.size) + "\n" + std::to_string(e.mtime) + "\n";
        if (e.name == ".pixelvr_vault_id") return;
    }
    const auto here = std::make_shared<const Above>(Above{fnv64(sum), dir.above});
    if (subdirs > 0) {
        // The same listing as a folder above: a loop. With nothing but one folder in it, it may as well be
        // "Album/Album" from an archive: only the third one counts (and up to there nothing is met twice).
        int same = 0;
        for (const Above* a = dir.above.get(); a != nullptr; a = a->up.get()) same += a->hash == here->hash;
        if (same > (rows.size() == 1 ? 1 : 0)) {
            if (want != job.expected.end()) keepForNow(job, dir.path);
            return;
        }
    }

    std::string cover;
    uint64_t coverStamp = 0;
    for (const RemoteEntry& e : rows) {
        const std::string path = dir.path + "/" + e.name;
        // A folder that is none now: a link whose disk is not there (SFTP says so).
        if (!e.dir && job.expected.contains(path) && keepForNow(job, path)) continue;
        if (e.dir || e.hidden || e.name.empty() || e.name[0] == '.' || e.name.find('/') != std::string::npos) continue;
        const int rank = coverRank(e.name);
        if (rank >= 0 && (cover.empty() || rank < coverRank(cover))) {
            cover = e.name;
            coverStamp = fileStamp(static_cast<int64_t>(e.size), e.mtime);
        }
        if (isAudioFile(e.name)) found(job, path, static_cast<int64_t>(e.size), e.mtime);
    }
    setCover(job, dir.path, cover, coverStamp);
    if (dir.depth + 1 >= kMaxDepth) {
        job.partial = job.partial || subdirs > 0;
        return;
    }
    for (auto e = rows.rbegin(); e != rows.rend(); ++e) {
        if (!e->dir || e->hidden || skippedFolder(e->name) || e->name.find('/') != std::string::npos) continue;
        job.dirs.push_back({dir.path + "/" + e->name, dir.depth + 1, here});
    }
}

void MusicIndex::Worker::setCover(Job& job, const std::string& dir, const std::string& name, uint64_t stamp) {
    const auto it = covers_.find(dir);
    if (name.empty()) {
        if (it != covers_.end()) {
            covers_.erase(it);
            changed();
        }
        return;
    }
    Cover& c = covers_[dir];
    c.seen = job.gen;
    if (c.name != name || c.stamp != stamp) {
        c.name = name;
        c.stamp = stamp;
        changed();
    }
}

// An audio file the walk met: nothing to do when it is known and unchanged.
void MusicIndex::Worker::found(Job& job, const std::string& path, int64_t size, int64_t mtime) {
    if (places_.contains(path)) return;
    count(job, &MusicScanCounts::found);
    const auto it = entries_.find(path);
    if (it != entries_.end()) {
        Entry& e = it->second;
        e.seen = job.gen;
        const bool same = e.size == size && e.mtime == mtime;
        if (same && (e.track || e.tries >= kTries)) return;
        if (!same && !e.track) e.tries = 0;  // (another file now)
    } else if (entries_.size() + job.todo.size() >= opt_.maxTracks) {
        ++skippedOverLimit_;
        return;
    }
    job.todo.push_back({path, size, mtime});
    count(job, &MusicScanCounts::toRead);
}

// Everything was listed: what was not met is gone (except where a folder could not be listed).
void MusicIndex::Worker::endWalk(Job& job) {
    job.walked = true;
    Root* root = rootOf(job);
    if (!job.remote) {
        if (!rootPresent(*root)) return finish(job, MusicRootState::Unavailable);
        checkLinks();  // (what lies on a drive that is not there stays)
        for (const std::string& path : offline_) if (inside(path, job.root)) job.unlisted.push_back(path);
    }
    if (job.partial) return;
    // (Its own entries only: a library folder in a hidden folder below this one has its own scan.)
    auto gone = [&](const std::string& path, uint32_t seen) {
        return seen != job.gen && owner(path) == root &&
               std::none_of(job.unlisted.begin(), job.unlisted.end(), [&](const std::string& d) { return inside(path, d); });
    };
    const auto a = std::erase_if(entries_, [&](const auto& kv) { return gone(kv.first, kv.second.seen); });
    const auto b = std::erase_if(covers_, [&](const auto& kv) { return gone(kv.first, kv.second.seen); });
    if (a + b > 0) changed();
    const auto c = std::erase_if(links_, [&](const auto& kv) { return gone(kv.first, kv.second.seen); });
    const auto d = std::erase_if(suspects_, [&](const auto& kv) { return gone(kv.first, kv.second.seen); });
    if (c + d > 0) cacheSave_.dirty = true;
}

void MusicIndex::Worker::readLocal(Job& job) {
    Todo t = std::move(job.todo.front());
    job.todo.pop_front();
    count(job, &MusicScanCounts::read);
    // The disk does not give the file: is it the file, or the drive? False: the scan of the folder is over.
    auto driveThere = [&] {
        checkLinks();
        if (rootPresent(*rootOf(job))) return true;
        finish(job, MusicRootState::Unavailable);
        return false;
    };
    // The file as it is now (a pipe named .mp3 would block the open).
    struct stat st {};
    if (::stat(t.path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        const bool missing = errno == ENOENT || errno == ENOTDIR || st.st_mode != 0;
        if (!driveThere() || !missing || offline(t.path)) return;
        if (entries_.erase(t.path) > 0) changed();
        return;
    }
    t.size = st.st_size;
    t.mtime = mtimeNs(st);
    AudioTags tags;
    MusicRead got;
    if (opt_.readTags) {
        got = opt_.readTags(t.path, tags, [this] { return s_->interrupt.load(); });
    } else {
        const AudioProbe p = probeAudioFile(t.path, tags);
        got = p == AudioProbe::Ok ? MusicRead::Ok : p == AudioProbe::NoAudio ? MusicRead::NoAudio : MusicRead::Failed;
    }
    if (got == MusicRead::Ok) return store(t, tags, *rootOf(job));
    if (got == MusicRead::Interrupted) {
        count(job, &MusicScanCounts::read, -1);
        job.todo.push_front(std::move(t));
        return;
    }
    if (!driveThere() || offline(t.path)) return;
    if (got == MusicRead::Failed) return count(job, &MusicScanCounts::unreadable);  // (not remembered)
    noAudio(job, t);
}

void MusicIndex::Worker::readShare(Job& job) {
    const Todo t = job.todo.front();
    job.about("read " + t.path);
    const Shared::Reply* file = job.ask(Ask::Read, t.path);
    if (file == nullptr) return;
    if (file->yielded) return later(job);
    if (!file->ok && Clock::now() - job.checked > std::chrono::seconds(10)) {
        // The file, or the share? (Asked at most every few seconds.)
        const Shared::Reply* top = job.ask(Ask::List, job.root);
        if (top == nullptr) return;
        if (top->yielded) return later(job);
        if (!top->ok) return shareGone(job);
        job.checked = Clock::now();
    }
    if (file->ok) store(t, file->tags, *rootOf(job));
    else noAudio(job, t);
    count(job, &MusicScanCounts::read);
    job.todo.pop_front();
    job.forgetAnswers();
}

// Nothing to play in it, as far as this scan can tell. The next ones look again, and only then it is left
// alone until it changes; a file that was fine before keeps its old tags so long.
void MusicIndex::Worker::noAudio(Job& job, const Todo& t) {
    Entry& e = entries_[t.path];
    e.seen = job.gen;
    ++e.tries;
    cacheSave_.dirty = true;
    if (e.track && e.tries < kTries) return;
    count(job, &MusicScanCounts::unreadable);
    if (e.track) libraryDirty_ = true;
    e.track = nullptr;
    e.size = t.size;
    e.mtime = t.mtime;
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
    changed();
}

// ---- worker: results ------------------------------------------------------------------------------------------

void MusicIndex::Worker::publish() {
    const auto start = Clock::now();
    purge();
    if (libraryDirty_) {
        std::vector<MusicLibrary::Item> items;
        items.reserve(entries_.size());
        for (const auto& [path, e] : entries_) {
            const Root* r = e.track ? owner(path) : nullptr;
            if (r != nullptr) items.push_back({e.track, static_cast<uint32_t>(r - roots_.data()), fileStamp(e.size, e.mtime)});
        }
        MusicLibrary::FolderCovers covers;
        for (const auto& [dir, c] : covers_) covers.emplace(dir, MusicLibrary::FolderCover{c.name, c.stamp});
        library_ = MusicLibrary::build(std::move(items), covers);
        libraryDirty_ = false;
        buildTime_ = Clock::now() - start;
    }
    viewDirty_ = publishNow_ = false;
    auto snap = std::make_shared<MusicSnapshot>();
    snap->loaded = true;
    snap->library = library_;
    for (const Played& p : played_) {
        snap->played.push_back(p.item);
        snap->played.back().track = library_->find(p.item.path);
    }
    for (const PlayedList& p : lists_) {
        MusicPlayedList item = p.item;
        if (item.source.kind == MusicSource::Kind::Album) {
            item.album = library_->albumById(item.source.album);
            // (New tags or a split can give the album another id: then where its track is now.)
            const int track = item.album < 0 ? library_->find(p.track) : -1;
            if (track >= 0) {
                item.album = static_cast<int>(library_->albumOf(static_cast<uint32_t>(track)));
                item.source.album = library_->albums()[static_cast<std::size_t>(item.album)].id;
            }
        }
        snap->playedLists.push_back(std::move(item));
    }
    std::vector<int> counts(roots_.size(), 0);
    for (uint32_t i = 0; i < library_->size(); ++i) ++counts[library_->rootOf(i)];
    bool allThere = offline_.empty();
    for (std::size_t i = 0; i < roots_.size(); ++i) {
        MusicRoot r;
        r.path = roots_[i].path;
        r.state = owner(roots_[i].path)->state;
        r.tracks = counts[i];
        allThere = allThere && r.state != MusicRootState::Unavailable && r.state != MusicRootState::NeedsLogin;
        snap->roots.push_back(std::move(r));
    }
    snap->offlineFolders = offline_;
    if (!allThere) {
        for (const MusicAlbum& a : library_->albums()) {
            MusicAlbumState state;
            std::size_t missing = 0;
            for (const uint32_t t : a.tracks) {
                if (snap->available(t)) continue;
                ++missing;
                const int root = static_cast<int>(library_->rootOf(t));
                state.root = state.root < 0 ? root : std::min(state.root, root);
            }
            if (missing > 0) state.available = missing == a.tracks.size() ? MusicAvailability::None : MusicAvailability::Some;
            snap->albumStates.push_back(state);
        }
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
    s_->scanning = !jobs_.empty();
    s_->waiting = !jobs_.empty() && std::all_of(jobs_.begin(), jobs_.end(), [](const auto& j) { return j->waiting; });
    s_->folders = counts_.folders;
    s_->found = counts_.found;
    s_->toRead = counts_.toRead;
    s_->read = counts_.read;
    s_->unreadable = counts_.unreadable;

    // (One lock for all of it, a few times a second.)
    const auto now = Clock::now();
    if (shownProgress_ && shownJobs_ == jobs_.size() && !jobs_.empty() && now - shownAt_ < std::chrono::milliseconds(100)) return;
    shownAt_ = now;
    shownJobs_ = jobs_.size();
    std::vector<MusicRootProgress> all;
    for (const Root& listed : roots_) {
        const Root& r = *owner(listed.path);  // (one inside another is read with that one)
        const auto job = std::find_if(jobs_.begin(), jobs_.end(), [&](const auto& j) { return j->root == r.path; });
        MusicRootProgress p;
        static_cast<MusicScanCounts&>(p) = job != jobs_.end() ? (*job)->counts : r.counts;
        p.path = listed.path;
        p.scanning = job != jobs_.end();
        p.waiting = p.scanning && (*job)->waiting;
        p.firstScan = !r.scanned;
        p.lastChecked = r.lastChecked;
        all.push_back(std::move(p));
    }
    if (shownProgress_ && *shownProgress_ == all) return;
    shownProgress_ = std::make_shared<const std::vector<MusicRootProgress>>(std::move(all));
    std::lock_guard<std::mutex> lk(s_->viewMutex);
    s_->rootProgress = shownProgress_;
}

void MusicIndex::Worker::run() {
    // (Below the frame, decode and audio threads, as the thumbnail worker.)
    ::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), 10);
    rootsFile_ = opt_.configDir + "/music-roots.txt";
    historyFile_ = opt_.configDir + "/music_history.tsv";
    cacheFile_ = opt_.cacheDir + "/music_index.tsv";
    readPlaces();
    if (!takeLock()) PIXELVR_LOG_INFO("Music index: another player keeps the library files, nothing is saved for now");
    load();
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
        if (s_->abandoned) return;
        if (!writer_ && !quit && Clock::now() - lockTried_ > std::chrono::seconds(1) && takeLock()) takeOver();
        for (Command& c : commands) handle(c);
        if (quit) break;
        if (Clock::now() - placesRead_ > std::chrono::milliseconds(250)) readPlaces();

        // Local folders first, then the shares that have an answer and do not have to wait: one busy or
        // slow share never keeps the others from being read.
        const auto now = Clock::now();
        Job* next = nullptr;
        bool asking = false;
        for (const auto& j : jobs_) {
            asking = asking || j->pending();
            if (j->pending() || j->retryAfter > now) continue;
            if (next == nullptr || (next->remote && !j->remote)) next = j.get();
        }
        if (next != nullptr) step(*next);
        if (s_->abandoned) return;
        setProgress();

        if (scanning && jobs_.empty()) {
            PIXELVR_LOG_INFO("Music index: scan ended, %d files in %d folders, %d read (%d without readable tags), %d over the limit",
                             counts_.found, counts_.folders, counts_.read, counts_.unreadable, skippedOverLimit_);
            if (std::exchange(usedSftp_, false)) s_->ask(s_, {Ask::DropIdle, {}, nullptr, nullptr});
        }
        scanning = !jobs_.empty();

        // Results now and then while a scan runs, at once when it is done or only waits, or when something
        // has to disappear.
        const auto pause = next == nullptr && !asking ? Clock::duration::zero()
                                                      : std::max<Clock::duration>(std::chrono::seconds(2), buildTime_ * 20);
        if ((libraryDirty_ && (jobs_.empty() || Clock::now() - published_ > pause)) || viewDirty_ || publishNow_) publish();
        saveAll(false);
        std::erase_if(retired_, [](const auto& p) { return p.use_count() == 1; });
        if (rootsChanged_ || !commands.empty()) {
            std::lock_guard<std::mutex> lk(s_->mutex);
            if (!jobs_.empty()) s_->idle = false;
            if (s_->commands.empty()) {
                s_->urgent = false;
                s_->roots.clear();
                for (const Root& r : roots_) s_->roots.push_back(r.path);
                s_->rootsKnown = true;
                rootsChanged_ = false;
            }
        }

        if (next != nullptr || viewDirty_ || publishNow_) continue;
        std::unique_lock<std::mutex> lk(s_->mutex);
        auto woken = [&] { return s_->quit || !s_->commands.empty() || s_->answered; };
        if (woken()) {
            s_->answered = false;
            continue;
        }
        if (jobs_.empty()) {
            s_->idle = true;
            s_->cv.notify_all();
            // (An old snapshot somebody still holds is looked at again now and then, as is a file that
            // could not be saved and the lock of another player.)
            if (retired_.empty() && writer_ && !rootsSave_.dirty && !cacheSave_.dirty && !historySave_.dirty) s_->cv.wait(lk, woken);
            else s_->cv.wait_for(lk, std::chrono::seconds(1), woken);
        } else {
            s_->cv.wait_for(lk, std::chrono::milliseconds(100), woken);
        }
        s_->answered = false;
    }
    if (!s_->abandoned) saveAll(true);
}

// ---- MusicIndex -----------------------------------------------------------------------------------------------

bool MusicSnapshot::available(uint32_t track) const {
    const uint32_t r = library->rootOf(track);
    if (r >= roots.size() || roots[r].state == MusicRootState::Unavailable || roots[r].state == MusicRootState::NeedsLogin) return false;
    return offlineFolders.empty() || std::none_of(offlineFolders.begin(), offlineFolders.end(), [&](const std::string& o) {
               return inside(library->track(track).path, o);
           });
}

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
    shared_->rootProgress = std::make_shared<const std::vector<MusicRootProgress>>();
}

MusicIndex::~MusicIndex() {
    const auto start = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lk(shared_->mutex);
    shared_->quit = true;
    shared_->quitting = true;
    shared_->interrupt.store(true);
    shared_->cv.notify_all();
    if (!shared_->started) return;
    // (The worker never waits for a server, so this is the time to write the files. Both threads are
    // detached and own what they use: a disk or a server that does not answer cannot hold up the exit.)
    const auto limit = start + std::chrono::milliseconds(shared_->urgent ? 3000 : 750);
    if (!shared_->cv.wait_until(lk, limit, [&] { return shared_->exited; })) shared_->abandoned = true;
    shared_->cv.wait_until(lk, start + std::chrono::milliseconds(750), [&] { return !shared_->sharesRunning; });
}

void MusicIndex::start() {
    std::lock_guard<std::mutex> lk(shared_->mutex);
    if (std::exchange(shared_->started, true)) return;
    std::thread([s = shared_] {
        Worker(s).run();
        {
            std::lock_guard<std::mutex> lk(s->sharesMutex);
            s->sharesQuit = true;
        }
        s->sharesCv.notify_all();
        std::lock_guard<std::mutex> done(s->mutex);
        s->exited = true;
        s->cv.notify_all();
    }).detach();
}

namespace {
std::string normalRoot(const std::string& path) {
    std::string norm;
    return checkMusicRoot(path, &norm) == MusicRootCheck::Ok ? norm : path;
}
// The library folder of `roots` that reads `path`: itself, else the innermost one around it.
std::string coveringRoot(const std::vector<std::string>& roots, const std::string& path) {
    std::string best;
    for (const std::string& r : roots) if (reachedFrom(path, r) && r.size() > best.size()) best = r;
    return best;
}
}  // namespace

void MusicIndex::rescan() { shared_->send({.kind = Shared::Command::Kind::Rescan}); }
void MusicIndex::rescan(const std::string& root) { shared_->send({.kind = Shared::Command::Kind::Rescan, .path = normalRoot(root)}); }
void MusicIndex::cancelScan() { shared_->send({.kind = Shared::Command::Kind::Cancel}); }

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
std::shared_ptr<const std::vector<MusicRootProgress>> MusicIndex::rootProgress() const {
    std::lock_guard<std::mutex> lk(shared_->viewMutex);
    return shared_->rootProgress;
}

MusicRootCheck MusicIndex::addRoot(const std::string& path, std::string* covering) {
    std::string norm;
    const MusicRootCheck check = checkMusicRoot(path, &norm);
    if (check != MusicRootCheck::Ok) return check;
    {
        std::lock_guard<std::mutex> lk(shared_->mutex);
        const std::string there = coveringRoot(shared_->roots, norm);
        if (!there.empty()) {
            if (covering) *covering = there;
            return MusicRootCheck::AlreadyIncluded;
        }
        if (shared_->rootsKnown) shared_->roots.push_back(norm);
        shared_->enqueue({.kind = Shared::Command::Kind::AddRoot, .path = norm});
    }
    shared_->cv.notify_all();
    return MusicRootCheck::Ok;
}
void MusicIndex::removeRoot(const std::string& path) {
    const std::string norm = normalRoot(path);
    {
        std::lock_guard<std::mutex> lk(shared_->mutex);
        std::erase(shared_->roots, norm);
        shared_->enqueue({.kind = Shared::Command::Kind::RemoveRoot, .path = norm});
    }
    shared_->cv.notify_all();
}
std::string MusicIndex::rootCovering(const std::string& path) const {
    std::string norm;
    if (checkMusicRoot(path, &norm) != MusicRootCheck::Ok) return {};
    std::lock_guard<std::mutex> lk(shared_->mutex);
    return coveringRoot(shared_->roots, norm);
}
void MusicIndex::notePlayed(const std::string& path, const std::string& title, const std::string& artist, const MusicSource& source) {
    shared_->send({.kind = Shared::Command::Kind::Played, .path = path, .title = title, .artist = artist, .source = source});
}
void MusicIndex::renamePlaylist(const std::string& from, const std::string& to) {
    shared_->send({.kind = Shared::Command::Kind::RenamePlaylist, .paths = {from, to}});
}
void MusicIndex::clearHistory() { shared_->send({.kind = Shared::Command::Kind::ClearHistory}); }
void MusicIndex::forget(const std::vector<std::string>& paths) {
    shared_->send({.kind = Shared::Command::Kind::Forget, .paths = paths});
}
void MusicIndex::purgePrivate() { shared_->send({.kind = Shared::Command::Kind::Purge}); }

bool MusicIndex::waitIdleForTest(std::chrono::milliseconds timeout) const {
    std::unique_lock<std::mutex> lk(shared_->mutex);
    return shared_->cv.wait_for(lk, timeout, [&] { return shared_->idle && shared_->commands.empty(); });
}

void removeMusicLibraryFiles(bool folders) {
    const char* h = std::getenv("HOME");
    if (!h || !*h) return;
    const fs::path config = fs::path(h) / ".config/pixelvr", cache = fs::path(h) / ".cache/pixelvr";
    int removed = 0;
    bool failed = false;
    std::error_code ec;
    const auto drop = [&](const fs::path& p) {
        const std::uintmax_t n = fs::remove_all(p, ec);
        if (ec) failed = true;
        else removed += static_cast<int>(n);
    };
    // (With what a player that was killed left half-written, as takeLock.)
    const auto dropWritten = [&](const fs::path& dir, const std::string& name) {
        drop(dir / name);
        for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            const std::string f = it->path().filename().string();
            if (hasPrefix(f, ("." + name + ".").c_str()) && f.ends_with(".pvtmp")) drop(it->path());
        }
    };
    dropWritten(config, "music_history.tsv");
    dropWritten(cache, "music_index.tsv");
    drop(cache / "music-covers");
    drop(config / "music_library.lock");
    if (folders) dropWritten(config, "music-roots.txt");
    if (removed > 0) PIXELVR_LOG_INFO("Music library: files of an earlier build removed");
    if (failed) PIXELVR_LOG_WARN("Music library: a file of an earlier build could not be removed");
}

}  // namespace pixelvr
