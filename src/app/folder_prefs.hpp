#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace pixelvr {

// Remembers, per folder, the order (Name / Newest / Largest and its direction) and the view
// (Large / Grid / List) the user picked in the file browser, so every folder keeps its own choice
// across restarts while a folder never touched starts at Name A-Z. Stored as one small
// tab-separated file next to the settings (folder_prefs.tsv), written through a temporary file.
//
// The key of a folder is a hash of its address with any login, password or token taken out, so the
// file never holds a user name, a password or a token, and the same folder reached through another
// login gets the same key. Nothing about a private folder (the vault, a vault share) is ever
// written: those choices live in memory only and go when the vault locks (forgetPrivate()).
//
// Thread-safe. A change marks the file dirty and a worker writes it off the frame loop; saveNow()
// writes at once (tests, and the last write on the way out). After a failed write the worker waits
// for the next change instead of retrying on a timer (saveNow() still retries).
class FolderPrefs {
public:
    // A folder's own choice. view -1: none picked there, the global view setting applies.
    struct Pref {
        int sort = 0;      // 0 = Name, 1 = Newest, 2 = Largest
        bool rev = false;  // the direction (Z-A / Oldest / Smallest)
        int view = -1;     // 0..2 as the browser's view modes, -1 = the global one
    };

    static FolderPrefs& instance();
    // `filePath` empty: the default next to the settings (~/.config/pixelvr/folder_prefs.tsv).
    // `privateTest` says whether a folder is private (the vault, a vault share): its choices stay
    // in memory only, never in the file. Default: VaultManager::isPrivatePath.
    explicit FolderPrefs(std::string filePath = {},
                         std::function<bool(const std::string&)> privateTest = {});
    ~FolderPrefs();
    FolderPrefs(const FolderPrefs&) = delete;
    FolderPrefs& operator=(const FolderPrefs&) = delete;

    static std::string defaultFilePath();

    // Reads the file (a broken one counts as empty). Done once at start-up; calling it again
    // re-reads (tests).
    void load();

    // The folder's own choice, or the default (Name A-Z, no own view) when it has none.
    // Notes the use, so the least recently used entries go first at the 1000-folder limit; the use
    // order is written too (the file is newest first), so it survives a restart.
    Pref prefFor(const std::string& folder);

    // The order the user picked in `folder` (its view choice stays as it was).
    void setOrder(const std::string& folder, int sort, bool rev);
    // The view the user picked in `folder` (-1: back to the global view; its order stays).
    // A folder back at Name A-Z with no own view loses its entry.
    void setView(const std::string& folder, int view);

    // The vault locked: every memory-only choice (private folders) goes.
    void forgetPrivate();

    // A share became a vault share (App::scrubShareTraces): the entries of its folders, stored
    // while it was a normal share, leave the plain file, which is then written without them.
    // Matched by the scope hash every entry carries, the same way SmbCredentialsManager matches
    // addresses (isVaultShareUri): a whole-server SMB share takes every share of that server, one
    // SMB share takes that share, an SFTP / WebDAV share takes its server and port. Entries without
    // a scope hash (local folders, special pages, files written before scope hashes existed) are
    // never matched.
    void forgetVaultShare(const std::string& protocol, const std::string& host, const std::string& share, int port);

    // Writes the file now (temporary file + rename, readable for the user only). False on failure.
    bool saveNow();
    bool dirty() const;
    // How many folders have an entry (both kinds), for tests.
    std::size_t size() const;

    // The stable key of a folder: a hash of its address without login, password, token, query or
    // default port, so another login for the same folder gives the same key and the file shows
    // nothing readable. Empty for an empty folder.
    static std::string keyFor(const std::string& folder);

    static constexpr std::size_t kMaxEntries = 1000;

private:
    struct Entry {
        Pref pref;
        uint64_t seq = 0;  // the use order (1 = oldest): exact within a session, and the file is
                           // written newest first, so it survives a restart
        uint64_t serverHash = 0;  // hash of the server scope key ("" -> 0: local, special page, old file)
        uint64_t scopeHash = 0;    // hash of the share scope key (SMB: with the share; else the server's)
    };
    // The *_Locked methods want mutex_ held.
    void loadLocked();
    void ensureLoadedLocked();
    std::string serializeLocked();
    void pruneLocked();
    void markChangedLocked();  // dirty_ + changed_ + wake the worker
    void scheduleSaveLocked();
    void workerMain();
    static bool writeFileContent(const std::string& path, const std::string& content);

    std::string filePath_;
    std::function<bool(const std::string&)> privateTest_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> entries_;         // keyed by keyFor(folder)
    std::unordered_map<std::string, Entry> privateEntries_;  // private folders: memory only
    bool loaded_ = false;
    bool dirty_ = false;    // there are unsaved changes
    bool changed_ = false;  // a change since the worker last looked: what wakes it (not dirty_:
                            // after a failed write it must wait for the next change)
    std::string newestKey_;  // the entry with the highest seq in entries_ ("" after a load of none)
    uint64_t nextSeq_ = 1;
    // The save worker (started by load() at start-up, else on the first change): writes the dirty
    // file off the frame loop, a moment after the last change so a row of clicks becomes one write.
    std::condition_variable cv_;
    bool stopWorker_ = false;
    std::thread worker_;
};

}  // namespace pixelvr
