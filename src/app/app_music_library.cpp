// The music library in the app (docs/MUSIC_PLAYER.md stage 7, docs/concepts/MUSIC_LIBRARY_UI.md): the index
// (app/music_index), what tells it about played, moved and deleted files, and the hub's Music tab.

#include "app/app.hpp"

#include "app/vault_manager.hpp"
#include "net/remote_fs.hpp"
#include "util/logging.hpp"
#include "util/media_files.hpp"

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
    if (home && *home) o.diskDir = std::string(home) + "/.cache/pixelvr/music-covers";
    return o;
}

void App::updateMusicIndex() {
    // (A bench run neither reads nor changes what the user has played; it needs no library either.)
    const bool on = settings_.musicLibrary() && benchScriptPath_.empty();
    if (on == musicIndexOn_) return;
    musicIndexOn_ = on;
    if (!on) {
        if (musicIndexStarted_) musicIndex_.cancelScan();
    } else if (musicIndexStarted_) {
        musicIndex_.rescan();
    } else {
        musicIndexStarted_ = true;
        musicIndex_.start();
    }
}

void App::musicForget(const std::vector<std::string>& paths, bool intoVault) {
    if (paths.empty()) return;
    musicIndex_.forget(paths);
    if (intoVault) musicCovers_.clearAll();
    if (!musicIndexStarted_ && benchScriptPath_.empty()) {
        // The library is off: its files from before are still there and must not keep the names. The
        // worker is started for that, without a scan.
        musicIndexStarted_ = true;
        musicIndex_.start();
        musicIndex_.cancelScan();
    }
}

void App::musicPurgePrivate() {
    musicIndex_.purgePrivate();
    musicCovers_.clearAll();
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

}  // namespace pixelvr
