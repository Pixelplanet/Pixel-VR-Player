#include "app/music_library_view.hpp"

#include "app/music_row_covers.hpp"
#include "app/vault_manager.hpp"
#include "gfx/ui_tokens.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_set>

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

float songPitch(float textScale) { return std::max(0.062f, tok::kTextBody * textScale + 0.022f); }

int itemOfHit(int hit) {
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
    for (const Element& e : elements) {
        if (e.hit < 0) continue;
        const bool touching = e.kind == Element::Kind::SortSegment || e.kind == Element::Kind::SongRow;
        const float padX = touching ? 0.0f : kHitPad;
        const float padY = e.kind == Element::Kind::SongRow ? 0.0f : std::max(kHitPad, 0.5f * kMinTarget - e.r.hh);
        if (std::fabs(x - e.r.cx) <= e.r.hw + padX && std::fabs(y - e.r.cy) <= e.r.hh + padY) return e.hit;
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

void View::update(const std::shared_ptr<const MusicSnapshot>& snap, const MusicScanProgress& scan,
                  const std::shared_ptr<const std::vector<MusicRootProgress>>& roots) {
    scan_ = scan;
    roots_ = roots;
    if (!snap || snap == snap_) return;
    const bool first = !snap_ || !snap_->loaded;
    // The focus stays on its album, artist or song, whatever comes or goes above it.
    const int columns = section_ == Section::Artists ? 1 : kCardColumns;
    const uint64_t rootId = rootFocusId();
    const int rootAbove = pages_.front().focus / columns - pages_.front().firstLine;
    const Page top = pages_.back();
    const int focusedAlbum = albumAt(top.focus), focusedTrack = trackAt(top.focus);
    const uint64_t topAlbum = focusedAlbum >= 0 ? snap_->library->albums()[static_cast<std::size_t>(focusedAlbum)].id : 0;
    const std::string topSong = focusedTrack >= 0 ? snap_->library->track(static_cast<uint32_t>(focusedTrack)).path : std::string();
    snap_ = snap;
    indexIds();
    if (first || order_.empty()) {
        sortSection();
    } else {
        // What is there keeps its place; what went away goes; what is new waits for the next visit, except
        // while a folder is read for the first time (then it comes at the end).
        const bool artists = section_ == Section::Artists;
        std::erase_if(order_, [&](uint64_t id) { return (artists ? artistIndex(id) : albumIndex(id)) < 0; });
        const bool filling = roots_ && std::any_of(roots_->begin(), roots_->end(), [](const MusicRootProgress& r) {
            return r.firstScan && (r.scanning || r.waiting);
        });
        if (filling || order_.empty()) {
            const std::unordered_set<uint64_t> known(order_.begin(), order_.end());
            const std::vector<uint64_t> before = std::move(order_);
            sortSection();
            std::vector<uint64_t> fresh;
            for (uint64_t id : order_) {
                if (!known.count(id)) fresh.push_back(id);
            }
            order_ = before;
            order_.insert(order_.end(), fresh.begin(), fresh.end());
        }
    }
    // A page whose album or artist is gone (deleted, moved into the vault) closes, also one further up the path.
    pages_.erase(std::remove_if(pages_.begin() + 1, pages_.end(),
                                [&](const Page& p) {
                                    return (p.kind == Page::Kind::Album ? albumIndex(p.id) : artistIndex(p.id)) < 0;
                                }),
                 pages_.end());
    restoreRootFocus(rootId, rootAbove);
    rebuild();
    Page& p = pages_.back();
    if (pages_.size() < 2 || p.kind != top.kind || p.id != top.id) return;
    for (int i = 0; i < items_; ++i) {
        const int a = albumAt(i), t = trackAt(i);
        if (a >= 0 ? (topAlbum == 0 || snap_->library->albums()[static_cast<std::size_t>(a)].id != topAlbum)
                   : (t < 0 || topSong.empty() || snap_->library->track(static_cast<uint32_t>(t)).path != topSong)) {
            continue;
        }
        p.focus = i;
        break;
    }
}

uint64_t View::rootFocusId() const {
    const int f = pages_.front().focus;
    return f >= 0 && f < static_cast<int>(order_.size()) ? order_[static_cast<std::size_t>(f)] : 0;
}

void View::restoreRootFocus(uint64_t id, int above) {
    const auto it = std::find(order_.begin(), order_.end(), id);
    if (id == 0 || it == order_.end()) return;  // (gone: what took its place)
    Page& root = pages_.front();
    root.focus = static_cast<int>(it - order_.begin());
    root.firstLine = std::max(0, root.focus / (section_ == Section::Artists ? 1 : kCardColumns) - std::max(0, above));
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

void View::sortSection() {
    order_.clear();
    if (!snap_) return;
    const MusicLibrary& lib = *snap_->library;
    if (section_ == Section::Artists) {
        for (const MusicArtist& a : lib.artists()) order_.push_back(a.id);
        return;
    }
    if (sort_ == AlbumSort::Name) {
        for (const MusicAlbum& a : lib.albums()) order_.push_back(a.id);
        return;
    }
    for (uint32_t i : sort_ == AlbumSort::Artist ? lib.albumsByArtist() : lib.recentAlbums()) order_.push_back(lib.albums()[i].id);
}

void View::rebuild() {
    albums_.clear();
    artists_.clear();
    songs_.clear();
    lines_.clear();
    items_ = 0;
    linkArtist_ = -1;
    anyReachable_ = false;
    if (!snap_) return;
    const MusicLibrary& lib = *snap_->library;
    auto cards = [&] {
        const int n = static_cast<int>(albums_.size());
        for (int i = 0; i < n; i += kCardColumns) lines_.push_back({LineKind::Cards, i, std::min(kCardColumns, n - i), {}});
    };
    Page& p = pages_.back();
    switch (p.kind) {
        case Page::Kind::Albums:
            for (uint64_t id : order_) {
                if (const int i = albumIndex(id); i >= 0) albums_.push_back(static_cast<uint32_t>(i));
            }
            cards();
            break;
        case Page::Kind::Artists:
            for (uint64_t id : order_) {
                if (const int i = artistIndex(id); i >= 0) artists_.push_back(static_cast<uint32_t>(i));
            }
            for (int i = 0; i < static_cast<int>(artists_.size()); ++i) lines_.push_back({LineKind::Artist, i, 1, {}});
            break;
        case Page::Kind::Album: {
            const int a = albumIndex(p.id);
            if (a < 0) break;
            songs_ = lib.albums()[static_cast<std::size_t>(a)].tracks;
            linkArtist_ = artistOfAlbum(lib, a);
            int disc = songs_.empty() ? 1 : lib.discOf(songs_.front());
            const bool startsLate = disc > 1;  // (only the second disc is there: it says so)
            for (int i = 0; i < static_cast<int>(songs_.size()); ++i) {
                const int d = lib.discOf(songs_[static_cast<std::size_t>(i)]);
                if (d != disc || (i == 0 && startsLate)) lines_.push_back({LineKind::Heading, i, 0, "Disc " + std::to_string(d)});
                disc = d;
                lines_.push_back({LineKind::Song, i, 1, {}});
            }
            break;
        }
        case Page::Kind::Artist: {
            const int a = artistIndex(p.id);
            if (a < 0) break;
            albums_ = lib.artists()[static_cast<std::size_t>(a)].albums;
            songs_ = alsoOn(lib, a);
            const std::vector<uint32_t> all = artistTracks(lib, a);
            anyReachable_ = std::any_of(all.begin(), all.end(), [&](uint32_t t) { return snap_->available(t); });
            cards();
            const int n = static_cast<int>(albums_.size());
            if (!songs_.empty()) lines_.push_back({LineKind::Heading, n, 0, n > 0 ? "Also on" : "Songs"});
            for (int i = 0; i < static_cast<int>(songs_.size()); ++i) lines_.push_back({LineKind::Song, n + i, 1, {}});
            break;
        }
    }
    items_ = static_cast<int>(albums_.size() + artists_.size() + songs_.size());
    p.focus = std::clamp(p.focus, 0, std::max(0, items_ - 1));
    p.firstLine = std::clamp(p.firstLine, 0, std::max(0, static_cast<int>(lines_.size()) - 1));
}

void View::openSection(Section s) {
    section_ = sectionPos(s) >= 0 ? s : kSections.front();
    pages_.assign(1, Page{section_ == Section::Artists ? Page::Kind::Artists : Page::Kind::Albums, 0, 0, kHitNone, 0});
    sortSection();
    rebuild();
}

void View::refresh() {
    Page& root = pages_.front();
    const uint64_t id = rootFocusId();
    const int above = root.focus / (section_ == Section::Artists ? 1 : kCardColumns) - root.firstLine;
    sortSection();
    if (std::find(order_.begin(), order_.end(), id) == order_.end()) root.focus = root.firstLine = 0;
    restoreRootFocus(id, above);
    rebuild();
}

void View::setSort(AlbumSort s) {
    sort_ = s;
    if (section_ != Section::Albums) return;
    sortSection();
    pages_.front().focus = pages_.front().firstLine = 0;
    rebuild();
}

void View::enter(Page p) {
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

bool View::openAlbum(uint64_t id) {
    if (!snap_ || albumIndex(id) < 0) return false;
    enter({Page::Kind::Album, id, 0, kHitNone, 0});
    return true;
}

bool View::openArtist(uint64_t id) {
    if (!snap_ || artistIndex(id) < 0) return false;
    enter({Page::Kind::Artist, id, 0, kHitNone, 0});
    return true;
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
        case LineKind::Cards: return kCardPitch;
        case LineKind::Artist: return kArtistPitch;
        case LineKind::Song: return songPitch(textScale);
        case LineKind::Heading: return tok::kTextCaption * textScale + 0.026f;
    }
    return 0.1f;
}

int View::shownLines(int first, float textScale) const {
    float y = kTop;
    int n = 0;
    for (std::size_t i = static_cast<std::size_t>(std::max(0, first)); i < lines_.size(); ++i) {
        const float h = lineHeight(lines_[i], textScale);
        // (The last card line needs no gap below it.)
        const float need = lines_[i].kind == LineKind::Cards ? cardHeight(textScale) : h;
        if (y - need < kBottom - 0.0005f) break;
        y -= h;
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

Edge View::moveFocus(int dx, int dy, float textScale, bool musicOpen) {
    Page& p = pages_.back();
    // The album page's own buttons, as rows from top to bottom (the same as addAlbumColumn).
    std::vector<std::vector<int>> rows;
    if (p.kind == Page::Kind::Album) {
        if (linkArtist_ >= 0) rows.push_back({kHitArtistLink});
        if (textScale > 1.4f) {
            rows.push_back({kHitPlay});
            rows.push_back({kHitShuffle});
        } else {
            rows.push_back({kHitPlay, kHitShuffle});
        }
        if (musicOpen) rows.push_back({kHitAddQueue, kHitMore});
        else rows.push_back({kHitMore});
    } else if (items_ == 0) {
        rows.push_back({kHitCheckAgain});
    }
    if (p.button != kHitNone || (items_ == 0 && !rows.empty())) {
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
            } else if (items_ > 0) {  // over to the songs: the focused one if it is on view, else the first there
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
    const int col = p.focus - lines_[static_cast<std::size_t>(line)].first;
    if (dy != 0) {
        int l = line + dy;
        while (l >= 0 && l < static_cast<int>(lines_.size()) && lines_[static_cast<std::size_t>(l)].count == 0) l += dy;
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
        if (col > 0) --p.focus;
        else if (p.kind == Page::Kind::Album) p.button = kHitPlay;
        else return Edge::Left;
    } else if (dx > 0 && col + 1 < lines_[static_cast<std::size_t>(line)].count) {
        ++p.focus;
    }
    ensureVisible(textScale);
    return Edge::None;
}

void View::focusHit(int hit) {
    Page& p = pages_.back();
    if (const int i = itemOfHit(hit); i >= 0) {
        if (i >= items_) return;
        p.focus = i;
        p.button = kHitNone;
    } else if (hit >= kHitPlay && hit <= kHitCheckAgain && p.kind != Page::Kind::Artist) {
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
    }
}

int View::focusedItem() const {
    const Page& p = pages_.back();
    return p.button == kHitNone && p.focus >= 0 && p.focus < items_ ? p.focus : -1;
}

int View::albumAt(int item) const {
    return item >= 0 && item < static_cast<int>(albums_.size()) ? static_cast<int>(albums_[static_cast<std::size_t>(item)]) : -1;
}

int View::artistAt(int item) const {
    return item >= 0 && item < static_cast<int>(artists_.size()) ? static_cast<int>(artists_[static_cast<std::size_t>(item)]) : -1;
}

int View::trackAt(int item) const {
    const int k = item - static_cast<int>(albums_.size() + artists_.size());
    return k >= 0 && k < static_cast<int>(songs_.size()) ? static_cast<int>(songs_[static_cast<std::size_t>(k)]) : -1;
}

int View::pageAlbum() const {
    return snap_ && page().kind == Page::Kind::Album ? albumIndex(page().id) : -1;
}

int View::pageArtist() const {
    return snap_ && page().kind == Page::Kind::Artist ? artistIndex(page().id) : -1;
}

std::vector<uint32_t> View::songsAround(int item, int& at) const {
    at = item - static_cast<int>(albums_.size() + artists_.size());
    return at >= 0 && at < static_cast<int>(songs_.size()) ? songs_ : std::vector<uint32_t>{};
}

// ---------------------------------------------------------------------------
// View: the frame

bool View::albumOffline(uint32_t album) const { return snap_->albumState(album).available == MusicAvailability::None; }

void View::addAlbumElement(Frame& f, const Rect& r, int item, const FrameInput& in) const {
    const uint32_t ai = albums_[static_cast<std::size_t>(item)];
    const MusicAlbum& a = snap_->library->albums()[ai];
    Element e;
    e.kind = Element::Kind::Card;
    e.r = r;
    e.hit = kHitItem + item;
    e.picture = {r.cx, r.top() - 0.010f - 0.5f * kCardCover, 0.5f * kCardCover, 0.5f * kCardCover};
    e.title = a.title;
    e.line2 = artistName(a.artist);
    e.line3 = joinDot({yearText(a.year), countText(a.tracks.size(), "song", "songs")});
    if (in.textScale > 1.4f && a.year > 0) e.line3 = yearText(a.year);  // (both do not fit in large text)
    e.offline = e.dimmed = albumOffline(ai);
    e.coverKey = MusicRowCovers::albumCoverKey(a.cover, a.coverStamp);
    e.cover = a.cover;
    e.coverIsTrack = a.coverIsTrack;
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

void View::addSongElement(Frame& f, const Rect& r, int item, const FrameInput& in) const {
    const MusicLibrary& lib = *snap_->library;
    const int k = item - static_cast<int>(albums_.size() + artists_.size());
    const uint32_t ti = songs_[static_cast<std::size_t>(k)];
    const MusicTrack& t = lib.track(ti);
    const MusicAlbum& a = lib.albums()[lib.albumOf(ti)];
    Element e;
    e.kind = Element::Kind::SongRow;
    e.r = r;
    e.hit = kHitItem + item;
    const bool own = pages_.back().kind == Page::Kind::Album;
    e.number = own ? std::to_string(t.track > 0 ? t.track : k + 1) : std::string();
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

void View::addAlbumColumn(Frame& f, const FrameInput& in) const {
    const int ai = pageAlbum();
    if (ai < 0) return;
    const MusicAlbum& a = snap_->library->albums()[static_cast<std::size_t>(ai)];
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
    // From the bottom: the buttons.
    const bool offline = albumOffline(static_cast<uint32_t>(ai));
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
    if (ts > 1.4f) {
        add(Element::Kind::Button, {kColCx, y, kColHw, hh}, kHitShuffle, "Shuffle", Element::Icon::Shuffle).dimmed = offline;
        y += 2.0f * hh + tok::kRowGap;
        Element& play = add(Element::Kind::Button, {kColCx, y, kColHw, hh}, kHitPlay, "Play", Element::Icon::Play);
        play.primary = true;
        play.dimmed = offline;
    } else {
        const float hw = 0.5f * (kColHw - 0.5f * tok::kRowGap);
        Element& play = add(Element::Kind::Button, {kColCx - kColHw + hw, y, hw, hh}, kHitPlay, "Play", Element::Icon::Play);
        play.primary = true;
        play.dimmed = offline;
        add(Element::Kind::Button, {kColCx + kColHw - hw, y, hw, hh}, kHitShuffle, "Shuffle", Element::Icon::Shuffle).dimmed = offline;
    }
    const float buttonsTop = y + hh;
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
    c.coverKey = MusicRowCovers::albumCoverKey(a.cover, a.coverStamp);
    c.cover = a.cover;
    c.coverIsTrack = a.coverIsTrack;
    c.coverSlot = 0;
    c.offline = c.dimmed = offline;
    f.elements.push_back(std::move(c));
    y = kTop - cover - gap - 0.5f * titleH;
    add(Element::Kind::Title, {kColCx, y, kColHw, 0.5f * titleH}, kHitNone, a.title);
    y -= 0.5f * (titleH + artistH);
    const bool link = linkArtist_ >= 0;  // (Various Artists have no page)
    add(link ? Element::Kind::Link : Element::Kind::Info, {kColCx, y, kColHw, 0.5f * artistH - kHitPad},
        link ? kHitArtistLink : kHitNone, artistName(a.artist));
    y -= 0.5f * (artistH + infoH);
    add(Element::Kind::Info, {kColCx, y, kColHw, 0.5f * infoH}, kHitNone,
        joinDot({yearText(a.year), countText(a.tracks.size(), "song", "songs"), totalText(a.duration)}));
}

void View::addHeader(Frame& f, const FrameInput& in) const {
    const Page& p = pages_.back();
    if (p.kind == Page::Kind::Albums && items_ > 0) {
        static const char* const kNames[3] = {"Name", "Artist", "Newest"};
        const float segW = kSortSegW * std::clamp(in.textScale / 1.2f, 1.0f, 1.40f);  // ("Newest" in large text)
        for (int s = 0; s < 3; ++s) {
            Element e;
            e.kind = Element::Kind::SortSegment;
            e.r = {kHeaderBtnL + segW * (static_cast<float>(s) + 0.5f), kHeaderY, 0.5f * segW, tok::kCtlS};
            e.hit = kHitSortFirst + s;
            e.title = kNames[s];
            e.selected = s == static_cast<int>(sort_);
            f.elements.push_back(std::move(e));
        }
    } else if (p.kind == Page::Kind::Artist) {
        const float k = std::clamp(in.textScale, 1.0f, 1.35f);
        float x = kHeaderBtnL;
        auto add = [&](float w, int hit, const char* text, Element::Icon icon) -> Element& {
            Element e;
            e.kind = hit == kHitMore ? Element::Kind::IconButton : Element::Kind::Button;
            e.r = {x + 0.5f * w, kHeaderY, 0.5f * w, tok::kCtlS};
            e.hit = hit;
            e.title = text;
            e.icon = icon;
            e.dimmed = !anyReachable_ && hit != kHitMore;
            x += w + tok::kRowGap;
            f.elements.push_back(std::move(e));
            return f.elements.back();
        };
        add(0.150f * k, kHitPlay, "Play", Element::Icon::Play).primary = true;
        add(0.170f * k, kHitShuffle, "Shuffle", Element::Icon::Shuffle);
        if (in.musicOpen) add(0.225f * k, kHitAddQueue, "Add to Queue", Element::Icon::QueueAdd);
        add(2.0f * tok::kCtlS, kHitMore, "", Element::Icon::More);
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
        if (pg.kind == Page::Kind::Album) {
            const int a = albumIndex(pg.id);
            f.crumbs.push_back(a >= 0 ? lib.albums()[static_cast<std::size_t>(a)].title : std::string());
        } else {
            const int a = artistIndex(pg.id);
            f.crumbs.push_back(artistName(a >= 0 ? lib.artists()[static_cast<std::size_t>(a)].name : std::string()));
        }
    }
    f.status = scanText(scan_, roots_.get());

    Page& p = pages_.back();
    if (items_ == 0) {
        if (!snap_->loaded || (scan_.scanning && lib.size() == 0)) {
            f.message = "Reading your music";
            f.messageLine = "Albums show up here as they are found.";
            return f;
        }
        f.message = "No music yet";
        f.messageLine = "Copy songs into the Music folder of this headset, then check again.";
        Element icon;
        icon.kind = Element::Kind::EmptyIcon;
        icon.r = {0.5f * (kLeft + kRight), 0.120f, 0.075f, 0.075f};
        f.elements.push_back(std::move(icon));
        Element b;
        b.kind = Element::Kind::Button;
        b.r = {0.5f * (kLeft + kRight), -0.200f, 0.150f, tok::kCtlL};
        b.hit = kHitCheckAgain;
        b.title = "Check Again";
        b.primary = true;
        b.focused = true;
        p.button = kHitCheckAgain;
        f.elements.push_back(std::move(b));
        f.enterLabel = "Check Again";
        return f;
    }
    if (p.button == kHitCheckAgain) p.button = kHitNone;
    if (p.button == kHitAddQueue && !in.musicOpen) p.button = kHitMore;  // (the music was closed)
    if (p.button == kHitArtistLink && linkArtist_ < 0) p.button = kHitPlay;
    addHeader(f, in);

    p.firstLine = std::clamp(p.firstLine, 0, lastFirst(in.textScale));
    const int shown = shownLines(p.firstLine, in.textScale);
    f.first = p.firstLine;
    f.perPage = shown;
    f.total = static_cast<int>(lines_.size());
    const float songL = p.kind == Page::Kind::Album ? kSongL : kLeft;
    if (p.kind == Page::Kind::Album) {
        f.divider = true;
        f.songDividerL = kSongL;
        addAlbumColumn(f, in);
    } else {
        f.songDividerL = kLeft;
    }
    f.songDividerR = kSongR;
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
                const float ch = cardHeight(in.textScale);
                for (int c = 0; c < line.count; ++c) {
                    const Rect r{kLeft + 0.5f * kCardW + static_cast<float>(c) * (kCardW + kCardGap), y - 0.5f * ch, 0.5f * kCardW,
                                 0.5f * ch};
                    addAlbumElement(f, r, line.first + c, in);
                }
                break;
            }
            case LineKind::Artist: {
                const MusicArtist& a = lib.artists()[artists_[static_cast<std::size_t>(line.first)]];
                Element e;
                e.kind = Element::Kind::ArtistRow;
                e.r = {0.5f * (kLeft + kRight), y - 0.5f * h, 0.5f * (kRight - kLeft), 0.040f};
                e.hit = kHitItem + line.first;
                e.picture = {e.r.left() + 0.050f, e.r.cy, 0.033f, 0.033f};
                e.title = artistName(a.name);
                e.line2 = joinDot({a.albums.empty() ? std::string() : countText(a.albums.size(), "album", "albums"),
                                   countText(a.tracks.size(), "song", "songs")});
                // The picture of the newest album (of the first one that has any).
                for (uint32_t ai : a.albums) {
                    const MusicAlbum& al = lib.albums()[ai];
                    if (al.cover.empty()) continue;
                    e.coverKey = MusicRowCovers::albumCoverKey(al.cover, al.coverStamp);
                    e.cover = al.cover;
                    e.coverIsTrack = al.coverIsTrack;
                    break;
                }
                e.coverSlot = line.first % kCoverSlots;
                e.focused = focusedItem() == line.first;
                if (e.focused) {
                    f.focusedName = e.title;
                    f.enterLabel = "Open";
                }
                f.elements.push_back(std::move(e));
                break;
            }
            case LineKind::Song:
                addSongElement(f, {0.5f * (songL + kSongR), y - 0.5f * h, 0.5f * (kSongR - songL), 0.5f * h}, line.first, in);
                break;
            case LineKind::Heading: {
                Element e;
                e.kind = Element::Kind::Heading;
                e.r = {0.5f * (songL + kSongR), y - 0.5f * h, 0.5f * (kSongR - songL), 0.5f * h};
                e.title = line.text;
                f.elements.push_back(std::move(e));
                break;
            }
        }
        y -= h;
    }
    if (p.button != kHitNone) f.enterLabel = p.button == kHitArtistLink || p.button == kHitMore ? "Open" : "Select";
    if (firstItem >= 0) {
        f.readout = thousands(static_cast<std::size_t>(firstItem) + 1) + "-" + thousands(static_cast<std::size_t>(endItem)) + " of " +
                    thousands(static_cast<std::size_t>(items_));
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

std::string scanText(const MusicScanProgress& scan, const std::vector<MusicRootProgress>* roots) {
    if (!roots || (!scan.scanning && !scan.waiting)) return {};
    for (const bool waiting : {false, true}) {  // one that is being read before one that waits
        for (const MusicRootProgress& r : *roots) {
            if (!r.firstScan || !r.scanning || r.waiting != waiting) continue;
            std::string name = r.path;
            while (!name.empty() && name.back() == '/') name.pop_back();
            name = name.substr(name.find_last_of('/') + 1);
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
        case Command::CheckForNew: return "Check for New Music";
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
        out.push_back(C::CheckForNew);
        return out;
    }
    if (in.subject != Subject::Song && !in.onOwnPage) out.push_back(C::Open);
    if (in.playable) {
        out.push_back(C::Play);
        if (in.subject != Subject::Song) out.push_back(C::Shuffle);
        if (in.musicOpen) {
            out.push_back(C::PlayNext);
            out.push_back(C::AddToQueue);
        }
        out.push_back(C::AddToPlaylist);
    }
    if (in.subject == Subject::Song && in.page != Page::Kind::Album) out.push_back(C::GoToAlbum);
    if (in.subject != Subject::Artist && in.hasArtist && !in.ownArtistPage) out.push_back(C::GoToArtist);
    if (in.subject != Subject::Artist) out.push_back(C::ShowInFiles);
    if (out.empty()) out.push_back(C::CheckForNew);  // (an artist's own page while their share is away)
    return out;
}

}  // namespace pixelvr::musiclib
