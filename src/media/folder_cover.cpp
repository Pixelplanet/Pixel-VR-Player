#include "media/folder_cover.hpp"

#include "media/folder_scan.hpp"

#include <vector>

namespace pixelvr {

std::string folderCoverPath(const std::string& trackPath, const std::function<bool()>& cancelled) {
    if (mediaPathPrivate(trackPath)) return {};
    const std::string folder = folderOfPath(trackPath);
    if (folder.empty()) return {};
    // Priority order; matched case-insensitively against the folder listing.
    static const std::vector<std::string> kCandidates = {
        "cover.jpg", "folder.jpg", "front.jpg", "cover.png", "album.jpg",
    };
    const std::string name = findInFolder(folder, kCandidates, cancelled);
    if (name.empty()) return {};
    return folder + "/" + name;
}

void clearFolderCoverCache() { clearFolderScanCache(); }

}  // namespace pixelvr
