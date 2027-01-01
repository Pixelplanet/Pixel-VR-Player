#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace pixelvr {

// What a walk of an smb:// folder can tell about server-side symlinks (see tools/nettest/README.md,
// "Symlinks over SMB"). A link is only detectable where the server shows it: a Windows server marks it
// with the reparse-point attribute; Samba (Synology, QNAP, TrueNAS, Linux) shows a followed link as an
// ordinary entry, but with the id of what it points to, which gives it away when that is inside the
// folder or beside it (its parent folder). A link to somewhere else, a link Samba hides
// (follow symlinks = no, wide links = no) and SMB1 servers stay invisible.
struct SmbLinkScan {
    bool ok = false;        // false: the walk did not finish (error says why; stopped = cancelled)
    bool stopped = false;
    std::string error;
    int items = 0;          // entries seen (files and folders, links included, hidden ones too)
    int folders = 0;        // of which folders
    int links = 0;          // entries that are certainly links: reparse attribute or a folder seen twice
    int linksByAttr = 0;    //   (reparse attribute)
    int linksByInode = 0;   //   (same folder id as another folder, same content)
    int maybeLinks = 0;     // files with the same id, size and date as another file: a hard link or a link
    int maybeFiles = 0;     //   (how many different files that is: a file with three names counts once)
    std::vector<std::string> maybePaths;  // every name of those files (all kept by a delete; also in keepPaths)
    // Addresses (as the walk built them: folder + "/" + name) of the certain links, and what a delete
    // must leave in place: those links, plus a folder inside the walked one that a link shares its id
    // with (which of the two names is the link cannot be told; one of them points at the other).
    std::vector<std::string> linkPaths;
    std::vector<std::string> fileLinkPaths;  // of linkPaths: the ones that are files (reparse attribute)
    std::vector<std::string> keepPaths;
};
// Walks `uri` (smb://host/share/folder) the way the delete does (depth limit 24, SMB lock held per
// folder, never across the walk) and counts links. Blocks; call it from a worker thread. `stop` ends it.
// `maxItems` > 0 ends the walk with an error after that many entries (a loop the server hides from the
// ids would otherwise run to the depth limit through every branch).
// `progress` (optional) counts the entries seen so far, for a "checking" display.
SmbLinkScan smbScanLinks(const std::string& uri, const std::atomic<bool>& stop, int maxItems = 0,
                         std::atomic<int>* progress = nullptr);

// What the confirmation of a network delete says (see Browser::startDeleteCheck). `check` is the
// finished check of an SMB folder, or null (files, SFTP, WebDAV, no check). Paragraphs are separated
// by '\n'.
struct DeleteCheckResult {
    std::string uri;
    bool ok = false;          // the walk finished (else `error`; a failed check does not block the delete)
    std::string error;
    int items = 0;            // entries inside the folder (all levels)
    int keptLinks = 0;        // certain links the delete leaves (not counting ones inside another kept one)
    int keptLinkDirs = 0;     //   of which links to folders
    int keptTargets = 0;      // folders inside that a kept link points to (kept with it)
    int keptMaybe = 0;        // files that appear under two or more names inside (kept, every name)
    int keptMaybeNames = 0;   //   how many names that is (not counting ones inside another kept folder)
    std::vector<std::string> keepPaths;
};
std::string networkDeleteQuestion(const std::string& label, bool isDir, bool isSmb, const DeleteCheckResult* check);
// The line every SMB folder delete question carries.
extern const char* const kSmbLinkWarning;

// A navigable file browser over local storage and SMB network shares. Pure model
// (no rendering): the app drives selection/navigation and the renderer draws the
// entries() list. SMB files are downloaded to local storage before playback.
class Browser {
public:
    struct Entry {
        std::string label;        // text shown in the list
        std::string path;         // local path or smb:// / sftp:// / dav(s):// URI (empty for actions)
        bool isDir = false;       // navigable container
        bool isVideo = false;     // playable file
        bool isBack = false;      // ".." navigation
        bool isNetwork = false;   // "Network (SMB)" entry point
        std::string detail;       // human-readable type/size for the row
        long long size = 0;       // bytes (0 if unknown)
        std::string previewPath;  // video file inside folder or self (for thumbnail)
        long long mtime = 0;      // last-modified time (seconds, for sorting)
        // A file or folder inside a network share (not a workgroup, server or share itself): the
        // only network rows Delete may offer.
        bool inShare = false;
        // A folder's card shows a mosaic of these pictures / videos directly in it (name order). Empty
        // when the scan found none; a fallback picture (one level deeper, or audio) is the single
        // member.
        std::vector<std::string> previewMembers;
        bool playlistLink = false;
        bool playlistUnavailable = false;
    };
    // Listing order within folders and files: 0 = name, 1 = newest first,
    // 2 = largest first; reversed gives Z-A, oldest first, smallest first.
    // Folders always stay ahead of files, and folders with media ahead of empty ones.
    // The order and the view belong to the folder shown: every folder starts at Name A-Z with
    // the global view, and a change the user makes there is remembered for that folder only
    // (src/app/folder_prefs.hpp). Special pages (Bookmarks, the network list, ...) keep no choice.
    void setSortMode(int mode, bool reversed = false);
    int sortMode() const { return sortMode_.load(); }
    bool sortReversed() const { return sortRev_.load(); }
    // The view of the folder shown (0 = Large, 1 = Grid, 2 = List): its own choice, else the global one.
    int viewMode() const { return viewMode_.load(); }
    // The user picked a view in the folder shown (remembered for that folder, like the order).
    void setViewMode(int mode);
    // The global view setting: what folders without their own choice get (App, once at start-up).
    void setViewFallback(int mode) {
        viewFallback_.store(((mode % 3) + 3) % 3);
        viewMode_.store(((mode % 3) + 3) % 3);
    }
    // InstallPlugin: a local .pvrplugin file was chosen; `playPath` holds its path.
    enum class Result { None, Navigated, Play, AddSmbShare, InstallPlugin };

    Browser();

    // (Re)opens the browser at the start location (local home directory).
    void open();
    // Opens the browser directly at a local directory (used when a finished
    // folder download is selected).
    void openPath(const std::string& localDir);
    // Direct shortcut navigation (for spatial browser sidebar rail)
    void openNetwork();
    // The folder `dir` (local or on a share) with the focus on its entry `child` (Show in Files).
    void openFolderAt(const std::string& dir, const std::string& child);
    void openHome();
    void openVideos();
    void openMusic();
    void openPlaylists(const std::string& playlistDir);
    bool onPlaylists() const { return location_ == "playlists://"; }
    void openDownloads();
    void openDrives();
    void openVault();
    struct Bookmark {
        std::string path;
        std::string label;
    };
    void openBookmarks();
    void addBookmark(const std::string& path, const std::string& label = "");
    void removeBookmark(const std::string& path);
    bool isBookmarked(const std::string& path) const;
    bool isCurrentBookmarked() const { return isBookmarked(location_); }
    const std::vector<Bookmark>& bookmarks() const { return bookmarks_; }
    void loadBookmarks();
    void saveBookmarks() const;
    bool onBookmarks() const { return location_ == "bookmarks://"; }

    void openQuickPath() { openBookmarks(); }
    void setQuickPath(const std::string& path) { addBookmark(path); }
    const std::string& quickPath() const { return quickPath_; }
    bool isCurrentQuickPath() const { return isCurrentBookmarked(); }
    bool inVault() const;
    // Browsing inside a vault network share (a private address).
    bool inPrivateShare() const;
    // The vault locked: every trace of vault shares goes (rows, bookmarks kept in memory, folder
    // history, the status line; their downloads are stopped and leave the list). The browser itself
    // stays where it is: the caller leaves a vault share first. The vault's download folder is
    // emptied (at once, or when the stopped download's thread has ended), so no plain copy of a
    // vault-share download outlasts the lock.
    void forgetPrivate();
    // A download from a vault share (into the vault) is running or queued.
    bool downloadingIntoVault() const;
    // Shares moved into / out of the vault (a share's vault switch saved): a download whose share no
    // longer matches where it writes stops (its partial file goes); queued ones get the new place.
    // Returns how many downloads were stopped or failed (0: nothing to tell the user).
    int reconcileVaultDownloads();
    // Quit: the running download stops at once (a paused one too) and its partial file goes; the
    // queue is dropped. Called before the XR / Vulkan teardown, so the player never waits for one.
    void shutdownDownloads();
    // The same without the wait: the queue goes and the running download is told to stop. Its thread
    // removes the partial file (a second or so for a big one) while the frames go on; once
    // downloadActive() is false, shutdownDownloads() returns at once.
    void beginShutdownDownloads();
    // `path` must not be played or opened now: a running or queued download writes it, or it is in
    // the vault's download folder (a plain copy waiting to be encrypted).
    // (A finished file inside a folder that is still downloading is not one: it has its real name.)
    bool isUnfinishedDownload(const std::string& path) const;
    // Shown instead of the vault while it lives on an SD card that is not inserted.
    static constexpr const char* kVaultMissing = "vault://missing";
    // A row that Move / Copy / Rename / Delete may act on (not "..", Network, placeholders, the SD card
    // itself, files still being written).
    bool isFileActionTarget(const Entry& e) const;
    bool deleteFocused(std::string& deletedName);
    // Network shares (SMB, SFTP, WebDAV): a file or folder inside a share that Delete may act on.
    bool isRemoteDeleteTarget(const Entry& e) const;
    // Deletes `e` (folders with everything in them) on a thread of its own: the network can be
    // slow. False with `why` when it can't start (one at a time; not a download's source).
    bool startRemoteDelete(const Entry& e, std::string& why);
    bool remoteDeleteActive() const { return rdActive_.load(); }
    // An SMB folder: before the question, it is walked for server-side links (smbScanLinks) on a thread
    // of its own; the delete then leaves the links found (and so their folders). The same guards as
    // startRemoteDelete. deleteCheckState(): 0 none, 1 checking, 2 done (deleteCheckResult() filled).
    // cancelDeleteCheck() stops the walk (it ends after the request it is on) and forgets it.
    static bool needsDeleteCheck(const Entry& e);
    bool startDeleteCheck(const Entry& e, std::string& why);
    int deleteCheckState();
    int deleteCheckProgress() const { return dcProgress_.load(); }
    bool deleteCheckRunning() const { return dcRunning_.load(); }  // (also a cancelled one, until its walk ends)
    const DeleteCheckResult& deleteCheckResult() const { return dcResult_; }
    void cancelDeleteCheck();
    // A finished network delete, once: what to tell the user, whether it worked, and whether that
    // text is private (a vault share: the notice goes when the vault locks).
    bool takeRemoteDeleteResult(std::string& message, bool& ok, bool& priv);
    // After a move: bookmarks follow the file / folder; into the vault they are dropped (a public
    // bookmark must not keep a name that is now private).
    void retargetBookmarks(const std::string& from, const std::string& to);
    void dropBookmarksUnder(const std::string& path);
    bool renameFocused(const std::string& newName);
    // Folder path as clickable levels, root first (the last one is the current folder).
    struct Crumb {
        std::string label;
        std::string path;
        bool smb = false;
    };
    std::vector<Crumb> crumbs() const;
    void openCrumb(int index);
    // New folder inside the current local folder (not on network shares).
    bool canCreateFolder() const;
    bool createFolder(const std::string& name);
    const std::string& currentLocation() const { return location_; }
    const std::string& currentPath() const { return location_; }
    std::string parentDir() const;
    std::string homeDir() const;
    std::string videosDir() const;
    std::string downloadsDir() const;
    bool isOpen() const { return open_; }
    // The download worker yields the shared SMB connection while the browser is
    // open, so directory listing stays responsive (downloads resume afterwards).
    void setOpen(bool o) {
        open_ = o;
        browseOpen_.store(o);
        if (!o) cancelPlaylistScan_.store(true);
    }

    const std::string& title() const { return title_; }
    const std::string& status() const { return status_; }
    void setStatus(const std::string& text) { status_ = text; }
    void rescan();  // re-reads the current folder (e.g. after a background move)
    const std::vector<Entry>& entries() const { return entries_; }
    int selected() const { return selected_; }
    void move(int delta);

    // Sets the highlighted entry directly (clamped); used by the VR pointer.
    void setSelected(int index) {
        const int n = static_cast<int>(entries_.size());
        selected_ = (n <= 0) ? 0 : (index < 0 ? 0 : (index >= n ? n - 1 : index));
    }
    void setFirst(int first) { first_ = first < 0 ? 0 : first; }
    int first() const { return first_; }
    bool consumeRestoredFirst(int& outFirst) {
        if (!hasPendingRestoreFirst_) return false;
        outFirst = pendingRestoreFirst_;
        hasPendingRestoreFirst_ = false;
        return true;
    }

    // Activates the current selection. On Result::Play, `playPath` receives the
    // path or smb:// URI for the media engine (SMB files stream in place).
    Result activate(std::string& playPath);

    // Starts an async download of the focused SMB video to local storage (the
    // explicit "Download" action). Streaming is the default via activate().
    bool downloadFocused();

    // Starts an async recursive copy of an SMB file OR folder into the download
    // directory (used after the caller confirms a folder download).
    void startDownload(const std::string& uri, const std::string& name,
                       bool isDir);

    // The entry currently selected (drives download/confirm), or nullptr.
    const Entry* focused() const;

    // True while browsing an SMB share (as opposed to local storage).
    bool onNetwork() const { return inSmb_; }
    int activeFilter() const { return activeFilter_; }

    // Advances any in-progress SMB download. Returns Result::Play with a LOCAL
    // playPath when a download finishes; otherwise Result::None.
    Result poll(std::string& playPath);
    bool isBusy() const { return dlActive_.load() || scanning_.load(); }
    // A directory scan is in flight (downloads are excluded: they run in a
    // separate process and must not block browsing).
    bool isScanning() const { return scanning_.load(); }

    // A network folder that needs a login: set when its scan lands (the folder then shows only its
    // Up row and a message). `refused`: a login was given and not accepted; else none was there.
    struct LoginNeed {
        std::string uri;
        bool refused = false;
    };
    bool takeLoginNeed(LoginNeed& out) {
        if (loginNeed_.uri.empty()) return false;
        out = std::move(loginNeed_);
        loginNeed_ = {};
        return true;
    }
    // Counts the scans that landed (a sign-in waits for the one it started).
    unsigned scanSerial() const { return scanSerial_; }
    bool lastScanOk() const { return lastScanOk_; }  // the last landed scan read its folder (no error)
    // Reads `uri` again (after a sign-in), keeping where the browser came from.
    void retryScan(const std::string& uri) { beginScan(uri, true, false); }
    // One step back from a folder that asked for a login (where the browser was before it), else the
    // network list.
    void leaveLoginFolder();

    // Directory the "Download" action copies into (default ~/Downloads).
    void setDownloadDir(const std::string& dir) { downloadDir_ = dir; }

    // Download state for a background status line shown even when the browser is
    // closed (downloads keep running while the panel is hidden).
    bool downloadActive() const { return dlActive_.load(); }
    // A Stop leaves the finished files of the folder that downloads: it was there before.
    bool stopKeepsFinished(bool isDir) const { return isDir && dlDestExisted_.load(); }
    std::string downloadText() const;
    long long downloadBytes() const { return dlBytes_.load(); }
    long long downloadTotal() const { return dlTotal_.load(); }
    double downloadSpeed() const { return dlSpeed_; }  // bytes/sec
    const std::string& downloadName() const { return dlName_; }

    // One file of a folder download (DownloadJob::files): what its row in the Downloads list shows.
    struct DownloadFile {
        std::string rel;       // path inside the folder, '/' separated
        std::string name;      // shown on its row (the leaf; the path inside when leaves repeat)
        long long size = 0;    // bytes on the server (0: unknown)
        long long mtime = 0;   // the server's modification time (a resume checks it has not changed)
        long long bytes = 0;   // live bytes while it transfers (its row's percentage; poll() fills it)
        int state = 0;         // a kFile... value below
        bool existed = false;  // a whole file was there before this run: it did not write it
        // This run wrote its .part: a resume may continue it (a part left by an earlier run may hold
        // another file's bytes), and a stop removes it whatever the row's state says now.
        bool wrotePart = false;
        // Resumed on its own row: it is fetched as soon as the running file is done (several: in the
        // order they were resumed). 0: in the list's order. Cleared when it starts.
        uint64_t resumeTurn = 0;
    };
    enum : int {
        kFileWaiting = 0,   // not started (passed over while paused or stopped)
        kFileActive = 1,    // being transferred (its row shows a percentage)
        kFilePaused = 2,    // passed over until resumed; its .part stays
        kFileDone = 3,      // whole, under its real name
        kFileStopped = 4,   // passed over; its unfinished part went (Resume brings it back)
        kFileFailed = 5,
    };
    // The file a folder download fetches next (index; -1: none waits): one resumed on its row first.
    static int nextWaitingFile(const std::vector<DownloadFile>& files);
    // Recent download jobs (for the downloads window), oldest first.
    struct DownloadJob {
        std::string name;
        std::string localPath;
        std::string uri;
        int state = 0;  // 0 downloading, 1 done, 2 failed, 3 stopped, 4 queued
        long long bytes = 0;
        long long total = 0;
        bool isDir = false;
        std::string error;  // why it failed ("SD card removed"), shown in the Downloads list
        bool wrote = false; // it wrote <localPath>.part itself (SMB): a failed one may leave that there
        // Decided once, when it starts (from its share's vault state then): it writes into the vault's
        // download folder and is encrypted into the vault when done. Everything later (logging,
        // settling, the lock, retry, the list) goes by this, never by the share's state at that moment.
        bool intoVault = false;
        // Set once files of this job were really stored in the vault (the settle pass was given
        // them): a retry cannot tell what is missing there and would fetch everything again, into
        // the vault a second time. A stopped job that never settled (a single file, a folder with
        // nothing whole left) has not — its retry starts over where the share belongs now.
        bool vaultStored = false;
        // A folder job: its files in download order, copied from the download thread in poll() (empty
        // until the listing lands, and empty for a single file). The rows of an open folder read these.
        std::vector<DownloadFile> files;
        bool listing = false;     // the file list is still being read (the rows fill in as it grows)
        bool listFailed = false;  // the listing failed: it downloads as before; the rows are read-only
        // Final counts of a folder run (its row's "12 of 14 files"); 0 while it runs.
        int filesDone = 0;
        int filesStopped = 0;
        int filesTotal = 0;
        // What this run wrote itself (Delete Files removes exactly these, never a file that was there
        // before) and the folders it created (empty ones go too). Filled when the run ends.
        std::vector<std::string> written;
        std::vector<std::string> madeDirs;
        // Its own number, given once when the job is added (two rows can share the uri: the Options
        // menu and the open arrow go by this, never by the uri alone).
        uint64_t id = 0;
        // The serial of its last failure (Browser::failureSerial()): 0 while it never failed. The app
        // compares it with the serial a pending close was asked at, so an old failed row does not
        // stop the close forever.
        uint64_t failSerial = 0;
    };
    struct DownloadQueueItem {
        std::string uri;
        std::string name;
        std::string destDir;  // (the target path)
        bool isDir = false;
        bool intoVault = false;
    };
    const std::vector<DownloadJob>& downloadJobs() const { return dlJobs_; }
    // Every failure gets the next serial (a job's failSerial): the app tells a failure that happened
    // after a pending close was asked from an older one.
    uint64_t failureSerial() const { return dlFailSerial_; }
    // A failed or stopped job again, to the same place. False (reason in status) if that is not possible.
    bool retryJob(int index);
    // `path` is (inside) a running or queued download's target: not to be moved or deleted now.
    bool isDownloadTarget(const std::string& path) const;
    bool hasDownloads() const { return !dlJobs_.empty(); }
    bool hasQueuedDownloads() const { return !dlQueue_.empty(); }
    void cancelQueued(const std::string& uri);
    // Every queued download out (they never started: nothing of theirs is on disk). The running one
    // is not touched. "Close Now" drops the queue so the close does not wait for it.
    void dropQueuedDownloads();
    bool downloadPaused() const { return dlPaused_.load(); }
    void togglePause();   // SIGSTOP/SIGCONT the curl child
    // Stops the running download. `mode`: 0 = as before (a new folder goes whole), 1 = the finished
    // files stay, 2 = delete what this run wrote (never a file that was there before). The
    // half-loaded file always goes. A folder with finished files asks first (App::askStopDownload).
    void stopDownload(int mode = 0);
    // Per-file control of the running folder download (its open rows' small buttons; the file index
    // is into the active job's files). Pause: a waiting file is passed over until resumed; the running
    // file's transfer ends (its .part stays) and the next one starts. Stop: only its unfinished part
    // goes and it is passed over; Resume brings it back. No-ops when no folder download runs.
    void pauseFile(int file);
    void resumeFile(int file);
    void stopFile(int file);
    // Resumes every paused file of the running folder download ("Finish Downloads, Then Close").
    void resumePausedFiles();
    // The running download goes on, whatever held it: paused as a whole, or only paused files left.
    void resumeDownload();
    // A Pause / Resume button for the whole running download: resumes it when it is held, else pauses it.
    void pauseOrResumeDownload();
    // The running download stands still until it is resumed (see resumeDownload()).
    bool downloadHeld() const;
    // The running download's job index (-1: none), and how many files its run has finished.
    int activeDownloadJob() const { return dlActive_.load() ? dlActiveJob_ : -1; }
    int runFilesDone() const { return dlRunFilesDone_.load(); }
    // Removes finished/stopped/failed jobs (deleting any partial files).
    void clearFinished();
    // Removes one finished / failed / stopped job from the list (index into
    // downloadJobs()). Partial files of unfinished single-file jobs are deleted;
    // completed files are kept.
    void removeJob(int index);

    // Background size probe for a folder (shown on the download confirmation).
    void measureFolder(const std::string& uri);
    bool measuring() const { return measuring_.load(); }
    long long measuredSize() const { return measuredSize_.load(); }

    ~Browser();
    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;

private:
    // Enumerated directory listing (local or SMB) produced off the main thread.
    struct ScanResult {
        std::vector<Entry> entries;
        std::string title;
        std::string status;
        std::string location;
        bool inSmb = false;
        int login = 0;  // the folder needs a login: 1 none given, 2 the one given was refused
        // The order the scan sorted with (-1: a listing that is not sorted, e.g. bookmarks), so
        // poll() can re-sort it when the user changed the order while the scan ran.
        int sortMode = -1;
        bool sortRev = false;
    };
    LoginNeed loginNeed_;
    unsigned scanSerial_ = 0;
    bool lastScanOk_ = false;
    std::string backLoc_;  // the folder before the current one (for leaveLoginFolder)
    bool backSmb_ = false;
    bool quietLogin_ = false;  // the next landed scan does not ask for a login (it left a login folder)
    std::atomic<bool> dlLoginFailed_{false};  // the download stopped: the share wants a login
    std::atomic<bool> dlBadName_{false};  // refused: a name smbclient cannot be handed safely (spawnCurl -2)
    // The running download (from a vault share) was stopped by locking: once its thread has ended,
    // its file (dlDroppedPath_) and the vault's download folder are removed.
    bool dlPrivateDropped_ = false;
    std::string dlDroppedPath_;
    // The running download was stopped because its share moved into / out of the vault (poll() then
    // says so once and removes its file).
    bool dlVaultSwitched_ = false;
    bool dlShutdown_ = false;  // the running download was told to stop because the player closes
    std::atomic<bool> dlQuiet_{false};  // the running download is private (read by its thread)
    void wipeVaultIncoming(const std::string& droppedPath);
    // A finished download from a vault share: encrypted from the hidden download folder into the vault.
    void settleIntoVault(DownloadJob& j);
    void beginScan(const std::string& location, bool isSmb,
                   bool restoreView = false,
                   const std::string& childPath = "");        // async navigate
    // The order and view of `location` into the atomics above: the folder's own remembered choice,
    // else Name A-Z with the global view (special pages: always the defaults, nothing remembered).
    void loadPrefsFor(const std::string& location);
    void runScan(std::string location, bool isSmb, const std::string& playlistDir);
    void saveCurrentFolderState();
    void updateActiveFilterFor(const std::string& loc, bool isSmb);
    int activeFilter_ = 0;
    // Navigation requested while a scan was already running (deferred so the
    // main thread never blocks joining a scan stuck on the SMB lock).
    std::string pendingScanLoc_;
    bool pendingScanSmb_ = false;
    bool pendingScanRestore_ = false;
    std::string pendingScanChildPath_;
    bool hasPendingScan_ = false;
    void scanLocalInto(const std::string& dir, ScanResult& out);
    void scanSmbInto(const std::string& uri, ScanResult& out);
    void scanBookmarksInto(ScanResult& out);
    void startDownloadFile(const std::string& uri, const std::string& local, bool intoVault);
    void startDownloadFolder(const std::string& uri, const std::string& name, bool intoVault);
    // Where a download of `uri` goes now: the vault's download folder for a vault share, else the
    // download folder. 0 = `target` set; else why not (kDestVaultUnusable / kDestVaultMoving).
    static constexpr int kDestVaultUnusable = 1;
    static constexpr int kDestVaultMoving = 2;
    int destinationFor(const std::string& uri, const std::string& name, std::string& target, bool& intoVault);
    // The running download names nothing in the log: it was private when it started, or its share is now.
    bool dlPrivate(const std::string& uri) const;
    void startNextQueued();
    // SFTP / WebDAV downloads: copied in-process through remote_fs, via a .part file.
    // `interrupt` (folder downloads): asked between chunks; when it fires the copy stops and the .part
    // STAYS (the caller removes it for a stop, keeps it for a pause). `resumeFrom` > 0: the source is
    // seeked there and the .part appended to (the caller checked the source has not changed).
    bool copyRemoteFile(const std::string& uri, const std::string& local, bool setTotal, std::string* usedLocal = nullptr,
                        const std::function<bool()>& interrupt = {}, long long resumeFrom = 0);
    void applyPendingRename();  // main thread: the server named the file differently (Content-Disposition)
    void downloadRemoteFile(const std::string& uri, const std::string& local, const std::string& name);
    void downloadRemoteFolder(const std::string& uri, const std::string& destDir);

    struct FolderViewState {
        int selected = 0;
        int first = 0;
        std::string selectedPath;
    };
    std::unordered_map<std::string, FolderViewState> folderHistory_;
    int first_ = 0;
    bool restoreViewOnScan_ = false;
    std::string restoreChildPath_;
    int pendingRestoreFirst_ = 0;
    bool hasPendingRestoreFirst_ = false;

    bool open_ = false;
    bool inSmb_ = false;
    std::string title_;
    std::string status_;
    std::string location_;   // current local dir or smb:// URI
    std::string homeDir_;
    std::string quickPath_;  // bookmarked folder for one-button jump
    std::string playlistDir_;
    std::atomic<bool> cancelPlaylistScan_{false};
    std::vector<Bookmark> bookmarks_;
    std::vector<Bookmark> scanBookmarks_;  // the scan thread's copy (the frame thread edits bookmarks_)
    std::string lastLocation_;  // last folder visited (local or smb), for re-open
    bool lastInSmb_ = false;
    std::vector<Entry> entries_;
    std::atomic<int> sortMode_{0};  // the order of the folder shown; read by the background scan thread
    std::atomic<bool> sortRev_{false};  // (also read by the scan thread)
    std::atomic<int> viewMode_{0};     // the view of the folder shown (its own choice, else the fallback)
    std::atomic<int> viewFallback_{0};  // the global view setting (App, once at start-up)
    int selected_ = 0;

    // Async directory scan (SMB discovery / large dirs) off the main thread.
    std::thread scanThread_;
    std::atomic<bool> scanning_{false};
    std::atomic<bool> scanReady_{false};  // results waiting to publish
    std::mutex scanMutex_;                // guards scanResult_
    ScanResult scanResult_;

    // Async SMB download.
    std::thread dlThread_;
    std::atomic<bool> dlActive_{false};
    std::atomic<bool> dlDone_{false};
    std::atomic<bool> dlOk_{false};
    std::atomic<long long> dlBytes_{0};
    std::atomic<long long> dlTotal_{0};
    std::string dlLocalPath_;
    std::string dlName_;
    std::string downloadDir_;  // "" => default ~/Downloads
    std::vector<DownloadJob> dlJobs_;
    std::deque<DownloadQueueItem> dlQueue_;
    uint64_t dlJobSerial_ = 0;    // the next job's id (never reused, so a row is never another one)
    uint64_t dlFailSerial_ = 0;   // the next failure's serial (failJob)
    // A job enters the failed state here (every site): state, reason, and the next failure serial.
    void failJob(DownloadJob& j, const std::string& error) {
        j.state = 2;
        j.error = error;
        j.failSerial = ++dlFailSerial_;
    }
    int dlActiveJob_ = -1;             // index of the job in flight, or -1
    std::atomic<bool> dlPaused_{false};
    std::atomic<bool> dlAbort_{false};
    std::atomic<bool> dlStopped_{false};
    std::atomic<bool> dlCardGone_{false};  // the drive under the target was pulled (not a user stop)
    std::atomic<bool> dlKeepFinished_{false};  // the player quits: a folder's finished files stay
    std::atomic<long long> dlSkippedBytes_{0};  // of files a folder download found whole already
    long long skippedSeen_ = 0;                 // (poll(): the part already taken out of the speed)
    std::atomic<int> dlFilesDone_{0};           // files folder downloads finished, ever
    int filesDoneShown_ = 0;
    std::chrono::steady_clock::time_point nextDownloadRescan_{};
    std::atomic<bool> dlDestExisted_{false};  // a folder download merges into a folder that was there
    std::chrono::steady_clock::time_point dlNextDriveCheck_{};
    std::atomic<bool> browseOpen_{false};  // worker yields while the panel is open
    // Downloads run as a CHILD PROCESS (curl) so they use their own SMB
    // connection and never contend with the browser's libsmbclient.
    std::atomic<int> dlPid_{-1};
    // Folder progress: bytes of completed files + the in-flight file's path.
    std::atomic<long long> dlBaseBytes_{0};
    std::mutex dlCurMutex_;
    std::mutex dlRenameMutex_;
    bool hasRename_ = false;
    std::string pendingRenameName_;
    std::string pendingRenameLocal_;
    std::string dlCurFile_;
    bool pausedByBrowse_ = false;  // child SIGSTOPped because the panel is open
    // The running folder download's file list: written by its thread under dlFilesMutex_ (poll()
    // copies it into the job when dlFilesSerial_ moves, so the frame thread never reads it live).
    // dlCurIndex_ is the file being transferred (-1: none); its .part is dlCurFile_ as above.
    mutable std::mutex dlFilesMutex_;
    uint64_t dlResumeTurn_ = 0;  // the last turn given to a resumed file (under dlFilesMutex_)
    std::vector<DownloadFile> dlFiles_;
    std::atomic<unsigned> dlFilesSerial_{0};
    std::atomic<int> dlCurIndex_{-1};
    // A per-file command for the RUNNING file (dlCurIndex_): 0 none, 1 pause, 3 stop, and the file
    // it targets (set before the command, so a late command never hits the next file).
    std::atomic<int> dlCurCmd_{0};
    std::atomic<int> dlCurCmdFile_{-1};
    std::atomic<int> dlRunFilesDone_{0};  // files this run finished (both folder paths)
    unsigned dlFilesShownSerial_ = 0;     // (frame thread) the serial poll() last copied into the job
    bool dlListing_ = false;   // (under dlFilesMutex_) the list is still being read
    bool dlListFailed_ = false;  // (under dlFilesMutex_) the listing failed: walk-copy as before
    // What a stop does with the finished files (stopDownload's mode): 0 plain, 1 keep, 2 delete the
    // files this run wrote. Read by the download thread once it unwinds.
    std::atomic<int> dlStopMode_{0};
    // The running folder download writes into the vault's download folder (set before its thread
    // starts, read by it): finished files a stop keeps are encrypted into the vault, never left
    // as plain copies.
    std::atomic<bool> dlIntoVault_{false};
    // Set by the download thread when a stop handed the run's remaining whole files to the vault's
    // settle pass (dlIntoVault_): poll() marks the job vaultStored once the thread has ended.
    std::atomic<bool> dlVaultSettled_{false};
    // What the running folder run wrote itself (its thread; poll() moves them into the job once the
    // thread has ended): Delete Files removes exactly these, and the empty folders it made.
    std::vector<std::string> dlWritten_;
    std::vector<std::string> dlMadeDirs_;
    // -1: smbclient could not be started; -2: refused, the name cannot be passed to smbclient safely.
    // `resume`: smbclient reget (appends to `local`; the caller checked size and mtime first).
    int spawnCurl(const std::string& uri, const std::string& local, bool quiet, bool resume = false);
    // Folder size probe (background).
    std::thread measureThread_;
    std::atomic<bool> measuring_{false};
    std::atomic<long long> measuredSize_{0};
    // Network delete (background): one at a time; poll() picks up its end.
    std::thread rdThread_;
    std::atomic<bool> rdActive_{false};
    std::atomic<bool> rdDone_{false};
    std::atomic<bool> rdAbort_{false};  // the browser is going away: stop between items
    std::mutex rdMutex_;                // guards rdError_ / rdOk_ (written by the thread)
    bool rdOk_ = false;
    std::string rdError_;
    std::string rdUri_;
    std::string rdName_;
    std::string rdParent_;  // the folder it was deleted from (rescanned when still shown)
    bool rdHasResult_ = false;
    bool rdResultOk_ = false;
    bool rdResultPriv_ = false;
    std::string rdResult_;
    std::vector<std::string> rdKeep_;  // (SMB) left by the delete: links found by the check
    int rdKeptMaybe_ = 0;              //   and kept names of files seen twice
    int rdKeptLinks_ = 0;              //   how many of them (for the result)
    int rdKeptSeen_ = 0;               // kept entries the delete met (written by the thread before rdDone_)
    // The check before an SMB folder delete (background).
    std::thread dcThread_;
    std::atomic<bool> dcRunning_{false};  // the thread has not ended yet (also after a cancel)
    std::atomic<bool> dcAbort_{false};
    std::atomic<int> dcProgress_{0};
    std::string dcUri_;                   // the folder being checked ("" = none / cancelled)
    bool dcHave_ = false;                 // dcResult_ is for dcUri_
    std::mutex dcMutex_;
    DeleteCheckResult dcPending_;         // written by the thread, taken in deleteCheckState()
    bool dcPendingSet_ = false;
    DeleteCheckResult dcResult_;
    double dlSpeed_ = 0.0;             // EMA bytes/sec for the status readout
    long long speedBytes_ = 0;
    std::chrono::steady_clock::time_point speedTime_{};
};

} // namespace pixelvr
