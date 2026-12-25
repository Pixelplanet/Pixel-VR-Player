#pragma once
// Network file access beyond SMB: SFTP (libssh) and WebDAV (libcurl). Both are
// optional at build time (PIXELVR_HAVE_LIBSSH / PIXELVR_HAVE_CURL).
//
// URIs: sftp://host[:port]/abs/path, dav://host[:port]/path (http) and
// davs://host[:port]/path (https). Credentials come from SmbCredentialsManager,
// matched by protocol, host and port.

#include "util/edit_fs.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pixelvr {

struct RemoteEntry {
    std::string name;
    bool dir = false;
    uint64_t size = 0;
    int64_t mtime = 0;
    // Not to be shown: SMB (listRemoteFolder) when the server marks it hidden; SFTP / WebDAV a name
    // starting with '.' (set by listRemoteFolder; remoteList leaves it false).
    bool hidden = false;
};

// Sequential reader with random access. Calls block; one thread at a time.
class RemoteFile {
public:
    virtual ~RemoteFile() = default;
    virtual int64_t size() const = 0;
    virtual int read(uint8_t* buf, int n) = 0;  // <0 error, 0 eof
    virtual bool seek(int64_t pos) = 0;
    // The most to ask the server for in one go from the next read on (a WebDAV read returns nothing before all of it
    // is there; the others read piece by piece).
    virtual void limitRequest(int64_t) {}
    // File name the server suggests (Content-Disposition; http(s) only), else "".
    virtual std::string fileName() const { return {}; }
    // Bytes that came over the network so far, read-ahead included (-1: not counted).
    virtual int64_t bytesFetched() const { return -1; }
};

inline bool hasPrefix(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
// Handled by remote_fs.cpp (everything but SMB).
inline bool isRemoteFsPath(const std::string& p) {
    return hasPrefix(p, "sftp://") || hasPrefix(p, "dav://") || hasPrefix(p, "davs://");
}
// A plain web URL: only ever downloaded (read-only), never browsed.
inline bool isHttpUrl(const std::string& p) { return hasPrefix(p, "http://") || hasPrefix(p, "https://"); }
// Any network path: SMB or one of the above.
inline bool isRemotePath(const std::string& p) { return hasPrefix(p, "smb://") || isRemoteFsPath(p); }
// "SMB" / "SFTP" / "WebDAV" for display; empty for local paths.
inline const char* remoteProtocolLabel(const std::string& p) {
    if (hasPrefix(p, "smb://")) return "SMB";
    if (hasPrefix(p, "sftp://")) return "SFTP";
    if (hasPrefix(p, "dav://") || hasPrefix(p, "davs://")) return "WebDAV";
    return "";
}

struct RemoteUri {
    std::string protocol;  // sftp | dav | davs | http | https
    std::string url;       // http(s) only: the address, used verbatim (query string included)
    std::string host;
    int port = 0;          // 0 = the protocol's default
    std::string path;      // starts with '/'
};
bool parseRemoteUri(const std::string& uri, RemoteUri& out);
std::string urlDecode(const std::string& in);
std::string urlEncodePath(const std::string& in);
// "sftp://host:22/a/b" -> "sftp://host:22/a" ("" above the server root)
std::string remoteParent(const std::string& uri);

// A share that needs a login, or refused the one given (SFTP / WebDAV): `err` is then exactly
// kRemoteLoginError, so callers can ask for a login instead of showing a plain failure. Where a
// login was refused, further tries fail at once until it changes (no wrong password sent again).
extern const char* const kRemoteLoginError;
inline bool isRemoteLoginError(const std::string& err) { return err == kRemoteLoginError; }
// Access denied where the same login already worked on that server: a folder or file the login
// may not open (not a login problem: no sign-in is asked for, nothing is blocked).
extern const char* const kRemotePermissionError;
inline bool isRemotePermissionError(const std::string& err) { return err == kRemotePermissionError; }
// The server answered that this file or one of its parent directories is absent.
extern const char* const kRemoteNotFoundError;

// Takes an SFTP server out of the player's known_hosts file (it became a vault share: its host key
// is then only kept in memory, see sshConnect).
void remoteForgetHostKey(const std::string& host, int port);

// `cancelled` (optional): asked between entries (SFTP) and about once a second while a WebDAV request
// waits for the server; true ends the listing, which then fails with err "cancelled".
bool remoteList(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
                const std::function<bool()>& cancelled = {});
// `smallReads`: a reader that takes a few small pieces (thumbnails: a header and one picture) asks the
// server for small amounts after each jump instead of the big read-ahead playback and downloads want.
// `cancelled` (small readers, optional): asked while a WebDAV request waits for the server (about once a
// second; true ends it, the read or open fails) and before each retry; SFTP small reads give up after a
// short timeout instead (libssh cannot be interrupted in a wait).
std::unique_ptr<RemoteFile> remoteOpen(const std::string& uri, std::string& err, bool smallReads = false,
                                       std::function<bool()> cancelled = {});
// Deletes a file or folder (SFTP: everything in it, deepest first, symlinks removed and never
// followed; WebDAV: one DELETE, the server removes what is inside). Blocks: run it off the frame
// thread. `stop` (optional) ends it between items. Something gone meanwhile inside a folder counts
// as deleted; the item itself gone is an error ("it is no longer there"). `isDir` only shapes the
// WebDAV address (SFTP asks the server what the item is).
bool remoteDelete(const std::string& uri, bool isDir, std::string& err, const std::atomic<bool>* stop = nullptr);

// Writing a picture's orientation (app/picture_orientation_writer.cpp): a file system for SFTP (null on
// failure, `why` says why), and the whole WebDAV edit (fetch, change the header, put it back only if
// the file is unchanged). Blocking: worker thread only.
std::unique_ptr<EditFs> makeSftpEditFs(const std::string& uri, std::function<bool()> interrupted, EditError& why);
// Replace a small WebDAV file with PUT to a sibling and MOVE, or conditional PUT
// if the server doesn't allow a temporary resource or MOVE. Worker thread only.
EditError replaceDavFile(const std::string& uri, const std::string& body);
OrientationWriteResult writeDavJpegOrientation(const std::string& uri, int target, int64_t expectSize,
                                               int64_t expectMtime, const std::function<bool()>& interrupted);

// Closes the SFTP connections small readers (thumbnails) kept for the next one (remoteOpen smallReads).
// The thumbnail worker calls it once it has been idle a while, so no SSH session stays open to the server,
// or on a login that has since been changed or removed.
void remoteDropIdleConns();

// Network playback activity, so background network work (thumbnails) never takes bandwidth or the SMB
// lock from a video that needs them now: it runs only while every open stream has enough read ahead
// (backgroundMayRead). MediaEngine reports it: a stream opened / closed, and each read (its
// decoder reads packets while playing, its read-ahead while buffering). Busy = a network stream is open
// and either a read is in progress (waitBegin .. waitEnd: a network read, or the decoder waiting for data
// that has not arrived) or one ended within the last 3 s; a paused video with a full buffer, or one at its
// end, is not.
namespace netplay {
void streamOpened();
void streamClosed();
void noteRead();
void waitBegin();
void waitEnd();
bool busy();
// Network streams open now (playing, paused or still opening). A paused one is not busy(), but an SMB
// connect for a thumbnail would make its next seek wait for the SMB lock: those wait while one is open.
int openStreams();
// Whether background work (thumbnails, queue covers, tags, lyrics) may read from a share now: nothing plays from
// the network, or every open stream has its cushion (cushionOn .. cushionOff: its read-ahead is well filled, or holds
// the rest of the file; none while its server fails). The work then takes short turns with it: libsmbclient takes one call at a time in
// the whole process (util/smb_lock.hpp; its thread switch smbc_thread_posix is declared but not in the library), and
// a thumbnail costs about 0.1 to 1 s on a home network against 4 s of cushion (ReadAhead). A stream that opens, seeks
// or runs low has none: background reads stop at their next step.
// Until 2026-12-25 they waited for as long as a network stream was open.
void cushionOn();
void cushionOff();
bool backgroundMayRead();
// An SMB server that did not answer background work (a NAS asleep or switched off): each further try would hold the
// SMB lock for the whole timeout again, and with it the playing stream's reads. While a network stream is open such
// a server is left alone for a minute (smbServerQuiet: true); by its host name, in memory only.
void smbServerSilent(const std::string& uri);
void smbServerAnswered(const std::string& uri);
bool smbServerQuiet(const std::string& uri);
// waitBegin .. waitEnd for one scope.
struct Waiting {
    Waiting() { waitBegin(); }
    ~Waiting() { waitEnd(); }
    Waiting(const Waiting&) = delete;
    Waiting& operator=(const Waiting&) = delete;
};
// Whether a background share lookup (the late folder-cover / sidecar-.lrc fetch, MU1 stage 6)
// must yield right now. The same rule as the music tag probe: never while a network read is in
// progress or just ended (busy); on smb:// also never while any stream is open, the lookup's own
// track's included. Each lookup on a share makes a fresh SMB context, and its connect, session
// setup, tree connect and open all run inside one hold of the SMB lock (up to the 5 s background
// timeout per wait), so the playing stream's next read or seek, a skip and a gapless prepare would
// wait behind it. On SMB the lookup therefore runs only when no SMB stream is open. Pure: tested
// headless.
inline bool backgroundShareLookupShouldWait(const std::string& uri, bool isBusy, int openStreamCount) {
    return isBusy || (uri.rfind("smb://", 0) == 0 && openStreamCount > 0);
}
// What the player's lookups ask: that rule, except that a stream with its cushion does not hold them up (a server
// that did not answer just now does).
inline bool backgroundShareLookupShouldWait(const std::string& uri) {
    if (smbServerQuiet(uri)) return true;
    return !backgroundMayRead() && backgroundShareLookupShouldWait(uri, busy(), openStreams());
}
}  // namespace netplay

}  // namespace pixelvr
