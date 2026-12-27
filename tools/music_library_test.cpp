// The hub's Music tab without a headset (docs/MUSIC_PLAYER.md stage 7): app/music_library_view's pages, focus
// and layout, the rail, the album covers, and the App's wiring to the real index with made-up songs.
// The library is parked (app/music_library_switch.hpp): it is turned on here, and the last part checks the
// player without it. Never touches the real settings, caches or ~/Music: HOME and XDG_* point into the
// scratch directory.
//
//   music_library_test <scratch directory>

#include "app/app.hpp"
#include "app/music_library_view.hpp"
#include "app/music_playlists.hpp"
#include "app/music_row_covers.hpp"
#include "gfx/hub_rail.hpp"
#include "media/scrub_preview.hpp"
#include "ui/settings_menu.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace pixelvr;
using namespace pixelvr::musiclib;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

static int checks = 0, failures = 0, skips = 0;
static bool check(bool ok, const std::string& what, const std::string& got = {}) {
    ++checks;
    std::printf("%s  %s%s\n", ok ? "PASS" : "FAIL", what.c_str(), ok || got.empty() ? "" : ("  [" + got + "]").c_str());
    if (!ok) ++failures;
    return ok;
}
static bool until(const std::function<bool()>& done, std::chrono::milliseconds limit = 10s) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!done()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(4ms);
    }
    return true;
}

// ---- a made-up library -------------------------------------------------------------------------------

static MusicLibrary::Item song(const std::string& path, const std::string& title, const std::string& artist,
                               const std::string& album, const std::string& albumArtist, int track, int disc = 0,
                               int year = 0, int64_t added = 0, uint32_t root = 0) {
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
    t->duration = 200.0;
    return {t, root, 1};
}
static std::shared_ptr<const MusicSnapshot> snapshot(std::vector<MusicLibrary::Item> items, bool shareAway = true) {
    auto s = std::make_shared<MusicSnapshot>();
    s->loaded = true;
    s->library = MusicLibrary::build(std::move(items), {{"/m/a0", {"cover.jpg", 7}}});
    s->roots = {{"/m", MusicRootState::Ready, 0}, {"smb://nas/m", shareAway ? MusicRootState::Unavailable : MusicRootState::Ready, 0}};
    for (const MusicAlbum& a : s->library->albums()) {
        const bool away = shareAway && a.roots == std::vector<uint32_t>{1};
        s->albumStates.push_back({away ? MusicAvailability::None : MusicAvailability::All, away ? 1 : -1});
    }
    return s;
}
// 23 numbered albums of 12 songs by 4 artists, one on two discs, one compilation, one on a share that is away.
static std::vector<MusicLibrary::Item> bigLibrary() {
    std::vector<MusicLibrary::Item> v;
    for (int a = 0; a < 23; ++a) {
        const std::string artist = "Artist " + std::to_string(a % 4), n = std::to_string(a);
        for (int t = 1; t <= 12; ++t) {
            v.push_back(song("/m/a" + n + "/" + std::to_string(t) + ".mp3", "Song " + std::to_string(t), artist, "Album " + n, artist, t, 0,
                             1990 + a, 1000 + a));
        }
    }
    for (int t = 1; t <= 6; ++t) {
        v.push_back(song("/m/discs/CD " + std::to_string(1 + t / 4) + "/" + std::to_string(t) + ".mp3", "D" + std::to_string(t), "Duo", "Discs",
                         "Duo", t, 1 + t / 4));
    }
    for (int t = 1; t <= 4; ++t) {
        v.push_back(song("/m/hits/" + std::to_string(t) + ".mp3", "Hit " + std::to_string(t), t == 4 ? "Only Here" : "Artist " + std::to_string(t % 4),
                         "Hits", "Various Artists", t));
    }
    for (int t = 1; t <= 3; ++t) v.push_back(song("smb://nas/m/far/" + std::to_string(t) + ".mp3", "Far " + std::to_string(t), "Away", "Far", "Away", t, 0, 0, 5000, 1));
    v.push_back(song("/m/loose/x.mp3", "x", "", "", "", 0));
    return v;
}
static uint64_t albumId(const MusicSnapshot& s, const std::string& title) {
    for (const MusicAlbum& a : s.library->albums()) if (a.title == title) return a.id;
    return 0;
}
static uint64_t artistId(const MusicSnapshot& s, const std::string& name) {
    for (const MusicArtist& a : s.library->artists()) if (a.name == name) return a.id;
    return 0;
}
// Playlists: two of the library's songs (one with 30, with a missing song and one the library does not know), a
// linked one, one whose file is gone, one on a share that is away, an empty one and one only the history knows.
static std::shared_ptr<const PlaylistTable> playlists() {
    auto t = std::make_shared<PlaylistTable>();
    t->loaded = true;
    const auto add = [&](const std::string& path, int songs, int64_t modified) -> PlaylistInfo& {
        PlaylistInfo p;
        p.path = path;
        p.id = playlistId(path);
        p.name = fs::path(path).stem().string();
        p.modified = modified;
        for (int i = 0; i < songs; ++i) {
            p.songs.push_back({"/m/a" + std::to_string(i % 23) + "/" + std::to_string(1 + i / 23) + ".mp3", "entry " + std::to_string(i), 100.0, false});
        }
        t->lists.push_back(p);
        return t->lists.back();
    };
    PlaylistInfo& big = add("/p/Evening Walk.m3u8", 30, 50);
    big.songs[3] = {"/m/gone.mp3", "Not there", 60.0, true};
    big.songs[4] = {"/elsewhere/new.mp3", "Unknown song", 0.0, false};
    add("/p/A short one.m3u8", 3, 90);
    add("/q/Linked with quite a long name.m3u", 12, 10).linked = true;
    PlaylistInfo& gone = add("/q/Gone.m3u", 0, 0);
    gone.linked = true;
    gone.available = false;
    PlaylistInfo& away = add("smb://nas/lists/Far away.m3u8", 4, 0);
    away.linked = true;
    away.available = false;
    add("/p/Nothing in it.m3u8", 0, 20);
    add("/p/Zz.m3u8", 2, 5);
    add("/elsewhere/Only played.m3u8", 6, 1).listed = false;
    return t;
}
static std::shared_ptr<const MusicSnapshot> withHistory(const std::shared_ptr<const MusicSnapshot>& from) {
    auto s = std::make_shared<MusicSnapshot>(*from);
    const auto album = [&](const std::string& title) {
        for (std::size_t i = 0; i < s->library->albums().size(); ++i) {
            if (s->library->albums()[i].title == title) s->playedLists.push_back({{MusicSource::Kind::Album, s->library->albums()[i].id, "", title}, "", 0, static_cast<int>(i)});
        }
    };
    const auto list = [&](const std::string& path) { s->playedLists.push_back({{MusicSource::Kind::Playlist, 0, path, ""}, "", 0, -1}); };
    album("Album 3");
    list("/p/Evening Walk.m3u8");
    list("/elsewhere/Only played.m3u8");
    list("/nowhere/never read.m3u8");
    album("Far");
    s->playedLists.push_back({{MusicSource::Kind::Album, 12345, "", "Not in the library"}, "", 0, -1});
    album("Album 9");
    album("Album 10");
    album("Album 11");
    return s;
}
static std::shared_ptr<const std::vector<MusicRootProgress>> rootsNow(const std::shared_ptr<const MusicSnapshot>& s, bool scanning = false) {
    auto v = std::make_shared<std::vector<MusicRootProgress>>();
    for (const MusicRoot& r : s->roots) {
        MusicRootProgress p;
        p.path = r.path;
        p.lastChecked = 1700000000;
        v->push_back(p);
    }
    if (scanning) {
        v->front().scanning = v->front().firstScan = true;
        v->front().toRead = 1250;
        v->front().read = 420;
    }
    return v;
}
static const auto kNoRoots = std::make_shared<const std::vector<MusicRootProgress>>();
static std::string join(const std::vector<std::string>& v) {
    std::string out;
    for (const std::string& s : v) out += (out.empty() ? "" : "|") + s;
    return out;
}
static std::string titles(const Frame& f, Element::Kind kind) {
    std::vector<std::string> v;
    for (const Element& e : f.elements) if (e.kind == kind) v.push_back(e.title);
    return join(v);
}

static std::string joinForTest(const std::string& a, const std::string& b) { return a + " \xC2\xB7 " + b; }

// ---- layout and targets --------------------------------------------------------------------------------

static bool overlap(const Rect& a, const Rect& b) {
    constexpr float e = 0.0004f;
    return a.left() < b.right() - e && b.left() < a.right() - e && a.bottom() < b.top() - e && b.bottom() < a.top() - e;
}

// Every page: nothing overlaps or leaves the panel, every target is at least kMinTarget and hit where it is drawn.
static void layoutOf(const Frame& f, const std::string& name, bool panel = false) {
    int outside = 0, overlaps = 0, small = 0, missed = 0, stolen = 0;
    std::string worst;
    std::set<int> hits;
    std::set<int> slots;
    bool unique = true, slotsOk = true;
    for (std::size_t i = 0; i < f.elements.size(); ++i) {
        const Element& e = f.elements[i];
        const bool header = std::fabs(e.r.cy - kHeaderY) < 0.001f;
        // (The panel: below its header's divider, above its edge.)
        const float top = panel ? 0.345f : header ? kHeaderY + 0.030f : kTop, right = panel ? 0.3105f : 0.8585f;
        const float left = panel ? -0.3105f : -0.4605f, bottom = panel ? -0.450f : kBottom;
        if (e.r.left() < left || e.r.right() > right || e.r.top() > top + 0.0006f || e.r.bottom() < bottom - 0.0006f || e.r.hw <= 0.0f ||
            e.r.hh <= 0.0f) {
            ++outside;
            worst += " out:" + e.title;
        }
        for (std::size_t k = i + 1; k < f.elements.size(); ++k) {
            const auto onRow = [](const Element& row, const Element& b) {  // (a folder's buttons lie on its row)
                return row.kind == Element::Kind::FolderRow && b.kind == Element::Kind::Button && row.r.contains(b.r.left(), b.r.top()) &&
                       row.r.contains(b.r.right(), b.r.bottom());
            };
            if (onRow(e, f.elements[k])) continue;
            if (overlap(e.r, f.elements[k].r)) {
                ++overlaps;
                worst += " over:" + e.title + "/" + f.elements[k].title;
            }
        }
        if (e.coverSlot >= 0) slotsOk = slotsOk && e.coverSlot < kCoverSlots && slots.insert(e.coverSlot).second;
        auto target = [&](int hit, const Rect& r) {
            unique = unique && hits.insert(hit).second;
            // How far the laser finds it from its middle, to each side.
            auto reach = [&](float dx, float dy) {
                float d = 0.0f;
                while (d < 1.5f && f.hitAt(r.cx + dx * d, r.cy + dy * d) == hit) d += 0.0005f;
                return d;
            };
            if (f.hitAt(r.cx, r.cy) != hit) {
                ++missed;
                worst += " missed:" + e.title;
                return;
            }
            if (reach(1, 0) + reach(-1, 0) < kMinTarget - 0.001f || reach(0, 1) + reach(0, -1) < kMinTarget - 0.001f) {
                ++small;
                worst += " small:" + e.title;
            }
            for (const float x : {-0.96f, 0.96f}) {
                for (const float y : {-0.96f, 0.96f}) {
                    const int got = f.hitAt(r.cx + x * r.hw, r.cy + y * r.hh);
                    if (got != hit && got != e.actionHit) ++stolen;
                }
            }
        };
        if (e.hit >= 0) target(e.hit, e.r);
        if (e.actionHit >= 0) {
            target(e.actionHit, e.action);
            if (!e.r.contains(e.action.left(), e.action.top(), 0.0005f) || !e.r.contains(e.action.right(), e.action.bottom(), 0.0005f)) ++outside;
        }
    }
    check(outside == 0 && overlaps == 0, name + ": everything on the panel, nothing overlaps", worst);
    check(small == 0 && missed == 0 && stolen == 0 && unique, name + ": targets of 5.3 cm, hit where they are drawn", worst);
    check(slotsOk, name + ": no picture slot used twice");
}

static void testLayout() {
    std::printf("== pages: layout and targets\n");
    const auto s = withHistory(snapshot(bigLibrary()));
    const auto none = snapshot({});
    const auto lists = playlists();
    const auto list = [&](const char* path) { return playlistId(path); };
    const std::pair<const char*, std::function<void(View&)>> pages[] = {
        {"albums", [](View&) {}},
        {"albums, scrolled", [](View& v) { v.scrollTo(1.0f, 1.0f); }},
        {"artists", [](View& v) { v.openSection(Section::Artists); }},
        {"album", [&](View& v) { v.openAlbum(albumId(*s, "Album 3")); }},
        {"album with discs", [&](View& v) { v.openAlbum(albumId(*s, "Discs")); }},
        {"album without an artist page", [&](View& v) { v.openAlbum(albumId(*s, "Hits")); }},
        {"album that is away", [&](View& v) { v.openAlbum(albumId(*s, "Far")); }},
        {"artist", [&](View& v) { v.openArtist(artistId(*s, "Artist 1")); }},
        {"artist, the end", [&](View& v) { v.openArtist(artistId(*s, "Artist 1")); v.scrollTo(1.0f, 1.0f); }},
        {"artist without albums", [&](View& v) { v.openArtist(artistId(*s, "Only Here")); }},
        {"playlists", [](View& v) { v.openSection(Section::Playlists); }},
        {"playlist", [&](View& v) { v.openPlaylist(list("/p/Evening Walk.m3u8")); }},
        {"playlist, the end", [&](View& v) { v.openPlaylist(list("/p/Evening Walk.m3u8")); v.scrollTo(1.0f, 1.0f); }},
        {"playlist that is gone", [&](View& v) { v.openPlaylist(list("/q/Gone.m3u")); }},
        {"playlist that is away", [&](View& v) { v.openPlaylist(list("smb://nas/lists/Far away.m3u8")); }},
        {"playlist without songs", [&](View& v) { v.openPlaylist(list("/p/Nothing in it.m3u8")); }},
        {"recent", [](View& v) { v.openSection(Section::Recent); }},
        {"recently played", [](View& v) { v.openSection(Section::Recent); v.openShowAll(0); }},
        {"folders", [](View& v) { v.openSection(Section::Folders); }},
        {"search", [](View& v) { v.search("al"); }},
        {"search, songs", [](View& v) { v.search("song 1"); v.scrollTo(0.5f, 1.0f); }},
        {"search, all found", [](View& v) { v.search("a"); v.openShowAll(0); v.openShowAll(5); }},
        {"search, nothing found", [](View& v) { v.search("no such thing"); }},
    };
    const std::pair<const char*, std::function<void(View&)>> small[] = {
        {"panel, albums", [](View&) {}},
        {"panel, albums, scrolled", [](View& v) { v.scrollTo(1.0f, 1.0f); }},
        {"panel, artists", [](View& v) { v.openSection(Section::Artists); }},
        {"panel, playlists", [](View& v) { v.openSection(Section::Playlists); }},
        {"panel, recent", [](View& v) { v.openSection(Section::Recent); }},
        {"panel, album", [&](View& v) { v.openAlbum(albumId(*s, "Album 3")); }},
        {"panel, album with discs", [&](View& v) { v.openAlbum(albumId(*s, "Discs")); }},
        {"panel, album that is away", [&](View& v) { v.openAlbum(albumId(*s, "Far")); }},
        {"panel, artist", [&](View& v) { v.openArtist(artistId(*s, "Artist 1")); }},
        {"panel, playlist", [&](View& v) { v.openPlaylist(list("/p/Evening Walk.m3u8")); }},
        {"panel, playlist without songs", [&](View& v) { v.openPlaylist(list("/p/Nothing in it.m3u8")); }},
        {"panel, playlist that is away", [&](View& v) { v.openPlaylist(list("smb://nas/lists/Far away.m3u8")); }},
    };
    for (const float ts : {0.85f, 1.0f, 1.2f, 1.4f, 1.45f, 1.75f}) {
        for (const bool music : {false, true}) {
            FrameInput in;
            in.textScale = ts;
            in.musicOpen = music;
            const std::string at = " at " + std::to_string(static_cast<int>(std::lround(ts * 100))) + " %" + (music ? ", music open" : "");
            for (const auto& [name, go] : pages) {
                View v;
                v.update(s, {}, rootsNow(s, true), lists);
                go(v);
                layoutOf(v.frame(in), name + at);
            }
            for (const auto& [name, go] : small) {
                if (!music) continue;  // (the panel is only there while music is open)
                View v(View::Panel);
                v.update(s, {}, rootsNow(s, true), lists);
                go(v);
                layoutOf(v.frame(in), name + at, true);
            }
            View v;
            v.update(none, {}, kNoRoots);
            layoutOf(v.frame(in), "no music" + at);
            for (const Section sec : {Section::Playlists, Section::Recent}) {
                v.openSection(sec);
                layoutOf(v.frame(in), std::string("no ") + sectionName(sec) + at);
            }
        }
    }
}

// ---- pages, focus, paths --------------------------------------------------------------------------------

static void testPages() {
    std::printf("== pages: opening, focus, back\n");
    const auto s = snapshot(bigLibrary());
    View v;
    FrameInput in;
    v.update(s, {}, kNoRoots);
    Frame f = v.frame(in);
    check(join(f.crumbs) == "Music|Albums" && f.total == 6 && f.perPage == 2 && f.readout == "1-10 of 27" && f.enterLabel == "Open" &&
              v.focusedItem() == 0,
          "albums: five in a row, two rows on view", join(f.crumbs) + " " + f.readout);
    check(titles(f, Element::Kind::Card).rfind("Album 0|Album 1|Album 2|Album 3|Album 4", 0) == 0, "by name, numbers by value", titles(f, Element::Kind::Card));
    check(v.moveFocus(-1, 0, 1, false) == Edge::Left && v.moveFocus(0, -1, 1, false) == Edge::Up, "the edges lead to the rail and the header row");
    for (int i = 0; i < 6; ++i) v.moveFocus(1, 0, 1, false);
    check(v.focusedItem() == 4, "right stops at the row's end");
    for (int i = 0; i < 9; ++i) v.moveFocus(0, 1, 1, false);
    f = v.frame(in);
    check(v.focusedItem() == 26 && f.readout == "16-27 of 27" ? true : v.focusedItem() == 26 && f.first + f.perPage == f.total,
          "down to the last row, which is short", std::to_string(v.focusedItem()) + " " + f.readout);
    v.scrollTo(0.0f, 1);
    f = v.frame(in);
    check(f.first == 0 && v.focusedItem() >= 0 && v.focusedItem() < 10 && f.find(kHitItem + v.focusedItem())->focused, "scrolling takes the focus along");

    v.setSort(AlbumSort::Newest);
    f = v.frame(in);
    check(titles(f, Element::Kind::Card).rfind("Far|Album 22|Album 21", 0) == 0 && v.focusedItem() == 0, "newest first", titles(f, Element::Kind::Card));
    check(f.find(kHitSearch) && f.find(kHitSortFirst + 2)->selected && !f.find(kHitSortFirst)->selected &&
              f.headerHits() == std::vector<int>({kHitSearch, 10, 11, 12}) && f.inHeader(11) && !f.inHeader(kHitItem),
          "the search field and the sort buttons are the header row");
    const Element* far = f.find(kHitItem);
    check(far->offline && far->dimmed && far->actionHit == kHitNone, "an album whose share is away: marked, no Play button");
    v.setSort(AlbumSort::Artist);
    check(titles(v.frame(in), Element::Kind::Card).rfind("Album 0|Album 4|Album 8|Album 12", 0) == 0, "by artist, then year", titles(v.frame(in), Element::Kind::Card));

    v.focusHit(kHitItem + 1);
    check(v.albumAt(v.focusedItem()) >= 0 && v.openAlbum(s->library->albums()[static_cast<std::size_t>(v.albumAt(1))].id), "an album opens");
    f = v.frame(in);
    check(join(f.crumbs) == "Music|Albums|Album 4" && f.divider && v.focusedItem() == 0 && f.enterLabel == "Play" && f.total == 12, "its page", join(f.crumbs));
    v.moveFocus(-1, 0, 1, false);
    check(v.page().button == kHitPlay && v.focusedItem() == -1 && v.moveFocus(-1, 0, 1, false) == Edge::Left, "left of the songs: Play, then the rail");
    v.moveFocus(0, 1, 1, false);
    check(v.page().button == kHitMore, "without music: Options below Play");
    v.moveFocus(0, -1, 1, true);
    v.moveFocus(0, -1, 1, true);
    check(v.page().button == kHitArtistLink && v.moveFocus(0, -1, 1, true) == Edge::Up, "the artist above, then the header row");
    v.moveFocus(1, 0, 1, true);
    check(v.focusedItem() == 0, "right goes back to the songs");
    v.focusHit(kHitAddQueue);
    v.frame(in);
    check(v.page().button == kHitMore, "Add to Queue goes when the music is closed: the focus moves on");
    check(v.linkArtist() >= 0 && v.openArtist(s->library->artists()[static_cast<std::size_t>(v.linkArtist())].id), "the artist link");
    f = v.frame(in);
    check(join(f.crumbs) == "Music|Albums|Album 4|Artist 0" && f.headerHits() == std::vector<int>({kHitSearch, kHitPlay, kHitShuffle, kHitMore}), "artist page", join(f.crumbs));
    v.openAlbum(albumId(*s, "Album 4"));
    check(v.frame(in).crumbs.size() == 3, "an album that is open already: back to it, the path does not grow");
    check(v.back() && !v.back() && v.focusedItem() == 1, "back to where the album was opened from");
    v.openAlbum(albumId(*s, "Hits"));
    f = v.frame(in);
    check(v.linkArtist() == -1 && !f.find(kHitArtistLink), "Various Artists have no page");
    check(f.crumbTarget(0) && f.crumbTarget(1) && !f.crumbTarget(2), "every part of the path but the last can be clicked");
    v.openCrumb(1);
    check(v.page().kind == Page::Kind::Albums, "the path leads back");
    check(v.frame(in).crumbTarget(0) && !v.frame(in).crumbTarget(1), "on a section's own page: Music");
    v.openCrumb(0);
    f = v.frame(in);
    check(v.section() == Section::Playlists && join(f.crumbs) == "Music|Playlists" && !f.crumbTarget(0) && !f.crumbTarget(1),
          "it opens the first section, where nothing pretends to be clickable", join(f.crumbs));
    v.openSection(Section::Albums);

    v.openAlbum(albumId(*s, "Discs"));
    check(titles(v.frame(in), Element::Kind::Heading) == "Disc 2", "a second disc has its heading", titles(v.frame(in), Element::Kind::Heading));
    for (int i = 0; i < 3; ++i) v.moveFocus(0, 1, 1, false);
    check(v.focusedItem() == 3, "the focus steps over it");
    v.openSection(Section::Artists);
    check(v.page().kind == Page::Kind::Artists && titles(v.frame(in), Element::Kind::ArtistRow).rfind("Artist 0|Artist 1", 0) == 0, "artists");
    v.openArtist(artistId(*s, "Artist 1"));
    v.scrollTo(1.0f, 1);
    check(titles(v.frame(in), Element::Kind::Heading) == "Also on" && titles(v.frame(in), Element::Kind::SongRow) == "Hit 1",
          "songs on other people's albums below", titles(v.frame(in), Element::Kind::SongRow));

    // New snapshots under an open page.
    v.openSection(Section::Albums);
    v.setSort(AlbumSort::Name);
    v.focusHit(kHitItem + 6);
    const uint64_t focused = s->library->albums()[static_cast<std::size_t>(v.albumAt(6))].id;
    v.openAlbum(albumId(*s, "Album 5"));
    auto items = bigLibrary();
    std::erase_if(items, [](const MusicLibrary::Item& i) { return i.track->album == "Album 5"; });
    items.push_back(song("/m/new/1.mp3", "n", "New", "Aaa New", "New", 1, 0, 0, 9000));
    const auto s2 = snapshot(items);
    v.update(s2, {}, kNoRoots);
    check(v.page().kind == Page::Kind::Albums, "an album that went away closes its page");
    check(titles(v.frame(in), Element::Kind::Card).find("Aaa New") == std::string::npos, "a new album does not push the others about");
    v.refresh();
    f = v.frame(in);
    check(titles(f, Element::Kind::Card).rfind("Aaa New", 0) == 0, "the next visit sorts it in", titles(f, Element::Kind::Card));
    v.focusHit(kHitItem + 7);
    const uint64_t before = s2->library->albums()[static_cast<std::size_t>(v.albumAt(7))].id;
    v.update(snapshot(bigLibrary()), {}, kNoRoots);
    v.refresh();
    check(v.snapshot()->library->albums()[static_cast<std::size_t>(v.albumAt(v.focusedItem()))].id == before && focused != 0, "and the focus stays on its album");
    v.openAlbum(albumId(*s, "Album 7"));
    v.focusHit(kHitItem + 5);
    items = bigLibrary();
    std::erase_if(items, [](const MusicLibrary::Item& i) { return i.track->path == "/m/a7/2.mp3" || i.track->album == "Album 1"; });
    v.update(snapshot(items), {}, kNoRoots);
    check(v.trackAt(v.focusedItem()) >= 0 && v.snapshot()->library->track(static_cast<uint32_t>(v.trackAt(v.focusedItem()))).path == "/m/a7/6.mp3",
          "a song deleted above the focused one: the focus stays on its song");
    v.back();
    check(v.snapshot()->library->albums()[static_cast<std::size_t>(v.albumAt(v.focusedItem()))].id == before, "also on the page below it");
}

static void testTexts() {
    std::printf("== texts\n");
    const auto none = snapshot({});
    View v;
    FrameInput in;
    MusicScanProgress scan;
    v.update(none, scan, kNoRoots);
    Frame f = v.frame(in);
    check(f.message == "No music yet" && f.find(kHitCheckAgain) && f.find(kHitAddFolder)->focused && f.enterLabel == "Add Folder", "no music: Add Folder, Check Again");
    check(v.moveFocus(0, -1, 1, false) == Edge::Up && v.moveFocus(-1, 0, 1, false) == Edge::Left, "its edges");
    v.moveFocus(1, 0, 1, false);
    check(v.frame(in).enterLabel == "Check Again" && v.page().button == kHitCheckAgain, "right: Check Again");
    v.moveFocus(-1, 0, 1, false);
    scan.scanning = true;
    MusicRootProgress r;
    r.path = "/home/x/Music";
    r.firstScan = r.scanning = true;
    std::vector<MusicRootProgress> roots{r};
    v.update(none, scan, std::make_shared<const std::vector<MusicRootProgress>>(roots));
    f = v.frame(in);
    check(f.message == "Reading your music" && f.elements.empty() && f.status == "Reading Music...", "the first scan", f.status);
    roots[0].toRead = 1250;
    roots[0].read = 420;
    check(scanText(scan, &roots) == "Reading Music: 420 of 1,250 songs", "its progress", scanText(scan, &roots));
    roots[0].waiting = true;
    check(scanText(scan, &roots) == "Reading Music: waiting while you play from it", "a share waits");
    roots[0].firstScan = false;
    check(scanText(scan, &roots).empty() && scanText({}, &roots).empty() && scanText(scan, nullptr).empty(), "later scans are quiet");
    check(countText(1, "song", "songs") == "1 song" && countText(1234567, "song", "songs") == "1,234,567 songs" && lengthText(185) == "3:05" &&
              lengthText(3730) == "1:02:10" && lengthText(0).empty() && lengthText(NAN).empty() && totalText(2820) == "47 min" &&
              totalText(7500) == "2 h 5 min" && totalText(7200) == "2 h" && totalText(5) == "1 min",
          "counts and lengths");
    MusicAlbum a;
    MusicTrack t;
    a.artist = "Glass Horizon";
    auto guest = [&](const char* artist) {
        t.artist = artist;
        return guestText(t, a);
    };
    check(guest("Glass Horizon").empty() && guest("GLASS horizon").empty() && guest("").empty(), "the album's own artist is not repeated");
    check(guest("Glass Horizon feat. Mira Vale") == "with Mira Vale" && guest("Glass Horizon (ft. Mira Vale)") == "with Mira Vale" &&
              guest("Glass Horizon & Oskar") == "with Oskar" && guest("Glass Horizons") == "Glass Horizons" && guest("Nova") == "Nova",
          "a guest is", guest("Glass Horizon (ft. Mira Vale)"));
}

static void testPlaying() {
    std::printf("== what plays, Options, Show in Files\n");
    const auto s = snapshot(bigLibrary());
    const MusicLibrary& lib = *s->library;
    const auto a3 = albumTracks(lib, lib.albumById(albumId(*s, "Album 3")));
    StartPlan p = planStart(*s, a3, 4);
    check(p.paths.size() == 12 && p.at == 4 && p.paths[4] == "/m/a3/5.mp3" && p.paths[11] == "/m/a3/12.mp3", "a song: its album from there on");
    p = planStart(*s, a3, -1);
    check(p.paths.size() == 12 && p.at == 0, "Play: from the first");
    const auto far = albumTracks(lib, lib.albumById(albumId(*s, "Far")));
    check(planStart(*s, far, -1).paths.empty() && planStart(*s, far, 1).paths.empty(), "nothing that is away");
    std::vector<uint32_t> mixed = far;
    mixed.insert(mixed.end(), a3.begin(), a3.end());
    check(planStart(*s, mixed, 4).at == 1 && planStart(*s, mixed, 4).paths.size() == 12 && planStart(*s, mixed, 0).paths.empty(),
          "it is left out, the clicked song keeps its place; a clicked song that is away plays nothing else");
    const auto priv = snapshot({song("/m/p/1.mp3", "1", "A", "P", "A", 1), song("/m/p/2.pvrv", "2", "A", "P", "A", 2)});
    check(planStart(*priv, albumTracks(*priv->library, 0), -1).paths == std::vector<std::string>{"/m/p/1.mp3"}, "never an encrypted file");
    const int artist1 = lib.artistById(artistId(*s, "Artist 1"));
    const auto all = artistTracks(lib, artist1);
    check(all.size() == 73 && lib.track(all.front()).album == "Album 21" && lib.track(all.back()).title == "Hit 1", "an artist: newest album first, guest songs last");
    const int hit4 = lib.find("/m/hits/4.mp3"), hits = lib.albumById(albumId(*s, "Hits"));
    check(artistOfAlbum(lib, hits) == -1 && artistOfTrack(lib, hit4) >= 0 && lib.artists()[static_cast<std::size_t>(artistOfTrack(lib, hit4))].name == "Only Here" &&
              artistOfTrack(lib, lib.find("/m/loose/x.mp3")) == -1 && artistOfTrack(lib, static_cast<int>(a3.front())) == artistOfAlbum(lib, lib.albumOf(a3.front())),
          "whose page Go to Artist opens");

    auto names = [](const OptionsInput& in) {
        std::vector<std::string> v;
        for (const Command c : optionsFor(in)) {
            v.push_back(commandName(c));
            if (commandFromName(commandName(c)) != c) return std::string("?");
        }
        return join(v);
    };
    OptionsInput o;
    check(names(o) == "Sort by Name|Sort by Artist|Sort by Newest|Check for New Music|Add Folder", "Options: nothing chosen", names(o));
    o.subject = Subject::Album;
    check(names(o) == "Open|Play|Shuffle|Add to Playlist|Go to Artist|Show in Files", "an album", names(o));
    o.musicOpen = o.onOwnPage = true;
    check(names(o) == "Play|Shuffle|Play Next|Add to Queue|Add to Playlist|Go to Artist|Show in Files", "an album's own page while music is open", names(o));
    o = {};
    o.subject = Subject::Song;
    o.page = Page::Kind::Artist;
    o.ownArtistPage = true;
    check(names(o) == "Play|Add to Playlist|Go to Album|Show in Files", "a song on its artist's page", names(o));
    o.playable = false;
    check(names(o) == "Go to Album|Show in Files", "a song that is away", names(o));

    o = {};
    o.page = Page::Kind::Playlists;
    check(names(o) == "Sort by Name|Sort by Newest|Check for New Music|Add Folder", "nothing chosen among the playlists", names(o));
    o.subject = Subject::Playlist;
    check(names(o) == "Open|Play|Shuffle|Rename|Delete", "a playlist", names(o));
    o.linked = o.musicOpen = o.onOwnPage = true;
    check(names(o) == "Play|Shuffle|Play Next|Add to Queue|Remove from Playlists", "a linked one's page while music is open", names(o));
    o.playable = false;
    check(names(o) == "Remove from Playlists", "a linked one that is gone", names(o));
    o = {};
    o.subject = Subject::Playlist;
    o.listed = false;
    check(names(o) == "Open|Play|Shuffle|Add to Playlists", "one from anywhere that was only played: no Rename, no Delete", names(o));
    o.listed = o.stream = true;
    o.playable = false;
    check(names(o) == "Play|Rename|Delete", "a stream", names(o));
    o = {};
    o.page = Page::Kind::Playlist;
    o.subject = Subject::PlaylistSong;
    check(names(o) == "Play|Add to Playlist|Go to Album|Go to Artist|Show in Files", "a playlist's song", names(o));
    o.hasAlbum = o.hasArtist = false;
    check(names(o) == "Play|Add to Playlist|Show in Files", "one that is not in the library", names(o));
    o.inFiles = false;
    check(names(o) == "Play|Add to Playlist", "a web address: not in Files", names(o));
    o.playable = false;
    check(names(o) == "Check for New Music", "never an empty menu", names(o));
    o.subject = Subject::Folder;
    check(names(o) == "Show in Files|Check for New Music|Remove from Library", "a library folder", names(o));

    auto place = [](const std::vector<std::string>& paths) {
        const FilesPlace f = filesPlace(paths);
        return f.folder + " > " + f.entry;
    };
    check(place({"/m/a/1.mp3"}) == "/m/a > /m/a/1.mp3" && place({"/m/a/1.mp3", "/m/a/2.mp3"}) == "/m/a > /m/a/1.mp3", "Show in Files: the song in its folder");
    check(place({"/m/a/CD 1/1.mp3", "/m/a/CD 2/1.mp3"}) == "/m/a > /m/a/CD 1" && place({"/m/ab/1.mp3", "/m/a/1.mp3"}) == "/m > /m/ab", "folders side by side: the one above",
          place({"/m/ab/1.mp3", "/m/a/1.mp3"}));
    check(place({"smb://nas/m/x/1.mp3"}) == "smb://nas/m/x > smb://nas/m/x/1.mp3" && filesPlace({"smb://nas/m/1.mp3", "/m/1.mp3"}).folder.empty() && filesPlace({}).folder.empty() &&
              filesPlace({"https://host/radio/show.mp3"}).folder.empty() && filesPlace({"http://host/x.mp3"}).folder.empty() && place({"sftp://h/m/1.mp3"}) == "sftp://h/m > sftp://h/m/1.mp3",
          "a share's address; nothing in common");
}

// ---- playlists, Recent, Folders ----------------------------------------------------------------------------

static void testPlaylists() {
    std::printf("== playlists\n");
    const auto s = snapshot(bigLibrary());
    auto lists = playlists();
    View v;
    FrameInput in;
    v.update(s, {}, kNoRoots, nullptr);
    v.openSection(Section::Playlists);
    check(v.frame(in).message == "Reading your playlists", "before they are read");
    v.update(s, {}, kNoRoots, lists);
    Frame f = v.frame(in);
    check(titles(f, Element::Kind::Card) == "A short one|Evening Walk|Far away|Gone|Linked with quite a long name|Nothing in it|Zz" && f.readout == "1-7 of 7",
          "by name; not the ones only the history knows", titles(f, Element::Kind::Card));
    check(f.headerHits() == std::vector<int>({kHitSearch, 10, 12}) && f.find(10)->selected, "sorted by name or newest");
    const Element* walk = f.find(kHitItem + 1);
    check(walk->line2 == "30 songs" && walk->line3.empty() && walk->parts.empty() && !walk->coverKey.empty(), "songs, no length while one is not known; one cover: that one",
          walk->line2);
    check(f.find(kHitItem)->line2 == joinForTest("3 songs", "10 min"), "songs and length", f.find(kHitItem)->line2);
    const Element* gone = f.find(kHitItem + 3);
    check(gone->tag == "Unavailable" && gone->line2 == "File not found" && gone->dimmed && gone->actionHit == kHitNone, "a file that is gone");
    check(f.find(kHitItem + 2)->line2 == "Not reachable" && f.find(kHitItem + 4)->tag == "Linked" && f.find(kHitItem + 5)->actionHit == kHitNone, "one on a share that is away; a linked one; an empty one");
    v.setPlaylistSort(AlbumSort::Newest);
    f = v.frame(in);
    check(titles(f, Element::Kind::Card).rfind("A short one|Evening Walk|Nothing in it|Linked", 0) == 0 && f.find(12)->selected && v.sort() == AlbumSort::Name,
          "newest first, Albums keep their own order", titles(f, Element::Kind::Card));

    v.focusHit(kHitItem + 1);
    check(v.playlistAt(1) && v.openPlaylist(v.playlistAt(1)->id), "a playlist opens");
    in.musicOpen = true;
    in.playing = "/m/a5/1.mp3";
    f = v.frame(in);
    check(join(f.crumbs) == "Music|Playlists|Evening Walk" && f.total == 30 && f.find(kHitItem)->title == "Song 1" && f.find(kHitItem)->line2 == "Artist 0" &&
              f.find(kHitItem)->number == "1" && f.find(kHitItem)->picture.hw > 0.0f, "its page: each song with artist and place for a cover", join(f.crumbs));
    check(f.find(kHitItem + 3)->dimmed && f.find(kHitItem + 3)->actionHit == kHitNone && f.find(kHitItem + 4)->title == "Unknown song" && !f.find(kHitItem + 4)->dimmed,
          "a missing song is grey, one the library does not know plays");
    check(f.find(kHitItem + 5)->playing && !f.find(kHitItem)->playing, "the song that plays");
    check(!f.find(kHitArtistLink) && f.find(kHitPlay) && f.find(kHitShuffle), "Play and Shuffle, no artist link");
    const PlaylistInfo& p = *v.pagePlaylist();
    StartPlan plan = planPlaylist(v, p, 5);
    check(plan.paths.size() == 29 && plan.at == 4 && plan.paths[4] == "/m/a5/1.mp3" && planPlaylist(v, p, 3).paths.empty(), "from a song; the missing one is left out");

    // Changes while it is open.
    v.focusHit(kHitItem + 7);
    auto changed = std::make_shared<PlaylistTable>(*lists);
    changed->lists[0].songs.erase(changed->lists[0].songs.begin() + 1);
    v.update(s, {}, kNoRoots, changed);
    check(v.focusedItem() == 6 && v.frame(in).total == 29, "a song taken out: the focus stays on its song", std::to_string(v.focusedItem()));
    auto renamed = std::make_shared<PlaylistTable>(*changed);
    renamed->lists[0].path = "/p/Night Walk.m3u8";
    renamed->lists[0].name = "Night Walk";
    renamed->lists[0].id = playlistId("/p/Night Walk.m3u8");
    v.playlistRenamed(playlistId("/p/Evening Walk.m3u8"), renamed->lists[0].id);
    v.update(s, {}, kNoRoots, renamed);
    check(join(v.frame(in).crumbs) == "Music|Playlists|Night Walk", "renamed: its page stays open", join(v.frame(in).crumbs));
    v.back();
    check(v.playlistAt(v.focusedItem()) && v.playlistAt(v.focusedItem())->name == "Night Walk", "and it keeps the focus below");
    v.openPlaylist(renamed->lists[0].id);
    auto deleted = std::make_shared<PlaylistTable>(*renamed);
    deleted->lists.erase(deleted->lists.begin());
    v.update(s, {}, kNoRoots, deleted);
    check(v.page().kind == Page::Kind::Playlists && v.frame(in).readout == "1-6 of 6", "deleted: its page closes");

    v.openPlaylist(playlistId("smb://nas/lists/Far away.m3u8"));
    in.placeName = [](const std::string&) { return std::string("Shelf Server"); };
    f = v.frame(in);
    bool said = false;
    for (const Element& e : f.elements) said = said || (e.warn && e.title == "Shelf Server is not reachable");
    check(said && f.find(kHitRetry) && !f.find(kHitPlay) && v.pageBlocked(), "one that is away: why, and Try Again");
    v.moveFocus(-1, 0, 1, true);
    check(v.page().button == kHitRetry, "left of its songs: Try Again");

    // A stream among the playlists.
    auto withStream = std::make_shared<PlaylistTable>(*lists);
    PlaylistInfo live;
    live.path = "/p/Live.m3u8";
    live.id = playlistId(live.path);
    live.name = "Live";
    live.hls = true;
    withStream->lists.push_back(live);
    for (const auto place : {View::Hub, View::Panel}) {
        View t(place);
        t.update(s, {}, kNoRoots, withStream);
        t.openSection(Section::Playlists);
        f = t.frame({});
        const Element* card = nullptr;
        for (const Element& e : f.elements) if (e.title == "Live") card = &e;
        check(card && card->line2 == "Stream" && !card->offline && card->tag.empty() && card->actionHit != kHitNone, "a stream: there, with Play", card ? card->line2 : "");
        if (!card) continue;
        t.focusHit(card->hit);
        check(place == View::Panel || t.frame({}).enterLabel == "Play", "A plays it");
        t.openPlaylist(live.id);
        f = t.frame({});
        check(f.find(kHitPlay) && !f.find(kHitPlay)->dimmed && f.find(kHitShuffle)->dimmed && !f.find(kHitRetry), "its page too");
    }

    // Deleted while the history still knows it: its page closes.
    {
        auto kept = std::make_shared<PlaylistTable>(*lists);
        PlaylistInfo& last = kept->lists.back();
        View t;
        t.update(s, {}, kNoRoots, kept);
        t.openSection(Section::Playlists);
        t.openPlaylist(last.id);
        t.playlistDeleted(last.id + 1);
        check(t.page().kind == Page::Kind::Playlist, "another playlist deleted: the page stays");
        t.playlistDeleted(last.id);
        last.listed = last.available = false;
        t.update(s, {}, kNoRoots, std::make_shared<PlaylistTable>(*kept));
        check(t.page().kind == Page::Kind::Playlists && join(t.frame({}).crumbs) == "Music|Playlists", "a deleted playlist's page closes");
    }

    // Four different covers.
    std::vector<MusicLibrary::Item> items;
    MusicLibrary::FolderCovers covers;
    auto four = std::make_shared<PlaylistTable>();
    four->loaded = true;
    PlaylistInfo q;
    q.path = "/p/four.m3u8";
    q.id = playlistId(q.path);
    q.name = "four";
    for (int i = 0; i < 6; ++i) {
        const std::string dir = "/m/c" + std::to_string(i / 2 * 2 + i % 2);
        items.push_back(song(dir + "/1.mp3", "x", "A", "C" + std::to_string(i), "A", 1));
        covers[dir] = {"cover.jpg", static_cast<uint64_t>(i + 1)};
        q.songs.push_back({dir + "/1.mp3", "x", 0.0, false});
    }
    four->lists.push_back(q);
    auto fs4 = std::make_shared<MusicSnapshot>();
    fs4->loaded = true;
    fs4->library = MusicLibrary::build(std::move(items), covers);
    View w;
    w.update(fs4, {}, kNoRoots, four);
    w.openSection(Section::Playlists);
    f = w.frame({});
    check(f.find(kHitItem)->parts.size() == 4 && f.find(kHitItem)->parts[0].cover == "/m/c0/cover.jpg" && f.find(kHitItem)->line2 == joinForTest("6 songs", "20 min"), "four covers make its picture");
    View none;
    none.update(s, {}, kNoRoots, std::make_shared<const PlaylistTable>(PlaylistTable{true, {}}));
    none.openSection(Section::Playlists);
    f = none.frame({});
    check(f.message == "No playlists yet" && !f.messageLine.empty() && f.headerHits() == std::vector<int>{kHitSearch}, "no playlists: how to make one");
    check(none.moveFocus(-1, 0, 1, false) == Edge::Left && none.moveFocus(0, -1, 1, false) == Edge::Up, "its edges");
}

static void testRecent() {
    std::printf("== Recent\n");
    const auto s = withHistory(snapshot(bigLibrary()));
    const auto lists = playlists();
    View v;
    FrameInput in;
    v.update(s, {}, kNoRoots, lists);
    v.openSection(Section::Recent);
    Frame f = v.frame(in);
    check(titles(f, Element::Kind::Heading) == "RECENTLY PLAYED|RECENTLY ADDED" && f.total == 4 && f.perPage == 4 && f.readout.empty(), "two rows, all on view",
          titles(f, Element::Kind::Heading) + std::to_string(f.perPage));
    check(titles(f, Element::Kind::Card) == "Album 3|Evening Walk|Only played|Far|Album 9|Far|Album 22|Album 21|Album 20|Album 19",
          "played: albums and playlists, without what is not there; added: the newest", titles(f, Element::Kind::Card));
    check(v.focusedItem() == 1 && f.find(kHitItem + 2)->line2 == joinForTest("Playlist", "30 songs") && f.find(kHitItem + 1)->line3.empty(), "starts on the first cover");
    check(titles(f, Element::Kind::Button) == "Show all|Show all", "both rows have more");
    v.moveFocus(0, 1, 1, false);
    check(v.focusedItem() == 7, "down: from cover to cover", std::to_string(v.focusedItem()));
    v.moveFocus(0, -1, 1, false);
    check(v.focusedItem() == 6 && v.frame(in).enterLabel == "Open", "up: Show all in between", std::to_string(v.focusedItem()));
    v.moveFocus(0, -1, 1, false);
    check(v.focusedItem() == 5, "then the row above it", std::to_string(v.focusedItem()));
    v.moveFocus(0, -1, 1, false);
    check(v.focusedItem() == 0 && v.moveFocus(0, -1, 1, false) == Edge::Up && v.moveFocus(-1, 0, 1, false) == Edge::Left, "and its Show all, the last thing up there");
    check(!v.openShowAll(1) && v.openShowAll(0), "it opens the whole list");
    f = v.frame(in);
    check(join(f.crumbs) == "Music|Recent|Recently played" && f.readout == "1-7 of 7", "with a page of its own", join(f.crumbs) + f.readout);
    v.back();
    check(v.focusedItem() == 0 && v.openShowAll(6) && v.frame(in).readout == "1-10 of 27", "recently added", v.frame(in).readout + " " + std::to_string(v.focusedItem()));
    v.back();
    const auto plain = snapshot(bigLibrary());
    v.update(plain, {}, kNoRoots, lists);
    check(titles(v.frame(in), Element::Kind::Heading) == "RECENTLY PLAYED|RECENTLY ADDED", "nothing moves while it is open");
    v.openSection(Section::Recent);
    f = v.frame(in);
    check(titles(f, Element::Kind::Heading) == "RECENTLY ADDED" && v.focusedItem() == 1, "nothing played yet: only what was added", titles(f, Element::Kind::Heading) + std::to_string(v.focusedItem()));
}

// The focus stays on view when the lines change under it: the panel's place in the hub, another Text Size.
static void testPlaces() {
    std::printf("== the focus stays on view\n");
    std::vector<MusicLibrary::Item> items;
    for (int i = 0; i < 200; ++i) {
        const std::string n = std::to_string(i);
        items.push_back(song("/m/" + n + "/1.mp3", "x", "One Artist", "Album " + n, "One Artist", 1));
    }
    const auto s = snapshot(items);
    auto lists = std::make_shared<PlaylistTable>();
    lists->loaded = true;
    for (int i = 0; i < 80; ++i) {
        PlaylistInfo p;
        p.path = "/p/List " + std::to_string(i) + ".m3u8";
        p.id = playlistId(p.path);
        p.name = "List " + std::to_string(i);
        lists->lists.push_back(p);
    }
    const FrameInput in;
    const auto onView = [&](View& v) {
        const Frame f = v.frame(in);
        const Element* e = f.find(kHitItem + v.focusedItem());
        return e != nullptr && e->focused;
    };
    const auto at = [](const View& v) { return "item " + std::to_string(v.focusedItem()) + ", line " + std::to_string(v.page().firstLine); };
    for (const int far : {3, 31, 190}) {
        View panel(View::Panel);
        panel.update(s, {}, kNoRoots, lists);
        panel.openSection(Section::Albums);
        panel.frame(in);
        panel.scrollLines(std::max(0, far - 1), 1.0f);
        panel.focusHit(kHitItem + far);
        View hub;
        hub.update(s, {}, kNoRoots, lists);
        hub.openAt(panel);
        check(hub.focusedItem() == far && onView(hub), "Full Library: the focused album is on view", at(hub));
        panel.openAlbum(s->library->albums()[static_cast<std::size_t>(panel.albumAt(far))].id);
        hub.openAt(panel);
        hub.frame(in);
        check(hub.back() && hub.focusedItem() == far && onView(hub), "also in the list below an open album", at(hub));
    }
    View panel(View::Panel);
    panel.update(s, {}, kNoRoots, lists);
    panel.openSection(Section::Playlists);
    panel.scrollLines(60, 1.0f);
    panel.focusHit(kHitItem + 61);
    View hub;
    hub.update(s, {}, kNoRoots, lists);
    hub.openAt(panel);
    check(hub.section() == Section::Playlists && hub.focusedItem() == 61 && onView(hub), "Playlists", at(hub));
    panel.openArtist(artistId(*s, "One Artist"));
    panel.scrollLines(120, 1.0f);
    panel.focusHit(kHitItem + 121);
    hub.openAt(panel);
    check(hub.page().kind == Page::Kind::Artist && hub.focusedItem() == 121 && onView(hub), "an artist's albums", at(hub));

    // Text Size raised in Settings.
    items.clear();
    for (int t = 1; t <= 30; ++t) items.push_back(song("/m/long/" + std::to_string(t) + ".mp3", "S" + std::to_string(t), "A", "Long", "A", t));
    const auto one = snapshot(items);
    for (const auto place : {View::Hub, View::Panel}) {
        View v(place);
        v.update(one, {}, kNoRoots, lists);
        v.openAlbum(albumId(*one, "Long"));
        FrameInput small, large;
        small.textScale = 0.85f;
        large.textScale = 1.6f;
        Frame f = v.frame(small);
        const int last = f.first + f.perPage - 1;
        v.focusHit(kHitItem + last);
        f = v.frame(large);
        check(f.perPage <= last && f.find(kHitItem + last), "larger text: fewer rows, the focused one is among them", std::to_string(f.perPage) + " rows from " + std::to_string(f.first));
        v.scrollTo(0.0f, large.textScale);
        check(v.frame(large).first == 0 && v.frame(large).first == 0, "and it scrolls as before");
    }
}

static void testFolders() {
    std::printf("== Folders, and albums that are away\n");
    auto snap = std::make_shared<MusicSnapshot>(*snapshot(bigLibrary()));
    snap->roots = {{"/home/x/Music", MusicRootState::Ready, 1250}, {"smb://nas/Albums", MusicRootState::Ready, 5118}, {"smb://attic/old/Old Recordings", MusicRootState::Unavailable, 112},
                   {"sftp://host/x/Tapes", MusicRootState::NeedsLogin, 1}, {"/run/media/card/Music", MusicRootState::Unavailable, 0}};
    auto roots = std::make_shared<std::vector<MusicRootProgress>>(*rootsNow(snap, true));
    const int64_t now = 1700000000 + 60;
    View v;
    FrameInput in;
    in.now = now;
    in.placeName = [](const std::string& p) { return p.rfind("smb://nas", 0) == 0 ? std::string("Shelf Server") : std::string(); };
    v.update(snap, {}, roots, playlists());
    v.openSection(Section::Folders);
    Frame f = v.frame(in);
    std::vector<const Element*> rows;
    for (const Element& e : f.elements) if (e.kind == Element::Kind::FolderRow) rows.push_back(&e);
    check(rows.size() == 5 && f.headerHits() == std::vector<int>({kHitSearch, kHitAddFolder}) && f.readout.empty(), "a row for each, Add Folder above");
    if (rows.size() != 5) return;
    check(rows[0]->title == "Music" && rows[0]->line2 == "This headset" && rows[0]->line3 == "1,250 songs" && rows[0]->status == "Reading: 420 of 1,250" &&
              std::fabs(rows[0]->progress - 0.336f) < 0.001f, "one that is being read", rows[0]->status);
    check(rows[1]->title == "Albums" && rows[1]->line2 == joinForTest("Shelf Server", "network share") && rows[1]->status.rfind("Checked today, ", 0) == 0 && !rows[1]->warn,
          "one that was read", rows[1]->line2 + " " + rows[1]->status);
    check(rows[2]->title == "Old Recordings" && rows[2]->line2 == joinForTest("attic", "network share") && rows[2]->status == "Not reachable" && rows[2]->warn, "one that is away",
          rows[2]->line2);
    check(rows[3]->status == "Sign-in needed" && rows[4]->status == "Not connected" && rows[4]->line2 == "Removable drive", "one that needs a sign-in; a drive that is not there");
    check(!f.find(kHitItemRetry + 1) && f.find(kHitItemRetry + 2)->title == "Try Again" && f.find(kHitItemRetry + 3)->title == "Sign In" && f.find(kHitItemRemove)->title == "Remove",
          "Remove on each, Try Again or Sign In where it helps");
    check(f.focusedName == joinForTest("5 folders", "290 songs") && f.enterLabel == "Open", "the bottom line", f.focusedName);
    check(checkedText(0, now) == "Not checked yet" && checkedText(now - 86400, now).rfind("Checked yesterday, ", 0) == 0 && checkedText(now - 20 * 86400, now).rfind("Checked 2", 0) == 0,
          "when it was read", checkedText(now - 20 * 86400, now));
    // Focus: the row, then its buttons.
    v.moveFocus(1, 0, 1, false);
    check(v.page().button == kHitItemRemove && v.focusedItem() == -1 && v.subjectItem() == 0, "right: its Remove");
    v.moveFocus(0, 1, 1, false);
    v.moveFocus(0, 1, 1, false);
    check(v.page().button == kHitItemRemove + 2 && v.frame(in).find(kHitItemRemove + 2)->focused, "down stays in the column");
    v.moveFocus(-1, 0, 1, false);
    check(v.page().button == kHitItemRetry + 2, "left: Try Again");
    v.moveFocus(-1, 0, 1, false);
    check(v.focusedItem() == 2 && v.moveFocus(-1, 0, 1, false) == Edge::Left, "then the row, then the rail");
    for (int i = 0; i < 9; ++i) v.moveFocus(0, 1, 1, false);
    check(v.focusedItem() == 4, "down to the last one");
    for (int i = 0; i < 4; ++i) v.moveFocus(0, -1, 1, false);
    check(v.focusedItem() == 0 && v.moveFocus(0, -1, 1, false) == Edge::Up, "up: Add Folder");
    v.focusHit(kHitItemRetry + 2);
    auto back = std::make_shared<MusicSnapshot>(*snap);
    back->roots[2].state = MusicRootState::Ready;
    v.update(back, {}, roots, playlists());
    v.frame(in);
    check(v.page().button == kHitNone && v.focusedItem() == 2, "it can be reached again: the button goes, the focus stays on the row");
    v.focusHit(kHitItemRemove + 2);
    back = std::make_shared<MusicSnapshot>(*back);
    back->roots.erase(back->roots.begin());
    v.update(back, {}, roots, playlists());
    check(v.page().button == kHitItemRemove + 1 && v.folderAt(v.subjectItem()) == 1, "a folder removed above: the focus goes along", std::to_string(v.page().button));

    // An album on a share that is away.
    auto away = std::make_shared<MusicSnapshot>(*snapshot(bigLibrary()));
    View a;
    a.update(away, {}, kNoRoots, playlists());
    a.openAlbum(albumId(*away, "Far"));
    auto said = [&] {
        std::string out;
        for (const Element& e : a.frame(in).elements) if (e.warn) out += e.title;
        return out;
    };
    f = a.frame(in);
    check(said() == "Shelf Server is not reachable" && f.find(kHitRetry)->title == "Try Again" && !f.find(kHitPlay) && f.find(kHitItem + 1)->dimmed && a.blockedRoot() == 1,
          "it still lists its songs, says why and offers Try Again", said());
    a.moveFocus(-1, 0, 1, false);
    a.moveFocus(0, 1, 1, false);
    check(a.page().button == kHitMore && a.moveFocus(0, -1, 1, false) == Edge::None && a.page().button == kHitRetry, "Try Again is where Play was");
    away = std::make_shared<MusicSnapshot>(*away);
    away->roots[1].state = MusicRootState::NeedsLogin;
    a.update(away, {}, kNoRoots, playlists());
    check(said() == "Shelf Server needs a sign-in" && a.frame(in).find(kHitRetry)->title == "Sign In", "or Sign In", said());
    a.update(snapshot(bigLibrary(), false), {}, kNoRoots, playlists());
    f = a.frame(in);
    check(f.find(kHitPlay) && !f.find(kHitRetry) && a.page().button == kHitPlay, "back again: Play, with the focus on it");
}

static void testSearch() {
    std::printf("== search and the letter bubble\n");
    auto items = bigLibrary();
    items.push_back(song("/m/z/1.mp3", "\xC3\x89toile du soir", "Zo\xC3\xAB", "Quiet", "Zo\xC3\xAB", 1));
    const auto s = snapshot(items);
    const auto lists = playlists();
    View v;
    FrameInput in;
    v.update(s, {}, kNoRoots, lists);
    v.focusHit(kHitItem + 7);
    v.search("  zoe ETOILE ");
    Frame f = v.frame(in);
    check(v.searching() && v.query() == "zoe ETOILE" && join(f.crumbs) == "Music|Search" && f.sectionPos == -1 && f.backLabel == "Back" &&
              titles(f, Element::Kind::FoundSong) == "\xC3\x89toile du soir",
          "every word, without accents or case", titles(f, Element::Kind::FoundSong));
    check(f.find(kHitSearch)->title == "zoe ETOILE" && f.find(kHitSearchClear) && v.trackAt(v.focusedItem()) >= 0 && f.enterLabel == "Play", "the field keeps it, its X is there; the focus is on the song");
    int at = -1;
    check(v.songsAround(v.focusedItem(), at).size() == 1 && at == 0, "a found song plays only itself");
    check(!v.back() ? false : v.page().kind == Page::Kind::Albums && v.focusedItem() == 7 && !v.searching() && v.query().empty(), "Back: the section, where it was");

    v.search("1");
    f = v.frame(in);
    const std::string cards = titles(f, Element::Kind::Card), rows = titles(f, Element::Kind::FoundSong);
    check(cards.find("Artist 1") != std::string::npos && cards.find("Album 1") != std::string::npos && !rows.empty(), "cards of each kind on top, songs below", cards + " / " + rows);
    check(!f.readout.empty() && f.readout.find("found") != std::string::npos, "how many were found", f.readout);
    int all = -1;
    for (const Element& e : f.elements) if (e.title == "Show all") all = itemOfHit(e.hit);
    check(all >= 0 && v.openShowAll(all) && v.page().kind == Page::Kind::SearchAll, "Show all: every card that was found");
    f = v.frame(in);
    check(f.total > 0 && titles(f, Element::Kind::Card).rfind("Artist 1", 0) == 0, "on a page of its own", titles(f, Element::Kind::Card));
    check(v.back() && v.page().kind == Page::Kind::Search, "back to the results");
    v.search("evening");
    check(titles(v.frame(in), Element::Kind::Card) == "Evening Walk", "playlists by name", titles(v.frame(in), Element::Kind::Card));
    v.search("only played");
    check(v.frame(in).message == "Nothing found for 'only played'", "not the ones only the history knows", v.frame(in).message);
    v.search("album 2");
    const std::string before = titles(v.frame(in), Element::Kind::Card);
    items.push_back(song("/m/new/1.mp3", "n", "Aaa", "Aaa Album 2", "Aaa", 1));
    v.update(snapshot(items), {}, kNoRoots, lists);
    check(titles(v.frame(in), Element::Kind::Card) == before, "found while the library grows: nothing on view moves", titles(v.frame(in), Element::Kind::Card));
    v.openAlbum(albumId(*s, "Album 2"));
    check(join(v.frame(in).crumbs) == "Music|Search|Album 2" && v.back() && v.searching(), "an album found opens, Back leads to the results", join(v.frame(in).crumbs));
    v.search("   ");
    check(!v.searching() && v.page().kind == Page::Kind::Albums, "a blank search ends it");
    v.search("album");
    v.openSection(Section::Artists);
    check(!v.searching() && v.page().kind == Page::Kind::Artists, "a section on the rail ends it");
    std::vector<MusicLibrary::Item> many;
    for (int i = 0; i < 400; ++i) many.push_back(song("/m/x/" + std::to_string(i) + ".mp3", "Same " + std::to_string(i), "A", "B", "A", i));
    View w;
    w.update(snapshot(many), {}, kNoRoots, lists);
    w.search("same");
    f = w.frame(in);
    check(f.readout.find("300+") != std::string::npos, "at most 300 of a kind", f.readout);

    // The letter.
    std::vector<MusicLibrary::Item> az;
    for (int i = 0; i < 26 * 5; ++i) {
        const std::string n = std::string(1, static_cast<char>('A' + i / 5)) + "lbum " + std::to_string(i);
        az.push_back(song("/m/" + n + "/1.mp3", "x", "Artist " + n, n, "Artist " + n, 1));
    }
    az.push_back(song("/m/99/1.mp3", "x", "99", "99", "99", 1));
    View l;
    l.update(snapshot(az), {}, kNoRoots, lists);
    check(l.frame(in).letter.empty(), "no letter while the list stands still");
    in.scrolling = true;
    check(l.frame(in).letter == "#", "numbers: #", l.frame(in).letter);
    l.scrollTo(0.5f, 1.0f);
    const std::string mid = l.frame(in).letter;
    check(mid.size() == 1 && mid[0] >= 'K' && mid[0] <= 'O', "in the middle", mid);
    l.setSort(AlbumSort::Newest);
    check(l.frame(in).letter.empty(), "not when sorted by date");
}

static void testPanelLibrary() {
    std::printf("== the side panel's Library\n");
    const auto s = withHistory(snapshot(bigLibrary()));
    const auto lists = playlists();
    View v(View::Panel);
    FrameInput in;
    in.musicOpen = true;
    in.playing = "/m/a3/2.mp3";
    v.update(s, {}, kNoRoots, lists);
    v.openSection(Section::Albums);
    Frame f = v.frame(in);
    check(titles(f, Element::Kind::SortSegment) == "Playlists|Recent|Albums|Artists" && f.find(kHitSectionFirst + 2)->selected && !f.find(kHitSearch) && !f.find(kHitSortFirst) &&
              !f.find(kHitMore),
          "four sections; no search, sorting or Options", titles(f, Element::Kind::SortSegment));
    check(titles(f, Element::Kind::Row).rfind("Album 0|Album 1", 0) == 0 && f.find(kHitItem)->line2.find("Artist 0") != std::string::npos && f.find(kHitItemPlay) &&
              f.find(kHitPanelPlay) && f.find(kHitFullLibrary),
          "one album a line, Play on it, the foot", titles(f, Element::Kind::Row));
    const int perPage = f.perPage;
    v.scrollLines(4, 1.0f);
    f = v.frame(in);
    check(f.first == 4 && f.perPage == perPage, "it scrolls by lines");
    const int item = itemOfHit(f.hitAt(0.0f, f.listTop - 0.03f));
    check(item == 4, "the laser finds the row it is on", std::to_string(item));
    v.focusHit(kHitItem + 5);
    check(v.openAlbum(s->library->albums()[static_cast<std::size_t>(v.albumAt(5))].id), "an album opens in the panel");
    f = v.frame(in);
    check(f.find(kHitBack)->title == "Albums" && f.find(kHitPlay) && f.find(kHitShuffle) && f.find(kHitAddQueue) && !titles(f, Element::Kind::SongRow).empty(), "its page: Back, Play, Shuffle, Add to Queue",
          titles(f, Element::Kind::SongRow));

    // Full Library: the same page, the same place.
    View hub;
    hub.update(s, {}, kNoRoots, lists);
    hub.openSection(Section::Artists);
    hub.openAt(v);
    check(hub.section() == Section::Albums && hub.page().kind == Page::Kind::Album && hub.page().id == v.page().id, "Full Library opens the same album");
    hub.back();
    check(hub.frame(in).find(kHitItem + 5) != nullptr, "with its place in the list on view");
    check(hub.focusedItem() == 5 && hub.albumAt(5) == [&] { v.back(); return v.albumAt(5); }(), "and Back there leads to the same place", std::to_string(hub.focusedItem()));
    v.openAlbum(albumId(*s, "Album 3"));
    f = v.frame(in);
    check(f.find(kHitItem + 1)->playing && !f.find(kHitItem)->playing, "the song that plays");
    v.openAlbum(albumId(*s, "Far"));
    f = v.frame(in);
    check(f.find(kHitRetry) && !f.find(kHitPlay) && !f.find(kHitAddQueue), "an album that is away: Try Again");
    View empty(View::Panel);
    empty.update(snapshot({}), {}, kNoRoots);
    empty.openSection(Section::Albums);
    f = empty.frame(in);
    check(f.message == "No music yet" && f.find(kHitFullLibrary) && !f.find(kHitAddFolder), "no music: Full Library adds folders");
}

static void testPlaylistReader(const std::string& dir) {
    std::printf("== the playlists' reader\n");
    const std::string root = dir + "/lists", music = dir + "/songs";
    fs::create_directories(root);
    fs::create_directories(music);
    for (const char* n : {"one.mp3", "two.mp3"}) std::ofstream(music + "/" + n) << "x";
    const auto write = [&](const std::string& path, const std::string& text) { std::ofstream(path) << text; };
    write(root + "/Mine.m3u8", "#EXTM3U\n#EXTINF:120,Artist - First\n" + music + "/one.mp3\n" + music + "/missing.mp3\n" + music + "/film.mkv\n" + music +
                                   "/secret.pvrv\nhttp://radio/x.mp3?token=1\n");
    write(dir + "/elsewhere.m3u", music + "/two.mp3\n");
    std::atomic<bool> wait{false};
    MusicPlaylists::Options o;
    o.root = root;
    o.mustWait = [&](const std::string&) { return wait.load(); };
    MusicPlaylists p(o);
    check(!p.table()->loaded, "nothing before it is asked");
    p.refresh({dir + "/elsewhere.m3u", root + "/Mine.m3u8", "/x/private.m3u8.pvrv"});
    check(p.waitIdleForTest(10s) && p.table()->loaded && p.table()->lists.size() == 2, "the user's own and the history's, nothing private", std::to_string(p.table()->lists.size()));
    const PlaylistInfo* mine = p.table()->find(playlistId(root + "/Mine.m3u8"));
    check(mine && mine->name == "Mine" && mine->listed && !mine->linked && mine->available && mine->modified > 0 && mine->songs.size() == 2, "songs only: no film, no vault file, no address with a password in it",
          mine ? std::to_string(mine->songs.size()) : "");
    if (!mine || mine->songs.size() != 2) return;
    check(mine->songs[0].length == 120.0 && !mine->songs[0].missing && mine->songs[1].missing && mine->songs[1].title == "missing", "lengths, titles, what is missing");
    const PlaylistInfo* other = p.table()->find(playlistId(dir + "/elsewhere.m3u"));
    check(other && !other->listed && other->songs.size() == 1, "one that was only played");
    const auto before = p.table();
    p.refresh({dir + "/elsewhere.m3u"});
    check(p.waitIdleForTest(10s) && p.table() == before, "nothing changed: the same table");
    fs::remove(music + "/one.mp3");
    fs::remove(dir + "/elsewhere.m3u");
    p.refresh({dir + "/elsewhere.m3u"});
    p.waitIdleForTest(10s);
    mine = p.table()->find(playlistId(root + "/Mine.m3u8"));
    other = p.table()->find(playlistId(dir + "/elsewhere.m3u"));
    check(mine && mine->songs[0].missing && other && !other->available, "a deleted song, a deleted playlist");
    write(root + "/Live.m3u8", "#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6,\nseg0.ts\n");
    p.refresh();
    p.waitIdleForTest(10s);
    const PlaylistInfo* live = p.table()->find(playlistId(root + "/Live.m3u8"));
    check(live && live->available && live->hls && live->songs.empty(), "a stream: there, not a list of songs");
    p.refresh();
    p.waitIdleForTest(10s);
    live = p.table()->find(playlistId(root + "/Live.m3u8"));
    check(live && live->available && live->hls, "also when it is not read again");
    fs::remove(root + "/Live.m3u8");
    // One on a share waits, the local ones do not.
    wait = true;
    p.refresh({"smb://127.0.0.1:1/x/far.m3u8"});
    const auto far = [&] { return p.table()->find(playlistId("smb://127.0.0.1:1/x/far.m3u8")); };
    check(until([&] { return far() != nullptr; }) && far()->pending && p.table()->find(playlistId(root + "/Mine.m3u8")), "a share's waits for playback");
    p.cancel();
    check(p.waitIdleForTest(3s), "Music turned off: the reader stops waiting for the share");
    wait = false;
    std::this_thread::sleep_for(50ms);
    check(far() && far()->pending, "and does not read it later");
    wait = true;
    p.refresh({"smb://127.0.0.1:1/x/far.m3u8"});
    check(until([&] { return !p.waitIdleForTest(0ms); }, 3s), "turned on again: it is asked for again");
    p.reset();
    check(!p.table()->find(playlistId("smb://127.0.0.1:1/x/far.m3u8")) && p.waitIdleForTest(10s) && p.table()->lists.size() == 1, "reset: forgotten at once, then read anew");
}

// ---- the rail ---------------------------------------------------------------------------------------------

static void testRail() {
    std::printf("== the rail with and without the Music tab\n");
    using namespace hub_rail;
    bool ids = true, apart = true, down = true, same = true;
    for (const bool music : {false, true}) {
        for (int n = 0; n <= kMaxShortcuts; ++n) {
            const Rail r{music, n};
            std::set<int> seen;
            for (int p = 0; p < r.tabs(); ++p) {
                const int id = r.idAt(p);
                ids = ids && id >= 0 && seen.insert(id).second && r.posOf(id) == p;
                if (p > 0) {
                    const float gap = (r.y(p - 1) - r.halfH() - r.hitPad(0.02f)) - (r.y(p) + r.halfH() + r.hitPad(0.02f));
                    apart = apart && gap > -1e-5f;
                }
            }
            ids = ids && r.idAt(r.tabs()) == -1 && r.idAt(-1) == -1 && r.idAt(0) == kFilesId && (r.posOf(kMusicId) == (music ? 1 : -1));
            down = down && r.dividerY() < r.y(r.tabs() - 1) - r.halfH() && r.subY(-0.47f) >= -0.5151f &&
                   r.subY(musicSubResting(0)) + r.musicSubHalfH() < r.dividerY();
            for (int s = 1; s < kSectionCount; ++s) {
                down = down && r.subY(musicSubResting(s - 1)) - r.musicSubHalfH() > r.subY(musicSubResting(s)) + r.musicSubHalfH() - 1e-5f;
            }
        }
    }
    const Rail off{false, 2};
    same = off.pitch() == 0.070f && off.y(2) == 0.365f - 0.140f && off.dividerY() == 0.035f && off.subShift() == 0.0f && off.subSqueeze() == 1.0f;
    check(ids, "every tab has its own id, and back");
    check(apart, "their targets never overlap");
    check(down, "the sections stay below the tabs and on the panel");
    check(same, "without Music and with two shortcuts it is the rail as it was");
    bool places = filesPosOf(kPlaylistsPlace, true) == -1 && filesPosOf(kPlaylistsPlace, false) == kPlaylistsPlace && filesPlaceAt(3, true) == 4 && filesPosOf(-1, true) == -1;
    for (const bool music : {false, true}) {
        for (int i = 0; i < (music ? 7 : 8); ++i) places = places && filesPosOf(filesPlaceAt(i, music), music) == i;
    }
    check(places, "the places of Files: Playlists only while there is no Music tab");
}

// ---- covers, settings ---------------------------------------------------------------------------------------

static void testCovers(const std::string& dir) {
    std::printf("== album covers\n");
    const std::string disk = dir + "/covers";
    std::atomic<int> loads{0};
    const auto loader = [&](const std::string&, MusicRowCovers::Source, std::vector<uint8_t>& rgba, int& w, int& h, const std::function<bool()>&,
                            const std::function<bool()>&, bool*) {
        ++loads;
        w = h = 8;
        rgba.assign(8 * 8 * 4, 180);
        return true;
    };
    const auto free = [](const std::string&) { return false; };
    MusicRowCovers::Options o;
    o.size = 64;
    o.diskDir = disk;
    const std::string key = MusicRowCovers::albumCoverKey("/m/secretname/cover.jpg", 5);
    check(!key.empty() && key != MusicRowCovers::albumCoverKey("/m/secretname/cover.jpg", 6) && MusicRowCovers::albumCoverKey("", 5).empty(), "the key follows the picture");
    auto files = [&] {
        int n = 0;
        std::error_code ec;
        for (const auto& e : fs::recursive_directory_iterator(disk, ec)) {
            if (e.path().string().find("secretname") != std::string::npos) return -1;
            n += e.is_regular_file() ? 1 : 0;
        }
        return n;
    };
    std::vector<uint8_t> px;
    {
        MusicRowCovers c(loader, free, o);
        const bool made = until([&] {
            c.requestAlbum(key, "/m/secretname/cover.jpg", false);
            return c.state(key) == 1;
        });
        check(made && c.get(key, px) && px.size() == 64u * 64u * 4u && loads == 1, "made in the size asked for");
        check(until([&] { return files() == 1; }), "kept on disk, without a name in it");
        c.requestAlbum("x", "/m/vault.pvrv", true);
        std::this_thread::sleep_for(100ms);
        check(c.state("x") != 1 && loads == 1, "never of an encrypted file");
    }
    {
        MusicRowCovers c(loader, free, o);
        check(until([&] {
                  c.requestAlbum(key, "/m/secretname/cover.jpg", false);
                  return c.state(key) == 1;
              }) && loads == 1 && c.get(key, px) && px.size() == 64u * 64u * 4u,
              "the next session takes it from the disk");
        const std::vector<MusicRowCovers::Part> four = {{"/m/1/cover.jpg", false}, {"/m/2/cover.jpg", false}, {"/m/3.mp3", true}, {"/m/4/cover.jpg", false}};
        const std::string mosaic = MusicRowCovers::mosaicKey({"a", "b", "c", "d"});
        check(until([&] {
                  c.requestMosaic(mosaic, four);
                  return c.state(mosaic) == 1;
              }) && loads == 5 && c.get(mosaic, px) && px.size() == 64u * 64u * 4u && px[0] == 180 && px[(63 * 64 + 63) * 4] == 180 && until([&] { return files() == 2; }),
              "four covers in one picture, kept on disk too", std::to_string(loads));
        c.requestMosaic("private", {{"/m/1/cover.jpg", false}, {"/m/x.pvrv", true}});
        std::this_thread::sleep_for(100ms);
        check(c.state("private") != 1 && loads == 5, "never with an encrypted file");
        c.clearAll();
        check(c.state(key) == 0 && until([&] { return files() == 0; }), "clearAll: gone from memory and disk");
    }
}

static void testSettings(const std::string& home) {
    std::printf("== settings\n");
    const std::string conf = home + "/.config/pixelvr/settings.conf";
    {
        SettingsMenu s;
        check(s.musicOn() && s.musicLibrarySection() < 0 && sectionFromSetting(s.musicLibrarySection()) == Section::Playlists && s.musicAlbumSort() == 0 &&
                  s.musicPlaylistSort() == 0, "on by default, Playlists first, by name");
        s.setMusicLibrarySection(static_cast<int>(Section::Artists));
        s.setMusicAlbumSort(2);
        s.setMusicPlaylistSort(2);
    }
    {
        SettingsMenu s;
        check(sectionFromSetting(s.musicLibrarySection()) == Section::Artists && s.musicAlbumSort() == 2 && s.musicPlaylistSort() == 2, "section and sort are remembered");
    }
    for (const auto& [text, on] : {std::pair<const char*, bool>{"0", false}, {"false", false}, {"1", true}, {"", true}, {"banana", true}, {"-3", true}}) {
        std::ofstream(conf) << "music=" << text << "\n";
        SettingsMenu s;
        check(s.musicOn() == on, std::string("music=") + text + (on ? ": on" : ": off"));
    }
    {
        SettingsMenu s;
        s.setMusicOn(false);
    }
    check(!SettingsMenu().musicOn(), "off is saved");
    std::ofstream(conf) << "music=0\nmusic_library_section=99\nmusic_album_sort=-7\nmusic_playlist_sort=1\n";
    {
        SettingsMenu s;
        check(!s.musicOn() && sectionPos(sectionFromSetting(s.musicLibrarySection())) >= 0 && s.musicAlbumSort() >= 0 && s.musicAlbumSort() <= 2 && s.musicPlaylistSort() == 0,
              "off is remembered, damaged values are harmless");
    }
    fs::remove(conf);
}

// Every stopped music leaves a new screen state with a scrub preview in it. Its thread once started before the
// members it reads were made: with old bytes in their place that ended the program.
static void testScrubWorker() {
    std::printf("== the scrub preview's thread starts last\n");
    alignas(ScrubPreview) static unsigned char mem[sizeof(ScrubPreview)];
    for (int i = 0; i < 3000; ++i) {
        std::memset(mem, 0x5a, sizeof(mem));
        ScrubPreview* p = new (mem) ScrubPreview;
        p->~ScrubPreview();
    }
    check(true, "3000 made on top of old bytes");
}

// ---- the App ----------------------------------------------------------------------------------------------

namespace pixelvr {
struct MusicAppTest {
    static void run(const std::string& home) {
        std::printf("== the App: index, opening, playing with the hub open\n");
#if defined(PIXELVR_HAVE_PULSE) && defined(PIXELVR_HAVE_FREETYPE) && defined(PIXELVR_HAVE_MEDIA)
        if (std::system("command -v ffmpeg >/dev/null 2>&1") != 0) {
            ++skips;
            std::printf("SKIP  ffmpeg unavailable\n");
            return;
        }
        const std::string music = home + "/Music";
        bool made = true;
        for (const char* album : {"One", "Two"}) {
            fs::create_directories(music + "/" + album);
            for (int t = 1; t <= 3; ++t) {
                const std::string n = std::to_string(t);
                made = made && std::system(("ffmpeg -v error -y -f lavfi -i sine=frequency=440:duration=20 -metadata title='" + std::string(album) + " " + n +
                                            "' -metadata artist=Tester -metadata album='" + album + "' -metadata track=" + n + " '" + music + "/" + album + "/" + n +
                                            ".flac'").c_str()) == 0;
            }
        }
        if (!check(made, "six made-up songs")) return;
        MediaEngine::newEngineSinkForTest = [](const int16_t*, size_t) {};
        App app;
        const auto quiet = [&] { app.stopBackgroundMusic(); };
        const auto frame = [&] {
            app.updateMusicIndex();
            app.updateMusicSwitch();
            app.pollPlaylistOperations();
            app.pollPanelPlaylistOpen();
            std::string played;
            app.browser_.poll(played);
            app.updateBackgroundMusicPolicy();
            app.pollMediaOpens(std::chrono::steady_clock::now());
            app.updateMusicPanel();
            app.publishMusicLibrary();
            app.publishPanelLibrary();
        };
        const auto pump = [&](const std::function<bool()>& done) {
            return until([&] {
                frame();
                return done();
            });
        };
        app.openMusicTab();
        check(app.musicTabShown() && app.browser_.isOpen(), "the Music tab opens over Files");
        check(app.musicLibraryView_.section() == Section::Playlists && pump([&] { return app.musicLibraryView_.section() == Section::Recent; }),
              "the first time without playlists: Recent");
        app.openMusicSection(Section::Albums);
        check(pump([&] { return app.musicLibraryFrame_.readout == "1-2 of 2"; }), "the index fills it", app.musicLibraryFrame_.readout + app.musicLibraryFrame_.message);
        check(app.musicLibraryFrame_.enterLabel == "Open" && !app.musicLibraryFrame_.find(kHitItem)->offline, "two albums");

        // The buttons, as a frame of the hub hands them over.
        const auto press = [&](float x, float y, bool a) {
            XrInputState in{};
            in.thumbstickX = x;
            in.thumbstickY = y;
            in.togglePlay = a;
            bool interacted = false;
            app.updateMusicLibraryNav(in, std::chrono::steady_clock::now(), -1, false, interacted);
            XrInputState rest{};
            app.updateMusicLibraryNav(rest, std::chrono::steady_clock::now(), -1, false, interacted);
            frame();
            return interacted && !in.togglePlay;
        };
        press(1.0f, 0.0f, false);
        check(app.musicLibraryView_.focusedItem() == 1, "the stick moves to the second card", std::to_string(app.musicLibraryView_.focusedItem()));
        check(press(0.0f, 0.0f, true) && app.musicLibraryView_.page().kind == Page::Kind::Album && join(app.musicLibraryFrame_.crumbs) == "Music|Albums|Two",
              "A opens it and is used up", join(app.musicLibraryFrame_.crumbs));
        app.musicLibraryBack();
        press(-1.0f, 0.0f, false);
        press(-1.0f, 0.0f, false);
        check(app.hubNavZone_ == VulkanRenderer::kNavRail && app.hubNavId_ == app.railEntryId(), "left of the first card: the rail");
        app.hubNavZone_ = VulkanRenderer::kNavContent;
        app.activateMusicHit(kHitItem);
        check(app.musicLibraryView_.page().kind == Page::Kind::Album, "a card opens its album");
        frame();
        app.settings_.setMusicShuffle(false);
        app.activateMusicHit(kHitItem + 1);
        const auto bg = [&]() -> App::ScreenState& { return app.screens_[App::kBackgroundMusicSlot]; };  // (the slot's state may change)
        check(pump([&] { return bg().open && !bg().opening; }) && bg().queue.size() == 3 && bg().queue.current() == 1 && bg().path == music + "/One/2.flac",
              "a song plays its album from there", bg().path);
        check(app.musicTabShown() && app.browser_.isOpen(), "and the hub stays open on the Music tab");
        check(bg().musicSource.kind == MusicSource::Kind::Album, "the album is noted as its source");
        check(pump([&] { return app.musicLibraryFrame_.find(kHitItem + 1) && app.musicLibraryFrame_.find(kHitItem + 1)->playing; }) &&
                  !app.musicLibraryFrame_.find(kHitItem)->playing, "its row shows that it plays");
        check(pump([&] { return !app.musicIndex_.snapshot()->playedLists.empty() && app.musicIndex_.snapshot()->played.size() == 1; }), "it is in the history");

        check(app.addLibraryPathsToQueue(app.librarySubjectPaths(app.librarySubjectOfItem(0)), false) && bg().queue.size() == 4, "a song joins the queue");
        quiet();
        app.activateMusicHit(kHitShuffle);
        check(app.settings_.musicShuffle() && pump([&] { return bg().open && !bg().opening && bg().queue.size() == 3; }), "Shuffle turns Shuffle on");
        quiet();
        app.activateMusicHit(kHitPlay);
        check(!app.settings_.musicShuffle() && pump([&] { return bg().open && !bg().opening && bg().path == music + "/One/1.flac"; }) && app.musicTabShown(),
              "Play turns it off and starts at the first", bg().path);

        app.openLibraryMenu(app.librarySubjectOfPage());
        check(app.actionMenu_.visible && app.actionMenu_.page == menupage::Library && join(app.actionMenu_.options) ==
                  "Play|Shuffle|Play Next|Add to Queue|Add to Playlist|Go to Artist|Show in Files", "Options of the page", join(app.actionMenu_.options));
        XrInputState in{};
        in.select = true;
        app.chooseLibraryMenu("Go to Artist", in);
        check(!app.actionMenu_.visible && !in.select && app.musicLibraryView_.page().kind == Page::Kind::Artist, "Go to Artist");
        check(app.musicLibraryBack() && app.musicLibraryBack() && !app.musicLibraryBack(), "back, back, then nothing left");
        app.openLibraryMenu(app.librarySubjectOfItem(1));
        app.chooseLibraryMenu("Show in Files", in);
        check(!app.musicTabShown() && app.browser_.isOpen() && app.browser_.currentPath() == music + "/Two", "Show in Files", app.browser_.currentPath());
        app.showInFiles({"smb://127.0.0.1/nothing/x", "smb://127.0.0.1/nothing/x/1.mp3"});
        check(app.browser_.onNetwork() && app.browser_.activeFilter() == 4 && app.browser_.currentLocation() == "smb://127.0.0.1/nothing/x", "a folder of an SMB share: Network");
        check(pump([&] { return !app.browser_.isScanning(); }) && !app.browser_.lastScanOk() && app.browser_.onNetwork(), "it is read as a share (this one is not there)");
        app.browser_.openPath(music);
        pump([&] { return !app.browser_.isScanning() && app.browser_.currentLocation() == music; });
        app.openMusicTab();
        check(app.musicTabShown(), "and back to the tab");
        // The path's first part.
        const auto crumb = [&](int level) {
            XrInputState a{};
            a.togglePlay = true;
            bool interacted = false;
            app.crumbPress_ = level;
            app.updateMusicLibraryNav(a, std::chrono::steady_clock::now(), -1, false, interacted);
            app.crumbPress_ = -1;
            frame();
        };
        app.openMusicSection(Section::Albums);
        crumb(0);
        check(app.musicLibraryView_.section() == Section::Playlists && app.settings_.musicLibrarySection() == 0, "Music in the path: the first section, remembered");

        // Playlists: save one, start it at a song, rename, delete.
        app.openMusicSection(Section::Playlists);
        frame();
        app.savePlaylistAsNew("Mix", {{music + "/One/1.flac", {}}, {music + "/Two/2.flac", {}}, {music + "/gone.flac", {}}, {music + "/One/3.flac", {}}}, {});
        check(pump([&] { return app.musicLibraryFrame_.readout == "1-1 of 1" && app.musicLibraryFrame_.find(kHitItem)->title == "Mix"; }), "a saved playlist shows up",
              app.musicLibraryFrame_.readout);
        app.activateMusicHit(kHitItem);
        frame();
        check(app.musicLibraryView_.page().kind == Page::Kind::Playlist && app.musicLibraryFrame_.find(kHitItem + 1)->title == "Two 2" && app.musicLibraryFrame_.find(kHitItem + 2)->dimmed,
              "its page, a missing song in grey");
        quiet();
        app.settings_.setMusicShuffle(true);
        app.activateMusicHit(kHitItem + 3);
        check(pump([&] { return bg().open && !bg().opening && bg().path == music + "/One/3.flac"; }) && bg().queue.size() == 4 && bg().queue.current() == 3 && app.settings_.musicShuffle(),
              "a song plays the playlist from there; Shuffle stays as it is", bg().path);
        check(bg().linkedPlaylist && bg().linkedPlaylist->name == "Mix" && app.musicTabShown() && bg().queue.next(false) != 3, "it can be saved back, the hub stays open");
        check(pump([&] { return !app.musicIndex_.snapshot()->playedLists.empty() && app.musicIndex_.snapshot()->playedLists.front().source.kind == MusicSource::Kind::Playlist; }),
              "Recently played knows the playlist");
        quiet();
        app.activateMusicHit(kHitItem + 2);
        frame();
        check(!app.panelPlaylistOpen_ && !bg().open, "the missing song starts nothing");
        app.activateMusicHit(kHitPlay);
        check(pump([&] { return bg().open && !bg().opening && bg().path == music + "/One/1.flac"; }) && !app.settings_.musicShuffle() && bg().queue.current() == 0, "Play: in order", bg().path);
        // On a music screen that is open: it plays there.
        quiet();
        app.loadMedia(home + "/Music/Playlists/Mix.m3u8", 0);
        const auto& screen = app.screens_[0];
        check(pump([&] { return app.isMusicScreen(0) && screen.open && !screen.opening && screen.path == music + "/One/1.flac"; }), "a playlist on a music screen", screen.path);
        app.openMusicTab();
        frame();
        app.activateMusicHit(kHitItem + 1);
        check(pump([&] { return screen.open && !screen.opening && screen.path == music + "/Two/2.flac"; }) && screen.queue.current() == 1 && !bg().open && app.musicTabShown(),
              "the chosen song plays on that screen", screen.path);
        // An album there: its queue is there before the first song is opened.
        app.activateMusicHit(kHitItem);
        check(pump([&] { return screen.open && !screen.opening && screen.path == music + "/One/1.flac"; }), "back at the first song");
        app.openMusicSection(Section::Albums);
        frame();
        app.activateMusicHit(kHitItemPlay + 1);
        check(screen.queue.size() == 3 && !screen.linkedPlaylist && screen.musicSource.kind == MusicSource::Kind::Album && app.selectedScreen_ == 0, "an album replaces the queue of that screen");
        check(pump([&] { return screen.open && !screen.opening && screen.path == music + "/Two/1.flac"; }) && !screen.engine.paused() && app.musicTabShown() && !bg().open,
              "and plays there", screen.path);
        std::ofstream(home + "/broken.flac") << "not music";
        app.hubNotice_.clear();
        app.startScreenQueue(0, {home + "/broken.flac", music + "/Two/2.flac", music + "/Two/3.flac"}, 0, {});
        check(pump([&] { return screen.open && !screen.opening && screen.path == music + "/Two/2.flac"; }) && screen.queue.size() == 3 && app.musicTabShown() &&
                  app.hubNotice_.rfind("Skipped broken.flac", 0) == 0, "a damaged first song is skipped, the tab says so", app.hubNotice_);
        app.hubNotice_.clear();
        app.startScreenQueue(0, {"smb://127.0.0.1/nothing/a.flac", "smb://127.0.0.1/nothing/b.flac"}, 0, {});
        check(pump([&] { return screen.musicNetworkPaused; }) && app.isMusicScreen(0) && screen.queue.size() == 2 && app.musicTabShown() &&
                  (app.hubNotice_.find("queue paused") != std::string::npos || app.shareLogin_.active), "a share that is gone: the queue waits, the tab says why", app.hubNotice_);
        app.closeShareLogin(false);
        app.actionMenu_.visible = false;
        app.hubNotice_.clear();
        app.startScreenQueue(0, {home + "/broken.flac"}, 0, {});
        check(pump([&] { return !app.isMusicScreen(0); }) && app.hubNotice_.find("can be played") != std::string::npos && app.browser_.isOpen(), "nothing that plays: said too", app.hubNotice_);
        fs::remove(home + "/broken.flac");
        app.closeMedia(0);
        app.openMusicTab();
        app.openMusicSection(Section::Playlists);
        frame();
        app.musicLibraryView_.openPlaylist(playlistId(home + "/Music/Playlists/Mix.m3u8"));
        frame();
        // The user goes on in the hub while the playlist is still being read.
        app.activateMusicHit(kHitPlay);
        app.musicLibraryOpen_ = false;
        app.actionMenu_.visible = true;
        app.actionMenu_.page = menupage::Main;
        check(pump([&] { return bg().open && !bg().opening; }) && app.browser_.isOpen() && app.actionMenu_.visible, "a playlist that starts late leaves the hub and its menu alone");
        app.actionMenu_.visible = false;
        app.openMusicTab();
        app.openLibraryMenu(app.librarySubjectOfPage());
        check(join(app.actionMenu_.options) == "Play|Shuffle|Play Next|Add to Queue|Rename|Delete", "Options of a playlist", join(app.actionMenu_.options));
        app.changePlaylistLibrary(App::PlaylistLibraryAction::RenameFile, home + "/Music/Playlists/Mix.m3u8", "Mix 2");
        check(pump([&] { return join(app.musicLibraryFrame_.crumbs) == "Music|Playlists|Mix 2"; }), "renamed, its page stays", join(app.musicLibraryFrame_.crumbs));
        const std::string mix2 = home + "/Music/Playlists/Mix 2.m3u8";
        check(bg().musicSource.playlist == mix2 && bg().linkedPlaylist && bg().linkedPlaylist->path == mix2 && pump([&] {
                  const auto now = app.musicIndex_.snapshot();
                  return !now->playedLists.empty() && now->playedLists.front().source.playlist == mix2;
              }), "what plays from it and the history know the new name", bg().musicSource.playlist);
        app.musicNext(App::kBackgroundMusicSlot);
        check(pump([&] {
                  const auto now = app.musicIndex_.snapshot();
                  return bg().open && !bg().opening && bg().path == music + "/Two/2.flac" && now->played.front().path == bg().path;
              }), "the next song", bg().path);
        app.openMusicSection(Section::Recent);
        frame();
        const std::string recent = "|" + titles(app.musicLibraryFrame_, Element::Kind::Card) + "|";
        check(recent.find("|Mix 2|") != std::string::npos && recent.find("|Mix|") == std::string::npos, "Recent has it once, under its new name", recent);
        // Played from somewhere else: not one of the user's own.
        fs::create_directories(home + "/Downloads");
        const std::string other = home + "/Downloads/Other.m3u8";
        std::ofstream(other) << music << "/One/2.flac\n" << music << "/One/3.flac\n";
        app.playFromBrowser(other);
        check(pump([&] {
                  const auto now = app.musicIndex_.snapshot();
                  return bg().open && !bg().opening && now->playedLists.front().source.playlist == other;
              }), "a playlist from Downloads");
        app.openMusicTab();
        app.openMusicSection(Section::Recent);
        check(pump([&] { return ("|" + titles(app.musicLibraryFrame_, Element::Kind::Card) + "|").find("|Other|") != std::string::npos; }), "Recent has it",
              titles(app.musicLibraryFrame_, Element::Kind::Card));
        App::LibrarySubject subject;
        subject.kind = Subject::Playlist;
        subject.id = playlistId(other);
        app.openLibraryMenu(subject);
        check(join(app.actionMenu_.options) == "Open|Play|Shuffle|Play Next|Add to Queue|Add to Playlists", "neither Rename nor Delete there", join(app.actionMenu_.options));
        app.chooseLibraryMenu("Add to Playlists", in);
        const auto otherIs = [&](bool listed) {
            return pump([&] {
                const PlaylistInfo* p = app.musicPlaylists_.table()->find(playlistId(other));
                return !app.playlistLibraryChange_.valid() && p && p->listed == listed;
            });
        };
        check(otherIs(true), "Add to Playlists");
        app.changePlaylistLibrary(App::PlaylistLibraryAction::RemoveLink, other);
        check(otherIs(false) && fs::exists(other), "and out again");
        // Saved from the side panel: no longer edited.
        app.saveLinkedPlaylist(App::kBackgroundMusicSlot, bg().linkedPlaylist, {music + "/Two/1.flac"});
        check(app.playlistSave_.valid() && pump([&] { return !app.playlistSave_.valid(); }) && bg().linkedPlaylist, "a playlist saved from the side panel");
        app.updateMusicView(App::kBackgroundMusicSlot);
        check(bg().queue.size() == 3 && bg().linkedPlaylist && !bg().linkedPlaylist->edited, "it is not edited any more");
        // It goes into the vault while it plays: the music goes on, nothing notes the playlist again.
        app.musicForget({other}, true);
        app.unlinkPlaylists([&](const std::string& p) { return p == other; });
        check(!bg().linkedPlaylist && bg().musicSource.kind == MusicSource::Kind::None, "a playlist that became private is unlinked in the side panel");
        app.musicNext(App::kBackgroundMusicSlot);
        check(pump([&] {
                  const auto now = app.musicIndex_.snapshot();
                  return bg().open && !bg().opening && bg().path == music + "/One/3.flac" && !now->played.empty() && now->played.front().path == bg().path;
              }), "its next song plays", bg().path);
        const auto after = app.musicIndex_.snapshot();
        check(std::none_of(after->playedLists.begin(), after->playedLists.end(), [&](const auto& p) { return p.source.playlist == other; }) &&
                  after->played.front().source.playlist.empty(), "the history does not name it again");
        fs::remove(other);
        app.openMusicSection(Section::Playlists);
        frame();
        app.musicLibraryView_.openPlaylist(playlistId(home + "/Music/Playlists/Mix 2.m3u8"));
        app.openLibraryMenu(app.librarySubjectOfPage());
        app.chooseLibraryMenu("Delete", in);
        check(app.actionMenu_.visible && app.actionMenu_.page == menupage::Confirm && app.actionMenu_.selectedOption == 1, "Delete asks first");
        if (app.confirmYes_) app.confirmYes_();
        app.actionMenu_.visible = false;
        check(pump([&] { return app.musicLibraryFrame_.message == "No playlists yet"; }), "deleted: gone here too", join(app.musicLibraryFrame_.crumbs));
        quiet();
        // A stream among them opens on a screen.
        const std::string live = home + "/Music/Playlists/Live.m3u8";
        std::ofstream(live) << "#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6,\nseg0.ts\n#EXT-X-ENDLIST\n";
        app.refreshMusicPlaylists();
        check(pump([&] { return app.musicLibraryFrame_.find(kHitItemPlay) != nullptr; }) && app.musicLibraryFrame_.find(kHitItem)->line2 == "Stream", "a stream shows up");
        app.activateMusicHit(kHitItem);
        check(app.screens_[0].path == live && app.screens_[0].opening && !app.browser_.isOpen() && app.backgroundRestoreSlot_ < 0, "it opens as a video", app.screens_[0].path);
        pump([&] { return !app.screens_[0].opening; });
        app.closeMedia(0);
        fs::remove(live);
        app.openMusicTab();
        check(pump([&] { return app.musicLibraryFrame_.message == "No playlists yet"; }), "and is gone with its file");

        // Files: no Playlists there while the tab has them.
        app.browser_.openPlaylists(app.playlistStore_.root());
        frame();
        check(!app.browser_.onPlaylists(), "Files does not stand on Playlists");

        // Library folders: the chooser, Files' Options, Remove.
        fs::create_directories(home + "/Extra");
        fs::copy(music + "/One/1.flac", home + "/Extra/extra.flac");
        app.openMusicSection(Section::Folders);
        frame();
        check(app.musicLibraryFrame_.find(kHitItem)->title == "Music" && app.musicLibraryFrame_.headerHits() == std::vector<int>({kHitSearch, kHitAddFolder}), "Folders: Music");
        app.activateMusicHit(kHitAddFolder);
        check(app.picking() && !app.musicTabShown() && app.browser_.isOpen(), "Add Folder: choose it in Files");
        const auto at = [&](const std::string& path) {
            app.browser_.openPath(path);
            return pump([&] { return !app.browser_.isScanning() && app.browser_.currentLocation() == path; });
        };
        check(at(music + "/Two") && app.pickReason().find("library already") != std::string::npos, "a folder inside one: refused", app.pickReason());
        app.confirmPick();
        check(app.picking() && app.musicIndex_.snapshot()->roots.size() == 1, "and nothing changes");
        check(at(home + "/Extra") && app.pickReason().empty(), "another one can be used", app.pickReason());
        app.confirmPick();
        check(!app.picking() && app.musicTabShown() && app.musicLibraryView_.section() == Section::Folders &&
                  pump([&] { return app.musicLibraryFrame_.find(kHitItem + 1) && app.musicLibraryFrame_.find(kHitItem + 1)->line3 == "1 song"; }),
              "back to Folders, its song is read");
        app.activateMusicHit(kHitAddFolder);
        app.cancelPick();
        check(app.musicTabShown() && app.musicLibraryView_.section() == Section::Folders && app.musicIndex_.snapshot()->roots.size() == 2, "stopped: back there too");
        app.musicLibraryOpen_ = false;
        const auto optionsAt = [&](const std::string& folder, const std::string& name) {
            app.browser_.openFolderAt(folder, folder + "/" + name);
            pump([&] { return !app.browser_.isScanning() && app.browser_.focused() && app.browser_.focused()->path == folder + "/" + name; });
            app.openActionMenu();
            app.actionMenu_.visible = false;
            return join(app.actionMenu_.options);
        };
        std::string opts = optionsAt(home, "Extra");
        check(opts.find("Remove from Music Library") != std::string::npos, "Files, Options of a library folder", opts);
        opts = optionsAt(music, "Two");
        check(opts.find("Music Library") == std::string::npos, "a folder inside one: nothing to add", opts);
        fs::create_directories(home + "/Other");
        opts = optionsAt(home, "Other");
        check(opts.find("Add to Music Library") != std::string::npos, "any other folder: Add", opts);
        app.settings_.setMusicOn(false);
        opts = optionsAt(home, "Other");
        check(opts.find("Music Library") == std::string::npos, "not while the library is off", opts);
        app.settings_.setMusicOn(true);
        app.openMusicTab();
        app.openMusicSection(Section::Folders);
        frame();
        app.activateMusicHit(kHitItemRemove + 1);
        check(pump([&] { return app.musicIndex_.snapshot()->roots.size() == 1 && !app.musicLibraryFrame_.find(kHitItem + 1); }) && fs::exists(home + "/Extra/extra.flac"),
              "Remove: out of the library, the file stays");
        check(app.addMusicFolder("smb://127.0.0.1/nothing") && pump([&] { return app.musicLibraryFrame_.find(kHitItemRetry + 1) != nullptr; }), "a share that does not answer: Try Again",
              app.musicLibraryFrame_.find(kHitItem + 1) ? app.musicLibraryFrame_.find(kHitItem + 1)->status : "");
        app.activateMusicHit(kHitItemRetry + 1);
        const std::string wasAt = app.browser_.currentLocation();
        app.openShareLogin("smb://127.0.0.1/nothing", false);
        app.closeShareLogin(true);
        check(app.musicTabShown() && app.browser_.currentLocation() == wasAt, "a sign-in given up here: Files stays where it was", app.browser_.currentLocation());
        app.activateMusicHit(kHitItemRemove + 1);
        pump([&] { return app.musicIndex_.snapshot()->roots.size() == 1; });
        app.openMusicSection(Section::Albums);
        frame();

        // Search, through the keyboard.
        app.activateMusicHit(kHitSearch);
        check(app.textEntry_.active && app.textEntry_.prompt == "Search Music" && app.textEntry_.enterLabel == "Search", "the search field opens the keyboard");
        if (app.kbOnDone_) app.kbOnDone_("two 2");
        app.textEntry_.active = false;
        frame();
        check(titles(app.musicLibraryFrame_, Element::Kind::FoundSong) == "Two 2", "Search shows what was found", titles(app.musicLibraryFrame_, Element::Kind::FoundSong));
        quiet();
        app.activateMusicHit(kHitItem + app.musicLibraryView_.focusedItem());
        check(pump([&] { return bg().open && !bg().opening; }) && bg().queue.size() == 1 && bg().path == music + "/Two/2.flac" && app.musicTabShown(), "a found song plays only itself", bg().path);
        app.activateMusicHit(kHitSearchClear);
        check(!app.musicLibraryView_.searching() && app.musicLibraryView_.section() == Section::Albums, "its X ends the search");

        // The side panel's Library.
        const int library = static_cast<int>(MusicPanelTab::Library), queue = static_cast<int>(MusicPanelTab::Queue);
        check(app.musicPanelTab_ == queue, "music started in the hub: the panel is on its Queue");
        app.browser_.setOpen(false);
        app.musicLibraryOpen_ = false;
        const auto click = [&](int hit) {
            app.handleMusicPanelClick(hit, {});
            frame();
        };
        const auto panel = [&](int hit) { click(kMusicHitLibraryBase + hit); };
        click(kMusicHitPanelTabLibrary);
        check(app.musicPanelTab_ == library && app.musicPanelFrame_.visible && app.musicPanelView_.section() == Section::Albums, "its Library tab opens where the hub was left");
        panel(kHitItem + 1);
        check(app.musicPanelView_.page().kind == Page::Kind::Album && app.musicLibraryView_.page().kind == Page::Kind::Albums, "an album opens in the panel, the hub's page stays");
        panel(kHitItem + 2);
        check(pump([&] { return bg().open && !bg().opening && bg().path == music + "/Two/3.flac"; }) && bg().queue.size() == 3 && app.musicPanelTab_ == library && !app.browser_.isOpen(),
              "a song started there: the panel stays on Library", bg().path);
        panel(kHitAddQueue);
        check(bg().queue.size() == 6 && !app.musicPanelNotice_.empty() && !app.musicPanelNoticeWarn_, "Add to Queue, and the panel says so", app.musicPanelNotice_);
        panel(kHitPanelPlay);
        check(bg().engine.paused() && app.musicPanelFrame_.find(kHitPanelPlay)->icon == Element::Icon::Play, "Pause at its foot");
        panel(kHitPanelPlay);
        panel(kHitFullLibrary);
        check(app.musicTabShown() && app.musicLibraryView_.page().kind == Page::Kind::Album && app.musicLibraryView_.page().id == app.musicPanelView_.page().id &&
                  app.musicLibraryView_.focusedItem() == 2, "Full Library: the hub, at the same place");
        app.browser_.setOpen(false);
        app.musicLibraryOpen_ = false;
        panel(kHitBack);
        check(app.musicPanelView_.page().kind == Page::Kind::Albums, "Back in the panel");
        app.savePlaylistAsNew("Mix", {{music + "/One/2.flac", {}}, {music + "/Two/1.flac", {}}}, {});
        panel(kHitSectionFirst);
        check(app.musicPanelView_.section() == Section::Playlists && pump([&] { return app.musicPanelFrame_.find(kHitItemPlay) != nullptr; }), "the playlists");
        panel(kHitItemPlay);
        check(pump([&] { return bg().open && !bg().opening && bg().path == music + "/One/2.flac"; }) && bg().queue.size() == 2 && app.musicPanelTab_ == library && bg().linkedPlaylist,
              "a playlist started there: still on Library", bg().path);
        check(app.maximizeBackgroundMusic() && app.isMusicScreen(0) && app.screens_[0].musicTab == queue, "Maximize from Library: the screen shows the Queue");
        const std::string heard = app.screens_[0].path;
        check(app.minimizeMusic() && app.musicPanelTab_ == queue && bg().path == heard, "and back to the panel");

        // The Music setting: off while music plays in the panel, on again.
        const auto cacheFiles = [&] {
            std::size_t n = 0;
            for (const auto& f : fs::recursive_directory_iterator(home + "/.cache")) n += f.is_regular_file() ? 1 : 0;
            return n;
        };
        const std::size_t playedBefore = app.musicIndex_.snapshot()->played.size(), filesBefore = cacheFiles();
        app.settings_.setMusicOn(false);
        frame();
        check(app.isMusicScreen(0) && app.backgroundRestoreSlot_ < 0 && app.screens_[0].path == heard && app.screens_[0].open, "off, no screen open: the music goes on, on a screen");
        check(!app.canMinimizeMusic(0) && !app.minimizeMusic() && !app.musicPanelFrame_.visible, "without the side panel");
        app.closeMedia(0);
        app.playFromBrowser(music + "/Two/1.flac");
        check(pump([&] { return app.isMusicScreen(0) && app.screens_[0].open && !app.screens_[0].opening; }) && app.backgroundRestoreSlot_ < 0 && app.screens_[0].path == music + "/Two/1.flac",
              "a music file from Files plays on a screen", app.screens_[0].path);
        app.closeMedia(0);
        app.browser_.setOpen(true);
        app.browser_.openPlaylists(app.playlistStore_.root());
        frame();
        app.openMusicTab();
        check(app.browser_.onPlaylists() && !app.musicTabShown(), "Playlists are back in Files, no Music tab");
        app.playFromBrowser(app.playlistStore_.root() + "/Mix.m3u8");
        check(pump([&] { return app.isMusicScreen(0) && app.screens_[0].open && !app.screens_[0].opening; }) && app.backgroundRestoreSlot_ < 0, "a playlist plays on a screen too");
        // Read for the side panel when Music was turned off.
        const std::string mix = app.playlistStore_.root() + "/Mix.m3u8", stays = app.screens_[0].path;
        app.settings_.open();
        app.readPlaylistForPanel(mix, {1, music + "/Two/1.flac"}, true);
        check(pump([&] { return !app.panelPlaylistOpen_; }) && !app.actionMenu_.visible && app.screens_[0].path == stays && app.hubNotice_.find("was not opened") != std::string::npos,
              "one that was still being read, with a screen open and Settings up: dropped with a word", app.hubNotice_);
        app.settings_.close();
        app.closeMedia(0);
        app.readPlaylistForPanel(mix, {1, music + "/Two/1.flac"}, true);
        check(pump([&] { return app.isMusicScreen(0) && app.screens_[0].open && !app.screens_[0].opening; }) && app.screens_[0].path == music + "/Two/1.flac" && app.backgroundRestoreSlot_ < 0,
              "with none open it starts at the chosen song", app.screens_[0].path);
        check(app.musicIndex_.snapshot()->played.size() == playedBefore && cacheFiles() >= filesBefore, "nothing is noted, the library's files stay");
        app.closeMedia(0);
        app.settings_.setMusicOn(true);
        app.browser_.setOpen(true);
        frame();
        check(!app.browser_.onPlaylists(), "on again: Files gives the playlists back");
        app.openMusicTab();
        app.openMusicSection(Section::Albums);
        check(pump([&] { return app.musicTabShown() && app.musicLibraryFrame_.readout == "1-2 of 2"; }), "and the tab is as before", app.musicLibraryFrame_.readout);
        app.playFromBrowser(music + "/Two/1.flac");
        check(pump([&] { return bg().open && !bg().opening; }) && app.backgroundRestoreSlot_ >= 0, "music opens in the side panel again");
        // A lookup of its lyrics (in the cache only, so that no test asks the network) ends with it.
        OnlineLyricsQuery query;
        query.artist = "Tester";
        query.title = "Two 1";
        app.onlineLyrics_.request(App::kBackgroundMusicSlot, 987654, query, /*cacheOnly=*/true, /*force=*/false);
        check(app.onlineLyrics_.waitIdleForTest(5000), "a lookup of lyrics");
        app.settings_.setMusicOn(false);
        app.updateMusicSwitch();
        uint64_t token = 0;
        OnlineLyricsResult lyrics;
        check(!app.onlineLyrics_.take(App::kBackgroundMusicSlot, token, lyrics), "is dropped when Music is turned off");
        app.settings_.setMusicOn(true);
        app.playFromBrowser(music + "/Two/1.flac");
        pump([&] { return bg().open && !bg().opening; });
        app.settings_.setMusicOn(false);
        app.playFromBrowser(music + "/Two/2.flac");  // (a screen opens in the same frame)
        pump([&] { return app.backgroundRestoreSlot_ < 0 && app.screens_[0].open && !app.screens_[0].opening; });
        check(app.backgroundRestoreSlot_ < 0 && app.screens_[0].path == music + "/Two/2.flac" && app.openScreenCount() == 1, "off with a screen open: the side panel's music stops", app.screens_[0].path);
        app.closeMedia(0);
        app.settings_.setMusicOn(true);
        app.openMusicTab();
        app.openMusicSection(Section::Albums);
        frame();

        // Deleted and vault files, the setting.
        fs::remove_all(music + "/One");  // (really gone: a scan that still runs would find it again)
        app.musicForget({music + "/One"}, true);
        check(pump([&] { return app.musicLibraryFrame_.readout == "1-1 of 1"; }), "a folder that moved into the vault is gone at once", app.musicLibraryFrame_.readout);
        app.settings_.close();
        app.settings_.setMusicOn(false);
        frame();
        check(!app.musicTabShown() && !app.musicLibraryOpen_ && !app.musicLibraryFrame_.visible && app.browser_.isOpen(), "Music Library off: the tab is gone, Files stays");
        app.openMusicTab();
        check(!app.musicTabShown(), "and does not open");
#else
        (void)home;
        ++skips;
        std::printf("SKIP  built without audio\n");
#endif
    }

    // The player without the library: what it had is gone, what a library build left on disk too, and music,
    // queues and playlists work. `songs`: the folder run() made its songs in.
    static void parked(const std::string& home, const std::string& songs) {
        std::printf("== the library parked\n");
#if defined(PIXELVR_HAVE_PULSE) && defined(PIXELVR_HAVE_FREETYPE) && defined(PIXELVR_HAVE_MEDIA)
        const std::string music = home + "/Music", config = home + "/.config/pixelvr", cache = home + "/.cache/pixelvr";
        std::error_code ec;
        fs::create_directories(music);
        fs::copy(songs + "/Two", music + "/Two", ec);
        if (!check(fs::exists(music + "/Two/3.flac"), "three made-up songs")) return;
        const auto put = [](const std::string& path) {
            fs::create_directories(fs::path(path).parent_path());
            std::ofstream(path) << "left over\n";
        };
        const std::vector<std::string> naming = {config + "/music_history.tsv", config + "/.music_history.tsv.7.pvtmp", config + "/music_library.lock",
                                                 cache + "/music_index.tsv", cache + "/.music_index.tsv.7.pvtmp", cache + "/music-covers/1a.pvc"};
        const std::string folders = config + "/music-roots.txt";
        const auto plant = [&] {
            for (const std::string& p : naming) put(p);
            put(folders);
        };
        const auto left = [&] {
            std::string s;
            for (const std::string& p : naming) {
                if (fs::exists(p)) s += fs::path(p).filename().string() + " ";
            }
            return s + (fs::exists(cache + "/music-covers") ? "music-covers" : "");
        };
        plant();
        put(config + "/playlists.txt");  // (not the library's)
        std::ofstream(config + "/settings.conf") << "music=1\nmusic_library_section=2\n";
        MediaEngine::newEngineSinkForTest = [](const int16_t*, size_t) {};
        App app;
        check(!musicLibraryAvailable() && app.settings_.musicOn() && !app.settings_.musicLibraryOn(), "Music is on, the library is not there");
        const auto frame = [&] {
            app.updateMusicIndex();
            app.updateMusicSwitch();
            app.pollPlaylistOperations();
            app.pollPanelPlaylistOpen();
            std::string played;
            app.browser_.poll(played);
            app.updateBackgroundMusicPolicy();
            app.pollMediaOpens(std::chrono::steady_clock::now());
            app.updateMusicPanel();
            app.publishMusicLibrary();
            app.publishPanelLibrary();
        };
        const auto pump = [&](const std::function<bool()>& done) {
            return until([&] {
                frame();
                return done();
            });
        };
        frame();
        check(left().empty(), "an earlier build's index, history and covers are gone after the start", left());
        check(fs::exists(folders) && fs::exists(config + "/playlists.txt"), "its list of folders and other files stay");

        // The hub: no Music tab, Playlists in Files.
        app.browser_.open();
        app.openMusicTab();
        frame();
        check(!app.musicTabShown() && !app.musicLibraryFrame_.visible && app.browser_.isOpen(), "no Music tab");
        const std::vector<int> items = app.railNavItems();
        check(std::find(items.begin(), items.end(), hub_rail::kMusicId) == items.end() && items.size() > 2 && items[1] != hub_rail::kMusicId, "nor its icon on the rail");
        bool never = true;
        for (int i = 0; i < 6; ++i) {
            app.cycleHubTab(1);
            frame();
            never = never && !app.musicTabShown() && !app.musicLibraryOpen_;
        }
        check(never && app.browser_.isOpen() && !app.settings_.isOpen() && !app.downloadsWindow_, "Bumpers go round Files, Downloads and Settings");
        check(app.renderer_.railSubCount() == 7, "seven places in Files", std::to_string(app.renderer_.railSubCount()));
        app.savePlaylistAsNew("Mix", {{music + "/Two/1.flac", {}}, {music + "/Two/3.flac", {}}}, {});
        const std::string mix = home + "/Music/Playlists/Mix.m3u8";
        check(pump([&] { return !app.playlistSave_.valid() && fs::exists(mix); }), "a playlist is saved");
        app.browser_.openPlaylists(app.playlistStore_.root());
        check(pump([&] {
                  if (app.browser_.isScanning()) return false;
                  for (const auto& e : app.browser_.entries()) {
                      if (e.path == mix) return true;
                  }
                  return false;
              }) && app.browser_.onPlaylists(),
              "Files has Playlists, with it");
        app.browser_.openFolderAt(music, music + "/Two");
        pump([&] { return !app.browser_.isScanning() && app.browser_.focused() && app.browser_.focused()->path == music + "/Two"; });
        app.openActionMenu();
        app.actionMenu_.visible = false;
        check(!app.actionMenu_.options.empty() && join(app.actionMenu_.options).find("Music Library") == std::string::npos, "Options of a folder: no library", join(app.actionMenu_.options));

        // Music plays, with its panel.
        const auto bg = [&]() -> App::ScreenState& { return app.screens_[App::kBackgroundMusicSlot]; };
        app.settings_.setMusicShuffle(false);
        check(app.openMusicRouted(music + "/Two/2.flac") && pump([&] { return bg().open && !bg().opening; }) && bg().path == music + "/Two/2.flac" && bg().queue.size() == 1,
              "a song from Files plays in the background, itself only", bg().path);
        check(app.browser_.isOpen() && app.musicPanelOpen_, "the hub stays open, the side panel comes out beside it");
        const XrInputState none{};
        app.handleMusicPanelClick(kMusicHitPanelTabLyrics, none);
        app.handleMusicPanelClick(kMusicHitPanelTabLibrary, none);
        frame();
        check(musicPanelTabCount() == 3 && app.musicPanelTab_ != static_cast<int>(MusicPanelTab::Library) && !app.musicPanelFrame_.visible, "the panel has three tabs, no Library");
        app.musicPanelTab_ = static_cast<int>(MusicPanelTab::Library);
        frame();
        check(app.musicPanelTab_ < 3 && !app.musicPanelFrame_.visible, "and never stands on the fourth");
        app.stopBackgroundMusic();
        check(app.openMusicRouted(mix) && pump([&] { return bg().open && !bg().opening && bg().queue.size() == 2 && bg().path == music + "/Two/1.flac"; }) && bg().linkedPlaylist,
              "a playlist plays and can be saved back", bg().path);
        for (int i = 0; i < 30; ++i) {
            frame();
            std::this_thread::sleep_for(10ms);
        }
        check(!app.musicIndexStarted_ && !app.musicIndexOn_ && app.musicIndex_.revision() == 0 && app.musicIndex_.snapshot()->played.empty(), "no index runs, nothing is noted as played");
        check(left().empty(), "and nothing was written", left());

        // The Music switch still ends it, and says what is true.
        app.settings_.setMusicOn(false);
        frame();
        check(backgroundOff(app), "Music off: the background music ends");
        app.settings_.setMusicOn(true);
        SettingsMenu& menu = app.settings_;
        std::string note, conf;
        menu.open();
        for (int s = 0; s < 8 && note.empty(); ++s) {
            menu.setSection(s);
            for (const SettingsMenu::Row& r : menu.rows()) {
                if (r.label == "Background Music") note = r.note;
            }
        }
        check(note.find("background") != std::string::npos && note.find("tab") == std::string::npos && note.find("albums") == std::string::npos, "its description names no library", note);
        std::ifstream in(config + "/settings.conf");
        conf.assign(std::istreambuf_iterator<char>(in), {});
        check(conf.find("music=1") != std::string::npos && conf.find("music_library") == std::string::npos && conf.find("music_album_sort") == std::string::npos,
              "nor does the settings file");

        // Into the vault: nothing on disk may name it, whoever wrote it since.
        plant();
        app.musicForget({music + "/Two/1.flac"}, false);
        check(!left().empty(), "a deleted file: nothing to do");
        app.musicForget({music + "/Two/1.flac"}, true);
        check(left().empty() && !fs::exists(folders), "a file moved into the vault: every file that could name it goes", left());
        plant();
        app.musicPurgePrivate();
        check(left().empty() && !fs::exists(folders), "the vault moved: the same", left());
#else
        (void)home, (void)songs;
        ++skips;
        std::printf("SKIP  built without audio\n");
#endif
    }
    static bool backgroundOff(App& app) { return app.backgroundRestoreSlot_ < 0 && !app.screens_[App::kBackgroundMusicSlot].open; }
};
}  // namespace pixelvr

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: music_library_test <scratch directory>\n");
        return 2;
    }
    const std::string dir = fs::absolute(argv[1]).string();
    fs::remove_all(dir);
    const std::string home = dir + "/home";
    for (const char* sub : {"/.config/pixelvr", "/.cache", "/.local/share"}) fs::create_directories(home + sub);
    setenv("PULSE_SERVER", ("unix:" + dir + "/no-sound").c_str(), 1);  // (never a real sound, whatever a test misses)
    setenv("HOME", home.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (home + "/.config").c_str(), 1);
    setenv("XDG_CACHE_HOME", (home + "/.cache").c_str(), 1);
    setenv("XDG_DATA_HOME", (home + "/.local/share").c_str(), 1);

    musicLibrarySwitchForTest = true;
    testLayout();
    testPages();
    testTexts();
    testPlaying();
    testPlaylists();
    testRecent();
    testPlaces();
    testFolders();
    testSearch();
    testPanelLibrary();
    testPlaylistReader(dir);
    testRail();
    testCovers(dir);
    testSettings(home);
    testScrubWorker();
    MusicAppTest::run(home);

    musicLibrarySwitchForTest = false;
    const std::string home2 = dir + "/parked";
    for (const char* sub : {"/.config/pixelvr", "/.cache", "/.local/share"}) fs::create_directories(home2 + sub);
    setenv("HOME", home2.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (home2 + "/.config").c_str(), 1);
    setenv("XDG_CACHE_HOME", (home2 + "/.cache").c_str(), 1);
    setenv("XDG_DATA_HOME", (home2 + "/.local/share").c_str(), 1);
    MusicAppTest::parked(home2, home + "/Music");

    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return failures == 0 ? 0 : 1;
}
