#include "app/music_library_view.hpp"

#include "app/music_row_covers.hpp"
#include "app/vault_manager.hpp"
#include "gfx/ui_tokens.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <unordered_set>
#include <utility>

namespace pixelvr::musiclib {

namespace tok = uitok;

namespace {
// Song rows: the add-to-queue button's column at the right end (while music is open).
constexpr float kSongL = -0.026f, kSongR = 0.858f;
constexpr float kQueueBtnHalf = 0.024f;
// Album page, left column.
constexpr float kColCx = -0.260f, kColHw = 0.195f;
// The header row's buttons on an artist page.
constexpr float kHeaderBtnL = -0.460f;
constexpr float kSortSegW = 0.118f;

std::string thousands(std::size_t n) {
    std::string s = std::to_string(n);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<std::size_t>(i), ",");
    return s;
}
std::string artistName(const std::string& s) { return s.empty() ? "Unknown Artist" : s; }
const char* const kDot = " \xC2\xB7 ";
std::string joinDot(std::initializer_list<std::string> parts) {
    std::string out;
    for (const std::string& p : parts) {
        if (p.empty()) continue;
        if (!out.empty()) out += kDot;
        out += p;
    }
    return out;
}
std::string yearText(int year) { return year > 0 ? std::to_string(year) : std::string(); }
}  // namespace

const char* sectionName(Section s) {
    switch (s) {
        case Section::Playlists: return "Playlists";
        case Section::Recent: return "Recent";
        case Section::Albums: return "Albums";
        case Section::Artists: return "Artists";
        case Section::Folders: return "Folders";
    }
    return "";
}

int sectionPos(Section s) {
    const auto it = std::find(kSections.begin(), kSections.end(), s);
    return it == kSections.end() ? -1 : static_cast<int>(it - kSections.begin());
}

Section sectionFromSetting(int v) {
    const Section s = static_cast<Section>(v);
    return sectionPos(s) >= 0 ? s : kSections.front();
}

float cardHeight(float textScale) {
    // The cover, then title, artist and year with their gaps.
    const float text = (tok::kTextSecondary + 2.0f * tok::kTextCaption) * textScale;
    return std::clamp(0.010f + kCardCover + text + 0.0255f, 0.366f, kCardPitch - kCardGap);
}

float songNumberWidth(float textScale) { return std::max(0.040f, 1.9f * tok::kTextCaption * textScale); }

float songPitch(float textScale) { return std::max(0.062f, tok::kTextBody * textScale + 0.022f); }

int itemOfHit(int hit) {
    if (hit >= kHitItemRetry) return hit - kHitItemRetry;
    if (hit >= kHitItemRemove) return hit - kHitItemRemove;
    if (hit >= kHitItemQueue) return hit - kHitItemQueue;
    if (hit >= kHitItemPlay) return hit - kHitItemPlay;
    return hit >= kHitItem ? hit - kHitItem : -1;
}

// ---------------------------------------------------------------------------
// Frame

const Element* Frame::find(int hit) const {
    if (hit < 0) return nullptr;
    for (const Element& e : elements) {
        if (e.hit == hit || e.actionHit == hit) return &e;
    }
    return nullptr;
}

Rect Frame::rectOf(int hit) const {
    const Element* e = find(hit);
    return !e ? Rect{} : (e->actionHit == hit ? e->action : e->r);
}

int Frame::hitAt(float x, float y) const {
    // The small buttons on a card or row first, with their invisible edge; then the elements themselves.
    for (const Element& e : elements) {
        if (e.actionHit < 0) continue;
        const float padX = std::max(kHitPad, 0.5f * kMinTarget - e.action.hw);
        const float padY = std::max(kHitPad, 0.5f * kMinTarget - e.action.hh);
        // (In a song list the rows touch: a button never reaches into the next one.)
        const float hh = std::min(e.action.hh + padY, e.kind == Element::Kind::SongRow ? e.r.hh : 1.0f);
        if (std::fabs(x - e.action.cx) <= e.action.hw + padX && std::fabs(y - e.action.cy) <= hh) return e.actionHit;
    }
    // (The buttons on a folder's row or beside a caption before what they lie on.)
    const auto isButton = [](const Element& e) { return e.kind == Element::Kind::Button || e.kind == Element::Kind::IconButton; };
    for (const bool buttons : {true, false}) {
        for (const Element& e : elements) {
            if (e.hit < 0 || isButton(e) != buttons) continue;
            const bool touching = e.kind == Element::Kind::SortSegment || e.kind == Element::Kind::SongRow;
            const float padX = touching ? 0.0f : kHitPad;
            const float padY = e.kind == Element::Kind::SongRow ? 0.0f : std::max(kHitPad, 0.5f * kMinTarget - e.r.hh);
            if (std::fabs(x - e.r.cx) <= e.r.hw + padX && std::fabs(y - e.r.cy) <= e.r.hh + padY) return e.hit;
        }
    }
    return kHitNone;
}

std::vector<int> Frame::headerHits() const {
    std::vector<const Element*> found;
    for (const Element& e : elements) {
        if (e.hit >= 0 && std::fabs(e.r.cy - kHeaderY) < 0.001f) found.push_back(&e);
    }
    std::sort(found.begin(), found.end(), [](const Element* a, const Element* b) { return a->r.cx < b->r.cx; });
    std::vector<int> out;
    for (const Element* e : found) out.push_back(e->hit);
    return out;
}

bool Frame::inHeader(int hit) const {
    const std::vector<int> ids = headerHits();
    return std::find(ids.begin(), ids.end(), hit) != ids.end();
}

// ---------------------------------------------------------------------------
// View: pages

namespace {
uint64_t pathKey(std::string_view path) {
    uint64_t h = 14695981039346656037ULL;
    for (const char c : path) {
        h ^= static_cast<uint8_t>(c);
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

Page::Kind rootPage(Section s) {
    switch (s) {
        case Section::Playlists: return Page::Kind::Playlists;
        case Section::Recent: return Page::Kind::Recent;
        case Section::Albums: return Page::Kind::Albums;
        case Section::Artists: return Page::Kind::Artists;
        case Section::Folders: return Page::Kind::Folders;
    }
    return Page::Kind::Albums;
}
bool isSectionPage(Page::Kind k) { return k <= Page::Kind::RecentlyAdded; }
// Cover on the left, songs on the right.
bool isListPage(Page::Kind k) { return k == Page::Kind::Album || k == Page::Kind::Playlist; }
// The section lists whose cards have two lines of text.
bool isShortCards(Page::Kind k) { return k == Page::Kind::Playlists || k == Page::Kind::Recent; }
}  // namespace

void View::update(const std::shared_ptr<const MusicSnapshot>& snap, const MusicScanProgress& scan,
                  const std::shared_ptr<const std::vector<MusicRootProgress>>& roots,
                  const std::shared_ptr<const PlaylistTable>& playlists) {
    scan_ = scan;
    roots_ = roots;
    if (!snap) return;
    const bool newLists = playlists != playlists_;
    const bool nowFilling = filling();
    const bool filled = wasFilling_ && !nowFilling;
    wasFilling_ = nowFilling;
    if (snap == snap_ && !newLists && !(filled && section_ == Section::Recent)) return;
    const bool first = !snap_ || !snap_->loaded;
    remember();
    const std::shared_ptr<const PlaylistTable> before = std::exchange(playlists_, playlists);
    if (newLists || snap->library != indexed_) facts_.clear();
    snap_ = snap;
    indexIds();
    if (!renamed_.empty() && newLists) {
        for (Page& p : pages_) {
            // (The old name can still be in the table: the history may know it.)
            const auto known = [&](uint64_t id) { return playlistIndex(id) >= 0; };
            if (const auto it = renamed_.find(p.id); p.kind == Page::Kind::Playlist && it != renamed_.end() && known(it->second)) p.id = it->second;
            if (const auto it = renamed_.find(p.key); it != renamed_.end() && known(it->second)) p.key = it->second;
        }
        std::erase_if(renamed_, [&](const auto& r) { return playlistIndex(r.second) >= 0; });
    }
    if (first || section_ == Section::Playlists || (order_.empty() && added_.empty())) {
        sortSection();
    } else if (section_ == Section::Recent && filled) {
        added_ = sortedAdded();  // (the newest are known now)
    }
    if (section_ != Section::Playlists) {
        // What is there keeps its place; what went away goes; what is new waits for the next visit, except
        // while a folder is read for the first time (then it comes at the end).
        const auto merge = [&](std::vector<Ref>& list, const std::vector<Ref>& now) {
            for (const Ref& r : now) {
                if (std::find(list.begin(), list.end(), r) == list.end()) list.push_back(r);
            }
        };
        const auto drop = [&](const Ref& r) { return indexOf(r) < 0; };
        std::erase_if(order_, drop);
        std::erase_if(added_, drop);
        if (nowFilling) {
            // (Sets: a big library must not be compared entry by entry.)
            for (std::vector<Ref>* list : {&order_, &added_}) {
                if (list == &order_ && section_ == Section::Recent) continue;
                if (list == &added_ && section_ != Section::Recent) continue;
                std::unordered_set<uint64_t> known;
                for (const Ref& r : *list) known.insert(r.id);
                for (const Ref& r : list == &order_ ? sortedOrder() : sortedAdded()) {
                    if (!known.count(r.id)) list->push_back(r);
                }
            }
        }
        if (section_ == Section::Recent && newLists) {
            // Playlists that could not be shown before (their files had not been read yet): in their place.
            std::vector<Ref> now;
            for (const Ref& r : sortedOrder()) {
                const bool fresh = r.playlist && (!before || !before->find(r.id));
                if (fresh || std::find(order_.begin(), order_.end(), r) != order_.end()) now.push_back(r);
            }
            merge(now, order_);
            order_ = std::move(now);
        }
    }
    // A page whose album, artist or playlist is gone (deleted, moved into the vault) closes, also one further
    // up the path.
    pages_.erase(std::remove_if(pages_.begin() + 1, pages_.end(), [&](const Page& p) { return gone(p); }), pages_.end());
    rebuild();
}

bool View::filling() const {
    return roots_ && std::any_of(roots_->begin(), roots_->end(), [](const MusicRootProgress& r) {
        return r.firstScan && (r.scanning || r.waiting);
    });
}

bool View::gone(const Page& p) const {
    switch (p.kind) {
        case Page::Kind::Album: return albumIndex(p.id) < 0;
        case Page::Kind::Artist: return artistIndex(p.id) < 0;
        case Page::Kind::Playlist: return playlistIndex(p.id) < 0 && !renamed_.count(p.id);
        case Page::Kind::RecentlyPlayed: return order_.empty();
        case Page::Kind::RecentlyAdded: return added_.empty();
        default: return false;
    }
}

void View::remember() {
    Page& p = pages_.back();
    if (p.focus < 0 || p.focus >= static_cast<int>(items_.size())) return;
    p.key = items_[static_cast<std::size_t>(p.focus)].key;
    p.above = std::max(0, lineOf(p.focus) - p.firstLine);
}

// (MusicLibrary::albumById walks the list: too slow for every entry of a big library.)
void View::indexIds() {
    if (indexed_ == snap_->library) return;
    indexed_ = snap_->library;
    albumIds_.clear();
    artistIds_.clear();
    const auto& albums = indexed_->albums();
    const auto& artists = indexed_->artists();
    for (std::size_t i = 0; i < albums.size(); ++i) albumIds_.emplace(albums[i].id, static_cast<uint32_t>(i));
    for (std::size_t i = 0; i < artists.size(); ++i) artistIds_.emplace(artists[i].id, static_cast<uint32_t>(i));
}

int View::albumIndex(uint64_t id) const {
    const auto it = albumIds_.find(id);
    return it == albumIds_.end() ? -1 : static_cast<int>(it->second);
}

int View::artistIndex(uint64_t id) const {
    const auto it = artistIds_.find(id);
    return it == artistIds_.end() ? -1 : static_cast<int>(it->second);
}

int View::playlistIndex(uint64_t id) const {
    const PlaylistInfo* p = playlist(id);
    return p ? static_cast<int>(p - playlists_->lists.data()) : -1;
}

std::vector<View::Ref> View::sortedOrder() const {
    std::vector<Ref> out;
    if (!snap_) return out;
    const MusicLibrary& lib = *snap_->library;
    switch (section_) {
        case Section::Artists:
            for (const MusicArtist& a : lib.artists()) out.push_back({false, a.id});
            break;
        case Section::Albums:
            if (sort_ == AlbumSort::Name) {
                for (const MusicAlbum& a : lib.albums()) out.push_back({false, a.id});
            } else {
                for (uint32_t i : sort_ == AlbumSort::Artist ? lib.albumsByArtist() : lib.recentAlbums()) out.push_back({false, lib.albums()[i].id});
            }
            break;
        case Section::Playlists: {
            if (!playlists_) break;
            struct Entry {
                std::string name;
                int64_t modified;
                uint64_t id;
            };
            std::vector<Entry> list;
            for (const PlaylistInfo& p : playlists_->lists) {
                if (p.listed) list.push_back({musicSortKey(p.name), p.modified, p.id});
            }
            const bool newest = playlistSort_ == AlbumSort::Newest;
            std::stable_sort(list.begin(), list.end(), [&](const Entry& a, const Entry& b) {
                return newest && a.modified != b.modified ? a.modified > b.modified : a.name < b.name;
            });
            for (const Entry& e : list) out.push_back({true, e.id});
            break;
        }
        case Section::Recent:
            for (const MusicPlayedList& p : snap_->playedLists) {
                Ref r;
                if (p.source.kind == MusicSource::Kind::Playlist) {
                    r = {true, playlistId(p.source.playlist)};
                    const PlaylistInfo* info = playlist(r.id);
                    if (!info || (!info->listed && !info->available)) continue;
                } else if (p.album >= 0) {
                    r = {false, lib.albums()[static_cast<std::size_t>(p.album)].id};
                } else {
                    continue;
                }
                if (std::find(out.begin(), out.end(), r) == out.end()) out.push_back(r);
            }
            break;
        case Section::Folders: break;
    }
    return out;
}

std::vector<View::Ref> View::sortedAdded() const {
    std::vector<Ref> out;
    if (!snap_ || section_ != Section::Recent) return out;
    const MusicLibrary& lib = *snap_->library;
    for (uint32_t i : lib.recentAlbums()) out.push_back({false, lib.albums()[i].id});
    return out;
}

void View::sortSection() {
    order_ = sortedOrder();
    added_ = sortedAdded();
}

void View::rebuild() {
    items_.clear();
    songTracks_.clear();
    lines_.clear();
    linkArtist_ = -1;
    anyReachable_ = false;
    if (!snap_) return;
    const MusicLibrary& lib = *snap_->library;
    const auto count = [&] { return static_cast<int>(items_.size()); };
    const auto cards = [&](int first) {
        for (int i = first; i < count(); i += kCardColumns) lines_.push_back({LineKind::Cards, i, std::min(kCardColumns, count() - i), {}});
    };
    const auto addRef = [&](const Ref& r, uint64_t salt = 0) {
        const int i = r.playlist ? playlistIndex(r.id) : albumIndex(r.id);
        if (i >= 0) items_.push_back({r.playlist ? ItemKind::Playlist : ItemKind::Album, static_cast<uint32_t>(i), r.id ^ salt});
    };
    const auto addSong = [&](uint32_t t) { items_.push_back({ItemKind::Song, t, pathKey(lib.track(t).path)}); };
    Page& p = pages_.back();
    switch (p.kind) {
        case Page::Kind::Albums:
        case Page::Kind::Playlists:
        case Page::Kind::RecentlyPlayed:
            for (const Ref& r : order_) addRef(r);
            cards(0);
            break;
        case Page::Kind::RecentlyAdded:
            for (const Ref& r : added_) addRef(r);
            cards(0);
            break;
        case Page::Kind::Recent: {
            constexpr uint64_t kAdded = 0x9E3779B97F4A7C15ULL;  // (an album may be in both rows)
            for (const bool played : {true, false}) {
                const std::vector<Ref>& list = played ? order_ : added_;
                if (list.empty()) continue;
                const bool more = list.size() > static_cast<std::size_t>(kCardColumns);
                lines_.push_back({LineKind::Caption, count(), more ? 1 : 0, played ? "RECENTLY PLAYED" : "RECENTLY ADDED"});
                if (more) items_.push_back({ItemKind::ShowAll, played ? 0u : 1u, played ? 1u : 2u});
                const int first = count();
                for (std::size_t i = 0; i < std::min<std::size_t>(list.size(), kCardColumns); ++i) addRef(list[i], played ? 0 : kAdded);
                cards(first);
            }
            break;
        }
        case Page::Kind::Artists:
            for (const Ref& r : order_) {
                if (const int i = artistIndex(r.id); i >= 0) items_.push_back({ItemKind::Artist, static_cast<uint32_t>(i), r.id});
            }
            for (int i = 0; i < count(); ++i) lines_.push_back({LineKind::Artist, i, 1, {}});
            break;
        case Page::Kind::Folders:
            for (std::size_t i = 0; i < snap_->roots.size(); ++i) {
                lines_.push_back({LineKind::Folder, count(), 1, {}});
                items_.push_back({ItemKind::Folder, static_cast<uint32_t>(i), pathKey(snap_->roots[i].path)});
            }
            if (count() > 0) {
                lines_.push_back({LineKind::Note, count(), 0, "Removing a folder only takes its songs out of the library. No file is deleted."});
            }
            break;
        case Page::Kind::Album: {
            const int a = albumIndex(p.id);
            if (a < 0) break;
            linkArtist_ = artistOfAlbum(lib, a);
            const std::vector<uint32_t>& songs = lib.albums()[static_cast<std::size_t>(a)].tracks;
            int disc = songs.empty() ? 1 : lib.discOf(songs.front());
            const bool startsLate = disc > 1;  // (only the second disc is there: it says so)
            for (uint32_t t : songs) {
                const int d = lib.discOf(t);
                if (d != disc || (count() == 0 && startsLate)) lines_.push_back({LineKind::Heading, count(), 0, "Disc " + std::to_string(d)});
                disc = d;
                lines_.push_back({LineKind::Song, count(), 1, {}});
                addSong(t);
            }
            break;
        }
        case Page::Kind::Playlist: {
            const PlaylistInfo* list = playlist(p.id);
            if (!list) break;
            for (std::size_t i = 0; i < list->songs.size(); ++i) {
                lines_.push_back({LineKind::Song, count(), 1, {}});
                items_.push_back({ItemKind::PlaylistSong, static_cast<uint32_t>(i), pathKey(list->songs[i].path)});
                songTracks_.push_back(lib.find(list->songs[i].path));
            }
            break;
        }
        case Page::Kind::Artist: {
            const int a = artistIndex(p.id);
            if (a < 0) break;
            const std::vector<uint32_t>& albums = lib.artists()[static_cast<std::size_t>(a)].albums;
            for (uint32_t i : albums) items_.push_back({ItemKind::Album, i, lib.albums()[i].id});
            const std::vector<uint32_t> all = artistTracks(lib, a);
            anyReachable_ = std::any_of(all.begin(), all.end(), [&](uint32_t t) { return snap_->available(t); });
            cards(0);
            const std::vector<uint32_t> more = alsoOn(lib, a);
            if (!more.empty()) lines_.push_back({LineKind::Heading, count(), 0, albums.empty() ? "Songs" : "Also on"});
            for (uint32_t t : more) {
                lines_.push_back({LineKind::Song, count(), 1, {}});
                addSong(t);
            }
            break;
        }
    }
    const bool chosen = p.key != 0;
    if (chosen && !items_.empty()) {
        const auto same = [&](const Item& i) { return i.key == p.key; };
        if (p.focus < 0 || p.focus >= count() || !same(items_[static_cast<std::size_t>(p.focus)])) {
            if (const auto it = std::find_if(items_.begin(), items_.end(), same); it != items_.end()) {
                p.focus = static_cast<int>(it - items_.begin());
                p.firstLine = std::max(0, lineOf(p.focus) - p.above);
            }  // (gone: what took its place)
        }
        p.key = 0;
    }
    p.focus = std::clamp(p.focus, 0, std::max(0, count() - 1));
    p.firstLine = std::clamp(p.firstLine, 0, std::max(0, static_cast<int>(lines_.size()) - 1));
    // Recent starts on a cover, not on "Show all".
    if (p.kind == Page::Kind::Recent && !chosen && p.focus == 0 && indexAt(0, ItemKind::ShowAll) >= 0 && count() > 1) p.focus = 1;
    if (const int row = itemOfHit(p.button); row >= 0) p.button = p.kind == Page::Kind::Folders && row < count() ? p.button - row + p.focus : kHitNone;
}

void View::openSection(Section s) {
    section_ = sectionPos(s) >= 0 ? s : Section::Albums;
    pages_.assign(1, Page{});
    pages_.front().kind = rootPage(section_);
    sortSection();
    rebuild();
}

void View::refresh() {
    remember();
    const uint64_t key = pages_.back().key;
    sortSection();
    pages_.erase(std::remove_if(pages_.begin() + 1, pages_.end(), [&](const Page& p) { return gone(p); }), pages_.end());
    rebuild();
    Page& p = pages_.back();
    if (p.focus < static_cast<int>(items_.size()) && key != 0 && items_[static_cast<std::size_t>(p.focus)].key != key) p.focus = p.firstLine = 0;
}

void View::setSort(AlbumSort s) {
    sort_ = s;
    if (section_ != Section::Albums) return;
    sortSection();
    pages_.front().focus = pages_.front().firstLine = 0;
    pages_.front().key = 0;
    rebuild();
}

void View::setPlaylistSort(AlbumSort s) {
    playlistSort_ = s == AlbumSort::Newest ? s : AlbumSort::Name;
    if (section_ != Section::Playlists) return;
    sortSection();
    pages_.front().focus = pages_.front().firstLine = 0;
    pages_.front().key = 0;
    rebuild();
}

void View::enter(Page p) {
    remember();
    // Back to a page that is open already (album > artist > the same album): not a longer and longer path.
    for (std::size_t i = 1; i < pages_.size(); ++i) {
        if (pages_[i].kind == p.kind && pages_[i].id == p.id) {
            pages_.resize(i + 1);
            rebuild();
            return;
        }
    }
    pages_.push_back(p);
    rebuild();
}

bool View::open(Page::Kind kind, uint64_t id) {
    Page p;
    p.kind = kind;
    p.id = id;
    if (!snap_ || gone(p)) return false;
    enter(p);
    return true;
}

bool View::openAlbum(uint64_t id) { return open(Page::Kind::Album, id); }
bool View::openArtist(uint64_t id) { return open(Page::Kind::Artist, id); }
bool View::openPlaylist(uint64_t id) { return open(Page::Kind::Playlist, id); }

bool View::openShowAll(int item) {
    const int which = indexAt(item, ItemKind::ShowAll);
    return which >= 0 && open(which == 0 ? Page::Kind::RecentlyPlayed : Page::Kind::RecentlyAdded, 0);
}

bool View::back() {
    if (pages_.size() <= 1) return false;
    pages_.pop_back();
    rebuild();
    return true;
}

void View::openCrumb(int level) {
    const std::size_t keep = static_cast<std::size_t>(std::max(1, level));  // "Music" and the section: its own page
    if (keep >= pages_.size()) return;
    pages_.resize(keep);
    rebuild();
}

// ---------------------------------------------------------------------------
// View: lines and focus

float View::lineHeight(const Line& l, float textScale) const {
    switch (l.kind) {
        case LineKind::Cards: return pages_.back().kind == Page::Kind::Recent ? kRecentPitch : kCardPitch;
        case LineKind::Artist: return kArtistPitch;
        case LineKind::Song: return songPitch(textScale);
        case LineKind::Heading: return tok::kTextCaption * textScale + 0.026f;
        case LineKind::Caption: return kCaptionBand;
        case LineKind::Folder: return kFolderPitch;
        case LineKind::Note: return tok::kTextCaption * textScale + 0.040f;
    }
    return 0.1f;
}

float View::lineNeed(const Line& l, float textScale) const {
    if (l.kind == LineKind::Cards) return isShortCards(pages_.back().kind) ? kRecentCardH : cardHeight(textScale);
    return l.kind == LineKind::Folder ? kFolderRowH : lineHeight(l, textScale);
}

int View::shownLines(int first, float textScale) const {
    float y = kTop;
    int n = 0;
    for (std::size_t i = static_cast<std::size_t>(std::max(0, first)); i < lines_.size(); ++i) {
        // (The last card line needs no gap below it.)
        if (y - lineNeed(lines_[i], textScale) < kBottom - 0.0005f) break;
        y -= lineHeight(lines_[i], textScale);
        ++n;
    }
    return std::max(n, lines_.empty() ? 0 : 1);
}

int View::lastFirst(float textScale) const {
    const int n = static_cast<int>(lines_.size());
    int first = std::max(0, n - 1);
    while (first > 0 && first - 1 + shownLines(first - 1, textScale) >= n) --first;
    return first;
}

int View::lineOf(int item) const {
    for (std::size_t i = 0; i < lines_.size(); ++i) {
        if (item >= lines_[i].first && item < lines_[i].first + lines_[i].count) return static_cast<int>(i);
    }
    return -1;
}

void View::ensureVisible(float textScale) {
    Page& p = pages_.back();
    p.firstLine = std::clamp(p.firstLine, 0, lastFirst(textScale));
    const int line = lineOf(p.focus);
    if (line < 0) return;
    if (line <= p.firstLine) {
        p.firstLine = line;
        // (The heading right above the first song comes along.)
        if (line > 0 && lines_[static_cast<std::size_t>(line - 1)].kind == LineKind::Heading) p.firstLine = line - 1;
    }
    while (p.firstLine < line && p.firstLine + shownLines(p.firstLine, textScale) <= line) ++p.firstLine;
}

// The page's own buttons, as rows from top to bottom (the same as addPageColumn and addEmptyPage).
std::vector<std::vector<int>> View::buttonRows(float textScale, bool musicOpen) const {
    std::vector<std::vector<int>> rows;
    const Page& p = pages_.back();
    if (isListPage(p.kind)) {
        if (linkArtist_ >= 0) rows.push_back({kHitArtistLink});
        if (pageBlocked()) {
            rows.push_back({kHitRetry});
        } else if (textScale > 1.4f) {
            rows.push_back({kHitPlay});
            rows.push_back({kHitShuffle});
        } else {
            rows.push_back({kHitPlay, kHitShuffle});
        }
        if (musicOpen) rows.push_back({kHitAddQueue, kHitMore});
        else rows.push_back({kHitMore});
    } else if (items_.empty() && snap_ && snap_->loaded && !(scan_.scanning && snap_->library->size() == 0) &&
               p.kind != Page::Kind::Playlists && p.kind != Page::Kind::Folders) {
        rows.push_back({kHitAddFolder, kHitCheckAgain});
    }
    return rows;
}

Edge View::moveFocus(int dx, int dy, float textScale, bool musicOpen) {
    Page& p = pages_.back();
    const int count = static_cast<int>(items_.size());
    if (p.kind == Page::Kind::Folders && count > 0) {
        // Each row: the folder, then its buttons.
        const auto retry = [&](int item) {
            const MusicRootState s = snap_->roots[items_[static_cast<std::size_t>(item)].index].state;
            return s == MusicRootState::Unavailable || s == MusicRootState::NeedsLogin;
        };
        const bool onRetry = p.button >= kHitItemRetry, onRemove = p.button >= kHitItemRemove && !onRetry;
        if (dy != 0) {
            if (p.focus + dy < 0) return Edge::Up;
            p.focus = std::min(p.focus + dy, count - 1);
            if (onRetry && retry(p.focus)) p.button = kHitItemRetry + p.focus;
            else p.button = onRetry || onRemove ? kHitItemRemove + p.focus : kHitNone;
        }
        if (dx > 0) p.button = p.button == kHitNone && retry(p.focus) ? kHitItemRetry + p.focus : kHitItemRemove + p.focus;
        if (dx < 0) {
            if (p.button == kHitNone) return Edge::Left;
            p.button = onRemove && retry(p.focus) ? kHitItemRetry + p.focus : kHitNone;
        }
        ensureVisible(textScale);
        return Edge::None;
    }
    const std::vector<std::vector<int>> rows = buttonRows(textScale, musicOpen);
    if (p.button != kHitNone || (items_.empty() && !rows.empty())) {
        int row = -1, col = 0;
        for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
            for (int c = 0; c < static_cast<int>(rows[static_cast<std::size_t>(r)].size()); ++c) {
                if (rows[static_cast<std::size_t>(r)][static_cast<std::size_t>(c)] == p.button) {
                    row = r;
                    col = c;
                }
            }
        }
        if (rows.empty()) {
            p.button = kHitNone;
            return Edge::None;
        }
        if (row < 0) row = linkArtist_ >= 0 && rows.size() > 1 ? 1 : 0;  // (gone meanwhile: the Play row)
        if (dy != 0) {
            if (dy < 0 && row == 0) return Edge::Up;
            row = std::clamp(row + dy, 0, static_cast<int>(rows.size()) - 1);
            col = std::min(col, static_cast<int>(rows[static_cast<std::size_t>(row)].size()) - 1);
        }
        if (dx < 0) {
            if (col == 0) return Edge::Left;
            --col;
        } else if (dx > 0) {
            if (col + 1 < static_cast<int>(rows[static_cast<std::size_t>(row)].size())) {
                ++col;
            } else if (!items_.empty()) {  // over to the songs: the focused one if it is on view, else the first there
                p.button = kHitNone;
                const int line = lineOf(p.focus);
                if (line < p.firstLine || line >= p.firstLine + shownLines(p.firstLine, textScale)) {
                    for (int l = p.firstLine; l < static_cast<int>(lines_.size()); ++l) {
                        if (lines_[static_cast<std::size_t>(l)].count > 0) {
                            p.focus = lines_[static_cast<std::size_t>(l)].first;
                            break;
                        }
                    }
                }
                return Edge::None;
            }
        }
        p.button = rows[static_cast<std::size_t>(row)][static_cast<std::size_t>(col)];
        return Edge::None;
    }
    const int line = lineOf(p.focus);
    if (line < 0) return dx < 0 ? Edge::Left : (dy < 0 ? Edge::Up : Edge::None);
    // (A caption's "Show all" is at its right end.)
    const bool onCaption = lines_[static_cast<std::size_t>(line)].kind == LineKind::Caption;
    const int col = onCaption ? kCardColumns - 1 : p.focus - lines_[static_cast<std::size_t>(line)].first;
    if (dy != 0) {
        // Down goes from cards to cards; "Show all" is met on the way up.
        const auto skipped = [&](int l) {
            const Line& to = lines_[static_cast<std::size_t>(l)];
            return to.count == 0 || (dy > 0 && to.kind == LineKind::Caption);
        };
        int l = line + dy;
        while (l >= 0 && l < static_cast<int>(lines_.size()) && skipped(l)) l += dy;
        if (l < 0) {
            if (p.firstLine > 0) p.firstLine = 0;  // (a heading above the first song)
            return Edge::Up;
        }
        if (l < static_cast<int>(lines_.size())) {
            const Line& to = lines_[static_cast<std::size_t>(l)];
            p.focus = to.first + std::min(col, to.count - 1);
        }
    }
    if (dx < 0) {
        if (!onCaption && col > 0) --p.focus;
        else if (isListPage(p.kind)) p.button = pageBlocked() ? kHitRetry : kHitPlay;
        else return Edge::Left;
    } else if (dx > 0 && !onCaption && col + 1 < lines_[static_cast<std::size_t>(line)].count) {
        ++p.focus;
    }
    ensureVisible(textScale);
    return Edge::None;
}

void View::focusHit(int hit) {
    Page& p = pages_.back();
    if (const int i = itemOfHit(hit); i >= 0) {
        if (i >= static_cast<int>(items_.size())) return;
        p.focus = i;
        p.button = hit >= kHitItemRemove ? hit : kHitNone;
    } else if (hit >= kHitPlay && hit <= kHitRetry && p.kind != Page::Kind::Artist) {
        p.button = hit;
    }
}

void View::scrollTo(float frac, float textScale) {
    Page& p = pages_.back();
    const int last = lastFirst(textScale);
    if (last <= 0) return;
    p.firstLine = static_cast<int>(std::lround(std::clamp(frac, 0.0f, 1.0f) * static_cast<float>(last)));  // (as in Files)
    const int end = p.firstLine + shownLines(p.firstLine, textScale);
    const int line = lineOf(p.focus);
    if (line >= p.firstLine && line < end) return;
    const int col = line >= 0 ? p.focus - lines_[static_cast<std::size_t>(line)].first : 0;
    int l = line < p.firstLine ? p.firstLine : end - 1;
    const int dir = line < p.firstLine ? 1 : -1;
    while (l >= p.firstLine && l < end && lines_[static_cast<std::size_t>(l)].count == 0) l += dir;
    if (l >= p.firstLine && l < end) {
        p.focus = lines_[static_cast<std::size_t>(l)].first + std::min(col, lines_[static_cast<std::size_t>(l)].count - 1);
        if (itemOfHit(p.button) >= 0) p.button = kHitNone;
    }
}

int View::focusedItem() const { return pages_.back().button == kHitNone ? subjectItem() : -1; }

int View::subjectItem() const {
    const Page& p = pages_.back();
    if (p.button != kHitNone && itemOfHit(p.button) < 0) return -1;
    return p.focus >= 0 && p.focus < static_cast<int>(items_.size()) ? p.focus : -1;
}

int View::indexAt(int item, ItemKind kind) const {
    if (item < 0 || item >= static_cast<int>(items_.size())) return -1;
    const Item& i = items_[static_cast<std::size_t>(item)];
    return i.kind == kind ? static_cast<int>(i.index) : -1;
}

const PlaylistInfo* View::playlistAt(int item) const {
    const int i = indexAt(item, ItemKind::Playlist);
    return i >= 0 && playlists_ ? &playlists_->lists[static_cast<std::size_t>(i)] : nullptr;
}

int View::pageAlbum() const { return snap_ && page().kind == Page::Kind::Album ? albumIndex(page().id) : -1; }

int View::pageArtist() const { return snap_ && page().kind == Page::Kind::Artist ? artistIndex(page().id) : -1; }

const PlaylistInfo* View::pagePlaylist() const { return page().kind == Page::Kind::Playlist ? playlist(page().id) : nullptr; }

bool View::playlistSongAvailable(const PlaylistSong& s) const {
    if (s.missing || !snap_) return false;
    const int t = snap_->library->find(s.path);
    return t < 0 || snap_->available(static_cast<uint32_t>(t));
}

int View::blockedRoot() const {
    const int a = pageAlbum();
    if (a < 0 || !albumOffline(static_cast<uint32_t>(a))) return -1;
    const int root = snap_->albumState(static_cast<uint32_t>(a)).root;
    return root >= 0 && root < static_cast<int>(snap_->roots.size()) ? root : -1;
}

bool View::pageBlocked() const {
    if (blockedRoot() >= 0) return true;
    const PlaylistInfo* p = pagePlaylist();
    return p && !p->available && !p->pending;
}

std::vector<uint32_t> View::songsAround(int item, int& at) const {
    at = -1;
    std::vector<uint32_t> songs;
    if (trackAt(item) < 0) return songs;
    for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
        if (items_[static_cast<std::size_t>(i)].kind != ItemKind::Song) continue;
        if (i == item) at = static_cast<int>(songs.size());
        songs.push_back(items_[static_cast<std::size_t>(i)].index);
    }
    return songs;
}

// ---------------------------------------------------------------------------
// View: the frame

bool View::albumOffline(uint32_t album) const { return snap_->albumState(album).available == MusicAvailability::None; }

const View::PlaylistFacts& View::factsOf(const PlaylistInfo& p) const {
    const auto [it, fresh] = facts_.try_emplace(p.id);
    PlaylistFacts& f = it->second;
    if (!fresh) return f;
    const MusicLibrary& lib = *snap_->library;
    bool all = true;
    for (const PlaylistSong& s : p.songs) {
        const int t = lib.find(s.path);
        const double length = t >= 0 && lib.track(static_cast<uint32_t>(t)).duration > 0.0 ? lib.track(static_cast<uint32_t>(t)).duration : s.length;
        if (length > 0.0) f.length += length;
        else all = false;
        if (t < 0 || f.covers.size() >= 4) continue;
        const MusicAlbum& a = lib.albums()[lib.albumOf(static_cast<uint32_t>(t))];
        if (a.cover.empty()) continue;
        std::string key = MusicRowCovers::albumCoverKey(a.cover, a.coverStamp);
        if (key.empty() || std::find(f.coverKeys.begin(), f.coverKeys.end(), key) != f.coverKeys.end()) continue;
        f.coverKeys.push_back(std::move(key));
        f.covers.push_back({a.cover, a.coverIsTrack});
    }
    if (!all) f.length = 0.0;
    return f;
}

namespace {
void setCover(Element& e, const MusicAlbum& a) {
    e.coverKey = MusicRowCovers::albumCoverKey(a.cover, a.coverStamp);
    e.cover = a.cover;
    e.coverIsTrack = a.coverIsTrack;
}
}  // namespace

// Four different covers make one picture; with fewer the first one stands for the playlist.
void View::setPlaylistCover(Element& e, const PlaylistFacts& facts) {
    if (facts.covers.empty()) return;
    if (facts.covers.size() == 4) {
        e.coverKey = MusicRowCovers::mosaicKey(facts.coverKeys);
        e.parts = facts.covers;
        return;
    }
    e.coverKey = facts.coverKeys.front();
    e.cover = facts.covers.front().cover;
    e.coverIsTrack = facts.covers.front().coverIsTrack;
}

void View::addAlbumElement(Frame& f, const Rect& r, int item, const FrameInput& in) const {
    const uint32_t ai = items_[static_cast<std::size_t>(item)].index;
    const MusicAlbum& a = snap_->library->albums()[ai];
    const Page::Kind page = pages_.back().kind;
    Element e;
    e.kind = Element::Kind::Card;
    e.r = r;
    e.hit = kHitItem + item;
    e.picture = {r.cx, r.top() - 0.010f - 0.5f * kCardCover, 0.5f * kCardCover, 0.5f * kCardCover};
    e.title = a.title;
    e.line2 = artistName(a.artist);
    if (page != Page::Kind::Recent) {
        e.line3 = joinDot({yearText(a.year), countText(a.tracks.size(), "song", "songs")});
        if (in.textScale > 1.4f && a.year > 0) e.line3 = yearText(a.year);  // (both do not fit in large text)
    }
    e.offline = e.dimmed = albumOffline(ai);
    if (e.offline) e.tag = "Offline";
    setCover(e, a);
    e.coverSlot = item % kCoverSlots;
    e.focused = focusedItem() == item;
    if (!e.offline) {  // (there on every card for the laser; drawn on the one in focus or under it)
        const float h = 0.5f * kPlayButton;
        e.action = {e.picture.right() - 0.010f - h, e.picture.bottom() + 0.010f + h, h, h};
        e.actionHit = kHitItemPlay + item;
    }
    if (e.focused) {
        f.focusedName = joinDot({a.title, e.line2});
        f.enterLabel = "Open";
    }
    f.elements.push_back(std::move(e));
}

void View::addPlaylistElement(Frame& f, const Rect& r, int item, const FrameInput&) const {
    const PlaylistInfo& p = *playlistAt(item);
    const PlaylistFacts& facts = factsOf(p);
    Element e;
    e.kind = Element::Kind::Card;
    e.r = r;
    e.hit = kHitItem + item;
    e.picture = {r.cx, r.top() - 0.010f - 0.5f * kCardCover, 0.5f * kCardCover, 0.5f * kCardCover};
    e.title = p.name;
    e.offline = e.dimmed = !p.available && !p.pending;
    const std::string songs = countText(p.songs.size(), "song", "songs");
    if (e.offline) e.line2 = p.path[0] == '/' ? "File not found" : "Not reachable";
    else if (p.pending) e.line2 = "Not read yet";
    else e.line2 = pages_.back().kind == Page::Kind::Playlists ? joinDot({songs, totalText(facts.length)}) : joinDot({"Playlist", songs});
    e.tag = e.offline ? "Unavailable" : (p.linked ? "Linked" : "");
    setPlaylistCover(e, facts);
    e.coverSlot = item % kCoverSlots;
    e.focused = focusedItem() == item;
    if (!e.offline && !p.pending && !p.songs.empty()) {
        const float h = 0.5f * kPlayButton;
        e.action = {e.picture.right() - 0.010f - h, e.picture.bottom() + 0.010f + h, h, h};
        e.actionHit = kHitItemPlay + item;
    }
    if (e.focused) {
        f.focusedName = p.name;
        f.enterLabel = "Open";
    }
    f.elements.push_back(std::move(e));
}

void View::addSongElement(Frame& f, const Rect& r, int item, const FrameInput& in) const {
    const MusicLibrary& lib = *snap_->library;
    const uint32_t ti = items_[static_cast<std::size_t>(item)].index;
    const MusicTrack& t = lib.track(ti);
    const MusicAlbum& a = lib.albums()[lib.albumOf(ti)];
    Element e;
    e.kind = Element::Kind::SongRow;
    e.r = r;
    e.hit = kHitItem + item;
    const bool own = pages_.back().kind == Page::Kind::Album;
    e.number = own ? std::to_string(t.track > 0 ? t.track : item + 1) : std::string();
    e.title = t.title;
    e.line2 = own ? guestText(t, a) : a.title;
    e.length = lengthText(t.duration);
    e.dimmed = !snap_->available(ti);
    e.playing = !in.playing.empty() && t.path == in.playing;
    e.paused = e.playing && in.playingPaused;
    e.focused = focusedItem() == item;
    if (in.musicOpen && !e.dimmed) {
        e.action = {r.right() - 0.036f, r.cy, kQueueBtnHalf, kQueueBtnHalf};
        e.actionHit = kHitItemQueue + item;
    }
    if (e.focused) {
        f.focusedName = joinDot({t.title, artistName(t.artist)});
        f.enterLabel = e.dimmed ? "" : "Play";
    }
    f.elements.push_back(std::move(e));
}

void View::addPlaylistSongElement(Frame& f, const Rect& r, int item, const FrameInput& in) const {
    const PlaylistInfo* list = pagePlaylist();
    if (!list) return;
    const std::size_t k = items_[static_cast<std::size_t>(item)].index;
    const PlaylistSong& s = list->songs[k];
    const MusicLibrary& lib = *snap_->library;
    const int ti = songTracks_[k];
    const MusicTrack* t = ti >= 0 ? &lib.track(static_cast<uint32_t>(ti)) : nullptr;
    Element e;
    e.kind = Element::Kind::SongRow;
    e.r = r;
    e.hit = kHitItem + item;
    e.number = std::to_string(item + 1);
    const float half = std::min(0.024f, r.hh - 0.006f);
    e.picture = {r.left() + 0.012f + songNumberWidth(in.textScale) + 0.008f + half, r.cy, half, half};
    e.title = t ? t->title : s.title;
    e.line2 = t ? t->artist : std::string();
    if (t) setCover(e, lib.albums()[lib.albumOf(static_cast<uint32_t>(ti))]);
    e.coverSlot = 1 + item % (kCoverSlots - 1);
    e.length = lengthText(t && t->duration > 0.0 ? t->duration : s.length);
    e.dimmed = s.missing || !list->available || (ti >= 0 && !snap_->available(static_cast<uint32_t>(ti)));
    e.playing = !in.playing.empty() && s.path == in.playing;
    e.paused = e.playing && in.playingPaused;
    e.focused = focusedItem() == item;
    if (in.musicOpen && !e.dimmed) {
        e.action = {r.right() - 0.036f, r.cy, kQueueBtnHalf, kQueueBtnHalf};
        e.actionHit = kHitItemQueue + item;
    }
    if (e.focused) {
        f.focusedName = joinDot({e.title, e.line2});
        f.enterLabel = e.dimmed ? "" : "Play";
    }
    f.elements.push_back(std::move(e));
}

void View::addArtistElement(Frame& f, float top, float h, int item) const {
    const MusicLibrary& lib = *snap_->library;
    const MusicArtist& a = lib.artists()[items_[static_cast<std::size_t>(item)].index];
    Element e;
    e.kind = Element::Kind::ArtistRow;
    e.r = {0.5f * (kLeft + kRight), top - 0.5f * h, 0.5f * (kRight - kLeft), 0.040f};
    e.hit = kHitItem + item;
    e.picture = {e.r.left() + 0.050f, e.r.cy, 0.033f, 0.033f};
    e.title = artistName(a.name);
    e.line2 = joinDot({a.albums.empty() ? std::string() : countText(a.albums.size(), "album", "albums"),
                       countText(a.tracks.size(), "song", "songs")});
    // The picture of the newest album (of the first one that has any).
    for (uint32_t ai : a.albums) {
        if (lib.albums()[ai].cover.empty()) continue;
        setCover(e, lib.albums()[ai]);
        break;
    }
    e.coverSlot = item % kCoverSlots;
    e.focused = focusedItem() == item;
    if (e.focused) {
        f.focusedName = e.title;
        f.enterLabel = "Open";
    }
    f.elements.push_back(std::move(e));
}

void View::addFolderElements(Frame& f, float top, int item, const FrameInput& in) const {
    const MusicRoot& root = snap_->roots[items_[static_cast<std::size_t>(item)].index];
    const bool share = root.path[0] != '/';
    MusicRootProgress now;
    if (roots_) {
        const auto it = std::find_if(roots_->begin(), roots_->end(), [&](const MusicRootProgress& p) { return p.path == root.path; });
        if (it != roots_->end()) now = *it;
    }
    Element e;
    e.kind = Element::Kind::FolderRow;
    e.r = {0.5f * (kLeft + kRight), top - 0.5f * kFolderRowH, 0.5f * (kRight - kLeft), 0.5f * kFolderRowH};
    e.hit = kHitItem + item;
    e.icon = share ? Element::Icon::Share : Element::Icon::Folder;
    e.title = folderName(root.path);
    e.line2 = folderPlace(root.path, in.placeName);
    e.line3 = countText(static_cast<std::size_t>(std::max(0, root.tracks)), "song", "songs");
    const bool blocked = root.state == MusicRootState::Unavailable || root.state == MusicRootState::NeedsLogin;
    if (now.waiting) {
        e.status = "Waiting while you play from it";
    } else if (now.scanning && now.toRead > 0) {
        e.status = "Reading: " + thousands(static_cast<std::size_t>(std::max(0, now.read))) + " of " + thousands(static_cast<std::size_t>(now.toRead));
        e.progress = std::clamp(static_cast<float>(now.read) / static_cast<float>(now.toRead), 0.0f, 1.0f);
    } else if (now.scanning) {
        e.status = now.firstScan ? "Reading..." : "Checking...";
    } else if (blocked) {
        e.status = root.state == MusicRootState::NeedsLogin ? "Sign-in needed" : (share ? "Not reachable" : "Not connected");
        e.warn = true;
    } else {
        e.status = checkedText(now.lastChecked, in.now != 0 ? in.now : static_cast<int64_t>(std::time(nullptr)));
    }
    e.focused = focusedItem() == item;
    if (e.focused) f.enterLabel = "Open";
    const Rect r = e.r;
    f.elements.push_back(std::move(e));
    const float hw = 0.095f * std::clamp(in.textScale, 1.0f, 1.15f);
    const auto button = [&](float right, float hw, int hit, const char* text) {
        Element b;
        b.kind = Element::Kind::Button;
        b.r = {right - hw, r.cy, hw, tok::kCtlS};
        b.hit = hit;
        b.title = text;
        b.focused = pages_.back().button == hit;
        if (b.focused) f.enterLabel = text;
        f.elements.push_back(std::move(b));
    };
    const float right = r.right() - 0.020f;
    if (blocked) {
        // ("Sign In" is short: its state, "Sign-in needed", gets the room.)
        const bool login = root.state == MusicRootState::NeedsLogin;
        button(right - 2.0f * hw - 0.014f, login ? 0.8f * hw : hw, kHitItemRetry + item, login ? "Sign In" : "Try Again");
    }
    button(right, hw, kHitItemRemove + item, "Remove");
}

void View::addPageColumn(Frame& f, const FrameInput& in) const {
    const int ai = pageAlbum();
    const PlaylistInfo* list = pagePlaylist();
    if (ai < 0 && !list) return;
    const MusicAlbum* a = ai >= 0 ? &snap_->library->albums()[static_cast<std::size_t>(ai)] : nullptr;
    const float ts = in.textScale;
    const int button = pages_.back().button;
    const float hh = tok::kCtlM;
    auto add = [&](Element::Kind kind, Rect r, int hit, std::string title, Element::Icon icon = Element::Icon::None) -> Element& {
        Element e;
        e.kind = kind;
        e.r = r;
        e.hit = hit;
        e.title = std::move(title);
        e.icon = icon;
        e.focused = hit >= 0 && hit == button;
        f.elements.push_back(std::move(e));
        return f.elements.back();
    };
    const bool blocked = pageBlocked();
    bool offline = blocked || (a && albumOffline(static_cast<uint32_t>(ai)));
    if (list && !offline) offline = std::none_of(list->songs.begin(), list->songs.end(), [&](const PlaylistSong& s) { return playlistSongAvailable(s); });
    // From the bottom: the buttons.
    float y = kBottom + hh;
    if (in.musicOpen) {
        const float w = 2.0f * kColHw - 2.0f * hh - tok::kRowGap;
        add(Element::Kind::Button, {kColCx - kColHw + 0.5f * w, y, 0.5f * w, hh}, kHitAddQueue, "Add to Queue",
            Element::Icon::QueueAdd).dimmed = offline;
        add(Element::Kind::IconButton, {kColCx + kColHw - hh, y, hh, hh}, kHitMore, "", Element::Icon::More);
    } else {
        add(Element::Kind::Button, {kColCx, y, kColHw, hh}, kHitMore, "Options", Element::Icon::More);
    }
    y += 2.0f * hh + tok::kRowGap;
    float buttonsTop = 0.0f;
    if (blocked) {
        // It cannot be played: why, and the way to get it back.
        std::string why = "Not reachable";
        bool signIn = false;
        if (const int r = blockedRoot(); r >= 0) {
            const MusicRoot& root = snap_->roots[static_cast<std::size_t>(r)];
            signIn = root.state == MusicRootState::NeedsLogin;
            why = ts > 1.4f ? (signIn ? "Sign-in needed" : (root.path[0] == '/' ? "Not connected" : "Not reachable")) : blockedText(root, in.placeName);
        } else if (list) {
            why = list->path[0] == '/' ? "File not found" : (ts > 1.4f ? "Not reachable" : blockedText({list->path, MusicRootState::Unavailable, 0}, in.placeName));
        }
        Element& b = add(Element::Kind::Button, {kColCx, y, kColHw, hh}, kHitRetry, signIn ? "Sign In" : "Try Again", signIn ? Element::Icon::None : Element::Icon::Refresh);
        b.primary = true;
        const float lineH = tok::kTextCaption * ts * 1.40f;
        add(Element::Kind::Info, {kColCx, y + hh + 0.006f + 0.5f * lineH, kColHw, 0.5f * lineH}, kHitNone, why).warn = true;
        buttonsTop = y + hh + 0.006f + lineH;
    } else if (ts > 1.4f) {
        add(Element::Kind::Button, {kColCx, y, kColHw, hh}, kHitShuffle, "Shuffle", Element::Icon::Shuffle).dimmed = offline;
        y += 2.0f * hh + tok::kRowGap;
        Element& play = add(Element::Kind::Button, {kColCx, y, kColHw, hh}, kHitPlay, "Play", Element::Icon::Play);
        play.primary = true;
        play.dimmed = offline;
        buttonsTop = y + hh;
    } else {
        const float hw = 0.5f * (kColHw - 0.5f * tok::kRowGap);
        Element& play = add(Element::Kind::Button, {kColCx - kColHw + hw, y, hw, hh}, kHitPlay, "Play", Element::Icon::Play);
        play.primary = true;
        play.dimmed = offline;
        add(Element::Kind::Button, {kColCx + kColHw - hw, y, hw, hh}, kHitShuffle, "Shuffle", Element::Icon::Shuffle).dimmed = offline;
        buttonsTop = y + hh;
    }
    // The texts want their height; the cover takes what is left.
    const float titleH = tok::kTextLarge * ts * 1.30f;
    const float artistH = std::max(kMinTarget, tok::kTextSecondary * ts * 1.35f);
    const float infoH = tok::kTextCaption * ts * 1.40f;
    const float gap = 0.012f;
    const float room = kTop - buttonsTop - 2.0f * gap - titleH - artistH - infoH;
    const float cover = std::clamp(room, 0.12f, 0.360f);
    Element c;
    c.kind = Element::Kind::Cover;
    c.r = {kColCx, kTop - 0.5f * cover, 0.5f * cover, 0.5f * cover};
    c.picture = c.r;
    if (a) {
        setCover(c, *a);
    } else {
        setPlaylistCover(c, factsOf(*list));
    }
    c.coverSlot = 0;
    c.offline = c.dimmed = blocked;
    if (blocked) c.tag = a ? "Offline" : "Unavailable";
    f.elements.push_back(std::move(c));
    y = kTop - cover - gap - 0.5f * titleH;
    add(Element::Kind::Title, {kColCx, y, kColHw, 0.5f * titleH}, kHitNone, a ? a->title : list->name);
    y -= 0.5f * (titleH + artistH);
    const bool link = linkArtist_ >= 0;  // (Various Artists have no page)
    add(link ? Element::Kind::Link : Element::Kind::Info, {kColCx, y, kColHw, 0.5f * artistH - kHitPad},
        link ? kHitArtistLink : kHitNone, a ? artistName(a->artist) : (list->linked ? "Linked playlist" : "Playlist"));
    y -= 0.5f * (artistH + infoH);
    add(Element::Kind::Info, {kColCx, y, kColHw, 0.5f * infoH}, kHitNone,
        a ? joinDot({yearText(a->year), countText(a->tracks.size(), "song", "songs"), totalText(a->duration)})
          : joinDot({countText(list->songs.size(), "song", "songs"), totalText(factsOf(*list).length)}));
}

void View::addHeader(Frame& f, const FrameInput& in) const {
    const Page& p = pages_.back();
    float x = kHeaderBtnL;
    auto add = [&](float w, int hit, const char* text, Element::Icon icon) -> Element& {
        Element e;
        e.kind = hit == kHitMore ? Element::Kind::IconButton : Element::Kind::Button;
        e.r = {x + 0.5f * w, kHeaderY, 0.5f * w, tok::kCtlS};
        e.hit = hit;
        e.title = text;
        e.icon = icon;
        x += w + tok::kRowGap;
        f.elements.push_back(std::move(e));
        return f.elements.back();
    };
    const float k = std::clamp(in.textScale, 1.0f, 1.35f);
    if ((p.kind == Page::Kind::Albums || p.kind == Page::Kind::Playlists) && !items_.empty()) {
        static const char* const kNames[3] = {"Name", "Artist", "Newest"};
        const bool playlists = p.kind == Page::Kind::Playlists;
        const float segW = kSortSegW * std::clamp(in.textScale / 1.2f, 1.0f, 1.40f);  // ("Newest" in large text)
        for (int s = 0; s < 3; ++s) {
            if (playlists && s == static_cast<int>(AlbumSort::Artist)) continue;
            Element e;
            e.kind = Element::Kind::SortSegment;
            e.r = {x + 0.5f * segW, kHeaderY, 0.5f * segW, tok::kCtlS};
            e.hit = kHitSortFirst + s;
            e.title = kNames[s];
            e.selected = s == static_cast<int>(playlists ? playlistSort_ : sort_);
            f.elements.push_back(std::move(e));
            x += segW;
        }
    } else if (p.kind == Page::Kind::Folders) {
        add(0.225f * k, kHitAddFolder, "Add Folder", Element::Icon::AddFolder);
    } else if (p.kind == Page::Kind::Artist) {
        Element& play = add(0.150f * k, kHitPlay, "Play", Element::Icon::Play);
        play.primary = true;
        play.dimmed = !anyReachable_;
        add(0.170f * k, kHitShuffle, "Shuffle", Element::Icon::Shuffle).dimmed = !anyReachable_;
        if (in.musicOpen) add(0.225f * k, kHitAddQueue, "Add to Queue", Element::Icon::QueueAdd).dimmed = !anyReachable_;
        add(2.0f * tok::kCtlS, kHitMore, "", Element::Icon::More);
    }
}

void View::addEmptyPage(Frame& f, const FrameInput& in) {
    Page& p = pages_.back();
    const float cx = 0.5f * (kLeft + kRight);
    const auto icon = [&] {
        Element e;
        e.kind = Element::Kind::EmptyIcon;
        e.r = {cx, 0.120f, 0.075f, 0.075f};
        f.elements.push_back(std::move(e));
    };
    if (p.kind == Page::Kind::Playlists) {
        if (!playlists_ || !playlists_->loaded) {
            f.message = "Reading your playlists";
            return;
        }
        icon();
        f.message = "No playlists yet";
        f.messageLine = "Play some music and choose Save as new in the queue.";
        return;
    }
    if (p.kind == Page::Kind::Folders) {
        if (!snap_->loaded) return;
        icon();
        f.message = "No folders";
        f.messageLine = "Add a folder of this headset, a drive or a network share.";
        return;
    }
    const std::vector<std::vector<int>> rows = buttonRows(in.textScale, in.musicOpen);
    if (rows.empty()) {
        f.message = "Reading your music";
        f.messageLine = "Albums show up here as they are found.";
        return;
    }
    icon();
    f.message = "No music yet";
    f.messageLine = "Copy songs into the Music folder of this headset,";
    f.messageLine2 = "or add a folder from a drive or a network share.";
    if (p.button != kHitCheckAgain) p.button = kHitAddFolder;
    const float hw = 0.135f * std::clamp(in.textScale, 1.0f, 1.25f), gap = 0.5f * tok::kRowGap;
    for (const int hit : rows.front()) {
        const bool addFolder = hit == kHitAddFolder;
        Element b;
        b.kind = Element::Kind::Button;
        b.r = {addFolder ? cx - gap - hw : cx + gap + hw, -0.215f, hw, tok::kCtlL};
        b.hit = hit;
        b.title = addFolder ? "Add Folder" : "Check Again";
        b.icon = addFolder ? Element::Icon::AddFolder : Element::Icon::Refresh;
        b.primary = addFolder;
        b.focused = hit == p.button;
        if (b.focused) f.enterLabel = b.title;
        f.elements.push_back(std::move(b));
    }
}

Frame View::frame(const FrameInput& in) {
    Frame f;
    f.visible = true;
    f.sectionPos = std::max(0, sectionPos(section_));
    f.crumbs = {"Music", sectionName(section_)};
    if (!snap_) return f;
    const MusicLibrary& lib = *snap_->library;
    for (std::size_t i = 1; i < pages_.size(); ++i) {
        const Page& pg = pages_[i];
        std::string name;
        if (pg.kind == Page::Kind::Album) {
            if (const int a = albumIndex(pg.id); a >= 0) name = lib.albums()[static_cast<std::size_t>(a)].title;
        } else if (pg.kind == Page::Kind::Playlist) {
            if (const PlaylistInfo* l = playlist(pg.id)) name = l->name;
        } else if (pg.kind == Page::Kind::RecentlyPlayed || pg.kind == Page::Kind::RecentlyAdded) {
            name = pg.kind == Page::Kind::RecentlyPlayed ? "Recently played" : "Recently added";
        } else {
            const int a = artistIndex(pg.id);
            name = artistName(a >= 0 ? lib.artists()[static_cast<std::size_t>(a)].name : std::string());
        }
        f.crumbs.push_back(std::move(name));
    }

    Page& p = pages_.back();
    const int count = static_cast<int>(items_.size());
    if (p.kind == Page::Kind::Folders) {
        if (count > 0) f.focusedName = joinDot({countText(static_cast<std::size_t>(count), "folder", "folders"), countText(lib.size(), "song", "songs")});
    } else {
        f.status = scanText(scan_, roots_.get());
    }
    if (items_.empty() && isSectionPage(p.kind)) {
        addHeader(f, in);
        addEmptyPage(f, in);
        return f;
    }
    // A button that is not there any more (the music was closed, the share came back): the one in its place.
    if (p.button != kHitNone && itemOfHit(p.button) < 0) {
        const std::vector<std::vector<int>> rows = buttonRows(in.textScale, in.musicOpen);
        const bool there = std::any_of(rows.begin(), rows.end(), [&](const std::vector<int>& r) { return std::find(r.begin(), r.end(), p.button) != r.end(); });
        if (!there) p.button = rows.empty() ? kHitNone : (p.button == kHitAddQueue ? kHitMore : (pageBlocked() ? kHitRetry : kHitPlay));
    } else if (p.button >= kHitItemRetry) {
        const MusicRootState s = snap_->roots[items_[static_cast<std::size_t>(p.focus)].index].state;
        if (s != MusicRootState::Unavailable && s != MusicRootState::NeedsLogin) p.button = kHitNone;
    }
    if (items_.empty() && p.button == kHitNone) p.button = pageBlocked() ? kHitRetry : kHitMore;  // (a playlist without songs)
    addHeader(f, in);

    p.firstLine = std::clamp(p.firstLine, 0, lastFirst(in.textScale));
    const int shown = shownLines(p.firstLine, in.textScale);
    f.first = p.firstLine;
    f.perPage = shown;
    f.total = static_cast<int>(lines_.size());
    const float songL = isListPage(p.kind) ? kSongL : kLeft;
    f.songDividerL = songL;
    f.songDividerR = kSongR;
    if (isListPage(p.kind)) {
        f.divider = true;
        addPageColumn(f, in);
    }
    if (const PlaylistInfo* list = pagePlaylist(); list && list->songs.empty()) {
        Element e;
        e.kind = Element::Kind::Info;
        e.r = {0.5f * (kSongL + kSongR), kTop - 0.060f, 0.5f * (kSongR - kSongL), 0.030f};
        e.title = list->pending ? "Reading the playlist..." : (list->available ? "There are no songs in this playlist." : "The playlist file can't be read right now.");
        f.elements.push_back(std::move(e));
    }
    int firstItem = -1, endItem = 0;
    float y = kTop;
    for (int l = p.firstLine; l < p.firstLine + shown && l < static_cast<int>(lines_.size()); ++l) {
        const Line& line = lines_[static_cast<std::size_t>(l)];
        const float h = lineHeight(line, in.textScale);
        if (line.count > 0) {
            if (firstItem < 0) firstItem = line.first;
            endItem = line.first + line.count;
        }
        switch (line.kind) {
            case LineKind::Cards: {
                const float ch = lineNeed(line, in.textScale);
                for (int c = 0; c < line.count; ++c) {
                    const Rect r{kLeft + 0.5f * kCardW + static_cast<float>(c) * (kCardW + kCardGap), y - 0.5f * ch, 0.5f * kCardW,
                                 0.5f * ch};
                    if (playlistAt(line.first + c)) addPlaylistElement(f, r, line.first + c, in);
                    else addAlbumElement(f, r, line.first + c, in);
                }
                break;
            }
            case LineKind::Artist: addArtistElement(f, y, h, line.first); break;
            case LineKind::Folder: addFolderElements(f, y, line.first, in); break;
            case LineKind::Song: {
                const Rect r{0.5f * (songL + kSongR), y - 0.5f * h, 0.5f * (kSongR - songL), 0.5f * h};
                if (playlistSongAt(line.first) >= 0) addPlaylistSongElement(f, r, line.first, in);
                else addSongElement(f, r, line.first, in);
                break;
            }
            case LineKind::Heading:
            case LineKind::Caption:
            case LineKind::Note: {
                Element e;
                e.kind = line.kind == LineKind::Note ? Element::Kind::Info : Element::Kind::Heading;
                e.r = {0.5f * (songL + kSongR), y - 0.5f * h, 0.5f * (kSongR - songL), 0.5f * h};
                e.title = line.text;
                const float hw = 0.060f * std::clamp(in.textScale, 1.0f, 1.35f);
                const bool button = line.kind == LineKind::Caption && line.count > 0;
                if (button) e.r = {0.5f * (songL + kRight - 2.0f * hw - 0.02f), e.r.cy, 0.5f * (kRight - 2.0f * hw - 0.02f - songL), e.r.hh};
                f.elements.push_back(std::move(e));
                if (!button) break;
                Element b;
                b.kind = Element::Kind::Button;
                b.r = {kRight - hw, y - 0.5f * h + 0.002f, hw, 0.022f};
                b.hit = kHitItem + line.first;
                b.title = "Show all";
                b.focused = focusedItem() == line.first;
                if (b.focused) f.enterLabel = "Open";
                f.elements.push_back(std::move(b));
                break;
            }
        }
        y -= h;
    }
    if (p.button != kHitNone && itemOfHit(p.button) < 0) f.enterLabel = p.button == kHitArtistLink || p.button == kHitMore ? "Open" : "Select";
    if (firstItem >= 0 && p.kind != Page::Kind::Recent && p.kind != Page::Kind::Folders) {
        f.readout = thousands(static_cast<std::size_t>(firstItem) + 1) + "-" + thousands(static_cast<std::size_t>(endItem)) + " of " +
                    thousands(static_cast<std::size_t>(count));
    }
    return f;
}

// ---------------------------------------------------------------------------
// Texts and lists

std::string countText(std::size_t n, const char* one, const char* many) { return thousands(n) + " " + (n == 1 ? one : many); }

std::string lengthText(double seconds) {
    if (!(seconds > 0.0) || seconds > 1e7) return {};
    const long s = std::lround(seconds);
    char buf[32];
    if (s >= 3600) std::snprintf(buf, sizeof(buf), "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else std::snprintf(buf, sizeof(buf), "%ld:%02ld", s / 60, s % 60);
    return buf;
}

std::string totalText(double seconds) {
    if (!(seconds > 0.0) || seconds > 1e8) return {};
    const long m = std::max(1L, std::lround(seconds / 60.0));
    if (m < 60) return std::to_string(m) + " min";
    return std::to_string(m / 60) + " h" + (m % 60 ? " " + std::to_string(m % 60) + " min" : "");
}

std::string guestText(const MusicTrack& t, const MusicAlbum& a) {
    if (t.artist.empty() || t.artist == a.artist) return {};
    if (a.compilation || a.artist.empty()) return t.artist;
    const std::string mine = musicFold(a.artist), his = musicFold(t.artist);
    if (mine == his) return {};
    // "Glass Horizon feat. Mira Vale" on an album by Glass Horizon: only the guest. (Compared folded, cut by
    // the album artist's own length: the same letters.)
    if (his.rfind(mine, 0) == 0 && t.artist.size() > a.artist.size() && musicFold(t.artist.substr(0, a.artist.size())) == mine) {
        std::string rest = t.artist.substr(a.artist.size());
        const std::size_t b = rest.find_first_not_of(" ([,;");
        rest = b == std::string::npos ? std::string() : rest.substr(b);
        const std::string low = musicFold(rest);
        for (const char* word : {"featuring ", "feat. ", "feat ", "ft. ", "ft ", "with ", "& ", "and ", "x ", "/ "}) {
            if (low.rfind(word, 0) != 0) continue;
            rest = rest.substr(std::min(rest.size(), std::string_view(word).size()));
            while (!rest.empty() && (rest.back() == ')' || rest.back() == ']' || rest.back() == ' ')) rest.pop_back();
            return rest.empty() ? std::string() : "with " + rest;
        }
    }
    return t.artist;
}

std::string folderName(const std::string& root) {
    std::string name = root;
    while (name.size() > 1 && name.back() == '/') name.pop_back();
    return name.substr(name.find_last_of('/') + 1);
}

namespace {
std::string placeOf(const std::string& path, const std::function<std::string(const std::string&)>& placeName) {
    std::string name = placeName ? placeName(path) : std::string();
    if (!name.empty()) return name;
    if (path.empty() || path[0] == '/') return path.rfind("/run/media/", 0) == 0 ? "Removable drive" : "This headset";
    const std::size_t scheme = path.find("://");
    name = scheme == std::string::npos ? path : path.substr(scheme + 3);
    name = name.substr(0, name.find('/'));
    return name.substr(name.find_last_of('@') + 1);
}
}  // namespace

std::string folderPlace(const std::string& root, const std::function<std::string(const std::string&)>& placeName) {
    const std::string place = placeOf(root, placeName);
    return root.empty() || root[0] == '/' ? place : place + kDot + "network share";
}

std::string blockedText(const MusicRoot& root, const std::function<std::string(const std::string&)>& placeName) {
    const std::string place = placeOf(root.path, placeName);
    if (root.state == MusicRootState::NeedsLogin) return place + " needs a sign-in";
    return place + (!root.path.empty() && root.path[0] == '/' ? " is not connected" : " is not reachable");
}

std::string checkedText(int64_t at, int64_t now) {
    if (at <= 0) return "Not checked yet";
    const auto local = [](int64_t t) {
        const std::time_t tt = static_cast<std::time_t>(t);
        std::tm out{};
        localtime_r(&tt, &out);
        return out;
    };
    const auto sameDay = [](const std::tm& a, const std::tm& b) { return a.tm_year == b.tm_year && a.tm_yday == b.tm_yday; };
    const std::tm then = local(at);
    char clock[16];
    std::snprintf(clock, sizeof(clock), "%02d:%02d", then.tm_hour % 24, then.tm_min % 60);
    if (sameDay(then, local(now))) return std::string("Checked today, ") + clock;
    if (sameDay(then, local(now - 86400))) return std::string("Checked yesterday, ") + clock;
    static const char* const kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    return "Checked " + std::to_string(then.tm_mday) + " " + kMonths[std::clamp(then.tm_mon, 0, 11)] + ", " + clock;
}

std::string scanText(const MusicScanProgress& scan, const std::vector<MusicRootProgress>* roots) {
    if (!roots || (!scan.scanning && !scan.waiting)) return {};
    for (const bool waiting : {false, true}) {  // one that is being read before one that waits
        for (const MusicRootProgress& r : *roots) {
            if (!r.firstScan || !r.scanning || r.waiting != waiting) continue;
            const std::string name = folderName(r.path);
            if (waiting) return "Reading " + name + ": waiting while you play from it";
            if (r.toRead <= 0) return "Reading " + name + "...";
            return "Reading " + name + ": " + thousands(static_cast<std::size_t>(std::max(0, r.read))) + " of " +
                   countText(static_cast<std::size_t>(r.toRead), "song", "songs");
        }
    }
    return {};
}

std::vector<uint32_t> albumTracks(const MusicLibrary& lib, int album) {
    return album >= 0 && album < static_cast<int>(lib.albums().size()) ? lib.albums()[static_cast<std::size_t>(album)].tracks
                                                                        : std::vector<uint32_t>{};
}

std::vector<uint32_t> alsoOn(const MusicLibrary& lib, int artist) {
    std::vector<uint32_t> out;
    if (artist < 0 || artist >= static_cast<int>(lib.artists().size())) return out;
    const MusicArtist& a = lib.artists()[static_cast<std::size_t>(artist)];
    const std::unordered_set<uint32_t> own(a.albums.begin(), a.albums.end());
    for (uint32_t t : a.tracks) {
        if (!own.count(lib.albumOf(t))) out.push_back(t);
    }
    return out;
}

std::vector<uint32_t> artistTracks(const MusicLibrary& lib, int artist) {
    std::vector<uint32_t> out;
    if (artist < 0 || artist >= static_cast<int>(lib.artists().size())) return out;
    for (uint32_t a : lib.artists()[static_cast<std::size_t>(artist)].albums) {
        const auto& t = lib.albums()[a].tracks;
        out.insert(out.end(), t.begin(), t.end());
    }
    const std::vector<uint32_t> more = alsoOn(lib, artist);
    out.insert(out.end(), more.begin(), more.end());
    return out;
}

int artistOfAlbum(const MusicLibrary& lib, int album) {
    if (album < 0) return -1;
    const auto& artists = lib.artists();
    for (std::size_t i = 0; i < artists.size(); ++i) {
        const std::vector<uint32_t>& own = artists[i].albums;
        if (artists[i].name.empty()) continue;  // (songs without any artist: no page worth a link)
        if (std::find(own.begin(), own.end(), static_cast<uint32_t>(album)) != own.end()) return static_cast<int>(i);
    }
    return -1;
}

int artistOfTrack(const MusicLibrary& lib, int track) {
    if (track < 0 || track >= static_cast<int>(lib.size())) return -1;
    const int album = artistOfAlbum(lib, static_cast<int>(lib.albumOf(static_cast<uint32_t>(track))));
    const auto& artists = lib.artists();
    for (std::size_t i = 0; i < artists.size(); ++i) {
        if (static_cast<int>(i) == album || artists[i].name.empty()) continue;
        const std::vector<uint32_t>& own = artists[i].tracks;
        if (std::find(own.begin(), own.end(), static_cast<uint32_t>(track)) != own.end()) return static_cast<int>(i);
    }
    return album;
}

FilesPlace filesPlace(const std::vector<std::string>& paths) {
    FilesPlace out;
    if (paths.empty()) return out;
    const std::string& first = paths.front();
    // (An address keeps its "smb://host".)
    const std::size_t scheme = first.find("://");
    const std::size_t root = scheme == std::string::npos ? 0 : first.find('/', scheme + 3);
    std::size_t cut = first.find_last_of('/');
    if (root == std::string::npos || cut == std::string::npos || cut < root) return out;
    for (const std::string& p : paths) {
        while (p.compare(0, cut + 1, first, 0, cut + 1) != 0) {
            if (cut <= root) return out;
            cut = first.find_last_of('/', cut - 1);
        }
    }
    out.folder = cut == 0 ? "/" : first.substr(0, cut);
    out.entry = first.substr(0, first.find('/', cut + 1));
    return out;
}

StartPlan planStart(const MusicSnapshot& snap, const std::vector<uint32_t>& tracks, int clicked) {
    StartPlan plan;
    bool found = false;
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
        const uint32_t t = tracks[static_cast<std::size_t>(i)];
        const std::string& path = snap.library->track(t).path;
        if (!snap.available(t) || path.empty() || VaultManager::isPrivatePath(path)) continue;
        if (i == clicked) {
            plan.at = static_cast<int>(plan.paths.size());
            found = true;
        }
        plan.paths.push_back(path);
    }
    if (clicked >= 0 && !found) plan = {};
    return plan;
}

StartPlan planPlaylist(const View& view, const PlaylistInfo& playlist, int clicked) {
    StartPlan plan;
    bool found = false;
    for (int i = 0; i < static_cast<int>(playlist.songs.size()); ++i) {
        const PlaylistSong& s = playlist.songs[static_cast<std::size_t>(i)];
        if (s.path.empty() || !view.playlistSongAvailable(s) || VaultManager::isPrivatePath(s.path)) continue;
        if (i == clicked) {
            plan.at = static_cast<int>(plan.paths.size());
            found = true;
        }
        plan.paths.push_back(s.path);
    }
    if (clicked >= 0 && !found) plan = {};
    return plan;
}

const char* commandName(Command c) {
    switch (c) {
        case Command::Open: return "Open";
        case Command::Play: return "Play";
        case Command::Shuffle: return "Shuffle";
        case Command::PlayNext: return "Play Next";
        case Command::AddToQueue: return "Add to Queue";
        case Command::AddToPlaylist: return "Add to Playlist";
        case Command::GoToAlbum: return "Go to Album";
        case Command::GoToArtist: return "Go to Artist";
        case Command::ShowInFiles: return "Show in Files";
        case Command::SortName: return "Sort by Name";
        case Command::SortArtist: return "Sort by Artist";
        case Command::SortNewest: return "Sort by Newest";
        case Command::Rename: return "Rename";
        case Command::Delete: return "Delete";
        case Command::RemoveFromPlaylists: return "Remove from Playlists";
        case Command::RemoveFromLibrary: return "Remove from Library";
        case Command::CheckForNew: return "Check for New Music";
        case Command::AddFolder: return "Add Folder";
        case Command::Cancel: return "Cancel";
    }
    return "";
}

Command commandFromName(std::string_view name) {
    for (int c = 0; c < static_cast<int>(Command::Cancel); ++c) {
        if (name == commandName(static_cast<Command>(c))) return static_cast<Command>(c);
    }
    return Command::Cancel;
}

std::vector<Command> optionsFor(const OptionsInput& in) {
    using C = Command;
    std::vector<C> out;
    if (in.subject == Subject::Nothing) {
        if (in.page == Page::Kind::Albums) out = {C::SortName, C::SortArtist, C::SortNewest};
        if (in.page == Page::Kind::Playlists) out = {C::SortName, C::SortNewest};
        out.push_back(C::CheckForNew);
        out.push_back(C::AddFolder);
        return out;
    }
    if (in.subject == Subject::Folder) return {C::ShowInFiles, C::CheckForNew, C::RemoveFromLibrary};
    const bool song = in.subject == Subject::Song || in.subject == Subject::PlaylistSong;
    if (!song && !in.onOwnPage) out.push_back(C::Open);
    if (in.playable) {
        out.push_back(C::Play);
        if (!song) out.push_back(C::Shuffle);
        if (in.musicOpen) {
            out.push_back(C::PlayNext);
            out.push_back(C::AddToQueue);
        }
        if (in.subject != Subject::Playlist) out.push_back(C::AddToPlaylist);
    }
    if (in.subject == Subject::Playlist) {
        if (in.linked) {
            out.push_back(C::RemoveFromPlaylists);
        } else {
            out.push_back(C::Rename);
            out.push_back(C::Delete);
        }
        return out;
    }
    if (song && in.hasAlbum && in.page != Page::Kind::Album) out.push_back(C::GoToAlbum);
    if (in.subject != Subject::Artist && in.hasArtist && !in.ownArtistPage) out.push_back(C::GoToArtist);
    if (in.subject != Subject::Artist) out.push_back(C::ShowInFiles);
    if (out.empty()) out.push_back(C::CheckForNew);  // (an artist's own page while their share is away)
    return out;
}

}  // namespace pixelvr::musiclib
