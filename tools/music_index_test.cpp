// Music library index test (headless, MU1 stage 7 backend): tags of generated files, incremental
// rescans, album grouping, cache damage, cancelling, privacy, shares (a fake server), search, sorting,
// history, and a 10 000-track library with timings. Development tool, never released.
//
//   music_index_test <scratch dir> [group ...]     groups: text albums files shares trouble
//                                                  links mounts safety roots big (default: all)
//
// The groups do not depend on each other: give each its own scratch directory to run them side by side.
// HOME and XDG_* point into the scratch directory, so the user's library, settings and vault are never
// touched. The "files" group needs the ffmpeg CLI.

#include "app/music_index.hpp"
#include "app/vault_manager.hpp"
#include "media/cover_art.hpp"
#include "net/remote_fs.hpp"
#include "util/logging.hpp"

#include <fcntl.h>
#include <malloc.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace pixelvr;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// Time limits only count in a normal build (ThreadSanitizer makes one memmem call read the whole text).
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
static constexpr bool kTimed = false;
#else
static constexpr bool kTimed = true;
#endif

static int failures = 0, checks = 0, skips = 0;
static std::string g_dir, g_home;

static bool check(bool ok, const std::string& what, const std::string& got = {}) {
    ++checks;
    std::printf("%s  %s%s\n", ok ? "PASS" : "FAIL", what.c_str(), ok || got.empty() ? "" : ("  [" + got + "]").c_str());
    if (!ok) ++failures;
    return ok;
}

static double ms(Clock::time_point since) { return std::chrono::duration<double, std::milli>(Clock::now() - since).count(); }

static std::string slurp(const std::string& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
static void spit(const std::string& file, const std::string& text) {
    fs::create_directories(fs::path(file).parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

static bool until(const std::function<bool()>& done, std::chrono::milliseconds limit = 5s) {
    const auto t0 = Clock::now();
    while (!done()) {
        if (Clock::now() - t0 > limit) return false;
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

// ---- helpers over a library ---------------------------------------------------------------------------

static MusicLibrary::Item item(const std::string& path, const std::string& title, const std::string& artist = {},
                               const std::string& album = {}, const std::string& albumArtist = {}, int track = 0,
                               int disc = 0, int year = 0, int64_t added = 0, bool cover = false, bool comp = false) {
    auto t = std::make_shared<MusicTrack>();
    t->path = path;
    t->title = title;
    t->artist = artist;
    t->album = album;
    t->albumArtist = albumArtist;
    t->track = track;
    t->disc = disc;
    t->year = year;
    t->added = added;
    t->embeddedCover = cover;
    t->compilation = comp;
    t->duration = 100.0;
    return {t, 0};
}

static std::string titles(const MusicLibrary& lib, const std::vector<uint32_t>& tracks) {
    std::string out;
    for (const uint32_t i : tracks) out += (out.empty() ? "" : "|") + lib.track(i).title;
    return out;
}
static std::string albumNames(const MusicLibrary& lib) {
    std::string out;
    for (const MusicAlbum& a : lib.albums()) out += (out.empty() ? "" : "|") + a.title + "/" + a.artist;
    return out;
}
static std::string artistNames(const MusicLibrary& lib) {
    std::string out;
    for (const MusicArtist& a : lib.artists()) out += (out.empty() ? "" : "|") + (a.name.empty() ? std::string("-") : a.name);
    return out;
}
static const MusicAlbum* album(const MusicLibrary& lib, const std::string& title) {
    for (const MusicAlbum& a : lib.albums()) if (a.title == title) return &a;
    return nullptr;
}
static std::string paths(const MusicLibrary& lib) {
    std::set<std::string> all;
    for (uint32_t i = 0; i < lib.size(); ++i) all.insert(lib.track(i).path);
    std::string out;
    for (const std::string& p : all) out += (out.empty() ? "" : " ") + p;
    return out;
}

// ---- text: folding, sorting, search ----------------------------------------------------------------------

static void testText() {
    std::printf("== text: folding, sorting, search\n");
    const std::pair<const char*, const char*> folds[] = {
        {"Björk", "bjork"}, {"BJO\xCC\x88RK", "bjork"}, {"Sigur Rós – Ágætis", "sigur ros - agaetis"},
        {"Motörhead", "motorhead"}, {"Dvořák", "dvorak"}, {"Łódź", "lodz"}, {"Straße", "strasse"},
        {"Œuvre", "oeuvre"}, {"Đorđe", "dorde"}, {"İstanbul ılık", "istanbul ilik"}, {"Việt Nam", "viet nam"},
        {"Άλφα ΩΜΈΓΑ", "αλφα ωμεγα"}, {"Ёлка Й", "елка и"}, {"Don’t", "don't"}, {"ＡＢＣ１", "abc1"},
        {"日本 語", "日本 語"}, {"a\tb\nc", "a b c"}, {"\xFF" "x", "?x"}, {"\xC3", "?"}, {"", ""},
    };
    for (const auto& [in, want] : folds) check(musicFold(in) == want, std::string("fold: ") + want, musicFold(in));

    auto less = [](const char* a, const char* b) { return musicSortKey(a) < musicSortKey(b); };
    check(less("2 x", "10 x") && less("Track 9", "track 10") && less("a1b2", "a1b10"), "sort: numbers by value");
    check(less("99999999999999999998", "99999999999999999999") && less("9", "123456789012345678901234567890"),
          "sort: numbers longer than 64 bits");
    check(musicSortKey("007") == musicSortKey("7") && less("0", "1") && less("a", "a 1") && less("1", "a"), "sort: zeros, digits before letters");
    check(less("apple", "Banana") && less("Éa", "eb") && less("zebra", "日本"), "sort: case and diacritics ignored");

    std::vector<MusicLibrary::Item> items = {
        item("/m/a/1.mp3", "Jóga", "Björk", "Homogenic", "", 1),
        item("/m/a/2.mp3", "Bachelorette", "Björk", "Homogenic", "", 2),
        item("/m/b/1.mp3", "Track 10", "Beyoncé", "Café Tacvba 2", "", 1),
        item("/m/b/2.mp3", "track 9", "Beyoncé", "Café Tacvba 2", "", 2),
        item("/m/c/1.mp3", "Élan", "", "Zeta", "", 1),
        item("/m/c/2.mp3", "elan vital", "", "Zeta", "", 2),
        item("/m/d/1.mp3", "Ünder", "The Beatles", "Album 10", "", 1),
        item("/m/e/1.mp3", "Help!", "The Beatles", "album 2", "", 1),
    };
    const auto lib = MusicLibrary::build(items, {});
    std::vector<uint32_t> all(lib->size());
    for (uint32_t i = 0; i < all.size(); ++i) all[i] = i;
    check(titles(*lib, all) == "Bachelorette|Élan|elan vital|Help!|Jóga|track 9|Track 10|Ünder", "all tracks in natural order", titles(*lib, all));
    check(albumNames(*lib) == "album 2/The Beatles|Album 10/The Beatles|Café Tacvba 2/Beyoncé|Homogenic/Björk|Zeta/",
          "albums in natural order", albumNames(*lib));
    check(artistNames(*lib) == "Beyoncé|Björk|The Beatles|-", "artists by name, unknown last", artistNames(*lib));

    auto found = [&](const char* q) { return titles(*lib, lib->search(q).tracks); };
    check(found("JOGA") == "Jóga" && found("jóga") == "Jóga", "search ignores case and diacritics, both ways");
    check(found("bjork") == "Bachelorette|Jóga" && lib->search("bjork").artists.size() == 1 &&
              lib->search("bjork").albums.size() == 1, "search by artist finds tracks, album and artist");
    check(found("elor") == "Bachelorette", "search inside a word");
    check(found("beatles help") == "Help!" && found("help beat") == "Help!", "search: every word, any field, any order");
    check(found("bjork help").empty() && found("").empty() && found("  ").empty(), "search: no match, empty query");
    check(found("cafe") == "track 9|Track 10" && lib->search("cafe", 1).tracks.size() == 1, "search by album, with a limit");
    check(found("ga\nbj").empty() || found("ga\nbj") == "Jóga", "search: a line break is only a space");
    check(lib->find("/m/a/1.mp3") >= 0 && lib->track(static_cast<uint32_t>(lib->find("/m/a/1.mp3"))).title == "Jóga" &&
              lib->find("/m/none.mp3") == -1, "a track by its path");
    const auto empty = MusicLibrary::build({}, {});
    check(empty->size() == 0 && empty->albums().empty() && empty->search("a").tracks.empty() && empty->find("/x") == -1, "an empty library");
}

// ---- albums and artists --------------------------------------------------------------------------------------

static void testAlbums() {
    std::printf("== albums and artists\n");
    {
        const auto lib = MusicLibrary::build({
            item("/m/X/CD1/02.mp3", "b", "X", "Big", "", 2), item("/m/X/CD1/01.mp3", "a", "X", "Big", "", 1),
            item("/m/X/CD 2/01.mp3", "c", "X feat. Y", "Big", "", 1), item("/m/X/CD 2/02.mp3", "d", "X", "BIG", "", 2),
        }, {{"/m/X", {"cover.jpg", 1}}});
        const MusicAlbum* a = album(*lib, "Big");
        check(lib->albums().size() == 1 && a && titles(*lib, a->tracks) == "a|b|c|d", "disc folders: one album, disc then track order", albumNames(*lib));
        check(a && a->artist == "X" && !a->compilation && a->cover == "/m/X/cover.jpg" && !a->coverIsTrack, "its artist, and the cover of the folder above");
        check(artistNames(*lib) == "X" && lib->artists()[0].tracks.size() == 4, "a guest (feat.) makes no artist of its own", artistNames(*lib));
    }
    {
        const auto lib = MusicLibrary::build({
            item("/m/hits/1.mp3", "one", "A", "Hits", "", 1, 0, 1999), item("/m/hits/2.mp3", "two", "B", "Hits", "", 2, 0, 2001),
            item("/m/hits/3.mp3", "three", "C", "Hits", "", 3, 0, 2001),
            item("/m/other/1.mp3", "four", "D", "Hits", "", 1), item("/m/other/2.mp3", "five", "E", "Hits", "", 2),
        }, {});
        check(lib->albums().size() == 2 && lib->albums()[0].compilation && lib->albums()[1].compilation &&
                  lib->albums()[0].artist == "Various Artists", "compilations without album artist: one per folder", albumNames(*lib));
        const MusicAlbum& h = lib->albums()[lib->albumOf(static_cast<uint32_t>(lib->find("/m/hits/1.mp3")))];
        check(titles(*lib, h.tracks) == "one|two|three" && h.year == 2001 && h.duration > 299.0, "its order, most common year, length");
        check(artistNames(*lib) == "A|B|C|D|E" && lib->artists()[0].albums.empty(), "its artists are found, without an album of their own", artistNames(*lib));
    }
    {
        const auto lib = MusicLibrary::build({
            item("/m/a/1.mp3", "one", "A", "Now", "Various Artists", 1), item("/m/b/2.mp3", "two", "B", "Now", "VARIOUS", 2),
            item("/m/c/1.mp3", "s1", "C", "Sound", "", 1, 0, 0, 0, false, true), item("/m/c/2.mp3", "s2", "C", "Sound", "", 2, 0, 0, 0, false, true),
        }, {});
        const MusicAlbum *now = album(*lib, "Now"), *sound = album(*lib, "Sound");
        check(now && now->tracks.size() == 2 && now->compilation, "compilation by album artist tag, spread over folders", albumNames(*lib));
        check(sound && sound->compilation, "compilation by its flag");
    }
    {
        const auto lib = MusicLibrary::build({
            item("/m/d/1.mp3", "1", "Duo", "Mix", "Duo", 1), item("/m/d/2.mp3", "2", "Guest", "Mix", "", 2), item("/m/d/3.mp3", "3", "Else", "Mix", "", 3),
            item("/m/e/1.mp3", "1", "P", "Greatest Hits", "", 1), item("/m/f/1.mp3", "1", "Q", "Greatest Hits", "", 1),
        }, {});
        const MusicAlbum* mix = album(*lib, "Mix");
        check(mix && mix->tracks.size() == 3 && mix->artist == "Duo", "tracks without album artist follow their neighbours", albumNames(*lib));
        check(lib->albums().size() == 3, "same album name, other artist: two albums", albumNames(*lib));
    }
    {
        const auto lib = MusicLibrary::build({
            item("/m/flac/1.flac", "one", "A", "Twice", "A", 1), item("/m/flac/2.flac", "two", "A", "Twice", "A", 2),
            item("/m/mp3/1.mp3", "one", "A", "Twice", "A", 1), item("/m/mp3/2.mp3", "two", "A", "Twice", "A", 2),
        }, {});
        check(lib->albums().size() == 2 && lib->albums()[0].tracks.size() == 2 && lib->albums()[0].id != lib->albums()[1].id,
              "the same album in two formats: two albums, no doubled tracks", albumNames(*lib));
    }
    {
        const auto lib = MusicLibrary::build({
            item("/m/Demo Tape/10 x.mp3", "10 x"), item("/m/Demo Tape/2 x.mp3", "2 x"), item("/m/Demo Tape/1 x.mp3", "1 x"),
            item("smb://nas/music/Rips/b.mp3", "b", "Z"), item("smb://nas/music/Rips/a.mp3", "a", "Z", "", "", 0, 0, 0, 0, true),
        }, {});
        const MusicAlbum *demo = album(*lib, "Demo Tape"), *rips = album(*lib, "Rips");
        check(demo && demo->fromFolder && demo->artist.empty() && titles(*lib, demo->tracks) == "1 x|2 x|10 x", "an untagged folder is an album in file name order");
        check(rips && rips->artist == "Z" && rips->cover == "smb://nas/music/Rips/a.mp3" && rips->coverIsTrack, "a folder album of one artist; the cover of a track");
        check(!lib->search("demo tape").tracks.empty(), "untagged tracks are found by their folder");
    }
    {
        const MusicLibrary::FolderCovers covers = {{"/m/singles", {"folder.jpg", 1}}};
        const auto lib = MusicLibrary::build({
            item("/m/singles/a.mp3", "a", "A", "First", "", 0, 0, 0, 50, true), item("/m/singles/b.mp3", "b", "B", "Second", "", 0, 0, 0, 90),
            item("/m/old/c.mp3", "c", "A", "Older", "", 1, 0, 1990, 10), item("/m/old2/c.mp3", "c", "A", "Middle", "", 1, 0, 2000, 20),
        }, covers);
        check(album(*lib, "First")->coverIsTrack && album(*lib, "Second")->cover == "/m/singles/folder.jpg", "mixed folder: a track's own cover before the folder's");
        std::string recent, by;
        for (const uint32_t a : lib->recentAlbums()) recent += lib->albums()[a].title + " ";
        check(recent == "Second First Middle Older " && titles(*lib, lib->recentTracks()).substr(0, 1) == "b", "recently added, newest first", recent);
        for (const uint32_t a : lib->artists()[0].albums) by += lib->albums()[a].title + " ";
        check(by == "Middle Older First ", "an artist's albums, newest first, unknown years last", by);
        const auto more = MusicLibrary::build({item("/m/old/c.mp3", "c", "A", "Older", "", 1), item("/m/0/0.mp3", "0", "0", "0", "", 1)}, {});
        check(more->albumById(album(*lib, "Older")->id) >= 0 && more->artistById(lib->artists()[0].id) >= 0 && more->albumById(1) == -1,
              "album and artist ids survive a rebuild");
    }
    {
        const auto lib = MusicLibrary::build({
            item("/m/W/Weezer (1994)/1.mp3", "My Name", "W", "W", "W", 1, 0, 1994), item("/m/W/Weezer (1994)/2.mp3", "No One", "W", "W", "W", 2, 0, 1994),
            item("/m/W/Weezer (2001)/1.mp3", "Dont Let", "W", "W", "W", 1, 0, 2001), item("/m/W/Weezer (2001)/2.mp3", "Photograph", "W", "W", "W", 2, 0, 2001),
        }, {{"/m/W/Weezer (1994)", {"cover.jpg", 5}}, {"/m/W/Weezer (2001)", {"cover.jpg", 6}}});
        const auto& all = lib->albums();
        check(all.size() == 2 && titles(*lib, all[0].tracks) == "My Name|No One" && titles(*lib, all[1].tracks) == "Dont Let|Photograph" &&
                  all[0].year == 1994 && all[1].year == 2001 && all[0].coverStamp == 5 && all[1].coverStamp == 6 && all[0].id != all[1].id,
              "two albums of one name by one artist stay apart, each with its year and cover", albumNames(*lib));
    }
    {
        const auto lib = MusicLibrary::build({
            item("/m/Live (CD 1)/1.mp3", "a", "X", "Live", "X", 1), item("/m/Live (CD 1)/2.mp3", "b", "X", "Live", "X", 2),
            item("/m/Live (CD 2)/1.mp3", "c", "X", "Live", "X", 1), item("/m/Live (CD 2)/2.mp3", "d", "X", "Live", "X", 2),
            item("/m/Raw - Disc 1/1.mp3", "e"), item("/m/Raw - Disc 2/1.mp3", "f"), item("/m/Raw [disk 03]/1.mp3", "g"),
            item("/m/ACDC 1/1.mp3", "h"), item("/m/ACDC 2/1.mp3", "i"),
        }, {});
        const MusicAlbum *live = album(*lib, "Live"), *raw = album(*lib, "Raw");
        check(live && titles(*lib, live->tracks) == "a|b|c|d" && lib->discOf(live->tracks[1]) == 1 && lib->discOf(live->tracks[2]) == 2,
              "sibling folders \"(CD 1)\" and \"(CD 2)\": one album, and discOf() for its disc lines", albumNames(*lib));
        check(raw && titles(*lib, raw->tracks) == "e|f|g" && lib->discOf(raw->tracks[2]) == 3, "the same without any tags", albumNames(*lib));
        check(album(*lib, "ACDC 1") && album(*lib, "ACDC 2"), "a name that only ends in \"cd\" is no disc", albumNames(*lib));
    }
    {
        auto at = [](MusicLibrary::Item i, uint32_t root, uint64_t stamp) {
            i.root = root;
            i.stamp = stamp;
            return i;
        };
        const auto lib = MusicLibrary::build({
            at(item("/m/a/1.mp3", "1", "Zed", "Old", "Zed", 1, 0, 1980, 0, true), 2, 77), at(item("/n/a/2.mp3", "2", "Zed", "Old", "Zed", 2, 0, 1980), 0, 78),
            item("/m/b/1.mp3", "3", "Zed", "New", "Zed", 1, 0, 1999), item("/m/c/1.mp3", "4", "Zed", "Any", "Zed", 1),
            item("/m/d/1.mp3", "5", "Abe", "Zz", "Abe", 1), item("/m/e/1.mp3", "6", "", "Nobody"), item("/m/f/1.mp3", "7", "Q", "Hits", "Various Artists", 1),
        }, {});
        std::string by;
        for (const uint32_t a : lib->albumsByArtist()) by += lib->albums()[a].title + " ";
        check(by == "Zz Old New Any Hits Nobody ", "albums by artist, then year; various and unknown last", by);
        const MusicAlbum* old = album(*lib, "Old");
        check(old && old->roots == std::vector<uint32_t>({0, 2}) && old->coverIsTrack && old->coverStamp == 77, "an album knows its library folders and its cover's stamp");
    }
}

// ---- real files ------------------------------------------------------------------------------------------

struct Run {  // an index over real files that counts what it opens
    std::atomic<int> reads{0};
    std::unique_ptr<MusicIndex> index;
    explicit Run(const std::string& root, const std::function<void(MusicIndex::Options&)>& more = {}) {
        MusicIndex::Options o;
        o.defaultRoots = {root};
        o.readTags = [this](const std::string& p, AudioTags& t, const std::function<bool()>&) {
            ++reads;
            const AudioProbe got = probeAudioFile(p, t);
            return got == AudioProbe::Ok ? MusicRead::Ok : got == AudioProbe::NoAudio ? MusicRead::NoAudio : MusicRead::Failed;
        };
        if (more) more(o);
        index = std::make_unique<MusicIndex>(std::move(o));
        index->start();
        wait();
    }
    bool wait() { return check(index->waitIdleForTest(30s), "(scan finished)"); }
    int rescan() {
        const int before = reads;
        index->rescan();
        index->waitIdleForTest(30s);
        return reads - before;
    }
    std::shared_ptr<const MusicLibrary> lib() const { return index->snapshot()->library; }
    const MusicTrack* at(const std::string& path) const {
        const int i = lib()->find(path);
        return i < 0 ? nullptr : &lib()->track(static_cast<uint32_t>(i));
    }
};

static bool ffmpegAll(const std::vector<std::string>& jobs) {  // (all at once: each is a second of a tone)
    std::string cmd;
    for (const std::string& j : jobs) cmd += "ffmpeg -v error -nostdin -y " + j + " & ";
    cmd += "wait";
    return std::system(cmd.c_str()) == 0;
}

static void resetConfig() {
    std::error_code ec;
    fs::remove_all(g_home + "/.config/pixelvr", ec);
    fs::remove_all(g_home + "/.cache/pixelvr", ec);
}

static void testFiles() {
    std::printf("== files: tags, rescans, cache, privacy\n");
    if (std::system("command -v ffmpeg >/dev/null 2>&1") != 0) {
        ++skips;
        std::printf("SKIP  no ffmpeg CLI\n");
        return;
    }
    const std::string m = g_home + "/Music", tmp = g_dir + "/gen";
    const std::string cacheFile = g_home + "/.cache/pixelvr/music_index.tsv";
    for (const char* d : {"/Zq Album", "/Zq Hits", "/Zq Untagged", "/Zq Loop/deep"}) fs::create_directories(m + d);
    fs::create_directories(tmp);
    auto q = [](const std::string& s) { return "'" + s + "'"; };
    const std::string tone = "-f lavfi -i sine=440:d=1 ";
    auto meta = [&](const std::string& kv) { return "-metadata " + q(kv) + " "; };
    const std::string full = meta("title=Zq Eins") + meta("artist=Zq Künstler") + meta("album_artist=Zq Band") + meta("album=Zq Platte") +
                             meta("track=3/12") + meta("disc=2/2") + meta("date=2004-05-01");
    std::system(("ffmpeg -v error -nostdin -y -f lavfi -i color=red:s=64x64 -frames:v 1 " + q(tmp + "/c.jpg")).c_str());
    check(ffmpegAll({
              tone + full + q(m + "/Zq Album/a.flac"), tone + full + q(m + "/Zq Album/b.ogg"), tone + full + q(m + "/Zq Album/c.m4a"),
              tone + full + q(m + "/Zq Album/d.opus"),
              tone + "-i " + q(tmp + "/c.jpg") + " -map 0:a -map 1:v -c:v copy -disposition:v attached_pic -id3v2_version 3 " + full + q(m + "/Zq Album/e.mp3"),
              tone + meta("title=H1") + meta("artist=Zq A") + meta("album=Zq Hits") + meta("track=1") + q(m + "/Zq Hits/1.mp3"),
              tone + meta("title=H2") + meta("artist=Zq B") + meta("album=Zq Hits") + meta("track=2") + q(m + "/Zq Hits/2.mp3"),
              tone + meta("compilation=1") + meta("title=H3") + meta("artist=Zq C") + meta("album=Zq Hits") + meta("track=3") + q(m + "/Zq Hits/3.mp3"),
              tone + "-map_metadata -1 " + q(m + "/Zq Untagged/10 Zq.wav"), tone + "-map_metadata -1 " + q(m + "/Zq Untagged/2 Zq.wav"),
              tone + q(m + "/Zq Loop/deep/x.mp3"),
              "-f lavfi -i color=red:s=64x64:d=1 -map 0:v -c:v ffv1 " + q(tmp + "/silent.mka"),
          }), "test files generated");
    AudioTags silent;
    check(probeAudioTags(tmp + "/silent.mka", silent) && probeAudioFile(tmp + "/silent.mka", silent) == AudioProbe::NoAudio &&
              probeAudioFile(m + "/Zq Album/b.ogg", silent) == AudioProbe::Ok, "a file with a picture only is no song for the index");
    spit(m + "/Zq Hits/cover.jpg", "x");
    spit(m + "/Zq Hits/broken.mp3", "this is no music file");
    spit(m + "/Zq Hits/notes.txt", "x");
    ::mkfifo((m + "/Zq Hits/pipe.mp3").c_str(), 0600);
    fs::create_directory_symlink("..", m + "/Zq Loop/deep/up");
    fs::create_directory_symlink(m, m + "/Zq Loop/all");
    fs::create_directory_symlink("Zq Album", m + "/A link");
    fs::create_symlink("x.mp3", m + "/Zq Loop/deep/again.mp3");
    fs::create_directories(g_dir + "/outside");
    fs::copy_file(m + "/Zq Hits/1.mp3", g_dir + "/outside/far.mp3");
    fs::create_directory_symlink(fs::absolute(g_dir + "/outside"), m + "/Zq Outside");
    // Private: the vault folder (also through a link), an encrypted file, another card's vault, hidden folders.
    const std::string vault = VaultManager::instance().vaultDir();
    check(vault.rfind(g_home, 0) == 0, "the vault of this test lies in the scratch directory");
    fs::create_directories(vault + "/sub");
    fs::copy_file(m + "/Zq Hits/1.mp3", vault + "/sub/Zqsecret.mp3");
    fs::copy_file(m + "/Zq Hits/1.mp3", vault + "/Zqsecret2.mp3");
    fs::create_directory_symlink(vault, m + "/Zq Link");
    fs::create_directory_symlink(vault + "/sub", m + "/Zq Link 2");
    fs::create_symlink(vault + "/Zqsecret2.mp3", m + "/Zq Hits/Zqlink.mp3");
    fs::copy_file(m + "/Zq Hits/1.mp3", m + "/Zq Hits/Zqsecret3.mp3.pvrv");
    fs::create_directories(m + "/Zq Card");
    spit(m + "/Zq Card/.pixelvr_vault_id", "1");
    fs::copy_file(m + "/Zq Hits/1.mp3", m + "/Zq Card/Zqsecret4.mp3");
    fs::create_directories(m + "/.hidden");
    fs::copy_file(m + "/Zq Hits/1.mp3", m + "/.hidden/h.mp3");

    int firstReads = 0;
    std::map<std::string, int64_t> added;
    {
        Run r(m);
        const auto lib = r.lib();
        firstReads = r.reads;
        check(lib->size() == 12 && r.reads == 13, "first scan: 12 tracks, 13 files opened (one is broken)",
              std::to_string(lib->size()) + " tracks, " + std::to_string(r.reads) + " opened: " + paths(*lib));
        for (const char* f : {"a.flac", "b.ogg", "c.m4a", "d.opus", "e.mp3"}) {
            const MusicTrack* t = r.at(m + "/Zq Album/" + f);
            check(t && t->title == "Zq Eins" && t->artist == "Zq Künstler" && t->albumArtist == "Zq Band" && t->album == "Zq Platte" &&
                      t->track == 3 && t->disc == 2 && t->year == 2004 && t->duration > 0.9 && t->duration < 1.2 && t->added > 0,
                  std::string("every tag: ") + f,
                  t ? t->title + "," + t->albumArtist + "," + std::to_string(t->track) + "," + std::to_string(t->disc) + "," + std::to_string(t->year) + "," + std::to_string(t->duration) : "missing");
        }
        check(r.at(m + "/Zq Album/e.mp3") && r.at(m + "/Zq Album/e.mp3")->embeddedCover && !r.at(m + "/Zq Album/a.flac")->embeddedCover, "embedded cover flag");
        const MusicAlbum* hits = album(*lib, "Zq Hits");
        check(hits && hits->compilation && hits->cover == m + "/Zq Hits/cover.jpg" && titles(*lib, hits->tracks) == "H1|H2|H3", "compilation folder with a cover file");
        const MusicAlbum* un = album(*lib, "Zq Untagged");
        check(un && un->fromFolder && titles(*lib, un->tracks) == "2 Zq|10 Zq", "untagged folder in natural order");
        check(paths(*lib).find("/A link") == std::string::npos && !r.at(m + "/Zq Loop/deep/again.mp3") && r.at(m + "/Zq Loop/deep/x.mp3"),
              "links back into the library: every file once, under its real path");
        check(r.at(m + "/Zq Outside/far.mp3") != nullptr, "a link to a folder elsewhere is followed");
        check(paths(*lib).find("secret") == std::string::npos && paths(*lib).find("Zqlink") == std::string::npos && paths(*lib).find(".hidden") == std::string::npos,
              "no vault, encrypted or hidden file in the index");
        const MusicScanProgress p = r.index->progress();
        check(!p.scanning && p.found == 13 && p.toRead == 13 && p.read == 13 && p.unreadable == 1 && p.folders > 5, "progress counts",
              std::to_string(p.found) + " " + std::to_string(p.toRead) + " " + std::to_string(p.read) + " " + std::to_string(p.unreadable));
        for (uint32_t i = 0; i < lib->size(); ++i) added[lib->track(i).path] = lib->track(i).added;
        check(r.rescan() == 1 && r.rescan() == 1, "only the broken file is looked at again, by two more scans");
        const auto when = fs::last_write_time(cacheFile);
        const uint64_t rev = r.index->revision();
        check(r.rescan() == 0 && fs::last_write_time(cacheFile) == when, "rescan: nothing opened, nothing written");
        check(r.lib() == lib && r.index->revision() == rev, "rescan without changes keeps the snapshot");
    }
    {
        const std::string cache = slurp(cacheFile);
        check(!cache.empty() && cache.find("secret") == std::string::npos && cache.find("Zqlink") == std::string::npos, "nothing private in the cache file");
        struct stat st {};
        check(::stat(cacheFile.c_str(), &st) == 0 && (st.st_mode & 077) == 0, "the cache file is the user's only");
        Run r(m);
        check(r.reads == 0 && r.lib()->size() == 12, "next start: all from the cache, nothing opened", std::to_string(r.reads));

        fs::copy_file(m + "/Zq Hits/2.mp3", m + "/Zq Hits/1.mp3", fs::copy_options::overwrite_existing);
        fs::copy_file(m + "/Zq Hits/3.mp3", m + "/Zq Hits/new.mp3");
        fs::remove(m + "/Zq Album/b.ogg");
        fs::remove_all(m + "/Zq Untagged");
        const int64_t before = std::time(nullptr);
        const int n = r.rescan();
        check(n == 2, "changed and new file: only those are opened", std::to_string(n));
        check(r.at(m + "/Zq Hits/1.mp3") && r.at(m + "/Zq Hits/1.mp3")->title == "H2" && r.at(m + "/Zq Hits/1.mp3")->added == added[m + "/Zq Hits/1.mp3"],
              "the changed file has its new tags and keeps its added time");
        check(r.at(m + "/Zq Hits/new.mp3") && r.at(m + "/Zq Hits/new.mp3")->added >= before, "a file that comes later is added now");
        check(!r.at(m + "/Zq Album/b.ogg") && !album(*r.lib(), "Zq Untagged") && r.lib()->size() == 10, "removed file and folder are gone", std::to_string(r.lib()->size()));

        fs::rename(m, m + ".away");
        r.rescan();
        check(r.lib()->size() == 10 && r.index->snapshot()->roots[0].state == MusicRootState::Unavailable && !r.index->snapshot()->available(0),
              "the whole folder missing: entries kept, folder unavailable");
        fs::rename(m + ".away", m);
        check(r.rescan() == 0 && r.lib()->size() == 10 && r.index->snapshot()->available(0), "back again: nothing opened");

        if (::geteuid() != 0) {
            ::chmod((m + "/Zq Hits").c_str(), 0);
            r.rescan();
            check(album(*r.lib(), "Zq Hits") != nullptr, "a folder that may not be read keeps its entries");
            ::chmod((m + "/Zq Hits").c_str(), 0755);
            r.rescan();
        }
        r.index->forget({m + "/Zq Hits", m + "/Zq Loop/deep/x.mp3"});
        r.wait();
        check(r.lib()->size() == 5 && slurp(cacheFile).find("/Zq Hits") == std::string::npos, "forget(): a folder and a file leave index and cache at once", paths(*r.lib()));
        for (int i = 0; i < 3; ++i) r.rescan();  // (the broken file is settled then)
    }
    {   // A damaged cache.
        const std::string good = slurp(cacheFile);
        const std::size_t total = Run(m).lib()->size();
        std::string bad = good;
        const std::size_t at = bad.find("\nT\t", bad.size() / 2);
        bad[at + 12] ^= 1;
        spit(cacheFile, bad);
        {
            Run r(m);
            check(r.reads == 1 && r.lib()->size() == total, "one flipped byte: one file read again", std::to_string(r.reads));
        }
        spit(cacheFile, good.substr(0, good.size() * 2 / 3));
        {
            Run r(m);
            check(r.reads > 0 && r.reads < static_cast<int>(total) && r.lib()->size() == total, "cut off: the rest is read again", std::to_string(r.reads));
        }
        std::string noise(20000, '\0');
        for (std::size_t i = 0; i < noise.size(); ++i) noise[i] = static_cast<char>(i * 7919 >> 3);
        for (const std::string& text : {noise, std::string(), "pixelvr-music-index 999\n" + good.substr(good.find('\n') + 1),
                                        good.substr(0, good.find('\n') + 1) + noise}) {
            spit(cacheFile, text);
            Run r(m);
            check(r.lib()->size() == total && r.reads >= static_cast<int>(total), "noise / empty / other version / noise after the header: rebuilt");
        }
        check(slurp(cacheFile).size() > good.size() / 2, "and written anew");
        int temps = 0;
        for (const auto& e : fs::directory_iterator(g_home + "/.cache/pixelvr")) temps += e.path().string().find("pvtmp") != std::string::npos;
        check(temps == 0, "no temporary files left");
    }
}

// ---- shares (a fake server) --------------------------------------------------------------------------------

struct FakeShare {
    std::mutex mutex;
    std::map<std::string, std::vector<RemoteEntry>> folders;
    std::set<std::string> badFiles, badFolders;
    bool down = false;
    std::atomic<bool> busy{false};       // the wait rule
    std::map<std::string, int> cutOnce;  // folder -> this many rows in its next listing, no error
    std::atomic<int> lists{0}, reads{0}, whileBusy{0};
    std::atomic<int> readDelayMs{0};

    void file(const std::string& path, int64_t size = 1000, int64_t mtime = 1000) {
        std::lock_guard<std::mutex> lk(mutex);
        add(path, false, size, mtime);
    }
    void add(const std::string& path, bool dir, int64_t size, int64_t mtime) {
        const std::size_t cut = path.rfind('/');
        const std::string parent = path.substr(0, cut), name = path.substr(cut + 1);
        auto& rows = folders[parent];
        std::erase_if(rows, [&](const RemoteEntry& e) { return e.name == name; });
        RemoteEntry e;
        e.name = name;
        e.dir = dir;
        e.size = static_cast<uint64_t>(size);
        e.mtime = mtime;
        rows.push_back(e);
        if (dir) folders[path];
        if (std::count(parent.begin(), parent.end(), '/') > 3) add(parent, true, 0, 5);
    }
    void remove(const std::string& path) {
        std::lock_guard<std::mutex> lk(mutex);
        const std::size_t cut = path.rfind('/');
        std::erase_if(folders[path.substr(0, cut)], [&](const RemoteEntry& e) { return e.name == path.substr(cut + 1); });
    }
    void connect(MusicIndex::Options& o) {
        o.listShare = [this](const std::string& uri, std::vector<RemoteEntry>& out, std::string& err, const std::function<bool()>& cancelled) {
            ++lists;
            if (busy) ++whileBusy;
            if (cancelled()) {
                err = "cancelled";
                return false;
            }
            std::lock_guard<std::mutex> lk(mutex);
            // (A folder reached through a loop link: ".../loop/x" is ".../x".)
            std::string real = uri;
            for (std::size_t p; (p = real.find("/loop")) != std::string::npos;) real.erase(p, 5);
            if (down || !folders.contains(real) || badFolders.contains(real)) {
                err = "the folder on the share could not be read";
                return false;
            }
            out = folders[real];
            if (const auto it = cutOnce.find(real); it != cutOnce.end()) {
                out.resize(static_cast<std::size_t>(it->second));
                cutOnce.erase(it);
            }
            return true;
        };
        o.readTags = [this](const std::string& uri, AudioTags& t, const std::function<bool()>& cancelled) {
            if (uri[0] == '/') {
                t.title = "local";
                return MusicRead::Ok;
            }
            ++reads;
            if (busy) ++whileBusy;
            const auto t0 = Clock::now();
            do {
                if (cancelled()) return MusicRead::Interrupted;
                if (readDelayMs > 0) std::this_thread::sleep_for(1ms);
            } while (ms(t0) < readDelayMs);
            std::lock_guard<std::mutex> lk(mutex);
            if (down || badFiles.contains(uri)) return MusicRead::NoAudio;
            t.title = "T" + uri.substr(uri.rfind('/') + 1);
            t.artist = "Zq Net";
            t.album = "Zq Net Album";
            return MusicRead::Ok;
        };
        o.mustWait = [this](const std::string&) { return busy.load(); };
    }
};

static void testShares() {
    std::printf("== shares\n");
    resetConfig();
    const std::string root = "smb://zqnas/zqmusic", cacheFile = g_home + "/.cache/pixelvr/music_index.tsv";
    const std::string local = g_dir + "/local";
    spit(local + "/one.mp3", "x");
    FakeShare net;
    for (int i = 0; i < 6; ++i) net.file(root + "/a/" + std::to_string(i) + ".mp3");
    for (int i = 0; i < 3; ++i) net.file(root + "/b/c/" + std::to_string(i) + ".flac");
    net.file(root + "/b/Cover.JPG");
    net.file(root + "/b/c/bad.mp3");
    net.badFiles.insert(root + "/b/c/bad.mp3");
    net.add(root + "/a/loop", true, 0, 5);  // a link back to the share's top folder
    auto options = [&](MusicIndex::Options& o) { net.connect(o); };
    {
        Run r(local, options);
        check(net.lists == 0 && r.lib()->size() == 1, "no share is looked at before it is added");
        net.busy = true;
        check(r.index->addRoot(root + "/") == MusicRootCheck::Ok, "share added");
        check(until([&] { return r.index->progress().waiting; }), "playback owns the network: the scan waits");
        spit(local + "/two.mp3", "x");
        r.index->rescan();
        check(until([&] { return r.lib()->size() == 2; }, 2s) && r.index->progress().scanning, "a new local file is indexed meanwhile");
        std::this_thread::sleep_for(500ms);
        check(net.lists == 0 && net.reads == 0, "nothing touched the share while it had to wait");
        net.busy = false;
        r.wait();
        check(r.lib()->size() == 11 && net.whileBusy == 0, "then it is read; the loop link gives nothing twice", paths(*r.lib()));
        const MusicAlbum* al = album(*r.lib(), "Zq Net Album");
        check(al && al->tracks.size() == 9, "one album over two folders", albumNames(*r.lib()));
        const auto snap = r.index->snapshot();
        check(snap->roots.size() == 2 && snap->roots[1].tracks == 9 && snap->roots[1].state == MusicRootState::Ready && snap->roots[0].tracks == 2, "folder list with counts");

        const int before = net.reads;
        r.rescan();
        r.rescan();
        r.rescan();
        check(net.reads - before == 2, "unchanged share: only the unreadable file is tried again, three times in all", std::to_string(net.reads - before));

        net.down = true;
        r.rescan();
        check(r.lib()->size() == 11 && r.index->snapshot()->roots[1].state == MusicRootState::Unavailable &&
                  r.index->snapshot()->roots[0].state == MusicRootState::Ready, "share not reachable: entries kept, share unavailable");
        const auto s = r.index->snapshot();
        check(!s->available(static_cast<uint32_t>(s->library->find(root + "/a/1.mp3"))) &&
                  s->available(static_cast<uint32_t>(s->library->find(local + "/one.mp3"))), "available() per track");
    }
    {
        Run r(local, options);
        check(r.lib()->size() == 11, "also after a restart with the share still away");
        net.down = false;
        {
            std::lock_guard<std::mutex> lk(net.mutex);
            net.cutOnce[root + "/a"] = 2;
        }
        r.rescan();
        check(r.lib()->size() == 11, "a listing cut short without an error removes nothing");
        std::vector<RemoteEntry> top;
        {
            std::lock_guard<std::mutex> lk(net.mutex);
            top = std::exchange(net.folders[root], {});
        }
        r.rescan();
        check(r.lib()->size() == 11 && r.index->snapshot()->roots[1].state == MusicRootState::Unavailable, "a share that is suddenly empty counts as unavailable");
        {
            std::lock_guard<std::mutex> lk(net.mutex);
            net.folders[root] = top;
            net.badFolders.insert(root + "/b/c");
        }
        r.rescan();
        check(r.lib()->size() == 11 && r.index->snapshot()->roots[1].state == MusicRootState::Ready, "one folder that fails keeps its entries");
        net.badFolders.clear();
        net.remove(root + "/a/0.mp3");
        net.file(root + "/a/1.mp3", 2000);
        const int before = net.reads;
        r.rescan();
        check(r.lib()->size() == 10 && net.reads - before == 1, "a file really removed, one changed", std::to_string(r.lib()->size()) + " " + std::to_string(net.reads - before));

        // Playback starts in the middle of a scan.
        for (int i = 0; i < 40; ++i) net.file(root + "/d/" + std::to_string(i) + ".mp3");
        net.readDelayMs = 10;
        r.index->rescan();
        until([&] { return r.index->progress().read >= 5; });
        net.busy = true;
        std::this_thread::sleep_for(50ms);
        const int during = net.reads + net.lists;
        std::this_thread::sleep_for(700ms);
        check(net.reads + net.lists == during, "playback starts: the scan stops within one read");
        const auto t0 = Clock::now();
        r.index->cancelScan();
        check(r.index->waitIdleForTest(2s) && ms(t0) < 500, "cancel while waiting");
        const std::size_t got = r.lib()->size();
        check(got >= 15 && got < 50 && r.index->progress().scanning == false, "cancel: what was read is kept", std::to_string(got));
        net.busy = false;
        const int left = net.reads;
        net.readDelayMs = 0;
        r.rescan();
        check(r.lib()->size() == 50 && net.reads - left == static_cast<int>(50 - got), "the next scan reads only the rest", std::to_string(r.lib()->size()));

        net.readDelayMs = 5000;  // a server that hangs
        net.file(root + "/d/slow.mp3");
        r.index->rescan();
        until([&] { return r.index->progress().scanning && net.lists > 0 && r.index->progress().toRead > 0; });
        r.index->removeRoot(root);
        const auto t1 = Clock::now();
        check(r.wait() && ms(t1) < 1000 && r.lib()->size() == 2 && slurp(cacheFile).find("zqnas") == std::string::npos, "removing the share while it is read: its entries leave index and cache");
        net.readDelayMs = 0;
    }
}

// Folders of a share that look empty, loops, and a server that hangs.
static void testShareTrouble() {
    std::printf("== shares: trouble\n");
    resetConfig();
    const std::string root = "smb://zqnas/zqmedia", local = g_dir + "/trouble";
    spit(local + "/one.mp3", "x");
    spit(local + "/two.mp3", "x");
    FakeShare net;
    for (int i = 0; i < 3; ++i) net.file(root + "/Music/A/" + std::to_string(i) + ".mp3");
    net.file(root + "/Films/f.mp3");
    net.file(root + "/Artist/Album/Album/song.mp3");
    int64_t clock = 2000000000;
    {
        Run r(local, [&](MusicIndex::Options& o) {
            net.connect(o);
            o.now = [&] { return clock; };
        });
        r.index->addRoot(root);
        r.wait();
        check(r.lib()->size() == 7 && r.at(root + "/Artist/Album/Album/song.mp3"), "a folder in a folder of the same name is no loop", paths(*r.lib()));
        const int64_t added = r.at(root + "/Music/A/1.mp3")->added;
        const int reads = net.reads;
        std::vector<RemoteEntry> music, top;
        {
            std::lock_guard<std::mutex> lk(net.mutex);
            music = std::exchange(net.folders[root + "/Music"], {});
        }
        clock += 10000;
        for (int i = 0; i < 5; ++i) r.rescan();
        check(r.lib()->size() == 7, "a folder of a share suddenly empty: its songs stay", paths(*r.lib()));
        {
            std::lock_guard<std::mutex> lk(net.mutex);
            net.folders[root + "/Music"] = music;
        }
        r.rescan();
        check(r.lib()->size() == 7 && net.reads == reads && r.at(root + "/Music/A/1.mp3")->added == added, "its disk back: nothing read again");
        {   // An SFTP link whose target is not there is listed as a file.
            std::lock_guard<std::mutex> lk(net.mutex);
            top = net.folders[root];
            for (RemoteEntry& e : net.folders[root]) if (e.name == "Music") e.dir = false;
        }
        r.rescan();
        check(r.lib()->size() == 7, "a folder that is listed as a file: the same");
        {
            std::lock_guard<std::mutex> lk(net.mutex);
            net.folders[root] = top;
            net.folders[root + "/Music"].clear();
        }
        r.rescan();  // (fine again in between? no: empty, but counted anew from here)
        r.rescan();
        r.rescan();
        clock += 7200;
        r.rescan();
        check(r.lib()->size() == 4 && !r.at(root + "/Music/A/1.mp3"), "empty in several scans over a longer time: they are gone", paths(*r.lib()));

        // One folder checked alone, and what the folder list shows.
        const int lists = net.lists;
        r.index->rescan(local);
        r.wait();
        check(net.lists == lists, "rescan(folder) leaves the others alone");
        r.index->rescan(root);
        r.wait();
        const auto p = r.index->rootProgress();
        check(net.lists > lists && p->size() == 2 && (*p)[1].path == root && !(*p)[1].scanning && !(*p)[1].firstScan && (*p)[1].lastChecked == clock &&
                  (*p)[1].found == 2 && (*p)[0].found == 2, "progress per library folder");
        net.busy = true;
        r.index->rescan();
        check(until([&] {
                  const auto now = r.index->rootProgress();
                  return (*now)[1].waiting && (*now)[1].scanning && !(*now)[0].scanning;
              }), "one folder waits for playback, the other is done");
        net.busy = false;
        r.wait();
        const std::string slow = "smb://zqnas/zqslow";
        for (int i = 0; i < 30; ++i) net.file(slow + "/" + std::to_string(i) + ".mp3");
        net.readDelayMs = 20;
        r.index->addRoot(slow);
        check(until([&] {
                  const auto now = r.index->rootProgress();
                  return now->size() == 3 && (*now)[2].firstScan && (*now)[2].scanning && (*now)[2].toRead == 30 && (*now)[2].read > 3 && !(*now)[1].scanning;
              }), "a new folder is read alone, with its own counts");

        // Forgotten while a scan runs: out of the views at once, not with the next results.
        const auto t0 = Clock::now();
        r.index->forget({local + "/one.mp3"});
        check(until([&] { return !r.at(local + "/one.mp3"); }) && ms(t0) < 1000 && r.index->progress().scanning, "forget() during a scan shows at once", std::to_string(ms(t0)));
        net.readDelayMs = 0;
        r.wait();
    }
    // A server that does not answer at all, whatever it is told.
    std::mutex gate;
    std::condition_variable open;
    bool hang = true;
    std::atomic<int> inside{0};
    {
        auto index = std::make_unique<Run>(local, [&](MusicIndex::Options& o) {
            net.connect(o);
            o.listShare = [&](const std::string&, std::vector<RemoteEntry>&, std::string&, const std::function<bool()>&) {
                ++inside;
                std::unique_lock<std::mutex> lk(gate);
                open.wait(lk, [&] { return !hang; });
                --inside;
                return false;
            };
            fs::remove_all(g_home + "/.config/pixelvr");
        });
        index->index->addRoot(root);
        check(until([&] { return inside == 1; }), "a request that hangs");
        auto t0 = Clock::now();
        index->index->notePlayed(local + "/two.mp3", "Zq two");
        check(until([&] { return index->index->snapshot()->played.size() == 1; }) && ms(t0) < 500, "the index goes on meanwhile", std::to_string(ms(t0)));
        spit(local + "/new.mp3", "x");
        index->index->rescan(local);
        check(until([&] { return index->at(local + "/new.mp3") != nullptr; }), "local files too");
        index->index->forget({local + "/two.mp3"});
        t0 = Clock::now();
        index->index.reset();
        check(ms(t0) < 1500, "the end does not wait for it", std::to_string(ms(t0)));
        const std::string text = slurp(g_home + "/.cache/pixelvr/music_index.tsv") + slurp(g_home + "/.config/pixelvr/music_history.tsv");
        check(text.find("two") == std::string::npos && text.find("new.mp3") != std::string::npos, "what was forgotten right before the end is not on disk");
        check(slurp(g_home + "/.config/pixelvr/music-roots.txt").find(root) != std::string::npos, "and the library folder is");
        {
            std::lock_guard<std::mutex> lk(gate);
            hang = false;
        }
        open.notify_all();
        until([&] { return inside == 0; });
        std::this_thread::sleep_for(50ms);
    }
}

// ---- links, drives and what is forgotten ---------------------------------------------------------------------

// Tags without files: the title is the file name. (The mount table can be faked too.)
static void fakeTags(MusicIndex::Options& o) {
    o.readTags = [](const std::string& p, AudioTags& t, const std::function<bool()>&) {
        t.title = "Zq " + fs::path(p).stem().string();
        t.artist = "Zq Artist";
        t.album = "Zq " + fs::path(p).parent_path().filename().string();
        return MusicRead::Ok;
    };
}
static bool onDisk(const std::string& name) {
    return slurp(g_home + "/.cache/pixelvr/music_index.tsv").find(name) != std::string::npos ||
           slurp(g_home + "/.config/pixelvr/music_history.tsv").find(name) != std::string::npos;
}

static void testLinks() {
    std::printf("== links, drives, forgetting\n");
    resetConfig();
    const std::string m = g_dir + "/links/Music", card = g_dir + "/links/card", away = g_dir + "/links/away", other = g_dir + "/links/other";
    spit(m + "/own/one.mp3", "x");
    spit(card + "/Music/Deep/two.mp3", "x");
    spit(card + "/Music/Deep/three.mp3", "x");
    spit(card + "/Loose/four.mp3", "x");
    spit(other + "/five.mp3", "x");
    fs::create_directory_symlink(card + "/Music", m + "/Card");
    fs::create_symlink(card + "/Loose/four.mp3", m + "/own/link4.mp3");
    fs::create_directory_symlink(other, m + "/Other");
    fs::create_directory_symlink("/", m + "/z:");
    fs::create_directory_symlink("/proc", m + "/system");
    fs::create_directory_symlink(g_dir, m + "/around");
    fs::create_directories(m + "/dosdevices");
    fs::create_directory_symlink(other, m + "/dosdevices/d:");
    std::atomic<bool> mounted{true};
    std::atomic<int> reads{0};
    int64_t clock = 2000000000;
    auto options = [&](MusicIndex::Options& o) {
        fakeTags(o);
        o.readTags = [&, inner = o.readTags](const std::string& p, AudioTags& t, const std::function<bool()>& c) {
            ++reads;
            return inner(p, t, c);
        };
        o.mountOf = [&](const std::string& p) { return mounted && p.rfind(card, 0) == 0 ? card : std::string("/"); };
        o.now = [&] { return clock; };
    };
    const std::string two = m + "/Card/Deep/two.mp3";
    {
        Run r(m, options);
        check(r.lib()->size() == 5 && r.at(two) && r.at(m + "/own/link4.mp3") && r.at(m + "/Other/five.mp3"), "links to a card, a file and a folder elsewhere", paths(*r.lib()));
        check(r.index->progress().folders < 12, "a link to \"/\", /proc or a folder around the library is not followed", std::to_string(r.index->progress().folders));
        const int64_t added = r.at(two)->added;
        const int before = reads;

        fs::rename(card, away);
        mounted = false;
        r.rescan();
        auto s = r.index->snapshot();
        const int t = s->library->find(two), one = s->library->find(m + "/own/one.mp3");
        check(s->library->size() == 5 && t >= 0 && !s->available(static_cast<uint32_t>(t)) && one >= 0 && s->available(static_cast<uint32_t>(one)) &&
                  s->roots[0].state == MusicRootState::Ready, "the linked card pulled: its songs stay, not available; the others are", paths(*s->library));
        const MusicAlbumState deep = s->albumState(s->library->albumOf(static_cast<uint32_t>(t))), own = s->albumState(s->library->albumOf(static_cast<uint32_t>(one)));
        check(deep.available == MusicAvailability::None && deep.root == 0 && own.available == MusicAvailability::Some, "and what that means for the albums");
        fs::create_directories(card + "/Music");  // (the mount folder is still there, empty)
        r.rescan();
        check(r.lib()->size() == 5 && !r.index->snapshot()->available(static_cast<uint32_t>(r.lib()->find(two))), "also when an empty mount folder is left");
        fs::remove_all(card);
        clock += 100000;
    }
    {
        Run r(m, options);
        check(r.lib()->size() == 5, "also after a restart without the card", paths(*r.lib()));
        const int before = reads;
        fs::rename(away, card);
        mounted = true;
        r.rescan();
        check(r.lib()->size() == 5 && reads == before && r.at(two)->added < clock - 1000 && r.index->snapshot()->available(static_cast<uint32_t>(r.lib()->find(two))),
              "the card back: nothing read again, nothing \"recently added\"", std::to_string(reads - before));

        // Forgetting through the link and past it, in the library and the history.
        r.index->notePlayed(m + "/Card/Deep/three.mp3", "Zq three");
        r.index->notePlayed(card + "/Music/Deep/two.mp3", "Zq two");
        r.index->notePlayed(m + "/own/link4.mp3", "Zq link4");
        r.wait();
        check(r.index->snapshot()->played.size() == 3 && onDisk("three") && onDisk("two"), "played through a link and past it");
        fs::rename(card + "/Music/Deep/three.mp3", g_dir + "/links/moved.mp3");
        r.index->forget({card + "/Music/Deep/three.mp3"});  // (the library has it as ~/Music/Card/Deep/three.mp3)
        r.wait();
        check(!r.at(m + "/Card/Deep/three.mp3") && r.index->snapshot()->played.size() == 2 && !onDisk("three"), "forget() by the real path of a linked file");
        r.index->forget({two});
        r.wait();
        check(!r.at(two) && r.index->snapshot()->played.size() == 1 && !onDisk("two"), "forget() through the link of a file played by its real path");
        fs::remove(card + "/Music/Deep/two.mp3");
        r.index->forget({card + "/Loose"});
        r.wait();
        check(r.index->snapshot()->played.empty() && !onDisk("link4"), "forget() of the folder a linked file lies in");
        fs::remove(m + "/own/link4.mp3");

        fs::remove(m + "/Other");
        r.rescan();
        check(r.lib()->size() == 1, "a link that was removed: its songs are gone", paths(*r.lib()));
        spit(other + "/six.mp3", "x");
        spit(m + "/real/seven.mp3", "x");
        fs::create_directory_symlink(other, m + "/Other");
        fs::create_directory_symlink(m + "/real", m + "/own/shortcut");
        r.rescan();
        check(r.at(m + "/Other/six.mp3") && r.at(m + "/real/seven.mp3"), "new links");
        fs::remove(m + "/real/seven.mp3");
        r.index->forget({m + "/own/shortcut/seven.mp3"});
        r.wait();
        check(!r.at(m + "/real/seven.mp3") && !onDisk("seven"), "forget() through a link of a file the library has by its real path");
        fs::remove_all(other);
        r.rescan();
        check(r.lib()->size() == 1, "the target of a link deleted, its drive there: gone", paths(*r.lib()));

        // Links into the vault, in the history.
        const std::string vault = VaultManager::instance().vaultDir();
        spit(vault + "/Zqhidden.mp3", "x");
        fs::create_directory_symlink(vault, m + "/In");
        fs::create_symlink(vault + "/Zqhidden.mp3", m + "/Zqplain.mp3");
        r.index->notePlayed(m + "/In/Zqhidden.mp3", "Zqhidden");
        r.index->notePlayed(m + "/Zqplain.mp3", "Zqhidden");
        MusicSource list;
        list.kind = MusicSource::Kind::Playlist;
        list.playlist = m + "/In/Zqhidden.m3u";
        r.index->notePlayed(m + "/own/one.mp3", "Zq one", {}, list);
        r.wait();
        const auto s = r.index->snapshot();
        check(s->played.size() == 1 && s->playedLists.empty() && s->played[0].source.kind == MusicSource::Kind::None && !onDisk("Zqhidden") && !onDisk("Zqplain"),
              "a vault file played through a link is not remembered, a playlist in the vault neither");
        r.rescan();
        check(!r.at(m + "/Zqplain.mp3") && !onDisk("Zqhidden"), "nor indexed");
    }
}

// Real mounts below a library folder. Needs a mount namespace of its own: unshare -rm music_index_test <dir> mounts
static void testMounts() {
    std::printf("== mounted drives below a library folder\n");
    resetConfig();
    const std::string m = g_dir + "/mounts/Music", drive = g_dir + "/mounts/drive";
    fs::create_directories(m + "/usb");
    fs::create_directories(m + "/sys");
    fs::create_directories(drive);
    if (::mount("none", drive.c_str(), "tmpfs", 0, "size=1m") != 0) {
        ++skips;
        std::printf("SKIP  may not mount here (run it with unshare -rm)\n");
        return;
    }
    spit(m + "/one.mp3", "x");
    spit(drive + "/Album/two.mp3", "x");
    spit(drive + "/Album/cover.jpg", "x");
    check(::mount(drive.c_str(), (m + "/usb").c_str(), nullptr, MS_BIND, nullptr) == 0, "drive mounted");
    const bool proc = ::mount("/proc", (m + "/sys").c_str(), nullptr, MS_BIND | MS_REC, nullptr) == 0;
    Run r(m, fakeTags);
    check(r.lib()->size() == 2 && r.at(m + "/usb/Album/two.mp3"), "a drive mounted in the library is read", paths(*r.lib()));
    if (proc) check(r.index->progress().folders < 8, "/proc mounted in it is not", std::to_string(r.index->progress().folders));
    check(::umount(((m + "/usb").c_str())) == 0, "drive unmounted");
    r.rescan();
    const auto s = r.index->snapshot();
    check(s->library->size() == 2 && s->offlineFolders.size() == 1 && !s->available(static_cast<uint32_t>(s->library->find(m + "/usb/Album/two.mp3"))) &&
              album(*s->library, "Zq Album")->cover == m + "/usb/Album/cover.jpg", "its songs and covers stay, offline", paths(*s->library));
    const int before = r.reads;
    ::mount(drive.c_str(), (m + "/usb").c_str(), nullptr, MS_BIND, nullptr);
    r.rescan();
    check(r.lib()->size() == 2 && r.reads == before && r.index->snapshot()->offlineFolders.empty(), "mounted again: as before");
    ::umount((m + "/usb").c_str());
    ::umount2((m + "/sys").c_str(), MNT_DETACH);
    ::umount(drive.c_str());
}

// ---- files that fail, files on disk --------------------------------------------------------------------------

static void testSafety() {
    std::printf("== read errors, saving, two players\n");
    resetConfig();
    const std::string config = g_home + "/.config/pixelvr", cache = g_home + "/.cache/pixelvr", cacheFile = cache + "/music_index.tsv";
    AudioTags none;
    check(probeAudioFile("/proc/self/mem", none) == AudioProbe::ReadError && probeAudioFile(g_dir + "/nothing.mp3", none) == AudioProbe::ReadError,
          "a file that cannot be read is told apart");
    const std::string m = g_dir + "/safe/Music";
    for (int i = 0; i < 4; ++i) spit(m + "/A/" + std::to_string(i) + ".mp3", "x");
    std::atomic<int> answer{static_cast<int>(MusicRead::Failed)}, reads{0};
    std::atomic<bool> drive{true};
    auto options = [&](MusicIndex::Options& o) {
        fakeTags(o);
        o.readTags = [&, inner = o.readTags](const std::string& p, AudioTags& t, const std::function<bool()>& c) {
            ++reads;
            const auto a = static_cast<MusicRead>(answer.load());
            return a == MusicRead::Ok ? inner(p, t, c) : a;
        };
        o.mountOf = [&](const std::string&) { return drive ? g_dir + "/safe" : std::string("/"); };
    };
    {
        Run r(m, options);
        check(r.lib()->size() == 0 && reads == 4 && r.index->progress().unreadable == 4, "every read fails");
        r.rescan();
        r.rescan();
        r.rescan();
        answer = static_cast<int>(MusicRead::Ok);
        r.rescan();
        check(r.lib()->size() == 4, "the disk works again: they are all there", std::to_string(r.lib()->size()));

        // The card is pulled while files are read: the first one tells.
        for (int i = 0; i < 4; ++i) spit(m + "/A/" + std::to_string(i) + ".mp3", "changed");
        answer = static_cast<int>(MusicRead::NoAudio);
        drive = false;
        const int before = reads;
        r.rescan();
        check(r.lib()->size() == 4 && reads == before && r.index->snapshot()->roots[0].state == MusicRootState::Unavailable, "the drive is gone: nothing is judged");
        drive = true;
        r.rescan();
        r.rescan();
        check(r.lib()->size() == 4 && reads == before + 8, "changed files without sound: the old tags stay for two scans", std::to_string(reads - before));
        r.rescan();
        check(r.lib()->size() == 0, "the third scan believes it");
        r.rescan();
        check(reads == before + 12, "and they are left alone", std::to_string(reads - before));
        spit(m + "/A/1.mp3", "changed again");
        answer = static_cast<int>(MusicRead::Ok);
        r.rescan();
        check(r.lib()->size() == 1 && reads == before + 13, "until one changes");
    }
    {   // A cover that is replaced under the same name.
        spit(m + "/A/cover.jpg", "one");
        Run r(m, options);
        const uint64_t stamp = r.lib()->albums()[0].coverStamp;
        spit(m + "/A/cover.jpg", "another");
        r.rescan();
        check(stamp != 0 && r.lib()->albums()[0].coverStamp != 0 && r.lib()->albums()[0].coverStamp != stamp, "a replaced cover has another stamp");
    }
    {   // Half-written files of a player that was killed.
        spit(cache + "/.music_index.tsv.1a2b.pvtmp", "Zqleft");
        spit(config + "/.music_history.tsv.1a2b.pvtmp", "Zqleft");
        spit(config + "/.other.1a2b.pvtmp", "not ours");
        Run r(m, options);
        check(!fs::exists(cache + "/.music_index.tsv.1a2b.pvtmp") && !fs::exists(config + "/.music_history.tsv.1a2b.pvtmp") &&
                  fs::exists(config + "/.other.1a2b.pvtmp"), "left-over temporary files are removed, only ours");
    }
    {   // No room for the file (a size limit stands in for a full disk).
        resetConfig();
        const std::string big = g_dir + "/safe/Big";
        for (int i = 0; i < 3000; ++i) spit(big + "/Zqbig " + std::to_string(i) + ".mp3", "x");
        ::signal(SIGXFSZ, SIG_IGN);
        rlimit old {};
        ::getrlimit(RLIMIT_FSIZE, &old);
        {
            Run r(big, [](MusicIndex::Options& o) {
                o.readTags = [](const std::string& p, AudioTags& t, const std::function<bool()>&) {
                    t.title = fs::path(p).stem().string() + std::string(400, 'x');
                    return MusicRead::Ok;
                };
            });
            check(fs::file_size(cacheFile) > (1u << 20) && onDisk("Zqbig 7.mp3"), "a cache of more than a megabyte");
            const rlimit small{1u << 20, old.rlim_max};
            ::setrlimit(RLIMIT_FSIZE, &small);
            fs::remove(big + "/Zqbig 7.mp3");
            r.index->forget({big + "/Zqbig 7.mp3"});
            r.wait();
            check(!onDisk("Zqbig 7.mp3"), "a file that cannot be written again does not keep what was forgotten");
            ::setrlimit(RLIMIT_FSIZE, &old);
        }
        check(onDisk("Zqbig 8.mp3") && !onDisk("Zqbig 7.mp3"), "the failed save is made up for");
    }
    {   // Two players.
        resetConfig();
        const std::string b = g_dir + "/safe/B", c = g_dir + "/safe/C";
        spit(b + "/b.mp3", "x");
        spit(c + "/c.mp3", "x");
        const std::string rootsFile = config + "/music-roots.txt";
        auto first = std::make_unique<Run>(m, options);
        Run second(m, options);
        second.index->addRoot(b);
        second.index->notePlayed(b + "/b.mp3", "Zq b");
        second.wait();
        check(second.lib()->size() == 5 && !fs::exists(rootsFile) && !onDisk("b.mp3"), "the second player works, and writes nothing", paths(*second.lib()));
        first->index->addRoot(c);
        first->index->notePlayed(c + "/c.mp3", "Zq c");
        first->wait();
        check(slurp(rootsFile).find(c + "\n") != std::string::npos, "the first one does");
        first.reset();
        check(until([&] { return slurp(rootsFile).find(b + "\n") != std::string::npos; }), "the first has ended: the second one's changes are saved");
        second.wait();
        const auto s = second.index->snapshot();
        check(slurp(rootsFile).find(c + "\n") != std::string::npos && s->roots.size() == 3 && s->played.size() == 2 && second.lib()->size() == 6 && onDisk("b.mp3") && onDisk("c.mp3"),
              "next to the first one's", slurp(rootsFile));
    }
}

// ---- library folders, history, privacy of both -----------------------------------------------------------

static void testRoots() {
    std::printf("== library folders and history\n");
    resetConfig();
    const std::pair<const char*, MusicRootCheck> rows[] = {
        {"/data/music/", MusicRootCheck::Ok}, {"smb://nas/share", MusicRootCheck::Ok}, {"sftp://nas:2222/srv/music", MusicRootCheck::Ok},
        {"dav://nas:8080/", MusicRootCheck::Ok}, {"davs://nas/a@b/c", MusicRootCheck::Ok},
        {"", MusicRootCheck::Invalid}, {"/", MusicRootCheck::Invalid}, {"music", MusicRootCheck::Invalid}, {"/proc/1", MusicRootCheck::Invalid},
        {"/a/../..", MusicRootCheck::Invalid}, {"smb://nas", MusicRootCheck::Invalid}, {"smb://", MusicRootCheck::Invalid}, {"sftp://nas/", MusicRootCheck::Invalid},
        {"smb://nas/a/../b", MusicRootCheck::Invalid}, {"https://x/y", MusicRootCheck::Invalid}, {"/a\nb", MusicRootCheck::Invalid},
        {"smb://user:pw@nas/share", MusicRootCheck::HasLogin}, {"dav://user@nas/", MusicRootCheck::HasLogin},
        {"/media/card/.pixelvr_vault", MusicRootCheck::Private}, {"/x/y.pvrv", MusicRootCheck::Private},
    };
    for (const auto& [path, want] : rows) check(checkMusicRoot(path) == want, std::string("library folder check: ") + path);
    check(checkMusicRoot(VaultManager::instance().vaultDir() + "/x") == MusicRootCheck::Private, "library folder check: the vault");

    const std::string a = fs::absolute(g_dir + "/roots/a").string(), b = fs::absolute(g_dir + "/roots/b").string();
    for (const char* f : {"/1.mp3", "/in/2.mp3", "/in/.own/3.mp3"}) spit(a + f, "x");
    spit(b + "/4.mp3", "x");
    fs::create_directory_symlink(b, a + "/to b");
    fs::create_directory_symlink(a, b + "/to a");
    auto fake = [](MusicIndex::Options& o) {
        o.readTags = [](const std::string&, AudioTags& t, const std::function<bool()>&) {
            t.artist = "x";
            return MusicRead::Ok;
        };
    };
    const std::string rootsFile = g_home + "/.config/pixelvr/music-roots.txt", historyFile = g_home + "/.config/pixelvr/music_history.tsv";
    {
        Run r(a, fake);
        check(r.lib()->size() == 3 && !fs::exists(rootsFile), "the default folder; no list is written for it", paths(*r.lib()));
        std::string there;
        check(r.index->addRoot(b) == MusicRootCheck::Ok && r.index->addRoot(a + "/in/.own") == MusicRootCheck::Ok, "folders added");
        check(r.index->addRoot(a + "/in", &there) == MusicRootCheck::AlreadyIncluded && there == a && r.index->addRoot(b + "/", &there) == MusicRootCheck::AlreadyIncluded && there == b,
              "one inside another, or added twice: says so");
        check(r.index->addRoot("smb://u:p@h/s") == MusicRootCheck::HasLogin, "an address with a login is refused");
        r.wait();
        check(r.index->rootCovering(a + "/in/x") == a && r.index->rootCovering(b) == b && r.index->rootCovering(a + "/in/.own/y") == a + "/in/.own" &&
                  r.index->rootCovering(a + "/.hid").empty() && r.index->rootCovering(a + "x").empty(), "which library folder reads a folder");
        check(r.lib()->size() == 4 && r.at(b + "/4.mp3") && r.index->snapshot()->roots.size() == 3, "folders inside or linked to each other: every file once", paths(*r.lib()));
        check(r.rescan() == 0 && r.lib()->size() == 4, "and their scans leave each other's files alone", paths(*r.lib()));
        const std::string text = slurp(rootsFile);
        check(text.find(a + "\n" + b + "\n") != std::string::npos && text.find("u:p") == std::string::npos, "the list is saved, no login in it", text);
        r.index->removeRoot(a + "/in/.own");
        r.wait();
        check(r.lib()->size() == 3 && !r.at(a + "/in/.own/3.mp3"), "a folder removed that only its own scan reached", paths(*r.lib()));
        r.index->addRoot(a + "/in/.own");
        r.index->removeRoot(a);
        r.wait();
        check(r.lib()->size() == 4 && r.at(b + "/to a/in/2.mp3"), "a folder removed: a link in another one leads to its files now", paths(*r.lib()));
        check(r.index->addRoot(a + "/in") == MusicRootCheck::Ok && r.index->addRoot(a) == MusicRootCheck::Ok, "one around another may be added");
        r.wait();
        check(r.lib()->size() == 4 && r.index->snapshot()->roots.size() == 4 && r.index->snapshot()->roots[2].tracks == 0 && r.at(a + "/1.mp3"), "and reads it too", paths(*r.lib()));
        r.index->removeRoot(a);
        r.wait();
        // (Its top file is still met, through the link in b; "in" is a library folder of its own.)
        check(r.lib()->size() == 4 && !r.at(a + "/1.mp3") && r.at(b + "/to a/1.mp3") && r.at(a + "/in/2.mp3") && r.at(a + "/in/.own/3.mp3") &&
                  fs::exists(a + "/1.mp3"), "a folder removed; the ones inside it stay; no file is touched", paths(*r.lib()));
    }
    {
        Run r(a, fake);
        check(r.index->snapshot()->roots.size() == 3 && r.lib()->size() == 4, "the list after a restart");
        r.index->notePlayed(b + "/4.mp3", "Four", "x");
        r.index->notePlayed("smb://zq/s/far.mp3", "Far", "Away");
        r.index->notePlayed("/elsewhere/zq song.mp3");
        r.index->notePlayed(b + "/4.mp3", "Four", "x");
        for (const std::string& bad : {VaultManager::instance().vaultDir() + "/Zqplayed.mp3", std::string("/x/Zqplayed.mp3.pvrv"), std::string("https://h/Zqplayed.mp3?token=1"),
                                       std::string("smb://u:pw@h/s/Zqplayed.mp3"), std::string()}) {
            r.index->notePlayed(bad, "Zqplayed");
        }
        r.wait();
        const auto s = r.index->snapshot();
        check(s->played.size() == 3 && s->played[0].path == b + "/4.mp3" && s->played[0].track == s->library->find(b + "/4.mp3") && s->played[0].track >= 0 &&
                  s->played[1].title == "zq song" && s->played[1].track == -1 && s->played[2].title == "Far" && s->played[0].playedAt > 0,
              "history: latest first, once each, found in the library or not");
        check(slurp(historyFile).find("Zqplayed") == std::string::npos, "no private file, web address or login in the history");
        const auto lib = s->library;
        r.index->notePlayed(a + "/in/2.mp3");
        r.wait();
        check(r.lib() == lib && r.index->revision() > s->revision, "a played track does not rebuild the library");
        // Started from an album or a playlist.
        {
            MusicSource al, list;
            al.kind = MusicSource::Kind::Album;
            al.album = lib->albums()[lib->albumOf(static_cast<uint32_t>(lib->find(a + "/in/2.mp3")))].id;
            list.kind = MusicSource::Kind::Playlist;
            list.playlist = a + "/lists/Evening.m3u8";
            r.index->notePlayed(a + "/in/2.mp3", "2", "x", al);
            r.index->notePlayed(b + "/4.mp3", "Four", "x", list);
            r.index->notePlayed(a + "/in/2.mp3", "2", "x", list);
            r.wait();
            auto now = r.index->snapshot();
            check(now->playedLists.size() == 2 && now->playedLists[0].source.title == "Evening" && now->playedLists[0].album == -1 &&
                      now->playedLists[1].source.kind == MusicSource::Kind::Album && now->playedLists[1].source.title == "in" && now->playedLists[1].artist == "x" &&
                      now->playedLists[1].album >= 0 && now->played[0].source.playlist == list.playlist, "albums and playlists that were started, latest first, once each");
            // Its file gets another name.
            const std::string night = a + "/lists/Night.m3u8";
            r.index->renamePlaylist(list.playlist, night);
            r.wait();
            now = r.index->snapshot();
            check(now->playedLists.size() == 2 && now->playedLists[0].source.playlist == night && now->playedLists[0].source.title == "Night" &&
                      now->played[0].source.playlist == night && now->played[0].source.title == "Night" && slurp(historyFile).find("Evening") == std::string::npos,
                  "a renamed playlist keeps its place in the history", now->playedLists[0].source.playlist);
            r.index->notePlayed(b + "/4.mp3", "Four", "x", list);
            r.index->renamePlaylist(list.playlist, night);
            r.index->renamePlaylist("/lists/never played.m3u", "/lists/x.m3u");
            r.wait();
            now = r.index->snapshot();
            check(now->playedLists.size() == 2 && now->playedLists[0].source.playlist == night && now->playedLists[1].source.kind == MusicSource::Kind::Album,
                  "one entry each, also when both names were in it");
            for (int i = 0; i < 80; ++i) {
                MusicSource more = list;
                more.playlist = "/lists/" + std::to_string(i) + ".m3u";
                r.index->notePlayed(b + "/4.mp3", "Four", "x", more);
            }
            r.wait();
            check(r.index->snapshot()->playedLists.size() == MusicIndex::kMaxPlayedLists, "their number is bounded");
            r.index->forget({"/lists"});
            r.index->notePlayed(b + "/4.mp3", "Four", "x", list);
            r.index->notePlayed(a + "/in/2.mp3", "2", "x", al);
            r.wait();
            now = r.index->snapshot();
            check(now->playedLists.size() == 2 && slurp(historyFile).find("/lists/7") == std::string::npos, "deleted playlists leave it");
        }
        for (int i = 0; i < 150; ++i) r.index->notePlayed("/many/" + std::to_string(i) + ".mp3");
        r.wait();
        check(r.index->snapshot()->played.size() == MusicIndex::kMaxPlayed && r.index->snapshot()->played[0].title == "149", "the history is bounded");
    }
    {
        Run r(a, fake);
        check(r.index->snapshot()->played.size() == MusicIndex::kMaxPlayed && r.index->snapshot()->played[0].title == "149" &&
                  r.index->snapshot()->playedLists.size() == 2 && r.index->snapshot()->playedLists[0].album >= 0, "the history after a restart");
        r.index->forget({"/many", b});
        r.wait();
        check(r.index->snapshot()->played.empty() && r.index->snapshot()->roots.size() == 2 && slurp(historyFile).find("many") == std::string::npos,
              "forget(): history and library folders too");
        check(r.index->snapshot()->playedLists.size() == 2, "the lists stay as long as something of them does");
        fs::rename(a + "/in/2.mp3", a + "/2.away");
        r.index->forget({a + "/in/2.mp3"});
        r.wait();
        check(r.index->snapshot()->playedLists.size() == 1 && slurp(historyFile).find("\t1\t") == std::string::npos, "an album without its last track does not", slurp(historyFile));
        fs::rename(a + "/2.away", a + "/in/2.mp3");
        r.rescan();
        r.index->notePlayed("/x/1.mp3");
        r.index->clearHistory();
        r.wait();
        check(r.index->snapshot()->played.empty() && r.index->snapshot()->playedLists.empty(), "clearHistory()");
        // A folder becomes private while its files are indexed.
        log::add_private_root(a + "/in/.own");
        r.index->purgePrivate();
        r.wait();
        check(r.lib()->size() == 1 && r.index->snapshot()->roots.size() == 1 && slurp(rootsFile).find(".own") == std::string::npos &&
                  slurp(g_home + "/.cache/pixelvr/music_index.tsv").find(".own") == std::string::npos, "a folder that became private leaves index and files", paths(*r.lib()));
    }
}

// ---- 10 000 tracks ------------------------------------------------------------------------------------------

static void testBig() {
    std::printf("== 10 000 tracks\n");
    resetConfig();
    constexpr int kArtists = 100, kAlbums = 10, kTracks = 10;
    const std::string root = fs::absolute(g_dir + "/big").string();
    for (int a = 0; a < kArtists; ++a) {
        for (int b = 0; b < kAlbums; ++b) {
            const std::string dir = root + "/Artist " + std::to_string(a) + "/Album " + std::to_string(b);
            fs::create_directories(dir);
            for (int t = 1; t <= kTracks; ++t) ::close(::open((dir + "/" + std::to_string(t) + " song.mp3").c_str(), O_CREAT | O_WRONLY, 0644));
        }
    }
    auto fake = [](MusicIndex::Options& o) {
        o.readTags = [](const std::string& p, AudioTags& t, const std::function<bool()>&) {
            const fs::path f(p);
            t.track = std::atoi(f.filename().c_str());
            t.artist = "Künstler " + f.parent_path().parent_path().filename().string();
            t.album = f.parent_path().filename().string() + " of " + t.artist;
            t.title = "Song number " + std::to_string(t.track) + " with a longer title, " + t.album.substr(0, 8);
            t.year = 1990 + t.track;
            t.duration = 200;
            return MusicRead::Ok;
        };
    };
    const std::string cacheFile = g_home + "/.cache/pixelvr/music_index.tsv";
    const auto mem0 = ::mallinfo2().uordblks;
    {
        auto t0 = Clock::now();
        Run r(root, fake);
        std::printf("INFO  first scan (tags faked): %.0f ms\n", ms(t0));
        const auto lib = r.lib();
        check(lib->size() == 10000 && lib->albums().size() == 1000 && lib->artists().size() == 100, "10 000 tracks, 1000 albums, 100 artists",
              std::to_string(lib->size()) + " " + std::to_string(lib->albums().size()) + " " + std::to_string(lib->artists().size()));
        const double mib = static_cast<double>(::mallinfo2().uordblks - mem0) / 1048576.0;
        std::printf("INFO  heap in use: %.1f MiB, cache file %.1f MiB\n", mib, static_cast<double>(fs::file_size(cacheFile)) / 1048576.0);
        check(mib < 60.0, "memory stays in bounds", std::to_string(mib));
        t0 = Clock::now();
        check(r.rescan() == 0, "rescan opens nothing");
        std::printf("INFO  rescan without changes: %.0f ms\n", ms(t0));

        std::vector<MusicLibrary::Item> items;
        for (uint32_t i = 0; i < lib->size(); ++i) items.push_back({std::make_shared<MusicTrack>(lib->track(i)), 0});
        t0 = Clock::now();
        const auto built = MusicLibrary::build(items, {});
        const double build = ms(t0);
        std::printf("INFO  library tables built: %.0f ms (on the worker)\n", build);
        check(built->size() == 10000 && (!kTimed || build < 2000), "build time");

        double worst = 0;
        for (const char* q : {"kunstler", "song number 7", "artist 42 album 3", "e", "nothing like this"}) {
            t0 = Clock::now();
            const auto found = built->search(q);
            const double took = ms(t0);
            worst = std::max(worst, took);
            std::printf("INFO  search \"%s\": %zu tracks, %zu albums, %zu artists, %.2f ms\n", q, found.tracks.size(), found.albums.size(), found.artists.size(), took);
        }
        std::size_t want = 0;
        for (uint32_t i = 0; i < built->size(); ++i) {
            const MusicTrack& t = built->track(i);
            want += musicFold(t.title + t.artist + t.album).find('7') != std::string::npos;  // (all have the words)
        }
        check(built->search("song number 7").tracks.size() == want, "search results", std::to_string(want));
        check(!kTimed || worst < 50, "search time", std::to_string(worst));

        t0 = Clock::now();
        for (int i = 0; i < 100000; ++i) if (r.index->snapshot()->library->size() == 0) std::abort();
        std::printf("INFO  snapshot(): %.3f us each\n", ms(t0) / 100.0);
        check(!kTimed || ms(t0) / 100.0 < 50, "taking a snapshot is cheap");

        // The frame thread's calls while the worker scans and rebuilds.
        double call = 0;
        for (int i = 0; i < 300; ++i) {
            if (i % 20 == 0) spit(root + "/Artist 1/Album 1/new" + std::to_string(i) + ".mp3", "x");
            t0 = Clock::now();
            if (i % 20 == 0) r.index->rescan();
            if (i % 10 == 0) r.index->notePlayed(root + "/Artist 0/Album 0/1 song.mp3", "x", "y");
            const auto s = r.index->snapshot();
            (void)r.index->progress();
            call = std::max(call, ms(t0));
            std::this_thread::sleep_for(1ms);
        }
        std::printf("INFO  slowest frame-thread call during scans: %.3f ms\n", call);
        r.wait();
        check(r.lib()->size() == 10015, "all of it arrived", std::to_string(r.lib()->size()));
    }
    auto t0 = Clock::now();
    MusicIndex::Options o;
    o.defaultRoots = {root};
    fake(o);
    MusicIndex index(std::move(o));
    index.start();
    until([&] { return index.snapshot()->loaded; });
    std::printf("INFO  start to first snapshot from the cache: %.0f ms\n", ms(t0));
    check(index.snapshot()->library->size() == 10015, "the last session's library is there at once");
    index.waitIdleForTest(30s);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: music_index_test <scratch dir> [text|albums|files|shares|trouble|links|mounts|safety|roots|big ...]\n");
        return 2;
    }
    std::error_code ec;
    fs::remove_all(argv[1], ec);
    fs::create_directories(argv[1], ec);
    g_dir = fs::canonical(argv[1]).string();
    g_home = g_dir + "/home";
    fs::create_directories(g_home, ec);
    setenv("HOME", g_home.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (g_home + "/.config").c_str(), 1);
    setenv("XDG_CACHE_HOME", (g_home + "/.cache").c_str(), 1);
    setenv("XDG_DATA_HOME", (g_home + "/.local/share").c_str(), 1);

    // Everything logged goes to a file: checked at the end for names, also with Detailed Logs on.
    const std::string logFile = g_dir + "/log.txt";
    const int logFd = ::open(logFile.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_APPEND, 0600);
    ::dup2(logFd, 2);
    log::set_detailed(true);

    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const std::pair<const char*, void (*)()> groups[] = {{"text", testText}, {"albums", testAlbums}, {"files", testFiles},
                                                         {"shares", testShares}, {"trouble", testShareTrouble}, {"links", testLinks},
                                                         {"mounts", testMounts}, {"safety", testSafety}, {"roots", testRoots}, {"big", testBig}};
    int ran = 0;
    for (const auto& [name, test] : groups) {
        const bool wanted = argc == 2 || std::any_of(argv + 2, argv + argc, [n = std::string(name)](const char* a) { return n == a; });
        if (!wanted) continue;
        ++ran;
        test();
    }
    const std::string text = slurp(logFile);
    if (argc == 2 || std::any_of(argv + 2, argv + argc, [](const char* a) { return std::string(a) != "text" && std::string(a) != "albums" && std::string(a) != "mounts"; })) {
        check(text.find("Music index: scan ended") != std::string::npos, "the log has the counts");
    }
    bool clean = true;
    for (const char* name : {"Zq", "zq", "secret", ".mp3", ".flac", "://", "Artist", "/home", "Künstler"}) clean = clean && text.find(name) == std::string::npos;
    check(clean, "no file name, tag, folder or address in the log, Detailed Logs on", text.substr(0, 600));
    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return ran == 0 ? 2 : failures == 0 ? 0 : 1;
}
