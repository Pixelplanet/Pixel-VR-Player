#pragma once
// Shared "everything of this media kind in this folder" helper, used by the
// picture slideshow, music queue (App::buildMusicQueue), and folder video
// stepping (App::noteFolderVideos) so all three share the file browser's sort
// modes (0 = Name, 1 = Newest, 2 = Largest) and sortReversed direction across
// local folders, network shares, and the vault.

#include "ui/browser.hpp"

#include <string>
#include <vector>

namespace pixelvr {

enum class FolderMediaKind {
    Pictures,
    Audio,
    Videos,
};

bool matchesFolderMediaKind(FolderMediaKind kind, const std::string& name);

std::vector<std::string> collectFolderMedia(const std::string& targetPath,
                                            FolderMediaKind kind,
                                            int sortMode = 0,
                                            bool sortReversed = false,
                                            const std::vector<Browser::Entry>* browserEntries = nullptr,
                                            const std::string& browserLocation = std::string());

#ifdef PIXELVR_HAVE_FREETYPE
inline std::vector<std::string> collectFolderMedia(const std::string& targetPath,
                                                   FolderMediaKind kind,
                                                   const Browser& browser) {
    return collectFolderMedia(targetPath, kind, browser.sortMode(), browser.sortReversed(),
                              &browser.entries(), browser.currentLocation());
}
#endif

}  // namespace pixelvr
