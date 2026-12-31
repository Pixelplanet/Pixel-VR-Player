#pragma once
// The hub's left rail: which tab stands where, and how the sections below them share what is left. Pure
// (panel metres, y up), used by the drawing, the laser test and the button navigation alike, so they can
// not disagree. Checked headlessly by music_library_test.
//
// Tabs from the top: Files, Music (Settings > Playback > Background Music), Downloads, Settings, then the
// user's web shortcuts. A tab's position changes with the Music tab; its hover id never does.

#include <algorithm>

namespace pixelvr::hub_rail {

// The Music tab's sections (Playlists, Recent, Albums, Artists, Folders) at rest, under "LIBRARY".
constexpr float kMusicSubTop = -0.040f, kMusicSubPitch = 0.066f, kMusicSubHalfH = 0.030f;
constexpr float musicSubResting(int sub) { return kMusicSubTop - kMusicSubPitch * static_cast<float>(sub); }

constexpr int kMaxShortcuts = 7;
constexpr int kMaxFixedTabs = 4;
constexpr int kMaxTabs = kMaxFixedTabs + kMaxShortcuts;

// Hover ids: 0 Files, 1 Downloads, 2 Settings, 3..8 sections, 9 Lock Vault, 10.. shortcuts, 20.. their
// Incog badges, 30 / 31 the seventh / eighth section, 32 Music, 40 the Close Player power button.
constexpr int kFilesId = 0, kDownloadsId = 1, kSettingsId = 2, kMusicId = 32;
constexpr int kPowerId = 40;
constexpr int kShortcutIdBase = 10;
constexpr int kShortcutIncogIdBase = 20;

// The places of Files: 0 Home, 1 Videos, 2 Music, 3 Playlists, 4 Network, 5 Downloads, 6 Bookmarks, 7 Vault
// (Browser::activeFilter). With the Music tab, Playlists are there instead.
constexpr int kPlaylistsPlace = 3;
constexpr int filesPlaceAt(int pos, bool music) { return music && pos >= kPlaylistsPlace ? pos + 1 : pos; }
constexpr int filesPosOf(int place, bool music) {
    return !music || place < kPlaylistsPlace ? place : (place == kPlaylistsPlace ? -1 : place - 1);
}

struct Rail {
    bool music = true;  // the Music tab is there
    int shortcuts = 2;
    int settingsSections = 7;  // Settings' sections: 8 while the vault is open

    int fixedTabs() const { return music ? 4 : 3; }
    int tabs() const { return fixedTabs() + shortcuts; }
    // The hover id of the tab at `pos`, and back (-1: no such tab).
    int idAt(int pos) const {
        if (pos < 0 || pos >= tabs()) return -1;
        if (pos >= fixedTabs()) return kShortcutIdBase + pos - fixedTabs();
        constexpr int kWith[4] = {kFilesId, kMusicId, kDownloadsId, kSettingsId};
        return music ? kWith[pos] : pos;
    }
    int posOf(int id) const {
        for (int p = 0; p < tabs(); ++p) {
            if (idAt(p) == id) return p;
        }
        return -1;
    }

    // Five tabs keep the classic 7 cm pitch; more tighten it a little, then the tabs grow downward and the
    // sections below slide down (and compress) to make room. With 11 the last one ends where the tenth does.
    float pitch() const { return tabs() <= 5 ? 0.070f : (tabs() <= 10 ? 0.060f : 0.054f); }
    float halfH() const { return tabs() <= 5 ? 0.030f : (tabs() <= 10 ? 0.026f : 0.0235f); }
    float y(int pos) const { return 0.365f - pitch() * static_cast<float>(pos); }
    // The laser's extra room above and below a tab: never into the next one.
    float hitPad(float pad) const { return std::min(pad, 0.5f * pitch() - halfH()); }
    float dividerY() const { return std::min(0.035f, y(tabs() - 1) - 0.050f); }

    // Sections: their resting layout shifted by how far the divider moved, then compressed so the lowest
    // item (and the vault lock) stay on the panel.
    float subShift() const { return dividerY() - 0.035f; }
    float subSqueeze() const {
        const float lowest = -0.47f + subShift();  // the lock button at rest + shift
        constexpr float kFloor = -0.515f;
        const float span = -0.47f - (-0.01f);  // highest to lowest resting item
        return lowest < kFloor ? (kFloor - (-0.01f + subShift())) / span : 1.0f;
    }
    float subY(float resting) const { return (-0.01f + subShift()) + (resting - (-0.01f)) * subSqueeze(); }
    float subHalfH(float resting) const { return resting * std::min(1.0f, subSqueeze() + 0.15f); }
    // The Music sections': as high as their (compressed) pitch allows, never into the next one.
    float musicSubHalfH() const { return std::min(kMusicSubHalfH, 0.5f * kMusicSubPitch * subSqueeze() - 0.001f); }
    // Settings' sections: an eighth one and Lock Vault move them closer together.
    float settingsSubPitch() const { return (settingsSections > 7 ? 0.0577f : 0.066f) * subSqueeze(); }
    float settingsSubY(int sub) const { return subY(-0.01f) - settingsSubPitch() * static_cast<float>(sub); }
    float settingsSubHalfH() const {
        return std::min(settingsSections > 7 ? 0.0268f : 0.030f, 0.5f * settingsSubPitch() - 0.001f);
    }
};

}  // namespace pixelvr::hub_rail
