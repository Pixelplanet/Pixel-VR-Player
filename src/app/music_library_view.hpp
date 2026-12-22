#pragma once
// The hub's Music tab (docs/concepts/MUSIC_LIBRARY_UI.md): its pages, focus, scrolling and layout. Pure: no
// disk, no Vulkan, no App. It turns the index's snapshot into a Frame, the list of everything on view with
// its place, and the renderer draws that Frame and tests the laser against that same Frame, so a target is
// always where it is drawn. Checked headlessly by music_library_test.
//
// Positions are hub panel metres (x right, y up), as in the renderer's hub layout. A View made for the music
// side panel (View::Panel) shows the same pages small, one entry per line, in that panel's own metres
// (app/music_queue.hpp: MusicPanelLayout).

#include "app/music_index.hpp"
#include "app/music_playlists.hpp"
#include "app/music_row_covers.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pixelvr::musiclib {

// The rail's list under "LIBRARY". The numbers are saved in the settings.
enum class Section : int { Playlists = 0, Recent = 1, Albums = 2, Artists = 3, Folders = 4 };
// In rail order.
inline constexpr std::array<Section, 5> kSections = {Section::Playlists, Section::Recent, Section::Albums, Section::Artists,
                                                     Section::Folders};
inline constexpr int kSectionCount = static_cast<int>(kSections.size());
const char* sectionName(Section s);
int sectionPos(Section s);         // in kSections, -1 when it is not there
Section sectionFromSetting(int v);  // the saved one, else the first

enum class AlbumSort : int { Name = 0, Artist = 1, Newest = 2 };  // (Playlists: Name or Newest)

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
constexpr int kCoverSlots = 14;            // pictures on view at most (the renderer's card slots): a playlist's page
constexpr float kRecentCardH = 0.355f, kRecentPitch = 0.361f, kCaptionBand = 0.052f;  // Recent: two rows fit exactly
constexpr float kFolderRowH = 0.112f, kFolderPitch = 0.1245f;
constexpr float kMinTarget = 0.053f;       // the smallest laser target, with its invisible edge
constexpr float kHitPad = 0.004f;
constexpr float kSearchL = -0.460f, kSearchR = -0.060f;  // the search field in the header row

// The side panel's Library tab, in panel metres.
constexpr float kPanelL = -0.304f, kPanelR = 0.304f;
constexpr float kPanelSectionsY = 0.306f, kPanelSectionsHh = 0.030f;  // the sections, or a page's Back button
constexpr float kPanelListTop = 0.262f, kPanelBottom = -0.352f;
constexpr float kPanelHeadTop = 0.268f;                               // a page's cover, title and buttons
constexpr float kPanelScrollX = 0.312f;
constexpr float kPanelFootLineY = -0.360f, kPanelFootY = -0.410f;
constexpr float kPanelFootPlayX = -0.270f, kPanelFootPlayR = 0.030f;
constexpr int kPanelSections = 4;                                     // (Folders are the hub's)
float panelRowPitch(float textScale);
float panelSongPitch(float textScale);
float panelHeadHeight(float textScale);
float panelPageTop(float textScale);       // of a page's list
float searchRowPitch(float textScale);     // a found song: title, then artist and album

float cardHeight(float textScale);
float songNumberWidth(float textScale);    // the number's column of a song row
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
    kHitAddFolder,
    kHitRetry,                 // Try Again / Sign In of an album or playlist that cannot be reached
    kHitSearch = 40,           // the search field (header row)
    kHitSearchClear,           // its X
    kHitBack,                  // the side panel's: the page before, Play / Pause, the hub's Music tab
    kHitPanelPlay,
    kHitFullLibrary,
    kHitSectionFirst = 50,     // + position in kSections
    kHitItem = 1000,           // + item
    kHitItemPlay = 1000000,    // + item: the Play button on its cover
    kHitItemQueue = 2000000,   // + item: the add-to-queue button of a song row
    kHitItemRemove = 3000000,  // + item: Remove of a library folder
    kHitItemRetry = 4000000,   // + item: its Try Again / Sign In
};
int itemOfHit(int hit);        // any of the item ids; -1

struct Page {
    enum class Kind { Playlists, Recent, Albums, Artists, Folders,  // the sections' own
                      RecentlyPlayed, RecentlyAdded, Album, Artist, Playlist,
                      Search, SearchAll } kind = Kind::Albums;  // (SearchAll: every artist, album and playlist found)
    uint64_t id = 0;  // the album's / artist's / playlist's
    int focus = 0;    // item
    int button = kHitNone;  // the focused button instead (album page, empty page, a folder's row)
    int firstLine = 0;
    uint64_t key = 0;  // what was in focus (View::remember), and how many lines below the top
    int above = 0;
    float scale = 0.0f;  // the Text Size firstLine was last shown with; another one now: the focus comes into view
};

// One thing on view.
struct Element {
    // (Row: the side panel's entry. FoundSong: a song of the search, in two lines. Search: the search field.)
    enum class Kind { Card, ArtistRow, SongRow, FolderRow, Heading, Cover, Title, Link, Info, Button, IconButton, SortSegment, EmptyIcon,
                      Row, FoundSong, Search };
    enum class Icon { None, Play, Shuffle, QueueAdd, More, AddFolder, Refresh, Folder, Share, Search, Back, Pause, Library };
    Kind kind = Kind::Info;
    Rect r;
    int hit = kHitNone;
    Rect picture;               // Card, ArtistRow, Row, FoundSong, a playlist's SongRow
    bool round = false;         // ... an artist's
    Rect action;                // Card, Row: its Play button; SongRow, FoundSong: add to queue; Search: its X
    int actionHit = kHitNone;   // kHitNone: not there
    std::string title, line2, line3;
    std::string number, length;  // SongRow
    // The cover (MusicRowCovers::requestAlbum); empty key: a note instead. Four `parts`: one made of those.
    std::string coverKey, cover;
    bool coverIsTrack = false;
    std::vector<MusicRowCovers::Part> parts;
    int coverSlot = -1;
    Icon icon = Icon::None;
    bool focused = false;
    bool selected = false;   // sort
    bool primary = false;
    bool dimmed = false;     // offline album, missing song
    bool offline = false;    // cannot be reached now
    std::string tag;         // on the cover: "Offline", "Linked", "Unavailable"
    std::string status;      // FolderRow: what it does or when it was last read
    bool warn = false;       // ... in the warning colour (also an Info line's title)
    float progress = -1.0f;  // ... 0..1: with a bar
    bool playing = false;    // SongRow: heard now (moving bars)
    bool paused = false;
};

struct Frame {
    bool visible = false;
    std::vector<std::string> crumbs;
    bool musicHere = false;  // the first section's own page: "Music" leads to it
    int sectionPos = 0;      // -1: search results
    std::vector<Element> elements;
    std::string readout;     // "1-10 of 46"
    std::string status;      // the first scan's progress
    std::string focusedName;
    std::string message, messageLine, messageLine2;  // the empty page
    bool divider = false;    // album page
    float songDividerL = 0.0f, songDividerR = 0.0f;
    int first = 0, perPage = 0, total = 0;  // the scroll bar, in lines
    std::string enterLabel;  // what A does ("Open" / "Play"; empty: nothing)
    std::string backLabel;   // what B does ("Close" on a section's own page)
    std::string letter;      // while the scroll bar is dragged through a list by name: where it is
    float listTop = kTop, listBottom = kBottom;

    const Element* find(int hit) const;  // the element with this hit or action
    Rect rectOf(int hit) const;
    int hitAt(float x, float y) const;   // the laser
    std::vector<int> headerHits() const;  // left to right: the header row's buttons
    bool inHeader(int hit) const;
    // Whether that part of the path leads anywhere: not the last one, nor "Music" where it is already.
    bool crumbTarget(int level) const { return level >= (musicHere ? 1 : 0) && level + 1 < static_cast<int>(crumbs.size()); }
};

struct FrameInput {
    float textScale = 1.0f;
    bool musicOpen = false;  // Play Next / Add to Queue make sense
    std::string playing;     // the path heard now
    bool playingPaused = false;
    bool scrolling = false;  // the scroll bar is dragged
    int64_t now = 0;         // Unix seconds ("Checked today, 09:12"); 0: the clock
    // How the place of a path is called ("Shelf Server" for a share, "SD card"); empty: a name made of the path.
    std::function<std::string(const std::string& path)> placeName;
};

enum class Edge { None, Left, Up };

// The tab's state. Everything here runs on the frame thread and touches memory only.
class View {
public:
    enum Place { Hub, Panel };
    explicit View(Place place = Hub) : panel_(place == Panel) {}

    // Once per frame while the tab shows (cheap while the snapshot and the table stay the same).
    void update(const std::shared_ptr<const MusicSnapshot>& snap, const MusicScanProgress& scan,
                const std::shared_ptr<const std::vector<MusicRootProgress>>& roots,
                const std::shared_ptr<const PlaylistTable>& playlists = nullptr);
    Frame frame(const FrameInput& in);

    void openSection(Section s);  // also: sorts it anew
    void refresh();               // the tab comes up again: what is new is sorted in, the focus stays on its item
    void setSort(AlbumSort s);    // of Albums
    void setPlaylistSort(AlbumSort s);
    Section section() const { return section_; }
    AlbumSort sort() const { return sort_; }
    AlbumSort playlistSort() const { return playlistSort_; }
    bool openAlbum(uint64_t id);
    bool openArtist(uint64_t id);
    bool openPlaylist(uint64_t id);
    bool openShowAll(int item);   // that item is a "Show all": its list
    // The playlist file was renamed: its page and the focus go along once the table knows it.
    void playlistRenamed(uint64_t from, uint64_t to) { renamed_[from] = to; }
    // ... was deleted here: its page closes (the history can still know the file for a moment).
    void playlistDeleted(uint64_t id);
    // The pages `other` has open, at the same place in the list ("Full Library").
    void openAt(View& other);
    // The library's artists, albums, playlists and songs with every word of `query`; a blank one ends the
    // search. The results stay where they are while the library grows, what is new comes at their end.
    void search(const std::string& query);
    bool searching() const { return pages_.size() > 1 && pages_[1].kind == Page::Kind::Search; }
    std::string query() const { return searching() ? query_ : std::string(); }
    static constexpr std::size_t kMaxFound = 300;  // of a kind
    bool back();                  // false: on the section's own page already
    // 0 the first section (from the search: back to the section under it), 1 the section, 2.. the pages
    void openCrumb(int level);
    const Page& page() const { return pages_.back(); }

    // dx / dy: +1 = right / down. Edge: the step leaves the page (rail, header row).
    Edge moveFocus(int dx, int dy, float textScale, bool musicOpen);
    void focusHit(int hit);       // the laser is on it
    void scrollTo(float frac, float textScale);
    void scrollLines(int down, float textScale);
    bool empty() const { return items_.empty(); }

    // The focused item, -1: none or a button. subjectItem: also the row whose button has the focus.
    int focusedItem() const;
    int subjectItem() const;
    // Its album / artist / song in the library (-1: another kind).
    int albumAt(int item) const { return indexAt(item, ItemKind::Album); }
    int artistAt(int item) const { return indexAt(item, ItemKind::Artist); }
    int trackAt(int item) const { return indexAt(item, ItemKind::Song); }
    const PlaylistInfo* playlistAt(int item) const;
    int playlistSongAt(int item) const { return indexAt(item, ItemKind::PlaylistSong); }  // on a playlist's page
    int folderAt(int item) const { return indexAt(item, ItemKind::Folder); }              // into snapshot()->roots
    int pageAlbum() const;        // of an album page
    int pageArtist() const;
    const PlaylistInfo* pagePlaylist() const;
    const PlaylistInfo* playlist(uint64_t id) const { return playlists_ ? playlists_->find(id) : nullptr; }
    // Whether that song can be played now, as far as is known.
    bool playlistSongAvailable(const PlaylistSong& s) const;
    // The library folder that keeps the page's album from playing (into snapshot()->roots), -1 when it plays.
    int blockedRoot() const;
    bool pageBlocked() const;     // ... or the page's playlist cannot be read
    int linkArtist() const { return linkArtist_; }  // the page behind an album's artist line, -1 when there is none
    const MusicSnapshot* snapshot() const { return snap_.get(); }

    // The songs a song row belongs to, in play order, and where it stands in them. (A found song: itself.)
    std::vector<uint32_t> songsAround(int item, int& at) const;

private:
    enum class ItemKind : uint8_t { Album, Artist, Song, Playlist, PlaylistSong, Folder, ShowAll };
    struct Item {
        ItemKind kind = ItemKind::Album;
        uint32_t index = 0;  // in the library's, the table's, the playlist's or the folders' list
        uint64_t key = 0;    // the same from one snapshot to the next
        bool operator==(const Item&) const = default;
    };
    struct Ref {  // an entry of a section's list
        bool playlist = false;
        uint64_t id = 0;
        bool operator==(const Ref&) const = default;
    };
    enum class LineKind { Cards, Artist, Song, Heading, Caption, Folder, Note, Row, FoundSong };
    struct Line {
        LineKind kind = LineKind::Cards;
        int first = 0, count = 0;  // items
        std::string text;          // Heading, Caption, Note
    };
    struct PlaylistFacts {
        double length = 0.0;  // 0: not known of every song
        std::vector<MusicRowCovers::Part> covers;  // up to four different ones
        std::vector<std::string> coverKeys;
    };
    int indexAt(int item, ItemKind kind) const;
    float listTop(float textScale) const;
    float listBottom() const { return panel_ ? kPanelBottom : kBottom; }
    float lineHeight(const Line& l, float textScale) const;
    float lineNeed(const Line& l, float textScale) const;  // without the gap below it
    int lineOf(int item) const;
    int shownLines(int first, float textScale) const;
    int lastFirst(float textScale) const;
    void ensureVisible(float textScale);
    void fitToScale(float textScale);      // the page is shown with another Text Size, or here for the first time
    void takeFocusAlong(float textScale);  // the list was scrolled: the focus stays on view
    void indexIds();      // after a new snapshot
    int albumIndex(uint64_t id) const;
    int artistIndex(uint64_t id) const;
    int playlistIndex(uint64_t id) const;
    int indexOf(const Ref& r) const { return r.playlist ? playlistIndex(r.id) : (section_ == Section::Artists ? artistIndex(r.id) : albumIndex(r.id)); }
    void remember();      // the page's focus, before its items change
    void find(bool again);  // the search; again: the library or the playlists changed under its results
    std::string pageName(const Page& p) const;
    std::string letterAt(int item) const;
    bool artistReachable(uint32_t artist) const;
    void rebuild();       // the page's items and lines from the library; the focus stays on what remember() saw
    std::vector<Ref> sortedOrder() const;
    std::vector<Ref> sortedAdded() const;
    void sortSection();
    bool filling() const;  // a library folder is read for the first time
    bool gone(const Page& p) const;
    void enter(Page p);
    bool open(Page::Kind kind, uint64_t id);
    bool albumOffline(uint32_t album) const;
    const PlaylistFacts& factsOf(const PlaylistInfo& p) const;
    static void setPlaylistCover(Element& e, const PlaylistFacts& facts);
    std::vector<std::vector<int>> buttonRows(float textScale, bool musicOpen) const;
    void addAlbumElement(Frame& f, const Rect& r, int item, const FrameInput& in) const;
    void addPlaylistElement(Frame& f, const Rect& r, int item, const FrameInput& in) const;
    void addSongElement(Frame& f, const Rect& r, int item, const FrameInput& in) const;
    void addPlaylistSongElement(Frame& f, const Rect& r, int item, const FrameInput& in) const;
    void addArtistElement(Frame& f, float top, float h, int item) const;
    void addArtistCard(Frame& f, const Rect& r, int item) const;
    void addFoundSong(Frame& f, const Rect& r, int item, const FrameInput& in) const;
    void addPanelRow(Frame& f, const Rect& r, int item) const;
    void addPanelHead(Frame& f, const FrameInput& in) const;    // the sections or the page's head, and the footer
    Frame panelFrame(const FrameInput& in);
    void addFolderElements(Frame& f, float top, int item, const FrameInput& in) const;
    void addPageColumn(Frame& f, const FrameInput& in) const;
    void addHeader(Frame& f, const FrameInput& in) const;
    void addEmptyPage(Frame& f, const FrameInput& in);

    bool panel_ = false;
    std::shared_ptr<const MusicSnapshot> snap_;
    MusicScanProgress scan_;
    std::shared_ptr<const std::vector<MusicRootProgress>> roots_;
    std::shared_ptr<const PlaylistTable> playlists_;
    Section section_ = Section::Albums;
    AlbumSort sort_ = AlbumSort::Name, playlistSort_ = AlbumSort::Name;
    std::vector<Page> pages_{Page{}};
    // The section's list (Recent: what was played, and in added_ the new albums): sorted when it is opened, so
    // that nothing moves under the laser while a scan goes on (what is found meanwhile comes at its end).
    std::vector<Ref> order_, added_;
    bool wasFilling_ = false;
    std::string query_;
    std::vector<Item> foundCards_, foundSongs_;
    bool foundMore_ = false;  // more than kMaxFound of a kind
    std::vector<Item> items_;
    std::vector<int> songTracks_;  // playlist page: each song's track in the library, -1
    std::vector<Line> lines_;
    int linkArtist_ = -1;
    bool anyReachable_ = false;  // artist page: some song of theirs can be played now
    std::unordered_map<uint64_t, uint64_t> renamed_;
    mutable std::unordered_map<uint64_t, PlaylistFacts> facts_;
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
// A library folder's name, where it is ("This headset", "SD card", "Shelf Server (dot) network share"), when it
// was last read ("Checked today, 09:12").
std::string folderName(const std::string& root);
std::string folderPlace(const std::string& root, const std::function<std::string(const std::string&)>& placeName = {});
std::string checkedText(int64_t at, int64_t now);
// Why a library folder's music cannot be played: "Shelf Server is not reachable".
std::string blockedText(const MusicRoot& root, const std::function<std::string(const std::string&)>& placeName = {});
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
// sub-folder with the first one, e.g. "CD 1"). Empty for an empty list, paths without a common folder and
// what Files cannot show (web addresses).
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
// The same for a playlist's songs that are not known to be missing.
StartPlan planPlaylist(const View& view, const PlaylistInfo& playlist, int clicked);

// Options (Y). (B closes the menu, as in Files: no Cancel row. Command::Cancel: not a command.)
enum class Command { Open, Play, Shuffle, PlayNext, AddToQueue, AddToPlaylist, GoToAlbum, GoToArtist, ShowInFiles,
                     SortName, SortArtist, SortNewest, Rename, Delete, AddToPlaylists, RemoveFromPlaylists, RemoveFromLibrary,
                     CheckForNew, AddFolder, Cancel };
const char* commandName(Command c);
Command commandFromName(std::string_view name);
enum class Subject { Nothing, Album, Song, Artist, Playlist, PlaylistSong, Folder };
struct OptionsInput {
    Subject subject = Subject::Nothing;
    Page::Kind page = Page::Kind::Albums;
    bool onOwnPage = false;     // the menu of the page's own album / artist: no Open
    bool musicOpen = false;
    bool playable = true;       // something of it can be reached
    bool hasArtist = true;
    bool hasAlbum = true;       // PlaylistSong: it is in the library
    bool linked = false;        // Playlist: a file kept elsewhere
    bool listed = true;         // Playlist: one of the user's own; false: only known from the history
    bool stream = false;        // Playlist: a stream, there is only Play
    bool inFiles = true;        // Song: Files can show where it is (not a web address)
    bool ownArtistPage = false; // the artist's page is the one that is open
};
std::vector<Command> optionsFor(const OptionsInput& in);

}  // namespace pixelvr::musiclib
