#pragma once
// What the player remembers of the way up the user turned a picture to (docs/PICTURE_VIEWER.md 6.5):
// the absolute EXIF-style orientation 1..8 of the stored pixels, not relative turns, so a decode that races
// the file being rewritten shows the same picture before and after.
//
//  * A JPEG (local disk, SMB, SFTP, WebDAV) gets the orientation written into the file, losslessly
//    (app/picture_orientation_writer.hpp), 2 s after the last turn / when the slide changes. Until that
//    is done, and for good where it is refused (read-only share or file, a file the writer will not
//    edit), the player keeps it itself.
//  * Every other format (PNG, WebP, GIF, HEIC / AVIF) is only kept by the player.
//  * Vault pictures (.pvrv files, vault shares) are never written; they are kept in an encrypted store
//    (names only as vaultcrypto::keyedName), loaded when the vault unlocks and gone from the memory
//    when it locks. Nothing about them reaches a log or the public store.
//
// The public store is ~/.config/pixelvr/picture_orientation.tsv (temp file + rename, pruned), each entry
// checked against the size and date of the file it was made for. All file and network work runs on one
// serial worker; the frame thread only records and polls.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace pixelvr {

class PictureOrientationService {
public:
    enum class EventKind {
        Written,   // the file now carries the orientation (or already did): the player's entry is gone
        Stored,    // kept by the player (not a JPEG the writer edits, or refused)
        ReadOnly,  // kept by the player because the file / share is read-only (a short notice)
        Dropped,   // the file is not what the entry was made for: the entry is gone
    };
    struct Event {
        EventKind kind = EventKind::Stored;
        std::string path;
        int target = 1;           // the orientation the entry had
        long long size = -1;      // Written: the file's size and date now (seconds; -1 unknown)
        long long mtime = -1;
    };

    // `publicFile` / `vaultFile` (tests): where the stores live; empty = the player's own places.
    explicit PictureOrientationService(std::string publicFile = {}, std::string vaultFile = {});
    ~PictureOrientationService();
    PictureOrientationService(const PictureOrientationService&) = delete;
    PictureOrientationService& operator=(const PictureOrientationService&) = delete;

    static constexpr std::size_t kMaxEntries = 5000;  // the oldest are pruned on save
    static constexpr int kDebounceMs = 2000;          // after the last turn, the write starts
    static constexpr int kRetryMs = 30000;            // a write that could not reach the server / was busy

    // Reads the public store (at start; a small file). Entries still waiting to be written are queued again.
    void load();
    // Every frame: notices the vault unlocking (its store is read on the worker) and locking.
    void tick();
    // The vault locked: its entries leave the memory, queued vault work is dropped. (Also done by tick().)
    void vaultLocked();
    // Stops the worker and saves what is unsaved (quitting). A write in progress is interrupted.
    void shutdown();

    // The orientation remembered for `path` (a local path or an address; vault items only while
    // unlocked); 0 = nothing. `size` / `mtime` (seconds, -1 unknown): an entry made for another size or
    // date is stale and is dropped. In memory only: any thread.
    int target(const std::string& path, long long size = -1, long long mtime = -1);
    bool pending(const std::string& path);  // a JPEG whose write is still to come

    // The user turned the picture to `target` (1..8). `fileOwn`: the orientation the file itself reads as
    // (target == fileOwn forgets the entry). `size` / `mtime`: the file as the user saw it, -1 where the
    // frame thread cannot know (a local file: the worker looks).
    void turned(const std::string& path, int target, int fileOwn, long long size, long long mtime);
    // The slide changed / the screen closed: a write waiting for its 2 s starts now.
    void flush(const std::string& path);
    void forget(const std::string& path);
    void forgetIf(const std::function<bool(const std::string&)>& match);  // public entries only
    void retarget(const std::string& from, const std::string& to);        // a moved / renamed file
    // What changed since the last call (frame thread).
    bool poll(Event& out);

    // Tests: waits until the worker has nothing queued and is not working (false: timed out).
    bool waitIdleForTest(int timeoutMs);
    // Tests: an entry's record (false: none).
    struct Entry {
        int target = 1;
        long long size = -1, mtime = -1;
        long long touched = 0;
        bool pending = false;
    };
    bool entryForTest(const std::string& path, Entry& out);
    std::size_t vaultCountForTest();

private:
    std::string publicFile() const;
    std::string vaultFile() const;
    void loop();
    void settle(const std::string& path);
    void loadVaultStore();
    void saveVaultStore();
    void savePublicStore();
    void scheduleLocked(const std::string& path, int delayMs);
    void settledWithoutWriteLocked(const std::string& path, Entry& entry, int writtenTarget);
    void post(Event e);
    static std::string vaultKey(const std::string& path);

    std::string publicFile_, vaultFile_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::unordered_map<std::string, Entry> entries_;       // public: by path / address
    std::unordered_map<std::string, Entry> vaultEntries_;  // vault: by keyedName (only while unlocked)
    std::unordered_set<std::string> vaultErased_;  // turned back / forgotten before the store was read
    std::map<std::string, int64_t> jobs_;                  // public path -> when its work is due (steady ms)
    std::unordered_map<std::string, std::pair<long long, long long>> stamps_;  // size / date after our own write
    std::deque<Event> events_;
    bool dirty_ = false;       // the public store has unsaved changes
    bool vaultDirty_ = false;
    int64_t vaultSaveDueMs_ = 0;
    bool vaultWanted_ = false;  // unlocked and not read yet
    bool vaultLoaded_ = false;  // the vault store is in vaultEntries_
    bool vaultUnreadable_ = false;  // the file is there but could not be read: never overwritten this unlock
    bool vaultKeySeen_ = false;
    uint64_t vaultGen_ = 0;     // up on every lock: vault work for an older unlock is dropped
    int64_t saveDueMs_ = 0;
    bool busy_ = false;
    std::string running_;      // the public path the worker is settling now (empty: none)
    std::atomic<bool> stop_{false};
    std::thread worker_;
};

}  // namespace pixelvr
