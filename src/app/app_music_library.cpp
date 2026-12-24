// The music library in the app (docs/MUSIC_PLAYER.md stage 7, docs/concepts/MUSIC_LIBRARY_UI.md): the index
// (app/music_index), what tells it about played, moved and deleted files, and the hub's Music tab. Parked:
// without app/music_library_switch.hpp's switch none of it runs, except updateMusicSwitch (background music).

#include "app/app.hpp"

#include "app/vault_manager.hpp"
#include "net/smb_credentials.hpp"
#include "net/remote_fs.hpp"
#include "util/logging.hpp"
#include "util/media_files.hpp"
#include "util/sdcard.hpp"

#include <algorithm>
#include <cstdlib>
#include <random>
#include <utility>

namespace pixelvr {

namespace {
constexpr int kMusicCoverPx = 256;  // sharp at the album page's 36 cm and the cards' 23 cm
}  // namespace

// ---------------------------------------------------------------------------
// The index

MusicRowCovers::Options App::albumCoverOptions() {
    MusicRowCovers::Options o;
    o.size = kMusicCoverPx;
    o.radius = 0.0f;  // (the renderer rounds them)
    o.maxKept = 96;
    const char* home = std::getenv("HOME");
    if (home && *home && musicLibraryAvailable()) o.diskDir = std::string(home) + "/.cache/pixelvr/music-covers";
    return o;
}

void App::updateMusicIndex() {
    if (!musicLibraryAvailable()) {
        // Parked: no index, no worker. An earlier build's files name songs and what was played: they go.
        if (benchScriptPath_.empty() && !std::exchange(musicLeftoversGone_, true)) removeMusicLibraryFiles(false);
        return;
    }
#ifdef PIXELVR_HAVE_FREETYPE
    // The tab lies over Files: another tab, a closed hub or the setting turned off ends it, so whatever comes
    // back to the hub later finds Files (or its own tab), not the music on top of it.
    if (musicLibraryOpen_ && !musicTabShown()) musicLibraryOpen_ = false;
    // Files has no Playlists while they are on the Music tab: where it stood on them it shows the Music folder.
    if (settings_.musicLibraryOn() && browser_.isOpen() && browser_.onPlaylists()) browser_.openMusic();
#endif
    // (A bench run neither reads nor changes what the user has played; it needs no library either.)
    const bool on = settings_.musicLibraryOn() && benchScriptPath_.empty();
    if (on && !musicPlaylistsHistory_ && musicIndexOn_ && musicIndex_.revision() != 0 && musicIndex_.snapshot()->loaded) {
        musicPlaylistsHistory_ = true;  // (what was played in the last session is known now)
        refreshMusicPlaylists();
    }
    if (on == musicIndexOn_) return;
    musicIndexOn_ = on;
    if (!on) {
        if (musicIndexStarted_) musicIndex_.cancelScan();
        musicPlaylists_.cancel();
    } else if (musicIndexStarted_) {
        musicIndex_.rescan();
    } else {
        musicIndexStarted_ = true;
        musicIndex_.start();
    }
    if (on) refreshMusicPlaylists();
}

void App::refreshMusicPlaylists(bool forgetAll) {
    if (!musicLibraryAvailable() || !benchScriptPath_.empty() || (!forgetAll && !settings_.musicOn())) return;
    // The history's playlists that are not in the user's list too: Recently played shows them.
    std::vector<std::string> played;
    for (const MusicPlayedList& p : musicIndex_.snapshot()->playedLists) {
        if (p.source.kind == MusicSource::Kind::Playlist) played.push_back(p.source.playlist);
    }
    if (forgetAll) {
        musicPlaylists_.reset(std::move(played));
        if (!settings_.musicOn()) musicPlaylists_.cancel();  // (forgotten all the same; nothing is read while Music is off)
    } else musicPlaylists_.refresh(std::move(played));
}

void App::musicForget(const std::vector<std::string>& paths, bool intoVault) {
    if (paths.empty()) return;
    if (!musicLibraryAvailable()) {
        // (Again, with the list of folders: whatever wrote them since, nothing may name what is the vault's now.)
        if (intoVault && benchScriptPath_.empty()) removeMusicLibraryFiles(true);
        return;
    }
    musicIndex_.forget(paths);
    if (intoVault) musicCovers_.clearAll();
    refreshMusicPlaylists(intoVault);
    if (!musicIndexStarted_ && benchScriptPath_.empty()) {
        // The library is off: its files from before are still there and must not keep the names. The
        // worker is started for that, without a scan.
        musicIndexStarted_ = true;
        musicIndex_.start();
        musicIndex_.cancelScan();
    }
}

void App::musicPurgePrivate() {
    if (!musicLibraryAvailable()) {
        if (benchScriptPath_.empty()) removeMusicLibraryFiles(true);
        return;
    }
    musicIndex_.purgePrivate();
    musicCovers_.clearAll();
    refreshMusicPlaylists(true);
    if (!musicIndexStarted_ && benchScriptPath_.empty()) {
        musicIndexStarted_ = true;
        musicIndex_.start();
        musicIndex_.cancelScan();
    }
}

void App::noteMusicPlayed(int slot) {
#ifdef PIXELVR_HAVE_MEDIA
    if (!musicIndexOn_) return;
    const ScreenState& sc = screens_[slot];
    // (The index refuses these itself; a vault file's title must not even be handed over.)
    if (sc.path.empty() || VaultManager::isPrivatePath(sc.path) || isHttpUrl(sc.path)) return;
    musicIndex_.notePlayed(sc.path, sc.musicTags.title, sc.musicTags.artist, sc.musicSource);
#else
    (void)slot;
#endif
}

// ---------------------------------------------------------------------------
// The Music tab

bool App::musicTabShown() const {
#ifdef PIXELVR_HAVE_FREETYPE
    return musicLibraryOpen_ && browser_.isOpen() && !downloadsWindow_ && !settings_.isOpen() && settings_.musicLibraryOn();
#else
    return false;
#endif
}

void App::openMusicTab() {
#ifdef PIXELVR_HAVE_FREETYPE
    if (!settings_.musicLibraryOn() || musicTabShown()) return;
    if (picking()) cancelPick(false);
    settings_.close();
    downloadsWindow_ = false;
    browser_.setOpen(true);
    musicLibraryOpen_ = true;
    refreshMusicPlaylists();
    musicLibraryView_.update(musicIndex_.snapshot(), musicIndex_.progress(), musicIndex_.rootProgress(), musicPlaylists_.table());
    if (!musicLibraryVisited_) {
        musicLibraryVisited_ = true;
        musicSectionUndecided_ = settings_.musicLibrarySection() < 0;
        musicLibraryView_.setSort(static_cast<musiclib::AlbumSort>(settings_.musicAlbumSort()));
        musicLibraryView_.setPlaylistSort(static_cast<musiclib::AlbumSort>(settings_.musicPlaylistSort()));
        musicLibraryView_.openSection(musiclib::sectionFromSetting(settings_.musicLibrarySection()));
    } else {
        musicLibraryView_.refresh();
    }
    rescanMusicSometimes();
#endif
}

// (Not on every step of the bumpers across the tabs.)
void App::rescanMusicSometimes() {
    if (const auto now = std::chrono::steady_clock::now(); musicIndexOn_ && now >= musicRescanAt_) {
        musicRescanAt_ = now + std::chrono::seconds(30);
        musicIndex_.rescan();
    }
}

void App::openPanelLibrary() {
    refreshMusicPlaylists();
    musicPanelView_.update(musicIndex_.snapshot(), musicIndex_.progress(), musicIndex_.rootProgress(), musicPlaylists_.table());
    musicPanelView_.setSort(static_cast<musiclib::AlbumSort>(settings_.musicAlbumSort()));
    musicPanelView_.setPlaylistSort(static_cast<musiclib::AlbumSort>(settings_.musicPlaylistSort()));
    if (musicPanelViewVisited_) {
        musicPanelView_.refresh();
    } else {
        // The section the hub was left on; the library's folders are the hub's alone.
        musicPanelViewVisited_ = true;
        musicPanelSectionUndecided_ = settings_.musicLibrarySection() < 0;
        const musiclib::Section s = musiclib::sectionFromSetting(settings_.musicLibrarySection());
        musicPanelView_.openSection(s == musiclib::Section::Folders ? musiclib::Section::Playlists : s);
    }
    rescanMusicSometimes();
}

void App::openFullLibrary() {
#ifdef PIXELVR_HAVE_FREETYPE
    openMusicTab();
    musicSectionUndecided_ = false;
    musicLibraryView_.openAt(musicPanelView_);
    settings_.setMusicLibrarySection(static_cast<int>(musicLibraryView_.section()));
    hubNavZone_ = VulkanRenderer::kNavContent;
#endif
}

void App::updateMusicSwitch() {
#ifdef PIXELVR_HAVE_MEDIA
    if (settings_.musicOn() || backgroundRestoreSlot_ < 0) return;
    // (Its view is not updated any more, so nothing else would stop a lookup of its lyrics.)
    onlineLyricsSlotsSwapped(kBackgroundMusicSlot, -1);
    ScreenState& bg = screens_[kBackgroundMusicSlot];
    if (bg.queue.empty() || bg.opening) return;  // (a track being opened: once it is there)
    // Music was turned off with music in the side panel or the strip. With no screen open it goes on, on a
    // screen with the ordinary controls. Next to a video there is no quiet place left for it: it stops.
    if (openScreenCount() == 0 && restoreBackgroundMusic()) return;
    stopBackgroundMusic();
    updateMusicDock();
    showNotice("Music was turned off: the music stopped");
#endif
}

// What a page starts goes to the music screen, if one is open (as openMusicRouted), else to the side panel.
int App::libraryStartScreen() const {
#ifdef PIXELVR_HAVE_MEDIA
    if (libraryInPanel_) return -1;  // (its own music, whatever plays on a screen)
    if (isMusicScreen(selectedScreen_)) return selectedScreen_;
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        if (isMusicScreen(i)) return i;
    }
#endif
    return -1;
}

void App::openMusicSection(musiclib::Section s) {
    musicSectionUndecided_ = false;
    if (s == musiclib::Section::Playlists || s == musiclib::Section::Recent) refreshMusicPlaylists();
    musicLibraryView_.openSection(s);
    settings_.setMusicLibrarySection(static_cast<int>(musicLibraryView_.section()));
}

bool App::musicLibraryBack() { return musicLibraryView_.back(); }

void App::publishMusicLibrary() {
#ifdef PIXELVR_HAVE_FREETYPE
    renderer_.setMusicTab(settings_.musicLibraryOn());
    if (!musicTabShown()) {
        if (musicLibraryFrame_.visible) {
            musicLibraryFrame_ = {};
            renderer_.setMusicLibrary({});
        }
        return;
    }
    const std::shared_ptr<const PlaylistTable> playlists = musicPlaylists_.table();
    musicLibraryView_.update(musicIndex_.snapshot(), musicIndex_.progress(), musicIndex_.rootProgress(), playlists);
    if (musicSectionUndecided_ && playlists->loaded) {
        // The very first time: not an empty page.
        musicSectionUndecided_ = false;
        const bool any = std::any_of(playlists->lists.begin(), playlists->lists.end(), [](const PlaylistInfo& p) { return p.listed; });
        if (!any && musicLibraryView_.section() == musiclib::Section::Playlists) musicLibraryView_.openSection(musiclib::Section::Recent);
    }

    musiclib::FrameInput in = libraryFrameInput(musicQueueTargetSlot());
    in.scrolling = browserScrollDrag_;
    musicLibraryFrame_ = musicLibraryView_.frame(in);
    feedLibraryCovers(musicLibraryFrame_);

    // What the buttons do here (as publishBrowserGuide for Files).
    std::vector<VulkanRenderer::BrowserHint> hints;
    const std::string ok = buttonName(InputAction::PlayOk);
    const std::string back = buttonName(InputAction::Back);
    if (hubNavZone_ != VulkanRenderer::kNavContent) {
        hints.push_back({ok, "Press"});
        hints.push_back({back, "Back to the music"});
    } else {
        if (!musicLibraryFrame_.enterLabel.empty()) hints.push_back({ok, musicLibraryFrame_.enterLabel});
        hints.push_back({back, musicLibraryFrame_.backLabel});
        hints.push_back({buttonName(InputAction::Options), "Options"});
        const std::string prev = buttonName(InputAction::Previous);
        if (prev == buttonName(InputAction::Next) && prev != XrContext::actionLabel(InputAction::Previous)) {
            hints.push_back({prev + "s", "Tab"});
        }
    }
    renderer_.setBrowserHints(std::move(hints));
    renderer_.setMusicLibrary(musicLibraryFrame_);
#endif
}

musiclib::FrameInput App::libraryFrameInput(int musicSlot) const {
    musiclib::FrameInput in;
    in.placeName = musicPlaceName;
    in.textScale = settings_.uiTextScale();
    in.musicOpen = musicSlot >= 0;
#ifdef PIXELVR_HAVE_MEDIA
    if (musicSlot >= 0) {
        const ScreenState& sc = screens_[musicSlot];
        in.playing = sc.path;  // (a vault file matches nothing in the library)
        in.playingPaused = sc.open && !sc.opening ? sc.engine.paused() : (sc.musicNetworkPaused || sc.musicHeldPaused);
    }
#endif
    return in;
}

// The covers on view: made on the worker, one upload a frame.
void App::feedLibraryCovers(const musiclib::Frame& frame) {
    bool uploaded = false;
    int order = 0;
    for (const musiclib::Element& e : frame.elements) {
        if (e.coverKey.empty() || e.coverSlot < 0 || renderer_.libraryCoverShown(e.coverSlot, e.coverKey)) continue;
        std::vector<uint8_t> rgba;
        if (!uploaded && musicCovers_.state(e.coverKey) == 1 && musicCovers_.get(e.coverKey, rgba)) {
            renderer_.updateLibraryCover(e.coverSlot, e.coverKey, rgba.data(), kMusicCoverPx);
            uploaded = true;
        } else if (!e.parts.empty()) {
            musicCovers_.requestMosaic(e.coverKey, e.parts, order++);
        } else {
            musicCovers_.requestAlbum(e.coverKey, e.cover, e.coverIsTrack, order++);
        }
    }
}

void App::publishPanelLibrary() {
#ifdef PIXELVR_HAVE_FREETYPE
    const bool on = settings_.musicLibraryOn() && backgroundRestoreSlot_ >= 0 && musicPanelOpen_ &&
                    musicPanelTab_ == static_cast<int>(MusicPanelTab::Library);
    if (!on) {
        if (musicPanelFrame_.visible) {
            musicPanelFrame_ = {};
            renderer_.setMusicPanelLibrary({});
        }
        return;
    }
    const std::shared_ptr<const PlaylistTable> playlists = musicPlaylists_.table();
    musicPanelView_.update(musicIndex_.snapshot(), musicIndex_.progress(), musicIndex_.rootProgress(), playlists);
    if (musicPanelSectionUndecided_ && playlists->loaded) {
        musicPanelSectionUndecided_ = false;
        const bool any = std::any_of(playlists->lists.begin(), playlists->lists.end(), [](const PlaylistInfo& p) { return p.listed; });
        if (!any && musicPanelView_.section() == musiclib::Section::Playlists) musicPanelView_.openSection(musiclib::Section::Recent);
    }
    musicPanelFrame_ = musicPanelView_.frame(libraryFrameInput(kBackgroundMusicSlot));
    // (Its covers have their own slots, after those of the hub's Music tab beside it.)
    for (musiclib::Element& e : musicPanelFrame_.elements) {
        if (e.coverSlot >= 0) e.coverSlot += musiclib::kCoverSlots;
    }
    if (renderer_.musicPanelShown()) feedLibraryCovers(musicPanelFrame_);
    renderer_.setMusicPanelLibrary(musicPanelFrame_);
#endif
}

void App::updateMusicLibraryNav(XrInputState& in, std::chrono::steady_clock::time_point now, int sbHover, bool laserActs,
                                bool& interacted) {
#ifdef PIXELVR_HAVE_FREETYPE
    const float ts = settings_.uiTextScale();
    const bool musicOpen = musicQueueTargetSlot() >= 0;
    auto tick = [&](float amplitude) { xr_.triggerHaptic(navHand(), 0.020f, 0.0f, amplitude); };
    // Stick / D-pad, as in Files: held for a while a page per step; a fresh press past the edge goes on to the
    // rail or the header row.
    if (const int dy = navStep(in.thumbstickY, now)) {
        const bool fresh = navLastFresh_;
        const int steps = navHeldLong(now) ? std::max(1, musicLibraryFrame_.perPage) : 1;
        for (int k = 0; k < steps; ++k) {
            const musiclib::Edge edge = musicLibraryView_.moveFocus(0, dy, ts, musicOpen);
            if (edge == musiclib::Edge::None) continue;
            if (fresh && edge == musiclib::Edge::Up) hubNavLeaveContent(kNavEdgeUp);
            break;
        }
    }
    if (const int dx = navStepX(in.thumbstickX, now)) {
        if (musicLibraryView_.moveFocus(dx, 0, ts, musicOpen) == musiclib::Edge::Left && navLastFresh_) {
            hubNavLeaveContent(kNavEdgeLeft);
        }
    }

    if (in.select && renderer_.browserScrollbarHovered() && sbHover < 0) {
        browserScrollDrag_ = true;
        in.select = in.togglePlay = false;
        tick(0.4f);
    }
    if (browserScrollDrag_ && !in.selectHeld) browserScrollDrag_ = false;
    if (float frac = 0.0f; browserScrollDrag_ && renderer_.browserScrollbarPointer(frac)) {
        musicLibraryView_.scrollTo(frac, ts);
        interacted = true;
        return;
    }

    const int hovered = sbHover < 0 ? renderer_.musicLibraryHovered() : -1;
    if (hovered >= 0 && laserFocus_.laserOwns()) musicLibraryView_.focusHit(hovered);
    if ((!in.togglePlay && !in.select) || sbHover >= 0) return;

    // The path, then the header row's buttons: the one under the laser, or the one the button focus is on.
    const int crumb = crumbPress_ >= 0 ? crumbPress_
                      : (headerPress_ >= 0 || !laserActs) ? -1 : renderer_.browserCrumbHovered();
    int hit = headerPress_ >= 0 ? headerPress_ : (laserActs ? renderer_.browserPageBtnHovered() : -1);
    if (crumb >= 0) {
        const musiclib::Section was = musicLibraryView_.section();
        musicLibraryView_.openCrumb(crumb);
        if (musicLibraryView_.section() != was) {  // ("Music": the first section)
            musicSectionUndecided_ = false;
            refreshMusicPlaylists();
            settings_.setMusicLibrarySection(static_cast<int>(musicLibraryView_.section()));
        }
        tick(0.5f);
    } else if (in.togglePlay || renderer_.pointerButton() < 0 || hit >= 0) {
        // (The strip at the hub's bottom takes its own clicks: the trigger's, not A.)
        if (hit < 0) {
            if (in.select || laserActs) hit = hovered;
            if (hit < 0 && in.togglePlay) {  // A: the focus, wherever the beam is
                const int item = musicLibraryView_.focusedItem();
                hit = item >= 0 ? musiclib::kHitItem + item : musicLibraryView_.page().button;
            }
        }
        if (hit < 0) return;
        if (in.togglePlay) laserFocus_.hold();  // (a page opened by A keeps the focus it starts with)
        activateMusicHit(hit);
        tick(0.45f);
    } else {
        return;
    }
    in.select = in.togglePlay = false;  // (a menu or page it opened must not take this press too)
    interacted = true;
#else
    (void)in;
    (void)now;
    (void)sbHover;
    (void)laserActs;
    (void)interacted;
#endif
}

void App::activateMusicHit(int hit) {
    musiclib::View& view = libraryView();
    if (view.snapshot() == nullptr) return;
    const MusicLibrary& lib = *view.snapshot()->library;
    if (libraryInPanel_) view.focusHit(hit);  // (so that Back and Full Library know the place)
    if (hit >= musiclib::kHitSectionFirst && hit < musiclib::kHitSectionFirst + musiclib::kSectionCount) {
        const musiclib::Section s = musiclib::kSections[static_cast<std::size_t>(hit - musiclib::kHitSectionFirst)];
        musicPanelSectionUndecided_ = false;
        if (s == musiclib::Section::Playlists || s == musiclib::Section::Recent) refreshMusicPlaylists();
        view.openSection(s);
        return;
    }
    if (hit >= musiclib::kHitSortFirst && hit < musiclib::kHitSortFirst + 3) {
        const int sort = hit - musiclib::kHitSortFirst;
        if (view.section() == musiclib::Section::Playlists) {
            view.setPlaylistSort(static_cast<musiclib::AlbumSort>(sort));
            settings_.setMusicPlaylistSort(sort);
        } else {
            view.setSort(static_cast<musiclib::AlbumSort>(sort));
            settings_.setMusicAlbumSort(sort);
        }
        return;
    }
    if (const int item = musiclib::itemOfHit(hit); item >= 0) {
        if (view.openShowAll(item)) return;
        const LibrarySubject s = librarySubjectOfItem(item);
        if (hit >= musiclib::kHitItemRetry) {
            retryMusicFolder(s.path);
        } else if (hit >= musiclib::kHitItemRemove) {
            removeMusicFolder(s.path);
        } else if (hit >= musiclib::kHitItemQueue) {
            addLibraryPathsToQueue(librarySubjectPaths(s), false);
        } else if (hit >= musiclib::kHitItemPlay) {
            playLibrarySubject(s, LibraryStart::Play);
        } else if (s.kind == musiclib::Subject::Album) {
            view.openAlbum(s.id);
        } else if (s.kind == musiclib::Subject::Artist) {
            view.openArtist(s.id);
        } else if (s.kind == musiclib::Subject::Playlist) {
            const PlaylistInfo* p = view.playlist(s.id);
            if (p != nullptr && p->hls && p->available) playLibraryPlaylist(s.id, -1, LibraryStart::Play);  // (no songs to show)
            else view.openPlaylist(s.id);
        } else if (s.kind == musiclib::Subject::PlaylistSong) {
            playLibraryPlaylist(s.id, s.at, LibraryStart::Song);
        } else if (s.kind == musiclib::Subject::Folder) {
            showInFiles({s.path, {}});
        } else if (s.kind == musiclib::Subject::Song) {
            int at = 0;
            const std::vector<uint32_t> songs = view.songsAround(item, at);
            playLibraryTracks(songs, at, LibraryStart::Song, librarySubjectSource(librarySubjectOfPage()));
        }
        return;
    }
    const LibrarySubject page = librarySubjectOfPage();
    switch (hit) {
        case musiclib::kHitPlay: playLibrarySubject(page, LibraryStart::Play); break;
        case musiclib::kHitShuffle: playLibrarySubject(page, LibraryStart::Shuffle); break;
        case musiclib::kHitAddQueue: addLibraryPathsToQueue(librarySubjectPaths(page), false); break;
        case musiclib::kHitMore: openLibraryMenu(page); break;
        case musiclib::kHitArtistLink:
            if (const int a = view.linkArtist(); a >= 0) view.openArtist(lib.artists()[static_cast<std::size_t>(a)].id);
            break;
        case musiclib::kHitCheckAgain:
            musicIndex_.rescan();
            showNotice("Checking for new music");
            break;
        case musiclib::kHitAddFolder: startMusicFolderPick(); break;
        case musiclib::kHitSearch:
            openKeyboard("Search Music", view.query(), false, {}, [this](const std::string& text) {
                musicLibraryView_.search(text);
#ifdef PIXELVR_HAVE_FREETYPE
                hubNavZone_ = VulkanRenderer::kNavContent;
#endif
            });
            textEntry_.enterLabel = "Search";
            break;
        case musiclib::kHitSearchClear: view.search({}); break;
        case musiclib::kHitBack: view.back(); break;
        case musiclib::kHitPanelPlay: toggleBackgroundMusicPause(); break;
        case musiclib::kHitFullLibrary: openFullLibrary(); break;
        case musiclib::kHitRetry: retryMusicPage(); break;
        default: break;
    }
}

App::LibrarySubject App::librarySubjectOfPage() const {
    LibrarySubject s;
    s.ownPage = true;
    const musiclib::Page& p = libraryView().page();
    if (p.kind == musiclib::Page::Kind::Album) s.kind = musiclib::Subject::Album;
    else if (p.kind == musiclib::Page::Kind::Artist) s.kind = musiclib::Subject::Artist;
    else if (p.kind == musiclib::Page::Kind::Playlist) s.kind = musiclib::Subject::Playlist;
    s.id = p.id;
    return s;
}

App::LibrarySubject App::librarySubjectOfItem(int item) const {
    LibrarySubject s;
    if (libraryView().snapshot() == nullptr) return s;
    const MusicLibrary& lib = *libraryView().snapshot()->library;
    if (const int a = libraryView().albumAt(item); a >= 0) {
        s.kind = musiclib::Subject::Album;
        s.id = lib.albums()[static_cast<std::size_t>(a)].id;
    } else if (const int r = libraryView().artistAt(item); r >= 0) {
        s.kind = musiclib::Subject::Artist;
        s.id = lib.artists()[static_cast<std::size_t>(r)].id;
    } else if (const int t = libraryView().trackAt(item); t >= 0) {
        s.kind = musiclib::Subject::Song;
        s.path = lib.track(static_cast<uint32_t>(t)).path;
    } else if (const PlaylistInfo* p = libraryView().playlistAt(item)) {
        s.kind = musiclib::Subject::Playlist;
        s.id = p->id;
    } else if (const int k = libraryView().playlistSongAt(item); k >= 0 && libraryView().pagePlaylist() != nullptr) {
        s.kind = musiclib::Subject::PlaylistSong;
        s.id = libraryView().page().id;
        s.path = libraryView().pagePlaylist()->songs[static_cast<std::size_t>(k)].path;
        s.at = k;
    } else if (const int f = libraryView().folderAt(item); f >= 0) {
        s.kind = musiclib::Subject::Folder;
        s.path = libraryView().snapshot()->roots[static_cast<std::size_t>(f)].path;
    }
    return s;
}

std::vector<uint32_t> App::librarySubjectTracks(const LibrarySubject& s) const {
    if (libraryView().snapshot() == nullptr) return {};
    const MusicLibrary& lib = *libraryView().snapshot()->library;
    switch (s.kind) {
        case musiclib::Subject::Album: return musiclib::albumTracks(lib, lib.albumById(s.id));
        case musiclib::Subject::Artist: return musiclib::artistTracks(lib, lib.artistById(s.id));
        case musiclib::Subject::Song:
        case musiclib::Subject::PlaylistSong:
            if (const int t = lib.find(s.path); t >= 0) return {static_cast<uint32_t>(t)};
            break;
        case musiclib::Subject::Playlist:
        case musiclib::Subject::Folder:
        case musiclib::Subject::Nothing: break;
    }
    return {};
}

std::vector<std::string> App::librarySubjectPaths(const LibrarySubject& s) const {
    if (libraryView().snapshot() == nullptr) return {};
    if (s.kind == musiclib::Subject::Playlist || s.kind == musiclib::Subject::PlaylistSong) {
        const PlaylistInfo* p = libraryView().playlist(s.id);
        if (p == nullptr) return {};
        if (s.kind == musiclib::Subject::Playlist) return musiclib::planPlaylist(libraryView(), *p, -1).paths;
        const musiclib::StartPlan plan = musiclib::planPlaylist(libraryView(), *p, s.at);
        return plan.paths.empty() || plan.paths[static_cast<std::size_t>(plan.at)] != s.path ? std::vector<std::string>{}
                                                                                            : std::vector<std::string>{s.path};
    }
    return musiclib::planStart(*libraryView().snapshot(), librarySubjectTracks(s), -1).paths;
}

MusicSource App::librarySubjectSource(const LibrarySubject& s) const {
    MusicSource src;
    if (s.kind == musiclib::Subject::Album) {
        src.kind = MusicSource::Kind::Album;
        src.album = s.id;
    }
    return src;
}

void App::playLibrarySubject(const LibrarySubject& s, LibraryStart how) {
    if (s.kind == musiclib::Subject::Playlist) playLibraryPlaylist(s.id, -1, how);
    else playLibraryTracks(librarySubjectTracks(s), -1, how, librarySubjectSource(s));
}

void App::supersedeMusicOpens() {
#ifdef PIXELVR_HAVE_MEDIA
    clearPendingPlayFolder();
    if (panelPlaylistOpen_) {
        panelPlaylistOpen_->playlist->cancelled.store(true, std::memory_order_release);
        panelPlaylistOpen_.reset();
    }
    if (folderPlayJob_) {
        folderPlayJob_->cancelled.store(true);
        folderPlayJob_.reset();
    }
#endif
}

bool App::playLibraryPlaylist(uint64_t id, int clicked, LibraryStart how) {
#ifdef PIXELVR_HAVE_MEDIA
    const PlaylistInfo* p = libraryView().playlist(id);
    if (p == nullptr) return false;
    if (p->hls && p->available) {
        // A stream: a screen plays it, as from Files (with something open it asks which one, in the hub).
        const std::string stream = p->path;
        supersedeMusicOpens();
        // (The screen it opens on ends its folder playlist there, in loadMedia; the others keep theirs.)
        if (libraryInPanel_ && multiScreenEnabled() && openScreenCount() > 0) openMusicTab();
        lastLoadFailed_ = false;
        hlsStream_ = stream;  // (music on a screen makes room for it, as for any video)
        playOnScreenFromBrowser(stream);
        return !lastLoadFailed_;
    }
    std::vector<int> rows;  // that can be played now
    for (int i = 0; i < static_cast<int>(p->songs.size()); ++i) {
        if (libraryView().playlistSongAvailable(p->songs[static_cast<std::size_t>(i)])) rows.push_back(i);
    }
    const bool gone = clicked >= 0 && std::find(rows.begin(), rows.end(), clicked) == rows.end();
    if (rows.empty() || gone || !p->available) {
        showNotice(p->pending ? "The playlist is still being read" : "This music can't be reached right now", true);
        return false;
    }
    int row = clicked >= 0 ? clicked : rows.front();
    if (how != LibraryStart::Song) {
        const bool shuffle = how == LibraryStart::Shuffle;
        if (settings_.musicShuffle() != shuffle) settings_.setMusicShuffle(shuffle);
        if (shuffle) {
            static std::mt19937 rng{std::random_device{}()};
            row = rows[std::uniform_int_distribution<std::size_t>(0, rows.size() - 1)(rng)];
        }
    }
    const PlaylistStart start{row, p->songs[static_cast<std::size_t>(row)].path};
    const std::string path = p->path;
    supersedeMusicOpens();
    const int slot = libraryStartScreen();
    if (slot < 0) {
        readPlaylistForPanel(path, start, /*keepHub=*/true);
        return true;
    }
    pendingMusicSourcePath_ = path;
    pendingMusicSource_ = {MusicSource::Kind::Playlist, 0, path, p->name};
    pendingPlaylistStart_ = start;
    loadMedia(path, slot);
    if (!lastLoadFailed_) return true;
    clearPendingMusicSource();
    return false;
#else
    (void)id;
    (void)clicked;
    (void)how;
    return false;
#endif
}

bool App::playLibraryTracks(const std::vector<uint32_t>& tracks, int clicked, LibraryStart how, const MusicSource& source) {
#ifdef PIXELVR_HAVE_MEDIA
    if (libraryView().snapshot() == nullptr) return false;
    musiclib::StartPlan plan = musiclib::planStart(*libraryView().snapshot(), tracks, clicked);
    if (plan.paths.empty()) {
        showNotice("This music can't be reached right now", true);
        return false;
    }
    if (how != LibraryStart::Song) {  // (a clicked song leaves the setting alone)
        const bool shuffle = how == LibraryStart::Shuffle;
        if (settings_.musicShuffle() != shuffle) settings_.setMusicShuffle(shuffle);
        plan.at = 0;
        if (shuffle) {
            static std::mt19937 rng{std::random_device{}()};
            plan.at = std::uniform_int_distribution<int>(0, static_cast<int>(plan.paths.size()) - 1)(rng);
        }
    }
    const std::string path = plan.paths[static_cast<std::size_t>(plan.at)];
    // As playFromBrowser: this is the newest thing the user opened; nothing still being read replaces it.
    supersedeMusicOpens();
    const int slot = libraryStartScreen();
    if (slot < 0) {
        if (openMusicInPanel(path, plan.paths, true, /*keepHub=*/true, source)) return true;
        showNotice("This music can't be played", true);
        return false;
    }
    // A music screen plays: its queue is replaced, the music stays on that screen (as openMusicRouted).
    return startScreenQueue(slot, plan.paths, plan.at, source);
#else
    (void)tracks;
    (void)clicked;
    (void)how;
    (void)source;
    return false;
#endif
}

// The queue is there before its first track is opened (as for a playlist), so that one which cannot be opened
// is skipped, or pauses the queue, like any other.
bool App::startScreenQueue(int slot, const std::vector<std::string>& paths, int at, const MusicSource& source) {
#ifdef PIXELVR_HAVE_MEDIA
    if (refuseUnfinishedDownload(paths[static_cast<std::size_t>(at)])) {  // (what plays goes on)
        lastLoadFailed_ = true;
        return false;
    }
    ScreenState& sc = screens_[slot];
    {
        std::lock_guard<std::mutex> lock(screenPlaybackMutex_);
        sc.musicPausedForHeadset = false;
        sc.musicPausedForVideo = false;
    }
    sc.linkedPlaylist.reset();
    sc.musicSource = source;
    sc.musicLibraryStart = true;
    sc.folderVideos.clear();
    sc.videoPlaylist = false;
    sc.skippedTracks = sc.openQueueTries = 0;
    sc.skippedNote.clear();
    sc.queue.setRepeat(musicRepeatFromInt(settings_.musicRepeat()));
    sc.queue.setShuffle(settings_.musicShuffle());
    sc.queue.set(paths, at, nullptr, MusicQueue::Probe::Defer);
    sc.musicScroll = {};
    sc.musicPlayedFolded = true;
    sc.musicScreen = true;
    sc.musicTab = kMusicOpenTab;
    hudDismissed_ = false;
    lastControllerActivity_ = std::chrono::steady_clock::now();
    playQueueTrack(slot, at);
    sc.musicHeldPaused = false;  // (it plays, whatever the music before it did)
    selectScreen(slot);
    return !lastLoadFailed_;
#else
    (void)slot;
    (void)paths;
    (void)at;
    (void)source;
    return false;
#endif
}

bool App::addLibraryPathsToQueue(const std::vector<std::string>& paths, bool playNext) {
    const int slot = libraryInPanel_ ? kBackgroundMusicSlot : musicQueueTargetSlot();
    if (slot < 0) return false;
    if (paths.empty()) {
        showNotice("This music can't be reached right now", true);
        return false;
    }
    if (!addTracksToMusicQueue(slot, paths, playNext, false)) return false;
    if (paths.size() > 1) {
        showNotice(musiclib::countText(paths.size(), "song", "songs") + (playNext ? " play next" : " added to the queue"));
    }
    return true;
}

// ---------------------------------------------------------------------------
// Library folders

std::string App::musicPlaceName(const std::string& path) {
    if (path.rfind("/run/media/", 0) == 0) {
        const std::string card = sdCardMount();
        if (card.empty()) return {};
        return path == card || path.rfind(card + "/", 0) == 0 ? "SD card" : "USB drive";
    }
    if (path.empty() || path[0] == '/') return {};
    SmbCredentialsManager::LoginTarget t;
    return SmbCredentialsManager::instance().loginTargetFor(path, t) ? t.label : std::string();
}

std::string App::musicFolderReason(const std::string& path) const {
    std::string root;
    switch (checkMusicRoot(path, &root)) {
        case MusicRootCheck::Ok: break;
        case MusicRootCheck::Private: return "Vault folders can't be in the music library";
        case MusicRootCheck::HasLogin: return "This address can't be in the music library";
        case MusicRootCheck::Invalid:
        case MusicRootCheck::AlreadyIncluded: return path.empty() || path[0] == '/' ? "This folder can't be added" : "Open a folder of a share";
    }
    const std::string covering = musicIndex_.rootCovering(root);
    if (covering == root) return "This folder is in the music library already";
    if (!covering.empty()) return "It is part of \"" + musiclib::folderName(covering) + "\", which is in the library already";
    if (removableMissing(root)) return "The drive was removed";
    return {};
}

bool App::addMusicFolder(const std::string& path) {
    if (const std::string why = musicFolderReason(path); !why.empty()) {
        showNotice(why, true);
        return false;
    }
    if (musicIndex_.addRoot(path) != MusicRootCheck::Ok) {
        showNotice("This folder can't be added", true);
        return false;
    }
    showNotice("\"" + musiclib::folderName(path) + "\" is in the music library now");
    PIXELVR_LOG_INFO("Music library: a folder was added");
    return true;
}

void App::removeMusicFolder(const std::string& path) {
    musicIndex_.removeRoot(path);
    showNotice("\"" + musiclib::folderName(path) + "\" left the music library. No file was deleted.");
    PIXELVR_LOG_INFO("Music library: a folder was removed");
}

void App::retryMusicFolder(const std::string& path) {
    const auto roots = musicIndex_.snapshot();
    const bool login = std::any_of(roots->roots.begin(), roots->roots.end(), [&](const MusicRoot& r) {
        return r.path == path && r.state == MusicRootState::NeedsLogin;
    });
    if (login) {
        if (libraryInPanel_) openFullLibrary();  // (the form is the hub's)
        openShareLogin(path, SmbCredentialsManager::instance().loginRefused(path));
        return;
    }
    musicIndex_.rescan(path);
    showNotice("Checking \"" + musiclib::folderName(path) + "\"");
}

void App::retryMusicPage() {
    if (libraryView().snapshot() == nullptr) return;
    if (const int root = libraryView().blockedRoot(); root >= 0) {
        retryMusicFolder(libraryView().snapshot()->roots[static_cast<std::size_t>(root)].path);
        return;
    }
    const PlaylistInfo* p = libraryView().pagePlaylist();
    if (p == nullptr) return;
    if (isRemotePath(p->path) && SmbCredentialsManager::instance().loginBlocked(p->path)) {
        if (libraryInPanel_) openFullLibrary();
        openShareLogin(p->path.substr(0, p->path.find_last_of('/')), SmbCredentialsManager::instance().loginRefused(p->path));
        return;
    }
    refreshMusicPlaylists();
    showNotice("Looking for the playlist again");
}

// ---------------------------------------------------------------------------
// Options

void App::openLibraryMenu(const LibrarySubject& s) {
#ifdef PIXELVR_HAVE_FREETYPE
    if (musicLibraryView_.snapshot() == nullptr) return;
    const MusicLibrary& lib = *musicLibraryView_.snapshot()->library;
    const std::vector<uint32_t> tracks = librarySubjectTracks(s);
    const PlaylistInfo* playlist = s.kind == musiclib::Subject::Playlist ? musicLibraryView_.playlist(s.id) : nullptr;
    const bool there = !tracks.empty() || playlist != nullptr || s.kind == musiclib::Subject::PlaylistSong || s.kind == musiclib::Subject::Folder;
    musiclib::OptionsInput in;
    in.subject = there ? s.kind : musiclib::Subject::Nothing;  // (gone meanwhile)
    in.page = musicLibraryView_.page().kind;
    in.onOwnPage = s.ownPage;
    in.musicOpen = musicQueueTargetSlot() >= 0;
    in.playable = !librarySubjectPaths(s).empty();
    in.hasAlbum = !tracks.empty();
    int artist = -1;
    std::string name = "Music";
    if (in.subject == musiclib::Subject::Album) {
        const int a = lib.albumById(s.id);
        artist = musiclib::artistOfAlbum(lib, a);
        name = lib.albums()[static_cast<std::size_t>(a)].title;
    } else if (in.subject == musiclib::Subject::Song) {
        artist = musiclib::artistOfTrack(lib, static_cast<int>(tracks.front()));
        name = lib.track(tracks.front()).title;
    } else if (in.subject == musiclib::Subject::Artist) {
        name = lib.artists()[static_cast<std::size_t>(lib.artistById(s.id))].name;
        if (name.empty()) name = "Unknown Artist";
    } else if (playlist != nullptr) {
        name = playlist->name;
        in.linked = playlist->linked;
        in.listed = playlist->listed;
        in.stream = playlist->hls && playlist->available;
        in.playable = in.playable && playlist->available;
    } else if (in.subject == musiclib::Subject::PlaylistSong) {
        if (!tracks.empty()) artist = musiclib::artistOfTrack(lib, static_cast<int>(tracks.front()));
        const PlaylistInfo* of = musicLibraryView_.playlist(s.id);
        name = !tracks.empty() ? lib.track(tracks.front()).title
               : of != nullptr && s.at < static_cast<int>(of->songs.size()) ? of->songs[static_cast<std::size_t>(s.at)].title : "Song";
    } else if (in.subject == musiclib::Subject::Folder) {
        name = musiclib::folderName(s.path);
    }
    if (s.kind == musiclib::Subject::PlaylistSong) in.inFiles = !musiclib::filesPlace({s.path}).folder.empty();
    in.hasArtist = artist >= 0;
    in.ownArtistPage = artist >= 0 && artist == musicLibraryView_.pageArtist();
    musicMenuSubject_ = s;
    actionMenu_.visible = true;
    actionMenu_.page = menupage::Library;
    actionMenu_.title = "Options";
    actionMenu_.subtitle = name;
    actionMenu_.options.clear();
    actionMenu_.optionKinds.clear();
    for (const musiclib::Command c : musiclib::optionsFor(in)) actionMenu_.options.push_back(musiclib::commandName(c));
    actionMenu_.selectedOption = 0;
    actionMenu_.dividerBefore = -1;
    actionMenu_.editingRow = -1;
    actionMenu_.footer = buttonName(InputAction::Back) + ": Close";
    menuStack_.clear();
#else
    (void)s;
#endif
}

void App::chooseLibraryMenu(const std::string& opt, XrInputState& in) {
    using C = musiclib::Command;
    actionMenu_.visible = false;
    in.select = in.togglePlay = false;  // (a page or picker it opens must not take this press)
    if (musicLibraryView_.snapshot() == nullptr) return;
    const MusicLibrary& lib = *musicLibraryView_.snapshot()->library;
    const LibrarySubject s = musicMenuSubject_;
    const std::vector<uint32_t> tracks = librarySubjectTracks(s);
    const C c = musiclib::commandFromName(opt);
    const PlaylistInfo* playlist = s.kind == musiclib::Subject::Playlist || s.kind == musiclib::Subject::PlaylistSong
                                       ? musicLibraryView_.playlist(s.id) : nullptr;
    const bool general = c == C::SortName || c == C::SortArtist || c == C::SortNewest || c == C::CheckForNew || c == C::AddFolder;
    if (!general && tracks.empty() && playlist == nullptr && s.kind != musiclib::Subject::Folder) {
        showNotice("The library changed meanwhile: choose it again", true);
        return;
    }
    switch (c) {
        case C::Open:
            if (s.kind == musiclib::Subject::Album) musicLibraryView_.openAlbum(s.id);
            else if (s.kind == musiclib::Subject::Artist) musicLibraryView_.openArtist(s.id);
            else if (s.kind == musiclib::Subject::Playlist) musicLibraryView_.openPlaylist(s.id);
            break;
        case C::Play: {
            const int item = musicLibraryView_.focusedItem();
            if (s.kind == musiclib::Subject::PlaylistSong) {
                playLibraryPlaylist(s.id, s.at, LibraryStart::Song);
            } else if (s.kind != musiclib::Subject::Song) {
                playLibrarySubject(s, LibraryStart::Play);
            } else if (musicLibraryView_.trackAt(item) == static_cast<int>(tracks.front())) {
                activateMusicHit(musiclib::kHitItem + item);  // what A does on its row: the list from here
            } else {
                playLibraryTracks(tracks, 0, LibraryStart::Song, {});
            }
            break;
        }
        case C::Shuffle: playLibrarySubject(s, LibraryStart::Shuffle); break;
        case C::PlayNext: addLibraryPathsToQueue(librarySubjectPaths(s), true); break;
        case C::AddToQueue: addLibraryPathsToQueue(librarySubjectPaths(s), false); break;
        case C::AddToPlaylist: openPlaylistPicker(librarySubjectPaths(s)); break;
        case C::GoToAlbum:
            if (!tracks.empty()) musicLibraryView_.openAlbum(lib.albums()[lib.albumOf(tracks.front())].id);
            break;
        case C::GoToArtist: {
            const int a = s.kind != musiclib::Subject::Album && !tracks.empty() ? musiclib::artistOfTrack(lib, static_cast<int>(tracks.front()))
                                                            : musiclib::artistOfAlbum(lib, lib.albumById(s.id));
            if (a >= 0) musicLibraryView_.openArtist(lib.artists()[static_cast<std::size_t>(a)].id);
            break;
        }
        case C::ShowInFiles: {
            if (s.kind == musiclib::Subject::Folder) {
                showInFiles({s.path, {}});
                break;
            }
            std::vector<std::string> paths;
            if (s.kind == musiclib::Subject::PlaylistSong) paths.push_back(s.path);
            else for (const uint32_t t : tracks) paths.push_back(lib.track(t).path);
            showInFiles(musiclib::filesPlace(paths));
            break;
        }
        case C::SortName:
        case C::SortArtist:
        case C::SortNewest: activateMusicHit(musiclib::kHitSortFirst + static_cast<int>(c) - static_cast<int>(C::SortName)); break;
        case C::CheckForNew:
            if (s.kind == musiclib::Subject::Folder) {
                retryMusicFolder(s.path);
                break;
            }
            musicIndex_.rescan();
            showNotice("Checking for new music");
            break;
        case C::AddFolder: startMusicFolderPick(); break;
        case C::RemoveFromLibrary: removeMusicFolder(s.path); break;
        case C::AddToPlaylists: changePlaylistLibrary(PlaylistLibraryAction::AddLink, playlist->path); break;
        case C::RemoveFromPlaylists: changePlaylistLibrary(PlaylistLibraryAction::RemoveLink, playlist->path); break;
        case C::Rename:
            openKeyboard("Rename Playlist", playlist->name, false, in, [this, path = playlist->path](const std::string& name) {
                changePlaylistLibrary(PlaylistLibraryAction::RenameFile, path, name);
            });
            textEntry_.enterLabel = "Rename";
            break;
        case C::Delete:
            askConfirm("Delete Playlist?", "\"" + playlist->name + "\" is deleted permanently. The songs stay.", "Yes, Delete",
                       [this, path = playlist->path] { changePlaylistLibrary(PlaylistLibraryAction::DeleteFile, path); });
            break;
        case C::Cancel: break;
    }
    xr_.triggerHaptic(navHand(), 0.020f, 0.0f, 0.4f);
}

void App::showInFiles(const musiclib::FilesPlace& place) {
#ifdef PIXELVR_HAVE_FREETYPE
    if (place.folder.empty()) return;
    musicLibraryOpen_ = false;
    hubNavZone_ = VulkanRenderer::kNavContent;
    browser_.openFolderAt(place.folder, place.entry);
#else
    (void)place;
#endif
}

}  // namespace pixelvr
