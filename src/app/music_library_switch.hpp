#pragma once
// The music library (its index, the hub's Music tab, the side panel's Library tab) is parked: the code stays
// and is tested, the player is built without it. cmake -DPIXELVR_MUSIC_LIBRARY=ON brings it back
// (docs/MUSIC_LIBRARY_PARKED.md).

namespace pixelvr {

#ifdef PIXELVR_MUSIC_LIBRARY
inline constexpr bool kMusicLibraryBuiltIn = true;
#else
inline constexpr bool kMusicLibraryBuiltIn = false;
#endif

// Only the tests change it (before they make an App), to check both states in one build.
inline bool musicLibrarySwitchForTest = kMusicLibraryBuiltIn;

// The one question everything of the library asks. (SettingsMenu::musicLibraryOn: and Music is on.)
inline bool musicLibraryAvailable() { return musicLibrarySwitchForTest; }

}  // namespace pixelvr
