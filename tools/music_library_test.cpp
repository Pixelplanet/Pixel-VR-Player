// The hub's Music tab without a headset (docs/MUSIC_PLAYER.md stage 7): app/music_library_view's pages, focus
// and layout, the rail, the album covers, and the App's wiring to the real index with made-up songs.
// Never touches the real settings, caches or ~/Music: HOME and XDG_* point into the scratch directory.
//
//   music_library_test <scratch directory>

#include "app/app.hpp"
#include "app/music_library_view.hpp"
#include "app/music_row_covers.hpp"
#include "gfx/hub_rail.hpp"
#include "media/scrub_preview.hpp"
#include "ui/settings_menu.hpp"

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

// ---- layout and targets --------------------------------------------------------------------------------

static bool overlap(const Rect& a, const Rect& b) {
    constexpr float e = 0.0004f;
    return a.left() < b.right() - e && b.left() < a.right() - e && a.bottom() < b.top() - e && b.bottom() < a.top() - e;
}

// Every page: nothing overlaps or leaves the panel, every target is at least kMinTarget and hit where it is drawn.
static void layoutOf(const Frame& f, const std::string& name) {
    int outside = 0, overlaps = 0, small = 0, missed = 0, stolen = 0;
    std::string worst;
    std::set<int> hits;
    std::set<int> slots;
    bool unique = true, slotsOk = true;
    for (std::size_t i = 0; i < f.elements.size(); ++i) {
        const Element& e = f.elements[i];
        const bool header = std::fabs(e.r.cy - kHeaderY) < 0.001f;
        const float top = header ? kHeaderY + 0.030f : kTop, right = 0.8585f;
        if (e.r.left() < -0.4605f || e.r.right() > right || e.r.top() > top + 0.0006f || e.r.bottom() < kBottom - 0.0006f || e.r.hw <= 0.0f ||
            e.r.hh <= 0.0f) {
            ++outside;
            worst += " out:" + e.title;
        }
        for (std::size_t k = i + 1; k < f.elements.size(); ++k) {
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
    const auto s = snapshot(bigLibrary());
    const auto none = snapshot({});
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
    };
    for (const float ts : {0.85f, 1.0f, 1.2f, 1.4f, 1.45f, 1.75f}) {
        for (const bool music : {false, true}) {
            FrameInput in;
            in.textScale = ts;
            in.musicOpen = music;
            const std::string at = " at " + std::to_string(static_cast<int>(std::lround(ts * 100))) + " %" + (music ? ", music open" : "");
            for (const auto& [name, go] : pages) {
                View v;
                v.update(s, {}, kNoRoots);
                go(v);
                layoutOf(v.frame(in), name + at);
            }
            View v;
            v.update(none, {}, kNoRoots);
            layoutOf(v.frame(in), "no music" + at);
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
    check(f.elements.front().kind == Element::Kind::SortSegment && f.find(kHitSortFirst + 2)->selected && !f.find(kHitSortFirst)->selected &&
              f.headerHits() == std::vector<int>({10, 11, 12}) && f.inHeader(11) && !f.inHeader(kHitItem),
          "the sort buttons are the header row");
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
    check(join(f.crumbs) == "Music|Albums|Album 4|Artist 0" && f.headerHits() == std::vector<int>({kHitPlay, kHitShuffle, kHitMore}), "artist page", join(f.crumbs));
    v.openAlbum(albumId(*s, "Album 4"));
    check(v.frame(in).crumbs.size() == 3, "an album that is open already: back to it, the path does not grow");
    check(v.back() && !v.back() && v.focusedItem() == 1, "back to where the album was opened from");
    v.openAlbum(albumId(*s, "Hits"));
    f = v.frame(in);
    check(v.linkArtist() == -1 && !f.find(kHitArtistLink), "Various Artists have no page");
    v.openCrumb(1);
    check(v.page().kind == Page::Kind::Albums, "the path leads back");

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
    check(f.message == "No music yet" && f.find(kHitCheckAgain) && f.enterLabel == "Check Again" && v.page().button == kHitCheckAgain, "no music: Check Again");
    check(v.moveFocus(0, -1, 1, false) == Edge::Up && v.moveFocus(-1, 0, 1, false) == Edge::Left, "its edges");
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
    check(names(o) == "Sort by Name|Sort by Artist|Sort by Newest|Check for New Music", "Options: nothing chosen", names(o));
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

    auto place = [](const std::vector<std::string>& paths) {
        const FilesPlace f = filesPlace(paths);
        return f.folder + " > " + f.entry;
    };
    check(place({"/m/a/1.mp3"}) == "/m/a > /m/a/1.mp3" && place({"/m/a/1.mp3", "/m/a/2.mp3"}) == "/m/a > /m/a/1.mp3", "Show in Files: the song in its folder");
    check(place({"/m/a/CD 1/1.mp3", "/m/a/CD 2/1.mp3"}) == "/m/a > /m/a/CD 1" && place({"/m/ab/1.mp3", "/m/a/1.mp3"}) == "/m > /m/ab", "folders side by side: the one above",
          place({"/m/ab/1.mp3", "/m/a/1.mp3"}));
    check(place({"smb://nas/m/x/1.mp3"}) == "smb://nas/m/x > smb://nas/m/x/1.mp3" && filesPlace({"smb://nas/m/1.mp3", "/m/1.mp3"}).folder.empty() && filesPlace({}).folder.empty(),
          "a share's address; nothing in common");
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
        c.clearAll();
        check(c.state(key) == 0 && until([&] { return files() == 0; }), "clearAll: gone from memory and disk");
    }
}

static void testSettings(const std::string& home) {
    std::printf("== settings\n");
    const std::string conf = home + "/.config/pixelvr/settings.conf";
    {
        SettingsMenu s;
        check(s.musicLibrary() && sectionFromSetting(s.musicLibrarySection()) == Section::Albums && s.musicAlbumSort() == 0, "on by default, Albums by name");
        s.setMusicLibrarySection(static_cast<int>(Section::Artists));
        s.setMusicAlbumSort(2);
    }
    {
        SettingsMenu s;
        check(sectionFromSetting(s.musicLibrarySection()) == Section::Artists && s.musicAlbumSort() == 2, "section and sort are remembered");
    }
    std::ofstream(conf) << "music_library=0\nmusic_library_section=99\nmusic_album_sort=-7\n";
    {
        SettingsMenu s;
        check(!s.musicLibrary() && sectionPos(sectionFromSetting(s.musicLibrarySection())) >= 0 && s.musicAlbumSort() >= 0 && s.musicAlbumSort() <= 2,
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
        App app;
        const auto silent = [](const int16_t*, size_t) {};
        const auto quiet = [&] {  // (stopping music leaves a new state in its slot: it needs the sink again)
            app.stopBackgroundMusic();
            for (int i = 0; i <= App::kBackgroundMusicSlot; ++i) app.screens_[i].engine.setAudioSinkForTest(silent);
        };
        quiet();
        const auto frame = [&] {
            app.updateMusicIndex();
            app.updateBackgroundMusicPolicy();
            app.pollMediaOpens(std::chrono::steady_clock::now());
            app.publishMusicLibrary();
        };
        const auto pump = [&](const std::function<bool()>& done) {
            return until([&] {
                frame();
                return done();
            });
        };
        app.openMusicTab();
        check(app.musicTabShown() && app.browser_.isOpen(), "the Music tab opens over Files");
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

        check(app.addLibraryTracksToQueue(app.librarySubjectTracks(app.librarySubjectOfItem(0)), false) && bg().queue.size() == 4, "a song joins the queue");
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
        app.openMusicTab();
        check(app.musicTabShown(), "and back to the tab");

        // Deleted and vault files, the setting.
        fs::remove_all(music + "/One");  // (really gone: a scan that still runs would find it again)
        app.musicForget({music + "/One"}, true);
        check(pump([&] { return app.musicLibraryFrame_.readout == "1-1 of 1"; }), "a folder that moved into the vault is gone at once", app.musicLibraryFrame_.readout);
        app.settings_.close();
        app.settings_.setMusicLibrary(false);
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

    testLayout();
    testPages();
    testTexts();
    testPlaying();
    testRail();
    testCovers(dir);
    testSettings(home);
    testScrubWorker();
    MusicAppTest::run(home);

    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return failures == 0 ? 0 : 1;
}
