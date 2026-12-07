#pragma once

#include <mutex>
#include <string>

namespace pixelvr {

// libsmbclient (Samba) is NOT thread-safe: it keeps process-global talloc, name
// cache, and connection state. Calling it from more than one thread at once (the
// file browser's directory scans, async downloads, and the media engine's SMB
// streaming prefetch) corrupts that state and aborts inside Samba name
// resolution (talloc_get_type_abort -> SIGABRT). Serialize EVERY libsmbclient
// entry point on this one process-wide lock. Hold it only around the actual
// libsmbclient calls (per read/seek chunk for streaming), never across waits, so
// the threads still interleave.
inline std::mutex& smbGlobalLock() {
    static std::mutex lock;
    return lock;
}

// The address as libsmbclient wants it. It reads "%20" in an address as a space, so a file whose
// name really holds such text ("percent%20sign.mp4") was looked up under another name (not found,
// size 0, "no longer there" on delete). Every '%' is written "%25", which it reads back as '%'.
// For every smbc_* call that takes an address; names from smbc_readdir are plain and need nothing.
inline std::string smbUrl(const std::string& uri) {
    if (uri.find('%') == std::string::npos) return uri;
    std::string out;
    out.reserve(uri.size() + 8);
    for (const char c : uri) {
        if (c == '%') out += "%25";
        else out += c;
    }
    return out;
}

} // namespace pixelvr
