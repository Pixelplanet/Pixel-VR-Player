#pragma once

#include "xr/xr_context.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <chrono>
#include <thread>
#include <string>
#include <vector>

namespace pixelvr {

class VaultManager {
public:
    enum class ComboResult {
        None,
        StepMatched,
        Unlocked,
        Locked,
        Failed
    };

    static VaultManager& instance();

    bool isUnlocked() const { return unlocked_.load(); }
    void lock();
    void unlock();

    // The buttons stay the combo's for 2.5 s after ANY combo press, right or wrong: whether they do
    // must not tell how far an entry got (it did after a right step only: a way to find the combo).
    bool isComboEntryActive(std::chrono::steady_clock::time_point now) const {
        using namespace std::chrono_literals;
        return lastComboInput_.time_since_epoch().count() != 0 && (now - lastComboInput_) < 2500ms;
    }

    // Process button input during frame loop.
    // If gripFullPressHeld is true, face buttons are consumed for the combo and
    // caller should suppress them from normal UI.
    ComboResult feedInput(int button, bool gripFullPressHeld,
                          std::chrono::steady_clock::time_point now);

    // Call when any user activity occurs (sticks, triggers, buttons)
    void recordActivity(std::chrono::steady_clock::time_point now);

    // Frame tick: checks inactivity timeout and headset focus loss.
    // Returns true if the vault was locked as a result of the tick.
    bool tick(std::chrono::steady_clock::time_point now, bool headsetFocused);

    // Where the vault lives: the internal ~/.pixelvr_vault, or <SD card>/.pixelvr_vault (SD2). The key
    // (vault.key), the written-down combination, the thumbnails and the network share list
    // (sharesFilePath) always stay internal, so moving the vault carries them along unchanged.
    enum class Location { Internal, SdCard };
    Location location() const;
    // The vault folder (thread-safe copy). On the SD card: the card's folder, or where it was last seen
    // while the card is out, so paths there still count as vault paths.
    std::string vaultDir() const;
    std::string internalVaultDir() const;
    // The vault folder can be used: internal always; SD card only while the card with THIS vault is in
    // (recognised by the id in <vault>/.pixelvr_vault_id).
    bool available() const;
    // Folder for a vault on the inserted SD card ("" without a card).
    static std::string cardVaultDirFor(const std::string& cardMount);
    // Encrypted thumbnails of vault files (internal, 0700).
    std::string thumbsDir() const;
    // path is the vault folder or inside it ('/' boundary).
    bool isVaultPath(const std::string& path) const;
    // A vault item: inside the vault folder, or ANY encrypted (.pvrv) file wherever it is (e.g. in a
    // folder moved out of the vault). Nothing about such paths may be remembered or shown while locked.
    // Addresses in a vault network share count too (SmbCredentialsManager::isVaultShareUri).
    static bool isPrivatePath(const std::string& path);
    // For log lines that name an item: "(private)" for a private path, else `text` (or the path).
    static std::string forLog(const std::string& path, const std::string& text = {});
    // The vault's network shares, encrypted with the vault key (internal, next to vault.key).
    std::string sharesFilePath() const;
    // Where downloads from vault shares are written until complete: a hidden folder inside the
    // vault (the encryption pass and the file list skip it). Then they are encrypted from there into
    // the vault itself (settleDownload). Emptied when the vault locks and when it unlocks.
    std::string incomingDir() const;
    // Encrypts the plain files in the vault now (in the background).
    void encryptLeftovers();
    // A finished download from a vault share (a file or a folder in a ".incoming" folder): encrypted
    // into the vault in the background, under its real name; the plain copy is deleted once the
    // encrypted one reads back at full size. No plain copy is ever put into the vault itself. When
    // the vault locks first, it is not encrypted (the plain copy is removed with the folder).
    void settleDownload(const std::string& path);
    // Creates the vault folder (0700) when available(); false if it can't be used (card missing).
    bool ensureDirectories();
    std::string keyFilePath() const;
    // After a relocation job copied everything (FileOps): switch to the new place and save it.
    void switchLocation(Location loc, const std::string& newDir, const std::string& cardId);
    std::string cardId() const;

    // Clean up cached public thumbnails for a file or directory
    void cleanPublicThumbs(const std::string& path);
    // Removes the encrypted thumbnail(s) of a vault file, or of every file under a folder, that is
    // about to be deleted or leaves the vault (call it while the files still exist).
    void cleanVaultThumbs(const std::string& path);

    // Command line (install.sh --uninstall): "--vault-info" prints the vault's place and size;
    // "--vault-export <dir>" decrypts every file into <dir> (keeping folders), deleting each encrypted
    // file once its plain copy is complete. Returns the process exit code.
    static int runCli(const std::string& mode, const std::string& dest);

    // Settings
    bool autoLockHeadsetOff() const { return autoLockHeadsetOff_; }
    void setAutoLockHeadsetOff(bool enable);

    int autoLockTimeoutSec() const { return autoLockTimeoutSec_; }
    void setAutoLockTimeoutSec(int sec);

    // How a combo press is felt (Settings > Vault > Combo Feedback). EveryPress: the same
    // tick for every press, right or wrong (the default; tells nothing). CorrectSteps: a tick for a
    // right step only (lets someone who knows of the vault find the combo one step at a time).
    // UnlockOnly: only opening / locking rumbles. Off: nothing.
    enum class ComboFeedback { EveryPress = 0, CorrectSteps = 1, UnlockOnly = 2, Off = 3 };
    ComboFeedback comboFeedback() const { return comboFeedback_; }
    void setComboFeedback(ComboFeedback f);

    // vault.conf still had the old in-app "File Actions Button" key (no longer
    // written); custom = it was not Y.
    bool legacyMoveButtonSeen() const { return legacyMoveButtonSeen_; }
    bool legacyMoveButtonCustom() const { return legacyMoveButtonCustom_; }

    const std::vector<int>& comboSequence() const { return comboSequence_; }
    std::string comboString() const;

    // Custom combo recording
    bool isRecordingCombo() const { return isRecordingCombo_; }
    void startRecordingCombo();
    void cancelRecordingCombo();
    bool feedRecordButton(int button);
    int recordedCount() const { return static_cast<int>(recordingBuffer_.size()); }

    // Encryption (docs: src/app/vault_crypto.hpp). Plain files found in the vault are encrypted in the
    // background after unlocking; progress for the UI.
    bool migrating() const { return migrating_.load(); }
    // A finished download is being encrypted into the vault, or waits for the pass: the player must
    // not close now — stopping the pass would leave its plain copies in the download folder, and
    // they go with it at the next unlock.
    bool storingDownloads();
    int migrationDone() const { return migDone_.load(); }
    int migrationTotal() const { return migTotal_.load(); }
    std::string recoveryFile() const;  // where the unlock combination is written down (user request)
    // Moving files into / out of the vault: FileOps (src/app/file_ops.hpp), on its worker thread.
    void loadConfig();
    void saveConfig() const;

private:
    VaultManager();
    ~VaultManager();  // stops the background encryption after the current file

    std::atomic<bool> unlocked_{false};
    mutable std::mutex dirMu_;     // guards the location fields (read from the scan / thumbnail / file threads)
    Location location_ = Location::Internal;
    std::string internalDir_;      // ~/.pixelvr_vault
    std::string cardDir_;          // <card>/.pixelvr_vault, last seen
    std::string cardId_;           // id written into the card vault's marker file
    std::string thumbsDir_;        // ~/.cache/pixelvr/vault-thumbs
    void writeInternalMarker() const;
    void registerLogRoots() const;  // the vault folders -> log::add_private_root

    // Combo state machine
    std::vector<int> comboSequence_;
    std::size_t comboIndex_ = 0;
    std::chrono::steady_clock::time_point lastComboInput_{};

    // Recording custom combo
    bool isRecordingCombo_ = false;
    std::vector<int> recordingBuffer_;

    // Settings
    bool autoLockHeadsetOff_ = true;
    int autoLockTimeoutSec_ = 0; // Disabled by default (headset face detection active)
    ComboFeedback comboFeedback_ = ComboFeedback::EveryPress;
    bool legacyMoveButtonSeen_ = false;
    bool legacyMoveButtonCustom_ = false;

    std::chrono::steady_clock::time_point lastActivity_{};
    std::chrono::steady_clock::time_point headsetLostTime_{};
    void startEncryption();      // after unlock: key + migration
    void writeRecovery() const;
    std::atomic<bool> migrating_{false};
    std::atomic<int> migDone_{0}, migTotal_{0};
    std::thread migThread_;
    std::atomic<bool> migStop_{false};  // exit: the encryption pass stops inside the current file
    // Guards migAgain_ and settle_, and every change of migrating_: a request made while a pass is
    // ending is either seen by that pass or starts a new one (never lost in between).
    std::mutex migMu_;
    bool migAgain_ = false;             // asked again while a pass ran: walk the vault once more
    std::vector<std::string> settle_;   // finished vault-share downloads waiting to be encrypted
    std::atomic<bool> settling_{false}; // the pass is encrypting the settle_ list right now
    // One finished download (file or folder) encrypted into `root`; returns the files it held.
    int settleOne(const std::string& src, const std::string& root, const std::function<bool()>& stop);
    mutable std::mutex cfgMu_;          // vault.conf writes (frame thread and the FileOps worker)
};

} // namespace pixelvr
