#pragma once
// The hub's Music tab (docs/concepts/MUSIC_LIBRARY_UI.md): its pages, focus, scrolling and layout. Pure: no
// disk, no Vulkan, no App. It turns the index's snapshot into a Frame, the list of everything on view with
// its place, and the renderer draws that Frame and tests the laser against that same Frame, so a target is
// always where it is drawn. Checked headlessly by music_library_test.
//
// Positions are hub panel metres (x right, y up), as in the renderer's hub layout.

#include "app/music_index.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pixelvr::musiclib {

// The rail's list under "LIBRARY". The numbers are saved in the settings.
enum class Section : int { Playlists = 0, Recent = 1, Albums = 2, Artists = 3, Folders = 4 };
// The ones that exist so far, in rail order (Playlists and Recent come with stage 7c, Folders with 7d).
inline constexpr std::array<Section, 2> kSections = {Section::Albums, Section::Artists};
inline constexpr int kSectionCount = static_cast<int>(kSections.size());
const char* sectionName(Section s);
int sectionPos(Section s);         // in kSections, -1 when it is not there
Section sectionFromSetting(int v);  // the saved one, else the first

enum class AlbumSort : int { Name = 0, Artist = 1, Newest = 2 };

struct Rect {
    float cx = 0.0f, cy = 0.0f, hw = 0.0f, hh = 0.0f;
    bool contains(float x, float y, float pad = 0.0f) const {
        return x >= cx - hw - pad && x <= cx + hw + pad && y >= cy - hh - pad && y <= cy + hh + pad;
    }
    float left() const { return cx - hw; }
    float right() const { return cx + hw; }
    float top() const { return cy + hh; }
    float bottom() const { return cy - hh; }
};

constexpr float kLeft = -0.455f, kRight = 0.855f, kTop = 0.372f, kBottom = -0.448f;
constexpr float kHeaderY = 0.414f;
constexpr int kCardColumns = 5;
constexpr float kCardW = 0.2508f, kCardGap = 0.014f, kCardCover = 0.2308f, kCardPitch = 0.406f;
constexpr float kPlayButton = 0.060f;      // the round Play button on a cover
constexpr float kArtistPitch = 0.0925f;
constexpr float kDividerX = -0.045f;       // album page: between the album and its songs
constexpr int kCoverSlots = 12;            // pictures on view at most (the renderer's card slots)
constexpr float kMinTarget = 0.053f;       // the smallest laser target, with its invisible edge
constexpr float kHitPad = 0.004f;

float cardHeight(float textScale);
float songPitch(float textScale);

// What the laser or a button press can be on. Items (albums, artists, songs of the page) are numbered.
enum Hit : int {
    kHitNone = -1,
    kHitSortFirst = 10,  // ..12 (header row, like the sort buttons of Files)
    kHitPlay = 20,
    kHitShuffle,
    kHitAddQueue,
    kHitMore,
    kHitArtistLink,
    kHitCheckAgain,
    kHitItem = 1000,           // + item
    kHitItemPlay = 1000000,    // + item: the Play button on its cover
    kHitItemQueue = 2000000,   // + item: the add-to-queue button of a song row
};
int itemOfHit(int hit);        // any of the item ids; -1

struct Page {
    enum class Kind { Albums, Artists, Album, Artist } kind = Kind::Albums;
    uint64_t id = 0;  // the album's / artist's
    int focus = 0;    // item
    int button = kHitNone;  // the focused button instead (album page, empty page)
    int firstLine = 0;
};

// One thing on view.
struct Element {
    enum class Kind { Card, ArtistRow, SongRow, Heading, Cover, Title, Link, Info, Button, IconButton, SortSegment, EmptyIcon };
    enum class Icon { None, Play, Shuffle, QueueAdd, More };
    Kind kind = Kind::Info;
    Rect r;
    int hit = kHitNone;
    Rect picture;               // Card, ArtistRow
    Rect action;                // Card: its Play button; SongRow: add to queue
    int actionHit = kHitNone;   // kHitNone: not there
    std::string title, line2, line3;
    std::string number, length;  // SongRow
    // The cover (MusicRowCovers::requestAlbum); empty key: a note instead.
    std::string coverKey, cover;
    bool coverIsTrack = false;
    int coverSlot = -1;
    Icon icon = Icon::None;
    bool focused = false;
    bool selected = false;   // sort
    bool primary = false;
    bool dimmed = false;     // offline album, missing song
    bool offline = false;    // the Offline tag
    bool playing = false;    // SongRow: heard now (moving bars)
    bool paused = false;
};

struct Frame {
    bool visible = false;
    std::vector<std::string> crumbs;
    int sectionPos = 0;
    std::vector<Element> elements;
    std::string readout;     // "1-10 of 46"
    std::string status;      // the first scan's progress
    std::string focusedName;
    std::string message, messageLine;  // the empty page
    bool divider = false;    // album page
    float songDividerL = 0.0f, songDividerR = 0.0f;
    int first = 0, perPage = 0, total = 0;  // the scroll bar, in lines
    std::string enterLabel;  // what A does ("Open" / "Play"; empty: nothing)

    const Element* find(int hit) const;  // the element with this hit or action
    Rect rectOf(int hit) const;
    int hitAt(float x, float y) const;   // the laser
    std::vector<int> headerHits() const;  // left to right: the header row's buttons
    bool inHeader(int hit) const;
};

struct FrameInput {
    float textScale = 1.0f;
    bool musicOpen = false;  // Play Next / Add to Queue make sense
    std::string playing;     // the path heard now
    bool playingPaused = false;
};

enum class Edge { None, Left, Up };

// The tab's state. Everything here runs on the frame thread and touches memory only.
class View {
public:
    // Once per frame while the tab shows (cheap while the snapshot stays the same).
    void update(const std::shared_ptr<const MusicSnapshot>& snap, const MusicScanProgress& scan,
                const std::shared_ptr<const std::vector<MusicRootProgress>>& roots);
    Frame frame(const FrameInput& in);

    void openSection(Section s);  // also: sorts it anew
    void refresh();               // the tab comes up again: what is new is sorted in, the focus stays on its item
    void setSort(AlbumSort s);
    Section section() const { return section_; }
    AlbumSort sort() const { return sort_; }
    bool openAlbum(uint64_t id);
    bool openArtist(uint64_t id);
    bool back();                  // false: on the section's own page already
    void openCrumb(int level);    // 0 the first section, 1 the section, 2.. the pages
    const Page& page() const { return pages_.back(); }

    // dx / dy: +1 = right / down. Edge: the step leaves the page (rail, header row).
    Edge moveFocus(int dx, int dy, float textScale, bool musicOpen);
    void focusHit(int hit);       // the laser is on it
    void scrollTo(float frac, float textScale);
    bool empty() const { return items_ == 0; }

    // The focused item: its album / artist / song (-1: none, or another kind).
    int focusedItem() const;
    int albumAt(int item) const;
    int artistAt(int item) const;
    int trackAt(int item) const;
    int pageAlbum() const;        // of an album page
    int pageArtist() const;
    int linkArtist() const { return linkArtist_; }  // the page behind an album's artist line, -1 when there is none
    const MusicSnapshot* snapshot() const { return snap_.get(); }

    // The songs a song row belongs to, in play order, and where it stands in them.
    std::vector<uint32_t> songsAround(int item, int& at) const;

private:
    enum class LineKind { Cards, Artist, Song, Heading };
    struct Line {
        LineKind kind = LineKind::Cards;
        int first = 0, count = 0;  // items
        std::string text;          // Heading
    };
    float lineHeight(const Line& l, float textScale) const;
    int lineOf(int item) const;
    int shownLines(int first, float textScale) const;
    int lastFirst(float textScale) const;
    void ensureVisible(float textScale);
    void indexIds();      // after a new snapshot
    int albumIndex(uint64_t id) const;
    int artistIndex(uint64_t id) const;
    void rebuild();       // the page's items and lines from the library
    uint64_t rootFocusId() const;             // what the section's own page has in focus, 0 when nothing
    void restoreRootFocus(uint64_t id, int above);  // `above`: lines between the top and the focus
    void sortSection();
    void enter(Page p);
    bool albumOffline(uint32_t album) const;
    void addAlbumElement(Frame& f, const Rect& r, int item, const FrameInput& in) const;
    void addSongElement(Frame& f, const Rect& r, int item, const FrameInput& in) const;
    void addAlbumColumn(Frame& f, const FrameInput& in) const;
    void addHeader(Frame& f, const FrameInput& in) const;

    std::shared_ptr<const MusicSnapshot> snap_;
    MusicScanProgress scan_;
    std::shared_ptr<const std::vector<MusicRootProgress>> roots_;
    Section section_ = Section::Albums;
    AlbumSort sort_ = AlbumSort::Name;
    std::vector<Page> pages_{Page{}};
    // The section's list, by id: sorted when it is opened, so that nothing moves under the laser while a
    // scan goes on (what is found meanwhile comes at its end).
    std::vector<uint64_t> order_;
    // The page's items: albums_ first (or artists_), then songs_.
    std::vector<uint32_t> albums_, artists_, songs_;
    std::vector<Line> lines_;
    int items_ = 0;
    int linkArtist_ = -1;
    bool anyReachable_ = false;  // artist page: some song of theirs can be played now
    std::shared_ptr<const MusicLibrary> indexed_;
    std::unordered_map<uint64_t, uint32_t> albumIds_, artistIds_;
};

// ---------------------------------------------------------------------------
// Texts and lists

std::string countText(std::size_t n, const char* one, const char* many);  // "1 song", "1,250 songs"
std::string lengthText(double seconds);  // "3:05", "1:02:10"; empty when unknown
std::string totalText(double seconds);   // "47 min", "2 h 5 min"; empty when unknown
// What a song's row adds to its title: "with Mira Vale" for a guest, the whole artist on an album of many.
std::string guestText(const MusicTrack& t, const MusicAlbum& a);
// The bottom line during the first scan of a folder ("Reading Music: 420 of 1,250 songs"), else empty.
std::string scanText(const MusicScanProgress& scan, const std::vector<MusicRootProgress>* roots);

std::vector<uint32_t> albumTracks(const MusicLibrary& lib, int album);
// Everything by an artist: their albums, newest first, then their songs on other people's.
std::vector<uint32_t> artistTracks(const MusicLibrary& lib, int artist);
std::vector<uint32_t> alsoOn(const MusicLibrary& lib, int artist);
// The artist whose page "Go to Artist" opens: an album's own (none for Various Artists), a song's (a guest on
// somebody's album before the album's). Index into artists(), -1 when there is none.
int artistOfAlbum(const MusicLibrary& lib, int album);
int artistOfTrack(const MusicLibrary& lib, int track);

// "Show in Files": the folder all of `paths` lie in and the entry of it to focus (the song itself, else the
// sub-folder with the first one, e.g. "CD 1"). Empty for an empty list or paths without a common folder.
struct FilesPlace {
    std::string folder, entry;
};
FilesPlace filesPlace(const std::vector<std::string>& paths);

// What starts playing. Private paths and songs that cannot be reached are left out; `at` is where the
// clicked song ends up. Nothing left, or the clicked song itself is gone: no paths.
struct StartPlan {
    std::vector<std::string> paths;
    int at = 0;
};
StartPlan planStart(const MusicSnapshot& snap, const std::vector<uint32_t>& tracks, int clicked);

// Options (Y). (B closes the menu, as in Files: no Cancel row. Command::Cancel: not a command.)
enum class Command { Open, Play, Shuffle, PlayNext, AddToQueue, AddToPlaylist, GoToAlbum, GoToArtist, ShowInFiles,
                     SortName, SortArtist, SortNewest, CheckForNew, Cancel };
const char* commandName(Command c);
Command commandFromName(std::string_view name);
enum class Subject { Nothing, Album, Song, Artist };
struct OptionsInput {
    Subject subject = Subject::Nothing;
    Page::Kind page = Page::Kind::Albums;
    bool onOwnPage = false;     // the menu of the page's own album / artist: no Open
    bool musicOpen = false;
    bool playable = true;       // something of it can be reached
    bool hasArtist = true;
    bool ownArtistPage = false; // the artist's page is the one that is open
};
std::vector<Command> optionsFor(const OptionsInput& in);

}  // namespace pixelvr::musiclib
