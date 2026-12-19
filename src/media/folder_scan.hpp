#pragma once
// Per-folder file-name listings, cached for the session, shared by the music
// folder-cover fallback and the sidecar .lrc lookup (MU1 stage 6). Local
// folders are listed from the disk, smb:// sftp:// dav(s):// shares through
// listRemoteFolder. A successful listing (even one without a match) is cached
// per folder, so a missing file is looked up once per folder per session; a
// cancelled or failed remote scan is not cached (it is retried later).
// Worker threads only: never called on the XR frame thread.

#include <functional>
#include <string>
#include <vector>

namespace pixelvr {

// True for paths that must never reach these lookups: the vault (encrypted
// files, private folders, vault shares) and http(s) streams.
bool mediaPathPrivate(const std::string& path);

// The folder part of a file path ("/a/b/t.mp3" -> "/a/b",
// "smb://host/share/a/t.mp3" -> "smb://host/share/a"). Empty when there is none.
std::string folderOfPath(const std::string& path);

// Looks up `candidates` (already lowercased) in the folder's listing,
// case-insensitively, in candidate order; returns the entry's actual name, or
// empty when none matches. Private paths are refused (empty, not cached).
// `cancelled` aborts a remote scan (nothing is cached then).
std::string findInFolder(const std::string& folderUri,
                         const std::vector<std::string>& candidatesLower,
                         const std::function<bool()>& cancelled = {});

// Test hook: drops the session cache.
void clearFolderScanCache();

}  // namespace pixelvr
