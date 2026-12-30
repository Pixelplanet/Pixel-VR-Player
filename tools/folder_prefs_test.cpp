// Checks the per-folder order and view (src/app/folder_prefs.*, wired into the file browser):
// the default, a change, a restart, subfolders, back-to-default forgetting, the 1000-folder
// limit, a broken file, keys without logins, private (vault) folders, the upgrade from the old
// global settings, and that the browser, the folder lists (next / previous, filmstrip, slideshow,
// prefetch all step through them) and Play Folder follow the folder's own order.
// Development tool, never released. Works in a scratch HOME, never the user's.
//
//   folder_prefs_test <scratch dir>          all in-process checks
//   folder_prefs_test <scratch dir> write    set a folder's order and view through the Browser, save
//   folder_prefs_test <scratch dir> read     a fresh process: the Browser finds them again (restart)

#include "app/folder_media.hpp"
#include "app/folder_prefs.hpp"
#include "ui/browser.hpp"
#include "ui/settings_menu.hpp"

#include <sys/stat.h>
#include <utime.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace pixelvr;

static int failures = 0, checks = 0, skips = 0;
static void check(bool ok, const std::string& what) {
    ++checks;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}
static void checkEq(const std::string& got, const std::string& want, const std::string& what) {
    ++checks;
    const bool ok = got == want;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) {
        ++failures;
        std::printf("      got:  %s\n      want: %s\n", got.c_str(), want.c_str());
    }
}
static void skip(const std::string& what) {
    ++skips;
    std::printf("SKIP  %s\n", what.c_str());
}

static std::string g_dir;   // the scratch dir
static std::string g_home;  // the scratch HOME

static std::string readFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static void writeFile(const std::string& path, const std::string& content) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << content;
}

// A file with a chosen name, size and mtime (seconds since the epoch).
static void makeFile(const std::string& path, long long size, long long mtime) {
    fs::create_directories(fs::path(path).parent_path());
    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f << std::string(static_cast<std::size_t>(size), 'x');
    }
    struct utimbuf t {
        static_cast<time_t>(mtime), static_cast<time_t>(mtime)
    };
    utime(path.c_str(), &t);
}

static void setMtime(const std::string& path, long long mtime) {
    struct utimbuf t {
        static_cast<time_t>(mtime), static_cast<time_t>(mtime)
    };
    utime(path.c_str(), &t);
}

// Calls Browser::poll() until the scan started after `serial` lands (App calls poll once per frame).
static bool pumpSince(Browser& b, unsigned serial, double timeoutSec = 20) {
    const auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < timeoutSec) {
        std::string play;
        b.poll(play);
        if (b.scanSerial() != serial && !b.isScanning()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    return false;
}

static bool openFolder(Browser& b, const std::string& dir) {
    const unsigned serial = b.scanSerial();
    b.openPath(dir);
    return pumpSince(b, serial);
}

static bool openBookmarks(Browser& b) {
    const unsigned serial = b.scanSerial();
    b.openBookmarks();
    return pumpSince(b, serial);
}

// The labels of the listed rows (no navigation rows), in order, joined with spaces.
static std::string rowLabels(const Browser& b) {
    std::string out;
    for (const Browser::Entry& e : b.entries()) {
        if (e.isBack || e.isNetwork || e.path.empty()) continue;
        out += e.label + " ";
    }
    return out;
}

// The file names of a path list, joined with spaces.
static std::string baseNames(const std::vector<std::string>& paths) {
    std::string out;
    for (const std::string& p : paths) out += fs::path(p).filename().string() + " ";
    return out;
}

static bool prefIs(const FolderPrefs::Pref& p, int sort, bool rev, int view) {
    return p.sort == sort && p.rev == rev && p.view == view;
}

// ---- the key: stable, and no login, password or token in it ------------------------------------
static void keyTests() {
    const std::string k = FolderPrefs::keyFor("sftp://alice@nas.example/x");
    check(!k.empty() && k.size() == 16 && k.find_first_not_of("0123456789abcdef") == std::string::npos,
          "key: 16 hex characters");
    check(FolderPrefs::keyFor("").empty(), "key: an empty folder has no key");
    check(FolderPrefs::keyFor("sftp://alice@nas.example/x") == FolderPrefs::keyFor("sftp://nas.example/x") &&
              FolderPrefs::keyFor("sftp://bob@nas.example:22/x") == FolderPrefs::keyFor("sftp://nas.example/x"),
          "key: the same folder through another login (user, password, default port) is the same key");
    check(FolderPrefs::keyFor("dav://user:secret@nas.example/x") == FolderPrefs::keyFor("dav://nas.example/x"),
          "key: a user:password in the address stays out");
    check(k.find("alice") == std::string::npos && k.find('@') == std::string::npos &&
              FolderPrefs::keyFor("/home/alice/Videos").find("alice") == std::string::npos,
          "key: no user name reads in the key (also not from a local path)");
    check(FolderPrefs::keyFor("https://plex.example/library?X-Plex-Token=abc123") ==
              FolderPrefs::keyFor("https://plex.example/library") &&
              FolderPrefs::keyFor("https://plex.example/library#frag") ==
                  FolderPrefs::keyFor("https://plex.example/library"),
          "key: a token in the query (or a fragment) stays out");
    check(FolderPrefs::keyFor("dav://nas.example:80/x") == FolderPrefs::keyFor("dav://nas.example/x") &&
              FolderPrefs::keyFor("dav://nas.example:8080/x") != FolderPrefs::keyFor("dav://nas.example/x"),
          "key: the default port is dropped, another port stays");
    check(FolderPrefs::keyFor("smb://NAS.example/share/x") == FolderPrefs::keyFor("smb://nas.example/share/x") &&
              FolderPrefs::keyFor("smb://nas.example/Share/x") != FolderPrefs::keyFor("smb://nas.example/share/x"),
          "key: the host is not case sensitive, the share name is");
    check(FolderPrefs::keyFor("/a/b/") == FolderPrefs::keyFor("/a/b") &&
              FolderPrefs::keyFor("/a/./b") == FolderPrefs::keyFor("/a/b") &&
              FolderPrefs::keyFor("/a/b") != FolderPrefs::keyFor("/a/c"),
          "key: local paths are tidied lexically (trailing slash, dot segments)");
    check(FolderPrefs::keyFor("smb://nas.example/share/x") != FolderPrefs::keyFor("smb://nas.example/share/y"),
          "key: different folders differ");
}

// ---- the store itself ---------------------------------------------------------------------------
static void storeTests() {
    const std::string path = g_dir + "/store/prefs.tsv";
    {
        FolderPrefs p(path);
        p.load();
        check(prefIs(p.prefFor("/fa"), 0, false, -1) && p.size() == 0,
              "store: a folder never touched starts at Name A-Z with no own view");
        p.setOrder("/fa", 1, false);
        check(prefIs(p.prefFor("/fa"), 1, false, -1) && p.size() == 1, "store: an order change counts for that folder");
        p.setView("/fa", 2);
        check(prefIs(p.prefFor("/fa"), 1, false, 2), "store: a view change counts for that folder too");
        check(prefIs(p.prefFor("/fa/sub"), 0, false, -1) && p.size() == 1,
              "store: a subfolder does not inherit the folder's choice");
        check(prefIs(p.prefFor("/fb"), 0, false, -1), "store: another folder is unaffected");
        check(p.saveNow(), "store: the file is written");
        struct stat st {};
        check(::stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
              "store: the file is readable for the user only (0600)");
        const std::string content = readFile(path);
        check(content.find("/fa") == std::string::npos && content.find("alice") == std::string::npos,
              "store: no folder name reads in the file");
    }
    {
        // A restart: a fresh store reads the file.
        FolderPrefs p(path);
        p.load();
        check(prefIs(p.prefFor("/fa"), 1, false, 2) && p.size() == 1,
              "store: after a restart the folder's order and view are back");
        // Back to the default forgets the entry.
        p.setOrder("/fa", 0, false);
        check(prefIs(p.prefFor("/fa"), 0, false, 2) && p.size() == 1,
              "store: back to Name A-Z alone keeps the entry (the own view is still there)");
        p.setView("/fa", -1);
        check(p.size() == 0 && prefIs(p.prefFor("/fa"), 0, false, -1),
              "store: back to Name A-Z with the normal view forgets the entry");
        p.setView("/fb", 1);
        check(p.size() == 1 && prefIs(p.prefFor("/fb"), 0, false, 1), "store: an own view alone is an entry");
        p.setView("/fb", -1);
        check(p.size() == 0, "store: the view back at the global one forgets a view-only entry");
        p.setOrder("/fc", 2, true);
        p.setOrder("/fc", 0, false);
        check(p.size() == 0, "store: an order back at Name A-Z forgets an order-only entry");
    }
    // A broken file is ignored.
    const std::string broken = g_dir + "/store/broken.tsv";
    writeFile(broken, "this is not a prefs file\n\x01\x02\n");
    {
        FolderPrefs p(broken);
        p.load();
        check(p.size() == 0 && prefIs(p.prefFor("/fa"), 0, false, -1), "store: a broken file is ignored");
    }
    writeFile(broken, std::string("pixelvr-folder-prefs\t1\n") + "zz\t1\t0\t-1\n" + FolderPrefs::keyFor("/fa") +
                          "\t9\t0\t-1\n" + FolderPrefs::keyFor("/fb") + "\t1\t0\t-1\n" + FolderPrefs::keyFor("/fc") +
                          "\t1\t0\n");
    {
        FolderPrefs p(broken);
        p.load();
        check(p.size() == 1 && prefIs(p.prefFor("/fb"), 1, false, -1) && prefIs(p.prefFor("/fa"), 0, false, -1) &&
                  prefIs(p.prefFor("/fc"), 0, false, -1),
              "store: a bad line is skipped, the good lines are still read");
    }
    // The 1000-folder limit, the least recently used going first.
    const std::string limited = g_dir + "/store/limited.tsv";
    {
        FolderPrefs p(limited);
        p.load();
        for (int i = 0; i < 1050; ++i) p.setOrder("/f" + std::to_string(i), 1, false);
        check(p.size() == FolderPrefs::kMaxEntries, "store: at most 1000 folders are kept");
        check(prefIs(p.prefFor("/f0"), 0, false, -1) && prefIs(p.prefFor("/f49"), 0, false, -1) &&
                  prefIs(p.prefFor("/f50"), 1, false, -1) && prefIs(p.prefFor("/f1049"), 1, false, -1),
              "store: the oldest entries went first");
        // A use keeps a folder alive.
        p.prefFor("/f500");
        for (int i = 1050; i < 1100; ++i) p.setOrder("/f" + std::to_string(i), 1, false);
        check(p.size() == FolderPrefs::kMaxEntries && prefIs(p.prefFor("/f500"), 1, false, -1) &&
                  prefIs(p.prefFor("/f51"), 0, false, -1),
              "store: a used folder survives, the least recently used goes");
        check(p.saveNow(), "store: the limited file is written");
    }
    {
        FolderPrefs p(limited);
        p.load();
        check(p.size() == FolderPrefs::kMaxEntries && prefIs(p.prefFor("/f500"), 1, false, -1) &&
                  prefIs(p.prefFor("/f1099"), 1, false, -1) && prefIs(p.prefFor("/f51"), 0, false, -1),
              "store: the limit and the use order survive a restart");
    }
}

// ---- private (vault) folders: memory only --------------------------------------------------------
static void privateTests() {
    const std::string path = g_dir + "/store/private.tsv";
    const auto isPrivate = [](const std::string& f) { return f.find("/vault") != std::string::npos; };
    {
        FolderPrefs p(path, isPrivate);
        p.load();
        p.setOrder("/vault/secret", 1, true);
        p.setView("/vault/secret", 2);
        p.setOrder("/public", 2, false);
        check(p.size() == 2 && prefIs(p.prefFor("/vault/secret"), 1, true, 2),
              "private: a private folder's choice is held in memory");
        check(p.saveNow(), "private: the file is written");
        const std::string content = readFile(path);
        check(content.find(FolderPrefs::keyFor("/public")) != std::string::npos &&
                  content.find(FolderPrefs::keyFor("/vault/secret")) == std::string::npos,
              "private: nothing about a private folder lands in the file");
        p.forgetPrivate();  // the vault locks
        check(p.size() == 1 && prefIs(p.prefFor("/vault/secret"), 0, false, -1) &&
                  prefIs(p.prefFor("/public"), 2, false, -1),
              "private: when the vault locks its choices go, the public ones stay");
    }
    {
        FolderPrefs p(path, isPrivate);
        p.load();
        check(prefIs(p.prefFor("/vault/secret"), 0, false, -1) && prefIs(p.prefFor("/public"), 2, false, -1),
              "private: after a restart a private folder has no remembered choice");
    }
    // Only private changes: nothing is written at all.
    const std::string onlyPrivate = g_dir + "/store/onlyprivate.tsv";
    {
        FolderPrefs p(onlyPrivate, isPrivate);
        p.load();
        p.setOrder("/vault/secret", 1, false);
        check(!p.dirty(), "private: a private change does not dirty the file");
        check(p.saveNow() && !fs::exists(onlyPrivate), "private: a file with only private choices is never written");
    }
}

// ---- the browser: the order and view belong to the folder shown ----------------------------------
static void browserTests() {
    // Folders with files whose name order, date order and size order all differ.
    // (The browser always lists folders ahead of files.)
    const std::string A = g_dir + "/media/A";
    const std::string B = g_dir + "/media/B";
    makeFile(A + "/a.jpg", 100, 300);  // name first, newest, smallest
    makeFile(A + "/b.jpg", 300, 100);  // name second, oldest, largest
    makeFile(A + "/c.jpg", 200, 200);  // name third, middle, middle
    makeFile(B + "/b1.jpg", 100, 100);
    makeFile(B + "/b2.jpg", 100, 200);
    makeFile(A + "/sub/s1.jpg", 100, 100);
    setMtime(A + "/sub", 50);  // the subfolder is the oldest dir

    FolderPrefs& prefs = FolderPrefs::instance();
    prefs.load();

    Browser b;
    b.setViewFallback(0);
    check(openFolder(b, A) && b.sortMode() == 0 && !b.sortReversed() && b.viewMode() == 0,
          "browser: a folder starts at Name A-Z with the global view");
    checkEq(rowLabels(b), "sub/ a.jpg b.jpg c.jpg ", "browser: the listing starts A-Z (folders first)");

    b.setSortMode(1, false);  // Newest, picked in A
    check(b.sortMode() == 1, "browser: the picked order applies at once");
    checkEq(rowLabels(b), "sub/ a.jpg c.jpg b.jpg ", "browser: ... and the listing is re-sorted (Newest)");
    check(prefIs(prefs.prefFor(A), 1, false, -1), "browser: the choice is remembered for A");

    check(openFolder(b, B) && b.sortMode() == 0, "browser: another folder starts at Name A-Z");
    checkEq(rowLabels(b), "b1.jpg b2.jpg ", "browser: ... and lists A-Z");
    check(openFolder(b, A) && b.sortMode() == 1, "browser: coming back to A, its own order is back");
    checkEq(rowLabels(b), "sub/ a.jpg c.jpg b.jpg ", "browser: ... and A's listing is in A's order again");
    check(openFolder(b, A + "/sub") && b.sortMode() == 0,
          "browser: a subfolder does not inherit A's order");

    // The view, same rules.
    check(openFolder(b, A) && b.viewMode() == 0, "browser: A has no own view yet");
    b.setViewMode(2);
    check(b.viewMode() == 2 && prefIs(prefs.prefFor(A), 1, false, 2), "browser: the picked view counts for A");
    check(openFolder(b, B) && b.viewMode() == 0, "browser: B keeps the global view");
    check(openFolder(b, A) && b.viewMode() == 2, "browser: coming back to A, its own view is back");
    b.setViewMode(0);  // back at the global view
    check(b.viewMode() == 0 && prefIs(prefs.prefFor(A), 1, false, -1),
          "browser: the view back at the global one drops the own view (the order stays)");

    // A special page keeps what it does today: no stored choice, the defaults.
    check(openBookmarks(b) && b.sortMode() == 0 && b.viewMode() == 0,
          "browser: the Bookmarks page starts at the defaults, not at A's order");
    b.setSortMode(2, true);  // picked on the special page
    check(b.sortMode() == 2 && b.sortReversed(), "browser: a pick on a special page applies for the visit");
    check(openFolder(b, A) && b.sortMode() == 1 && !b.sortReversed(),
          "browser: ... and is not stored (A keeps its own order)");
    check(openBookmarks(b) && b.sortMode() == 0, "browser: the special page is back at the default on the next visit");

    // Back to Name A-Z with the normal view in A forgets its entry.
    check(openFolder(b, A), "browser: A opens");
    b.setSortMode(0, false);
    b.setViewMode(0);
    check(prefs.size() == 0 && prefIs(prefs.prefFor(A), 0, false, -1),
          "browser: back at Name A-Z with the normal view, A's entry is forgotten");
    prefs.saveNow();
    check(readFile(FolderPrefs::defaultFilePath()).find(FolderPrefs::keyFor(A)) == std::string::npos,
          "browser: ... and nothing about A is left in the file");
}

// ---- the lists everything steps through follow the folder's order --------------------------------
static void folderListTests() {
    const std::string A = g_dir + "/media/A";
    FolderPrefs& prefs = FolderPrefs::instance();

    // The browser is NOT showing A: the disk fallback sorts with A's own order.
    Browser elsewhere;
    elsewhere.setViewFallback(0);
    check(openFolder(elsewhere, g_dir + "/media/B"), "lists: the browser shows another folder");

    prefs.setOrder(A, 1, false);  // Newest in A
    std::vector<std::string> list = collectFolderMedia(A + "/a.jpg", FolderMediaKind::Pictures, elsewhere);
    checkEq(baseNames(list), "a.jpg c.jpg b.jpg ",
            "lists: next / previous / filmstrip / slideshow / prefetch step in the folder's own order (Newest)");
    prefs.setOrder(A, 0, true);  // Name Z-A
    list = collectFolderMedia(A + "/a.jpg", FolderMediaKind::Pictures, elsewhere);
    checkEq(baseNames(list), "c.jpg b.jpg a.jpg ", "lists: ... and in Name Z-A when that is the folder's order");
    prefs.setOrder(A, 2, false);  // Largest
    list = collectFolderMedia(A + "/a.jpg", FolderMediaKind::Pictures, elsewhere);
    checkEq(baseNames(list), "b.jpg c.jpg a.jpg ", "lists: ... and in Largest when that is the folder's order");

    // The browser IS showing A: its listing (in A's order) is the list.
    prefs.setOrder(A, 1, false);
    Browser here;
    here.setViewFallback(0);
    check(openFolder(here, A), "lists: the browser shows A");
    list = collectFolderMedia(A + "/a.jpg", FolderMediaKind::Pictures, here);
    checkEq(baseNames(list), "a.jpg c.jpg b.jpg ",
            "lists: with the browser showing the folder, its listing (in the folder's order) is used");
    prefs.setOrder(A, 0, false);  // back to the default: no entry left for A
    check(prefs.size() == 0, "lists: A's entry is gone again");
}

// ---- Play Folder follows the folder's order -------------------------------------------------------
static void playFolderTests() {
    const std::string A = g_dir + "/play/A";
    // A: two movie folders (one video each) and two loose videos; name, date and size orders differ.
    makeFile(A + "/M1/m1.mp4", 100, 100);
    makeFile(A + "/M2/m2.mp4", 300, 300);
    makeFile(A + "/a.mp4", 400, 400);
    makeFile(A + "/b.mp4", 200, 200);
    setMtime(A + "/M1", 100);
    setMtime(A + "/M2", 300);

    const FolderLister lister = [](const std::string& d, std::vector<FolderMediaEntry>& out, std::string& err) {
        return scanLocalFolderMedia(d, out, err, true);
    };
    FolderPrefs& prefs = FolderPrefs::instance();

    // Play Folder on A's card, the way App::playFolderCard builds the request: the order of the
    // folder it starts from, all the way down.
    prefs.setOrder(A, 1, false);        // Newest in A
    prefs.setOrder(A + "/M1", 2, true);  // M1's own choice must not leak into A's Play Folder
    {
        PlayFolderRequest req;
        req.dir = A;
        const FolderPrefs::Pref pref = prefs.prefFor(A);
        req.sortMode = pref.sort;
        req.sortRev = pref.rev;
        const PlayFolderPlan plan = planPlayFolder(req, lister);
        checkEq(baseNames(plan.groups.videos), "m2.mp4 m1.mp4 a.mp4 b.mp4 ",
                "Play Folder: a folder card plays in the folder's own order, all the way down (Newest)");
    }
    prefs.setOrder(A, 0, false);  // Name A-Z
    {
        PlayFolderRequest req;
        req.dir = A;
        const FolderPrefs::Pref pref = prefs.prefFor(A);
        req.sortMode = pref.sort;
        req.sortRev = pref.rev;
        const PlayFolderPlan plan = planPlayFolder(req, lister);
        checkEq(baseNames(plan.groups.videos), "m1.mp4 m2.mp4 a.mp4 b.mp4 ",
                "Play Folder: ... and in Name A-Z when that is the folder's order");
    }

    // A movie folder's card plays the listing of the folder it lies in, in THAT folder's order.
    prefs.setOrder(A, 1, false);        // the parent: Newest
    prefs.setOrder(A + "/M1", 2, false);  // M1 itself: Largest (must not leak into the parent's listing)
    {
        PlayFolderRequest req;
        req.dir = A + "/M1";
        const FolderPrefs::Pref own = prefs.prefFor(A + "/M1");
        req.sortMode = own.sort;
        req.sortRev = own.rev;
        const FolderPrefs::Pref parent = prefs.prefFor(A);
        req.rowSortMode = parent.sort;
        req.rowSortRev = parent.rev;
        const PlayFolderPlan plan = planPlayFolder(req, lister);
        check(plan.ok && plan.start == A + "/M1/m1.mp4", "Play Folder: a movie folder's card starts at its own movie");
        checkEq(baseNames(plan.groups.videos), "m2.mp4 m1.mp4 a.mp4 b.mp4 ",
                "Play Folder: ... and plays its parent's listing in the parent's order (Newest)");
    }
    prefs.setOrder(A, 0, false);
    prefs.setOrder(A + "/M1", 0, false);
    check(prefs.size() == 0, "Play Folder: the test folders are back at the default");
}

// ---- the upgrade from the old global settings -----------------------------------------------------
static void upgradeTests() {
    // An old settings.conf: a global order (Newest, reversed) and a global view (List).
    writeFile(g_home + "/.config/pixelvr/settings.conf",
              "browser_sort=1\nbrowser_sort_rev=1\nbrowser_view_mode=2\n");
    SettingsMenu m;
    check(m.browserViewMode() == 2, "upgrade: the old global view stays as the view for folders without their own");
    m.saveConfig();
    const std::string saved = readFile(g_home + "/.config/pixelvr/settings.conf");
    check(saved.find("browser_sort=") == std::string::npos && saved.find("browser_sort_rev=") == std::string::npos &&
              saved.find("browser_view_mode=2") != std::string::npos,
          "upgrade: the old global order is not written any more, the view is kept");

    // A folder starts at Name A-Z (the old global order is dropped) with the old global view.
    const std::string fresh = g_dir + "/media/fresh";
    makeFile(fresh + "/x.jpg", 100, 100);
    Browser b;
    b.setViewFallback(m.browserViewMode());
    check(openFolder(b, fresh) && b.sortMode() == 0 && !b.sortReversed() && b.viewMode() == 2,
          "upgrade: after the update every folder starts at Name A-Z with the old global view");
}

// ---- the cross-process restart (write / read modes) ------------------------------------------------
static int writeMode() {
    const std::string A = g_dir + "/rw/A";
    makeFile(A + "/a.jpg", 100, 300);
    makeFile(A + "/b.jpg", 300, 100);
    makeFile(A + "/c.jpg", 200, 200);
    Browser b;
    b.setViewFallback(0);
    if (!openFolder(b, A)) {
        std::printf("FAIL  write: A does not open\n");
        return 1;
    }
    b.setSortMode(1, false);  // Newest in A
    b.setViewMode(2);         // List in A
    FolderPrefs::instance().saveNow();
    check(prefIs(FolderPrefs::instance().prefFor(A), 1, false, 2), "write: A's order and view are set");
    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return failures == 0 ? 0 : 1;
}

static int readMode() {
    const std::string A = g_dir + "/rw/A";
    const std::string B = g_dir + "/rw/B";
    makeFile(B + "/b1.jpg", 100, 100);
    Browser b;
    b.setViewFallback(0);
    check(openFolder(b, A) && b.sortMode() == 1 && !b.sortReversed() && b.viewMode() == 2,
          "read: a fresh process finds A's own order (Newest) and view (List) again");
    checkEq(rowLabels(b), "a.jpg c.jpg b.jpg ", "read: A's listing is in A's remembered order");
    check(openFolder(b, B) && b.sortMode() == 0 && b.viewMode() == 0,
          "read: a folder never touched still starts at Name A-Z with the global view");
    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return failures == 0 ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: folder_prefs_test <scratch dir> [write|read]\n");
        return 2;
    }
    g_dir = fs::absolute(argv[1]).string();
    fs::create_directories(g_dir);
    // A home of its own: the stores under ~/.config/pixelvr are the scratch dir's, never the user's.
    g_home = g_dir + "/home";
    fs::create_directories(g_home);
    setenv("HOME", g_home.c_str(), 1);

    const std::string mode = argc >= 3 ? argv[2] : "";
    if (mode == "write") return writeMode();
    if (mode == "read") return readMode();

    keyTests();
    storeTests();
    privateTests();
    browserTests();
    folderListTests();
    playFolderTests();
    upgradeTests();

    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return failures == 0 ? 0 : 1;
}
