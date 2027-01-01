// Network test harness: runs the player's own network code (Browser, remote_fs, SmbCredentialsManager,
// MediaEngine) headlessly against the real Samba / OpenSSH / Apache(mod_dav) servers that
// tools/nettest/servers.sh starts, filled with the tree tools/nettest/make_tree.sh makes.
//
//   net_test [--conf <file>]            all checks (run.sh does this)
//   net_test --probe [--conf <file>]    a short sweep only, for the log check with PIXELVR_LOG_DETAILED=1
//
// One line per check: PASS / FAIL / SKIP / KNOWN / INFO, then a summary. Exit code = number of FAILs
// (99 at most; 100 = the harness could not run). KNOWN is a check that fails because of something that is understood and left alone on
// purpose (see tools/nettest/README.md); INFO records behaviour that is documented, not judged.
//
// The program calls the classes the way App does: shares are saved like the share editor does, a login
// asked for is answered like the sign-in dialog does (setSessionLogin, retryScan, takeLoginNeed,
// keepSessionLogin / dropSessionLogin), Browser::poll() is driven in a loop, a folder is entered with
// activate(). HOME points at a scratch folder: nothing of a real user's configuration is read or written.
#include "app/folder_media.hpp"
#include "app/music_index.hpp"
#include "app/music_queue.hpp"
#include "app/playlist_store.hpp"
#include "app/picture_orientation.hpp"
#include "app/picture_orientation_writer.hpp"
#include "media/cover_art.hpp"
#include "media/jpeg_orientation.hpp"
#include "media/media_engine.hpp"
#include "media/picture_decoder.hpp"
#include "util/media_files.hpp"
#include "net/remote_fs.hpp"
#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "net/smb_credentials.hpp"
#include "ui/browser.hpp"
#include "ui/downloads_model.hpp"
#include "ui/thumbnail_cache.hpp"
#include "util/file_copy.hpp"
#include "util/logging.hpp"
#include "util/smb_lock.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace pixelvr;
using Clock = std::chrono::steady_clock;

namespace {

// ---------------------------------------------------------------------------------------------
// Configuration (written by servers.sh) and the report
// ---------------------------------------------------------------------------------------------
struct Conf {
    std::string dir, smbHost, sshHost, sshHost2, davHost, user, pass, smbLog, sshLog, davLog;
    int sshPort = 2222, davPort = 8080;
} C;

bool loadConf(const std::string& file) {
    std::ifstream in(file);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "dir") C.dir = v;
        else if (k == "smb_host") C.smbHost = v;
        else if (k == "ssh_host") C.sshHost = v;
        else if (k == "ssh_host2") C.sshHost2 = v;
        else if (k == "ssh_port") C.sshPort = std::atoi(v.c_str());
        else if (k == "dav_host") C.davHost = v;
        else if (k == "dav_port") C.davPort = std::atoi(v.c_str());
        else if (k == "user") C.user = v;
        else if (k == "pass") C.pass = v;
        else if (k == "smb_log") C.smbLog = v;
        else if (k == "ssh_log") C.sshLog = v;
        else if (k == "dav_log") C.davLog = v;
    }
    return !C.dir.empty() && !C.user.empty();
}

int gPass = 0, gFail = 0, gSkip = 0, gKnown = 0, gInfo = 0;

void report(const char* status, const std::string& name, const std::string& detail) {
    std::printf("%-5s %s%s%s\n", status, name.c_str(), detail.empty() ? "" : " - ", detail.c_str());
    std::fflush(stdout);
}
bool check(bool ok, const std::string& name, const std::string& detail = "") {
    if (ok) {
        ++gPass;
        report("PASS", name, detail);
    } else {
        ++gFail;
        report("FAIL", name, detail);
    }
    return ok;
}
void skip(const std::string& name, const std::string& why) {
    ++gSkip;
    report("SKIP", name, why);
}
// A check that is known to fail for a reason that is understood and left alone (see the README).
// If it passes, it is a plain PASS (the thing got fixed).
void known(bool ok, const std::string& name, const std::string& why) {
    if (ok) {
        ++gPass;
        report("PASS", name, "(was KNOWN: " + why + ")");
    } else {
        ++gKnown;
        report("KNOWN", name, why);
    }
}
void info(const std::string& name, const std::string& text) {
    ++gInfo;
    report("INFO", name, text);
}

// ---------------------------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------------------------
double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }
void nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }
bool endsWith(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}
std::string join(const std::vector<std::string>& v, std::size_t max = 6) {
    std::string out;
    for (std::size_t i = 0; i < v.size() && i < max; ++i) out += (i ? "; " : "") + v[i];
    if (v.size() > max) out += "; ... (" + std::to_string(v.size()) + " in all)";
    return out;
}

// One folder level of the served copy on disk: what the player must see. stat() follows links (that is
// what a server shows for a link), lstat() says whether it is one.
struct Node {
    std::string name;
    bool dir = false, link = false;
    long long size = 0, mtime = 0;
};
std::vector<Node> readLocal(const fs::path& d) {
    std::vector<Node> out;
    std::error_code ec;
    for (fs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) {
        Node n;
        n.name = it->path().filename().string();
        struct stat ls{}, st{};
        if (::lstat(it->path().c_str(), &ls) != 0) continue;
        n.link = S_ISLNK(ls.st_mode);
        if (::stat(it->path().c_str(), &st) != 0) continue;  // a broken link: not listed by any server
        n.dir = S_ISDIR(st.st_mode);
        n.size = st.st_size;
        n.mtime = n.link ? ls.st_mtime : st.st_mtime;
        out.push_back(std::move(n));
    }
    return out;
}
void collectNames(const fs::path& d, std::set<std::string>& names) {
    for (const Node& n : readLocal(d)) {
        names.insert(n.name);
        if (n.dir && !n.link) collectNames(d / n.name, names);
    }
}
bool sameFile(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return fs::is_regular_file(a, ec) && fs::is_regular_file(b, ec) && fs::file_size(a, ec) == fs::file_size(b, ec) &&
           readFile(a) == readFile(b);
}
// Differences between two folder trees (names, kinds, bytes), empty when they match.
void diffTrees(const fs::path& a, const fs::path& b, const std::string& rel, std::vector<std::string>& out) {
    std::map<std::string, Node> ma, mb;
    for (const Node& n : readLocal(a)) ma[n.name] = n;
    for (const Node& n : readLocal(b)) mb[n.name] = n;
    for (const auto& [name, n] : ma) {
        const auto it = mb.find(name);
        if (it == mb.end()) {
            out.push_back("missing: " + rel + name);
        } else if (n.dir != it->second.dir) {
            out.push_back("kind differs: " + rel + name);
        } else if (n.dir) {
            diffTrees(a / name, b / name, rel + name + "/", out);
        } else if (!sameFile(a / name, b / name)) {
            out.push_back("bytes differ: " + rel + name);
        }
    }
    for (const auto& [name, n] : mb) {
        if (!ma.count(name)) out.push_back("extra: " + rel + name);
    }
}

// ---------------------------------------------------------------------------------------------
// Driving the Browser the way App does
// ---------------------------------------------------------------------------------------------
// Calls Browser::poll() until `done` holds (App calls it once per frame).
bool pumpUntil(Browser& b, const std::function<bool()>& done, double timeoutSec) {
    const auto t0 = Clock::now();
    while (since(t0) < timeoutSec) {
        std::string play;
        b.poll(play);
        if (done()) return true;
        nap(4);
    }
    return false;
}
// Opens `uri` and waits for the listing to land (retryScan is what App calls after a sign-in).
bool navigate(Browser& b, const std::string& uri, double timeoutSec = 40) {
    const unsigned serial = b.scanSerial();
    b.retryScan(uri);
    return pumpUntil(b, [&] { return b.scanSerial() != serial && !b.isScanning(); }, timeoutSec);
}
std::vector<Browser::Entry> rows(const Browser& b) {
    std::vector<Browser::Entry> out;
    for (const Browser::Entry& e : b.entries()) {
        if (!e.isBack && !e.path.empty()) out.push_back(e);
    }
    return out;
}
const Browser::Entry* findRow(const std::vector<Browser::Entry>& v, const std::string& name) {
    for (const Browser::Entry& e : v) {
        std::string label = e.label;
        if (!label.empty() && label.back() == '/') label.pop_back();
        if (label == name) return &e;
    }
    return nullptr;
}
// (the browser's "playable" flag: videos, .webm clips and pictures open, audio is playable too)
bool isVid(const std::string& name) { return isPlayableFile(name); }

// Files with names that trip up URLs, shells, wildcards and command lines (make_tree.sh makes them).
const std::vector<std::string> kOddNames = {
    "hash#tag.mp4",       "percent%20sign.mp4", "it's mine.mp4",   "100% done.mp4",       "Movie (1995).mp4",
    "Tom & Jerry.mkv",    "café.mp4",           "über.mkv",        "日本語.mp4",           "semi;colon.mp4",
    "say \"hi\".mp4",      "[brackets] {braces} $dollar ~tilde @at `tick`.mp4",   "star*question?.mp4",
    "ampersand&plus+equals=.mp4",               "cafe\xcc\x81 decomposed.mp4",
};

// ---------------------------------------------------------------------------------------------
// The servers under test
// ---------------------------------------------------------------------------------------------
struct Target {
    std::string id;     // "smb-guest", "smb-secure", "smb-locked", "sftp", "dav"
    std::string proto;  // smb | sftp | dav
    std::string root;   // where the browser opens it
    std::string base;   // the address children are made from (no trailing slash)
    fs::path dir;       // the served copy on disk
    bool needsLogin = false;
    bool hasLinks = false;  // symlinks in the tree
    std::string host;
    int port = 0;
    std::string share;  // smb share name
};
std::vector<Target> gTargets;

// Windows file names cannot hold " * ? < > | : and Samba, like Windows, hides them behind a short
// 8.3 name (SAQ03S~T.MP4) instead: a name like that cannot be tested over SMB, whatever the player does.
bool smbHidesName(const Target& t, const std::string& name) {
    return t.proto == "smb" && name.find_first_of("\"*?<>|:") != std::string::npos;
}
bool looksMangled(const std::string& label) { return label.find('~') != std::string::npos && label.find_first_of("abcdefghijklmnopqrstuvwxyz ") == std::string::npos; }
std::vector<std::string> oddNamesFor(const Target& t) {
    std::vector<std::string> out;
    for (const std::string& n : kOddNames) {
        if (!smbHidesName(t, n)) out.push_back(n);
    }
    return out;
}

const Target& target(const std::string& id) {
    for (const Target& t : gTargets) {
        if (t.id == id) return t;
    }
    std::printf("net_test: no target %s (left out by --targets?)\n", id.c_str());  // (stderr is the player's log)
    std::exit(100);
}
void makeTargets() {
    const fs::path data = fs::path(C.dir) / "data";
    auto smb = [&](const std::string& id, const std::string& share, bool login) {
        Target t;
        t.id = id;
        t.proto = "smb";
        t.host = C.smbHost;
        t.share = share;
        t.root = t.base = "smb://" + C.smbHost + "/" + share;
        t.dir = data / id;
        t.needsLogin = login;
        t.hasLinks = true;
        gTargets.push_back(t);
    };
    smb("smb-guest", "guest", false);
    smb("smb-secure", "secure", true);
    smb("smb-locked", "locked", false);
    smb("smb-odd", "Filme & Mehr ü", false);  // a share name with spaces, & and a non-ASCII letter
    Target s;
    s.id = "sftp";
    s.proto = "sftp";
    s.host = C.sshHost;
    s.port = C.sshPort;
    s.dir = data / "sftp";
    s.root = s.base = "sftp://" + C.sshHost + ":" + std::to_string(C.sshPort) + s.dir.string();
    s.needsLogin = true;
    s.hasLinks = true;
    gTargets.push_back(s);
    Target d;
    d.id = "dav";
    d.proto = "dav";
    d.host = C.davHost;
    d.port = C.davPort;
    d.dir = data / "dav";
    d.base = "dav://" + C.davHost + ":" + std::to_string(C.davPort);
    d.root = d.base + "/";
    d.needsLogin = true;
    gTargets.push_back(d);
}

// A share saved the way the share editor saves it.
SmbShare shareFor(const Target& t, const std::string& pw, bool savePassword) {
    SmbShare s;
    s.protocol = t.proto;
    s.port = t.port;
    s.host = t.host;
    s.share = t.proto == "smb" ? t.share : "";
    s.username = C.user;
    s.password = pw;
    s.workgroup = "WORKGROUP";
    s.name = s.host + (s.share.empty() ? "" : "/" + s.share);
    s.id = s.name;
    s.savePassword = savePassword;
    return s;
}
void saveLogin(const Target& t) { SmbCredentialsManager::instance().addOrUpdateShare(shareFor(t, C.pass, true)); }

// Failed logins the server has seen for the test user, from the server's own log (a moment is
// given for the server to write its line).
int failedLogins(const Target& t) {
    nap(250);
    int n = 0;
    std::string line;
    if (t.proto == "smb") {
        std::ifstream in(C.smbLog);
        while (std::getline(in, line)) {
            if (contains(line, "Auth:") && contains(line, "\\[" + C.user + "]") && !contains(line, "NT_STATUS_OK")) ++n;
        }
    } else if (t.proto == "sftp") {
        std::ifstream in(C.sshLog);
        while (std::getline(in, line)) {
            if (contains(line, "Failed password for") && contains(line, " " + C.user + " ")) ++n;
        }
    } else {
        std::ifstream in(C.davLog);
        while (std::getline(in, line)) {  // "%h %u %>s %m %U"
            if (contains(line, " " + C.user + " 401 ")) ++n;
        }
    }
    return n;
}

// ---------------------------------------------------------------------------------------------
// 1. Logins
// ---------------------------------------------------------------------------------------------
struct SignIn {
    bool asked = false;    // the folder asked for a login again
    bool refused = false;  // ... and said the one given was not accepted
    bool opened = false;   // the folder opened with it
    std::string status;
};
// What App::submitShareLogin / pollShareLogin do.
SignIn signIn(Browser& b, const std::string& uri, const std::string& user, const std::string& pw, bool save) {
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    SmbCredentialsManager::LoginTarget lt;
    creds.loginTargetFor(uri, lt);
    creds.setSessionLogin(lt, user, pw);
    SignIn r;
    navigate(b, uri);
    Browser::LoginNeed need;
    r.asked = b.takeLoginNeed(need);
    r.refused = r.asked && need.refused;
    r.status = b.status();
    if (!r.asked && b.currentLocation() == uri && b.lastScanOk()) {
        r.opened = creds.keepSessionLogin(lt, save);
    } else {
        creds.dropSessionLogin(lt);
    }
    return r;
}

void loginTests(const Target& t) {
    const std::string tag = "login/" + t.id + ": ";
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    Browser b;
    // (a) Nothing saved: the folder asks for a user name and password.
    navigate(b, t.root);
    Browser::LoginNeed need;
    bool asked = b.takeLoginNeed(need);
    check(asked && !need.refused && contains(b.status(), "needs a user name and password"),
          tag + "no login saved: the folder asks for one", "status: " + b.status());
    check(rows(b).empty(), tag + "an asking folder lists nothing");

    // Cancel in the sign-in dialog: one step back to the folder the browser came from, without a second question.
    const Target* comeFrom = nullptr;  // a share that needs no login to come from
    for (const Target& o : gTargets) {
        if (!o.needsLogin && !comeFrom) comeFrom = &o;
    }
    if (comeFrom == nullptr) {
        skip(tag + "Cancel in the sign-in goes back one folder", "no share without a login in this run (--targets)");
    } else {
        Browser c;
        navigate(c, comeFrom->root);
        navigate(c, t.root);
        Browser::LoginNeed n2;
        const bool first = c.takeLoginNeed(n2);
        const unsigned serial = c.scanSerial();
        c.leaveLoginFolder();
        pumpUntil(c, [&] { return c.scanSerial() != serial && !c.isScanning(); }, 30);
        check(first && c.currentLocation() == comeFrom->root && !c.takeLoginNeed(n2) && !rows(c).empty(),
              tag + "Cancel in the sign-in goes back one folder and does not ask again",
              "first=" + std::to_string(first) + " loc=" + c.currentLocation() + " status=" + c.status() + " rows=" + std::to_string(rows(c).size()));
    }

    // (b) A share saved with a user name and no password (saving off): asks before anything is sent,
    //     except SFTP, which may sign in with a key (the server is tried).
    creds.addOrUpdateShare(shareFor(t, "", false));
    const int before = failedLogins(t);
    navigate(b, t.root);
    asked = b.takeLoginNeed(need);
    check(asked && !need.refused, tag + "user name but no password: asks for the password", "status: " + b.status());
    if (t.proto == "sftp") {
        skip(tag + "no password: nothing sent to the server", "SFTP may sign in with a key, so the server is asked");
    } else {
        check(failedLogins(t) == before, tag + "no password: nothing sent to the server",
              std::to_string(failedLogins(t) - before) + " attempts seen");
    }

    // (c) A saved password that is wrong (the share editor): "not accepted", then never sent again.
    creds.addOrUpdateShare(shareFor(t, "definitely-wrong-password", true));
    const int beforeWrong = failedLogins(t);
    navigate(b, t.root);
    asked = b.takeLoginNeed(need);
    const int afterWrong = failedLogins(t);
    check(asked && need.refused && contains(b.status(), "was not accepted"), tag + "wrong saved password: \"not accepted\"", "status: " + b.status());
    check(afterWrong > beforeWrong, tag + "wrong saved password: the server saw the attempt",
          std::to_string(afterWrong - beforeWrong) + " failed login(s) in its log");
    // The browser tries again by itself in many places (rescan, going into a folder, a thumbnail ...):
    // none of it may send the refused login again.
    for (int i = 0; i < 3; ++i) navigate(b, t.root);
    navigate(b, t.base + "/Old Stuff");
    b.rescan();
    pumpUntil(b, [&] { return !b.isScanning(); }, 10);
    b.takeLoginNeed(need);
    const int afterRetries = failedLogins(t);
    check(afterRetries == afterWrong, tag + "a refused login is never sent again (5 more tries)",
          std::to_string(afterRetries - afterWrong) + " more failed login(s)");
    check(creds.loginRefused(t.root), tag + "the refusal is remembered (loginRefused)");

    // (c2) Another wrong password typed in the sign-in dialog: one more try is allowed, then not again.
    SignIn w = signIn(b, t.root, C.user, "another-wrong-password", true);
    const int afterTyped = failedLogins(t);
    check(w.asked && w.refused && !w.opened && contains(w.status, "was not accepted"),
          tag + "wrong password typed in the sign-in: \"not accepted\"", "status: " + w.status);
    check(afterTyped > afterRetries, tag + "a typed login gets one more try even where one was refused",
          std::to_string(afterTyped - afterRetries) + " failed login(s)");
    for (int i = 0; i < 3; ++i) navigate(b, t.root);
    b.takeLoginNeed(need);
    check(failedLogins(t) == afterTyped, tag + "and that one is not sent again either", std::to_string(failedLogins(t) - afterTyped) + " more");

    // (d) The right password: opens, is kept, and works for subfolders.
    SignIn r = signIn(b, t.root, C.user, C.pass, true);
    check(r.opened && !r.asked, tag + "right password: the folder opens", "status: " + r.status);
    check(!rows(b).empty(), tag + "right password: the listing has entries", std::to_string(rows(b).size()) + " rows");
    check(navigate(b, t.base + "/Old Stuff") && findRow(rows(b), "old notes.txt") != nullptr,
          tag + "right password: a subfolder lists too");
    SmbShare saved;
    check(creds.findShare(t.host, t.proto == "smb" ? t.share : "", saved, t.proto, t.port) && saved.password == C.pass,
          tag + "the login is saved with the share");
}

void sftpHostKeyTests() {
    // The player trusts a host on first use and remembers its key (a temp HOME is used here: the
    // file is $HOME/.config/pixelvr/known_hosts). A different key later is refused.
    const std::string home = std::getenv("HOME");
    const fs::path kh = fs::path(home) / ".config/pixelvr/known_hosts";
    std::error_code ec;
    fs::create_directories(kh.parent_path(), ec);
    {
        // Another name of the same server, known by a key that is not its own.
        std::ofstream out(kh, std::ios::app);
        out << "[" << C.sshHost2 << "]:" << C.sshPort
            << " ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIGKeeqJIZVeD57ETq963FsrKoNR53ZqY0mBRRFxUIa+O wrong\n";
    }
    const Target& t = target("sftp");
    Browser b;
    const std::string wrongUri = "sftp://" + C.sshHost2 + ":" + std::to_string(C.sshPort) + t.dir.string();
    navigate(b, wrongUri);
    Browser::LoginNeed need;
    const bool asked = b.takeLoginNeed(need);
    check(!asked && !b.lastScanOk() && contains(b.status(), "host key changed"),
          "sftp/hostkey: a changed host key is refused (no login asked, nothing listed)", "status: " + b.status());
    check(rows(b).empty(), "sftp/hostkey: nothing is listed from a server with a changed key");
    // (Its login is only tried after the key is accepted: so no login of the test user reached it.)
    const std::string before = fs::exists(kh, ec) ? readFile(kh) : "";
    check(!contains(before, "[" + C.sshHost + "]"), "sftp/hostkey: the real server is not known yet (first use is still to come)");
}
void sftpFirstUseCheck() {
    const fs::path kh = fs::path(std::getenv("HOME")) / ".config/pixelvr/known_hosts";
    const std::string text = fs::exists(kh) ? readFile(kh) : "";
    check(contains(text, "[" + C.sshHost + "]:" + std::to_string(C.sshPort)),
          "sftp/hostkey: first use is trusted and the key remembered in known_hosts");
    // The wrong line is untouched (a refused key is never overwritten).
    check(contains(text, "AAAAC3NzaC1lZDI1NTE5AAAAIGKeeqJIZVeD57ETq963FsrKoNR53ZqY0mBRRFxUIa+O"),
          "sftp/hostkey: the refused key's line is left as it was");
}

void savedFileCheck() {
    const fs::path f = fs::path(std::getenv("HOME")) / ".config/pixelvr/smb_shares.json";
    const std::string text = fs::exists(f) ? readFile(f) : "";
    check(!text.empty() && contains(text, C.user), "login/file: the saved shares are in smb_shares.json");
    check(!contains(text, C.pass), "login/file: no password in plain text in smb_shares.json");
    struct stat st{};
    check(::stat(f.c_str(), &st) == 0 && (st.st_mode & 077) == 0, "login/file: smb_shares.json is private (0600)");
}

// ---------------------------------------------------------------------------------------------
// 2. Listing
// ---------------------------------------------------------------------------------------------
struct Problems {
    std::map<std::string, std::vector<std::string>> by;
    int folders = 0, entries = 0;
    void add(const std::string& kind, const std::string& msg) { by[kind].push_back(msg); }
};

void compareFolder(Browser& b, const Target& t, const std::string& rel, Problems& P) {
    const std::string uri = rel.empty() ? t.root : t.base + "/" + rel;
    if (!navigate(b, uri)) {
        P.add("scan", "no listing for a folder (timeout): " + rel);
        return;
    }
    ++P.folders;
    const std::vector<Browser::Entry> got = rows(b);
    P.entries += static_cast<int>(got.size());
    if (!b.status().empty() || !b.lastScanOk()) P.add("scan", "folder '" + rel + "' said: " + b.status());
    const std::vector<Node> want = readLocal(t.dir / rel);
    int mangledNames = 0;
    for (const Node& n : want) {
        if (smbHidesName(t, n.name)) {
            ++mangledNames;
            continue;
        }
        const bool hidden = !n.name.empty() && n.name[0] == '.';
        const Browser::Entry* e = findRow(got, n.name);
        if (hidden) {
            if (e != nullptr) {
                P.add("hidden", n.name);
            }
            continue;
        }
        if (e == nullptr) {
            P.add("missing", rel + "/" + n.name);
            continue;
        }
        if (e->label != n.name + (n.dir ? "/" : "")) P.add("label", e->label + " for " + n.name);
        if (e->isDir != n.dir) P.add("kind", n.name + (e->isDir ? " shown as folder" : " shown as file"));
        const std::string childUri = (uri.back() == '/' ? uri.substr(0, uri.size() - 1) : uri) + "/" + n.name;
        if (e->path != childUri) P.add("path", e->path + " expected " + childUri);
        if (!e->inShare) P.add("inshare", n.name + " not marked as inside a share");
        if (!n.dir) {
            if (e->size != n.size) P.add("size", n.name + ": " + std::to_string(e->size) + " expected " + std::to_string(n.size));
            if (e->isVideo != isVid(n.name)) P.add("video", n.name + (e->isVideo ? " flagged as video" : " not flagged as video"));
        }
        if (!n.link && e->mtime != n.mtime) {
            P.add(n.dir ? "dirtime" : "filetime",
                  n.name + ": " + std::to_string(e->mtime) + " expected " + std::to_string(n.mtime));
        }
    }
    std::set<std::string> wanted;
    for (const Node& n : want) wanted.insert(n.name + (n.dir ? "/" : ""));
    for (const Browser::Entry& e : got) {
        if (wanted.count(e.label)) continue;
        if (mangledNames > 0 && looksMangled(e.label)) {  // the short name of a name the server cannot show
            --mangledNames;
            continue;
        }
        P.add("extra", rel + "/" + e.label);
    }
    // Down into every real folder (a link to a folder is listed, not walked: its target is walked itself).
    for (const Node& n : want) {
        if (n.dir && !n.link && !(n.name[0] == '.')) compareFolder(b, t, rel.empty() ? n.name : rel + "/" + n.name, P);
    }
}

void listingTests(const Target& t) {
    const std::string tag = "list/" + t.id + ": ";
    Browser b;
    Problems P;
    const auto t0 = Clock::now();
    compareFolder(b, t, "", P);
    const std::string scope = std::to_string(P.folders) + " folders, " + std::to_string(P.entries) + " rows, " +
                              std::to_string(since(t0)).substr(0, 4) + " s";
    auto verdict = [&](const char* kind, const char* what) {
        const auto it = P.by.find(kind);
        const bool ok = it == P.by.end();
        check(ok, tag + what, ok ? scope : join(it->second));
    };
    verdict("scan", "every folder lists without an error");
    verdict("missing", "every name is listed (spaces # % ' & () é ü 日本, 210 characters)");
    verdict("label", "names and the folder slash are shown as they are");
    verdict("path", "each row's address is the folder address + the name");
    verdict("kind", "folders and files are told apart");
    verdict("size", "file sizes match");
    verdict("filetime", "file modification times match");
    verdict("dirtime", "folder modification times are there (1.23)");
    verdict("video", "videos are recognised, text and data files are not");
    verdict("inshare", "rows are marked as inside a share");
    verdict("extra", "nothing extra is listed");
    const bool hiddenOk = !P.by.count("hidden");
    check(hiddenOk, tag + "files and folders starting with a dot are skipped", hiddenOk ? scope : join(P.by["hidden"]));
    // Entering folders the way the UI does (activate on a row, then the up row).
    {
        Browser n;
        bool ok = navigate(n, t.root);
        std::string where = "";
        for (const char* step : {"deep", "a", "b", "c", "d"}) {
            const auto r = n.entries();
            int idx = -1;
            for (std::size_t i = 0; i < r.size(); ++i) {
                if (r[i].label == std::string(step) + "/") idx = static_cast<int>(i);
            }
            if (idx < 0) { ok = false; break; }
            n.setSelected(idx);
            std::string play;
            const unsigned serial = n.scanSerial();
            ok = ok && n.activate(play) == Browser::Result::Navigated && pumpUntil(n, [&] { return n.scanSerial() != serial && !n.isScanning(); }, 30);
            where += std::string(step) + "/";
        }
        ok = ok && findRow(rows(n), "leaf.mkv") != nullptr;
        check(ok, tag + "enter 5 nested folders with activate() and find the file", "at " + where);
        // Up row back to the top.
        bool up = true;
        for (int i = 0; i < 5 && up; ++i) {
            const auto r = n.entries();
            int idx = -1;
            for (std::size_t k = 0; k < r.size(); ++k) {
                if (r[k].isBack) idx = static_cast<int>(k);
            }
            if (idx < 0) { up = false; break; }
            n.setSelected(idx);
            std::string play;
            const unsigned serial = n.scanSerial();
            up = n.activate(play) == Browser::Result::Navigated && pumpUntil(n, [&] { return n.scanSerial() != serial && !n.isScanning(); }, 30);
        }
        check(up && findRow(rows(n), "deep") != nullptr, tag + "the up row climbs back to the top of the share");
    }
    // A big folder: all of it, and how long it takes (SMB asks the server about each file in turn).
    {
        Browser n;
        const auto m0 = Clock::now();
        const bool ok = navigate(n, t.base + "/Many Files", 120);
        const double secs = since(m0);
        check(ok && rows(n).size() == 300 && n.lastScanOk(), tag + "a folder of 300 files lists completely", std::to_string(rows(n).size()) + " rows, " + std::to_string(secs).substr(0, 4) + " s");
        info(tag + "listing time of 300 files", std::to_string(secs).substr(0, 5) + " s");
    }
    // Empty folder: just the up row, no error.
    {
        Browser n;
        navigate(n, t.base + "/Empty Folder");
        check(rows(n).empty() && n.lastScanOk() && n.status().empty(), tag + "an empty folder lists nothing and is not an error");
    }
    // The links folder: a link to a folder is a folder, a link to a file a file.
    if (t.hasLinks) {
        Browser n;
        navigate(n, t.base + "/Link Holder");
        const auto r = rows(n);
        const Browser::Entry* lf = findRow(r, "link to folder");
        const Browser::Entry* lk = findRow(r, "link to file");
        check(lf && lf->isDir && lk && !lk->isDir && lk->size == 18, tag + "symlinks: a link to a folder lists as a folder, a link to a file as a file",
              lf && lk ? std::string(lf->isDir ? "dir" : "file") + " / " + (lk->isDir ? "dir" : "file") + " size " + std::to_string(lk->size)
                       : "a link is not listed");
    }
}

// ---------------------------------------------------------------------------------------------
// 3. Sorting
// ---------------------------------------------------------------------------------------------
void sortTests(const Target& t) {
    const std::string tag = "sort/" + t.id + ": ";
    Browser b;
    const std::vector<Node> disk = readLocal(t.dir);
    std::map<std::string, Node> byName;
    for (const Node& n : disk) byName[n.name] = n;
    const char* modeName[] = {"Name", "Newest", "Largest"};
    // The order belongs to the folder shown now: it is picked there (setSortMode applies it at once
    // and remembers it for that folder), and a fresh scan of the folder comes back in it.
    if (!navigate(b, t.root)) {
        check(false, tag + "listing");
        return;
    }
    for (int mode = 0; mode < 3; ++mode) {
        for (int rev = 0; rev < 2; ++rev) {
            b.setSortMode(mode, rev != 0);
            for (int pass = 0; pass < 2; ++pass) {  // 0: the listing as re-sorted, 1: after a fresh scan
                if (pass == 1) {
                    b.rescan();
                    pumpUntil(b, [&] { return !b.isScanning(); }, 30);
                }
                std::vector<std::string> got;
                std::vector<Browser::Entry> r = rows(b);
                struct K {
                    std::string label;
                    bool dir, media;
                    long long mtime, size;
                };
                std::vector<K> expect;
                bool dirsFirst = true, seenFile = false;
                for (const Browser::Entry& e : r) {
                    got.push_back(e.label);
                    if (!e.isDir) seenFile = true;
                    else if (seenFile) dirsFirst = false;
                    std::string name = e.label;
                    if (e.isDir) name.pop_back();
                    const auto it = byName.find(name);
                    if (it == byName.end()) {  // (a short name made by the server: the list check judges extras)
                        got.pop_back();
                        continue;
                    }
                    expect.push_back({e.label, e.isDir, !e.isDir && isVid(name), it->second.mtime, e.isDir ? 0 : it->second.size});
                }
                // The documented order: folders, then files; files that are videos ahead of other files;
                // inside that by the key (equal keys stay A-Z, also reversed).
                std::stable_sort(expect.begin(), expect.end(), [&](const K& a, const K& c) {
                    if (a.dir != c.dir) return a.dir;
                    if (a.media != c.media) return a.media;
                    if (mode == 1 && a.mtime != c.mtime) return rev ? a.mtime < c.mtime : a.mtime > c.mtime;
                    if (mode == 2 && a.size != c.size) return rev ? a.size < c.size : a.size > c.size;
                    if (mode == 0 && rev) return c.label < a.label;
                    return a.label < c.label;
                });
                std::vector<std::string> want;
                for (const K& k : expect) want.push_back(k.label);
                std::string detail;
                if (got != want) {
                    for (std::size_t i = 0; i < got.size() && i < want.size(); ++i) {
                        if (got[i] != want[i]) {
                            detail = "first difference at row " + std::to_string(i) + ": got '" + got[i] + "', expected '" + want[i] + "'";
                            break;
                        }
                    }
                    if (detail.empty()) detail = "different number of rows";
                }
                check(got == want && dirsFirst,
                      tag + modeName[mode] + (rev ? ", reversed" : "") + (pass == 1 ? " (a fresh scan keeps it)" : ""),
                      got == want ? std::to_string(got.size()) + " rows" + (dirsFirst ? "" : ", but a folder came after a file") : detail);
            }
        }
    }
    // A sort chosen while the listing is open applies to the next scan the same way (App: setSortMode + rescan).
    b.setSortMode(1, false);
    b.rescan();
    pumpUntil(b, [&] { return !b.isScanning(); }, 30);
    const auto r1 = rows(b);
    b.setSortMode(1, true);
    b.rescan();
    pumpUntil(b, [&] { return !b.isScanning(); }, 30);
    const auto r2 = rows(b);
    check(!r1.empty() && r1.size() == r2.size() && r1.front().label != r2.front().label,
          tag + "reversing the active order flips the first folder", r1.empty() ? "" : r1.front().label + " vs " + r2.front().label);
    b.setSortMode(0, false);  // back at the default: the folder's entry is forgotten
}

// A special page with a fixed address (Bookmarks, Playlists, the network list) keeps its own pick:
// the order and view chosen there are stored under the page's own address, so leaving the page and
// opening it again (or rescanning it) does not fall back to Name A-Z and the global view.
void specialPagePrefsTests(const Target& t) {
    const std::string tag = "sort/special: ";
    Browser c;
    c.addBookmark(t.dir.string(), "one");
    c.addBookmark((t.dir / "Long Clips").string(), "two");
    if (!navigate(c, "bookmarks://")) {
        check(false, tag + "the Bookmarks page opens");
        return;
    }
    c.setSortMode(1, true);  // Newest, reversed, picked on the page
    c.setViewMode(2);        // and its own view (the global view here is 0)
    navigate(c, t.dir.string());  // leave the page
    const bool back = navigate(c, "bookmarks://");
    check(back && c.sortMode() == 1 && c.sortReversed() && c.viewMode() == 2,
          tag + "Bookmarks keeps the order and view picked there when it is left and opened again",
          "now sort " + std::to_string(c.sortMode()) + (c.sortReversed() ? " reversed" : "") + ", view " +
              std::to_string(c.viewMode()));
    c.rescan();  // a rescan of the page (a bookmark removed, say) keeps them too
    pumpUntil(c, [&] { return !c.isScanning(); }, 30);
    check(c.sortMode() == 1 && c.sortReversed() && c.viewMode() == 2, tag + "a rescan of the page keeps them",
          "now sort " + std::to_string(c.sortMode()) + (c.sortReversed() ? " reversed" : "") + ", view " +
              std::to_string(c.viewMode()));
    // Back at the defaults: the page's entry is forgotten, nothing is left stored for it.
    c.setViewMode(0);
    c.setSortMode(0, false);
    navigate(c, t.dir.string());
    const bool back2 = navigate(c, "bookmarks://");
    check(back2 && c.sortMode() == 0 && !c.sortReversed() && c.viewMode() == 0,
          tag + "back at the default, the page starts at Name A-Z and the global view again",
          "now sort " + std::to_string(c.sortMode()) + (c.sortReversed() ? " reversed" : "") + ", view " +
              std::to_string(c.viewMode()));
    // Leave no bookmarks behind for the later sections.
    navigate(c, t.dir.string());
    c.removeBookmark(t.dir.string());
    c.removeBookmark((t.dir / "Long Clips").string());
}

// ---------------------------------------------------------------------------------------------
// 4. Playback (MediaEngine over the network)
// ---------------------------------------------------------------------------------------------
struct PlayOut {
    bool opened = false;
    std::string err, codec;
    int w = 0, h = 0;
    double duration = 0, seekedTo = -1;
    int frames = 0;
    bool varied = false;
};
PlayOut playOnce(const std::string& uri, bool seekToo = true) {
    PlayOut o;
    MediaEngine e;
    e.setMuted(true);
    if (!e.open(uri)) {
        o.err = e.lastError();
        return o;
    }
    o.opened = true;
    o.w = e.width();
    o.h = e.height();
    o.duration = e.duration();
    o.codec = e.codecName();
    e.setPaused(false);
    VideoFrame f;
    uint64_t last = 0;
    const auto t0 = Clock::now();
    while (since(t0) < 12.0 && o.frames < 10) {
        if (e.latestFrame(f) && f.serial != last) {
            last = f.serial;
            ++o.frames;
            if (!f.y.empty()) {
                const auto mm = std::minmax_element(f.y.begin(), f.y.end());
                if (*mm.second - *mm.first > 60) o.varied = true;
            }
        }
        nap(5);
    }
    if (!seekToo) return o;
    // Seek to the middle: frame accurate, so the next frame is at (or just after) the target.
    e.seek(o.duration / 2.0);
    const auto t1 = Clock::now();
    while (since(t1) < 12.0) {
        if (e.latestFrame(f) && f.serial != last) {
            last = f.serial;
            if (!e.seekPending() && f.pts >= o.duration / 2.0 - 0.05) {
                o.seekedTo = f.pts;
                break;
            }
        }
        nap(5);
    }
    return o;
}

void playTest(const Target& t, const std::string& name, const char* codec) {
    const std::string tag = "play/" + t.id + ": ";
    const std::string uri = (t.proto == "dav" ? t.base : t.base) + "/" + name;
    const PlayOut o = playOnce(uri);
    if (!check(o.opened, tag + name + " opens", o.opened ? "" : o.err)) return;
    std::ostringstream d;
    d << o.w << "x" << o.h << ", " << o.duration << " s, " << o.codec << ", " << o.frames << " frames, seek -> " << o.seekedTo;
    check(o.w == 320 && o.h == 240 && std::abs(o.duration - 3.0) < 0.25 && contains(o.codec, codec), tag + name + ": size, duration, codec", d.str());
    check(o.frames >= 10 && o.varied, tag + name + ": decodes frames with a real picture", d.str());
    check(o.seekedTo >= o.duration / 2.0 - 0.05 && o.seekedTo < o.duration / 2.0 + 0.8, tag + name + ": seek to the middle lands there", d.str());
}

void playTests(const Target& t) {
    // Through the browser: the row's Play result carries the address the engine opens.
    {
        Browser b;
        navigate(b, t.root);
        const auto r = b.entries();
        int idx = -1;
        for (std::size_t i = 0; i < r.size(); ++i) {
            if (r[i].label == "plain.mp4") idx = static_cast<int>(i);
        }
        std::string play;
        if (idx >= 0) b.setSelected(idx);
        const bool ok = idx >= 0 && b.activate(play) == Browser::Result::Play && play == t.base + "/plain.mp4";
        check(ok, "play/" + t.id + ": activate() on a video row returns Play with its address", play);
    }
    playTest(t, "plain.mp4", "h264");
    playTest(t, "Tom & Jerry.mkv", "hevc");
    playTest(t, "moov at end.mp4", "h264");  // the index is at the far end: needs a seek before the first frame
    // Odd names must survive the address -> request -> file round trip.
    for (const std::string& odd : oddNamesFor(t)) {
        if (isVid(odd) && endsWith(odd, ".mkv")) continue;  // (the mkv files are played above)
        const PlayOut o = playOnce(t.base + "/" + odd, false);
        check(o.opened && o.frames >= 5, "play/" + t.id + ": odd name opens and decodes: " + odd, o.opened ? std::to_string(o.frames) + " frames" : o.err);
    }
    {
        const PlayOut o = playOnce(t.base + "/deep/a/b/c/d/leaf.mkv");
        check(o.opened && o.frames >= 5, "play/" + t.id + ": a file 5 folders deep plays", o.opened ? "" : o.err);
    }
    {
        PlayOut o = playOnce(t.base + "/notes.txt");  // not a media file
        check(!o.opened, "play/" + t.id + ": a text file is refused, not played", o.opened ? "opened?!" : o.err);
        o = playOnce(t.base + "/no such file.mp4");
        check(!o.opened, "play/" + t.id + ": a file that is not there fails with a message", o.err);
    }
}

// ---------------------------------------------------------------------------------------------
// 5. Downloads (the Browser's own download path)
// ---------------------------------------------------------------------------------------------
bool download(Browser& b, const std::string& uri, const std::string& name, bool isDir, std::string& why) {
    b.startDownload(uri, name, isDir);
    const bool done = pumpUntil(b,
                                [&] {
                                    if (b.downloadActive() || b.hasQueuedDownloads()) return false;
                                    for (const Browser::DownloadJob& j : b.downloadJobs()) {
                                        if (j.state == 0 || j.state == 4) return false;
                                    }
                                    return true;
                                },
                                60);
    if (!done) {
        why = "timeout";
        return false;
    }
    const auto& jobs = b.downloadJobs();
    if (jobs.empty()) {
        why = "no job: " + b.status();
        return false;
    }
    why = "state " + std::to_string(jobs.back().state) + " " + jobs.back().error + " " + b.status();
    return jobs.back().state == 1;
}

// How much of a file the system holds in memory (its page cache), in bytes.
long long cachedBytes(const fs::path& p) {
    const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st {};
    long long cached = 0;
    if (::fstat(fd, &st) == 0 && st.st_size > 0) {
        void* m = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_SHARED, fd, 0);
        if (m != MAP_FAILED) {
            const size_t page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
            std::vector<unsigned char> in((static_cast<size_t>(st.st_size) + page - 1) / page);
            if (::mincore(m, static_cast<size_t>(st.st_size), in.data()) == 0) {
                for (unsigned char c : in) cached += (c & 1) ? static_cast<long long>(page) : 0;
            }
            ::munmap(m, static_cast<size_t>(st.st_size));
        }
    }
    ::close(fd);
    return cached;
}

// A child process writes a big file, as smbclient does: how much of it stays in the memory. At 600 MB/s,
// several times what the headset's Wi-Fi can do; as fast as it can (gigabytes a second, where one wait for
// the disk lets hundreds of MB through) only the holding and the finished file are checked. (On a real file system: a container's overlay ignores sync_file_range. NT_DISK_DIR.)
void bigFileMemoryTest() {
    const std::string tag = "download/memory: ";
    const char* env = std::getenv("NT_DISK_DIR");
    const fs::path dir = fs::path(env != nullptr ? env : C.dir) / "nt-memory";
    const fs::path p = dir / "big.bin";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    constexpr long long kMb = 1 << 20, kBig = 1024 * kMb;
    const auto writer = [&](long long size, long long mbPerSec = 0) {
        const pid_t pid = ::fork();
        if (pid == 0) {
            static char block[1 << 20];
            const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            bool ok = fd >= 0;
            const auto start = std::chrono::steady_clock::now();
            for (long long k = 0; ok && k < size; k += kMb) {
                ok = ::write(fd, block, sizeof block) == static_cast<ssize_t>(sizeof block);
                if (mbPerSec > 0) std::this_thread::sleep_until(start + std::chrono::microseconds(1000000 * (k / kMb + 1) / mbPerSec));
            }
            ::_exit(ok ? 0 : 1);
        }
        return pid;
    };
    // Does this file system let go of written data at all, with the calls the trimming uses? (Not fsync:
    // an overlay obeys that one, but not sync_file_range.)
    int status = 0;
    ::waitpid(writer(64 * kMb), &status, 0);
    if (const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC); fd >= 0) {
        ::sync_file_range(fd, 0, 0, SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER);
        ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        ::close(fd);
    }
    if (cachedBytes(p) > 8 * kMb) {
        skip(tag + "a big file does not fill the memory", "this file system keeps written data cached (set NT_DISK_DIR)");
        fs::remove_all(dir, ec);
        return;
    }
    const auto run = [&](bool trimmed, long long mbPerSec, long long& most) {
        fs::remove(p, ec);
        most = 0;
        const pid_t pid = writer(kBig, mbPerSec);
        std::atomic<bool> done{false};
        std::thread watch([&] {
            while (!done.load()) {
                most = std::max(most, cachedBytes(p));
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
        int st = 0;
        if (trimmed) st = filecopy::waitForWriter(pid, p.string());
        else ::waitpid(pid, &st, 0);
        done.store(true);
        watch.join();
        return WIFEXITED(st) && WEXITSTATUS(st) == 0 && fs::file_size(p, ec) == static_cast<uintmax_t>(kBig);
    };
    long long with = 0, without = 0, fastest = 0;
    const bool ok1 = run(false, 600, without);
    const bool ok2 = run(true, 600, with);
    check(ok1 && ok2, tag + "a file at a fast network's speed is complete");
    check(run(true, 0, fastest), tag + "the writer is held and let go again, and the file is complete");
    check(with <= 400 * kMb && with < without / 2, tag + "a big file does not fill the memory",
          std::to_string(with / kMb) + " MB at most, " + std::to_string(without / kMb) + " MB without the trimming");
    info(tag + "most of a 1024 MB file in the memory", std::to_string(with / kMb) + " MB, without the trimming " + std::to_string(without / kMb) + " MB, at full disk speed " + std::to_string(fastest / kMb) + " MB");
    // A stopped child still ends at once when it is killed.
    fs::remove(p, ec);
    const pid_t pid = writer(kBig);
    std::thread killer([pid] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        ::kill(pid, SIGSTOP);
        ::kill(pid, SIGKILL);
    });
    const auto t0 = std::chrono::steady_clock::now();
    const int st = filecopy::waitForWriter(pid, p.string());
    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    killer.join();
    check(sec < 3.0 && (WIFSIGNALED(st) || WIFEXITED(st)), tag + "a download that is stopped ends quickly", std::to_string(sec) + " s");
    fs::remove_all(dir, ec);
}

// The report of 30 Dec 2026: a folder of films downloads, a finished one is opened, SteamVR ends.
void folderWhileDownloadingTests(const Target& t) {
    const std::string tag = "download/" + t.id + ": ";
    const fs::path out = fs::path(C.dir) / "downloads" / (t.id + "-season");
    // (The SFTP tree belongs to the server's user; that server also shows any other folder it may read.)
    const bool ownTree = t.proto != "sftp";
    const fs::path srcRoot = ownTree ? t.dir : fs::path(C.dir) / "nt-season-src";
    const std::string base = ownTree ? t.base : "sftp://" + t.host + ":" + std::to_string(t.port) + srcRoot.string();
    const fs::path src = srcRoot / "nt-season";
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::remove_all(src, ec);
    fs::create_directories(src / "extra", ec);
    constexpr int kFiles = 6;
    constexpr size_t kSize = 48u << 20;
    {
        std::vector<char> block(1u << 20);
        for (int i = 0; i < kFiles; ++i) {
            const fs::path p = i < kFiles - 1 ? src / ("part " + std::to_string(i) + ".mp4") : src / "extra" / "last.mp4";
            std::ofstream f(p, std::ios::binary);
            for (size_t k = 0; k < kSize / block.size(); ++k) {
                for (size_t b = 0; b < block.size(); b += 64) block[b] = static_cast<char>(k * 31 + b / 64 + static_cast<size_t>(i));
                f.write(block.data(), static_cast<std::streamsize>(block.size()));
            }
        }
    }
    const fs::path dst = out / "nt-season";
    const auto files = [&](bool parts) {
        std::vector<fs::path> v;
        std::error_code e;
        for (fs::recursive_directory_iterator it(dst, e), end; !e && it != end; it.increment(e)) {
            std::error_code te;
            if (it->is_regular_file(te) && (it->path().extension() == ".part") == parts) v.push_back(it->path());
        }
        return v;
    };
    std::vector<std::pair<fs::path, ino_t>> kept;
    {
        Browser b;
        b.setDownloadDir(out.string());
        navigate(b, t.root);
        b.startDownload(base + "/nt-season", "nt-season", true);
        const bool some = pumpUntil(b, [&] { return !b.downloadActive() || files(false).size() >= 2; }, 60);
        b.togglePause();
        const bool running = b.downloadActive();
        check(some && running, tag + "a folder download is paused with finished files in it", std::to_string(files(false).size()));
        bool playable = true;
        for (const fs::path& p : files(false)) playable = playable && !b.isUnfinishedDownload(p.string());
        check(running && playable, tag + "a finished file can be opened while the rest of its folder downloads");
        check(b.isUnfinishedDownload((dst / "part 0.mp4.part").string()) && b.isUnfinishedDownload(dst.string()),
              tag + "the file being written, and the folder as a whole, still count as unfinished");
        const std::vector<fs::path> before = files(false);
        b.shutdownDownloads();  // (the player quits, or SteamVR ended)
        const std::vector<fs::path> after = files(false);
        bool whole = after.size() >= before.size() && !after.empty();
        for (const fs::path& p : after) {
            whole = whole && sameFile(p, src / fs::relative(p, dst));
            struct stat st {};
            ::stat(p.c_str(), &st);
            kept.emplace_back(p, st.st_ino);
        }
        check(whole, tag + "the player quits: finished files of the folder stay", std::to_string(before.size()) + " before, " + std::to_string(after.size()) + " after");
        check(files(true).empty(), tag + "the player quits: the unfinished file goes");
    }
    {
        Browser b;
        b.setDownloadDir(out.string());
        std::string why;
        const bool ok = download(b, base + "/nt-season", "nt-season", true, why);
        std::vector<std::string> diffs;
        if (ok) diffTrees(src, dst, "", diffs);
        check(ok && diffs.empty(), tag + "downloaded again after that: the folder is complete", ok ? join(diffs) : why);
        bool same = !kept.empty();
        for (const auto& [p, ino] : kept) {
            struct stat st {};
            same = same && ::stat(p.c_str(), &st) == 0 && st.st_ino == ino;
        }
        check(same, tag + "the files that were there are not fetched again");
    }
    // The folder is open while it downloads: finished files appear in it by themselves.
    {
        fs::remove_all(out, ec);
        Browser b;
        b.setDownloadDir(out.string());
        b.setOpen(true);
        b.startDownload(base + "/nt-season", "nt-season", true);
        pumpUntil(b, [&] { return !b.downloadActive() || !files(true).empty(); }, 60);
        const unsigned serial = b.scanSerial();
        b.openPath(dst.string());
        pumpUntil(b, [&] { return b.scanSerial() != serial && !b.isScanning(); }, 20);
        const std::size_t atFirst = rows(b).size();
        pumpUntil(b, [&] { return !b.downloadActive(); }, 120);
        const bool shown = pumpUntil(b, [&] {
            int whole = 0;
            for (const Browser::Entry& e : rows(b)) whole += e.path.size() > 4 && e.path.compare(e.path.size() - 4, 4, ".mp4") == 0;
            return whole == kFiles - 1;
        }, 10);
        check(shown, tag + "finished files appear in the open folder by themselves",
              std::to_string(atFirst) + " rows at first, " + std::to_string(rows(b).size()) + " at the end");
    }
    // Stop, chosen by the user, says the files are deleted: a new folder still goes.
    {
        fs::remove_all(out, ec);
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(base + "/nt-season", "nt-season", true);
        const bool some = pumpUntil(b, [&] { return !b.downloadActive() || !files(false).empty(); }, 60) && b.downloadActive();
        b.stopDownload();
        pumpUntil(b, [&] { return !b.downloadActive(); }, 30);
        b.shutdownDownloads();
        check(some && !fs::exists(dst), tag + "Stop chosen by the user still removes the new folder");
    }
    fs::remove_all(out, ec);
    fs::remove_all(src, ec);
}

// A folder download's own files (the open folder in the Downloads list): the file list is known up
// front, each file can be paused, resumed and stopped on its own, a stop keeps or deletes exactly
// what the run wrote, a retry fetches only what is missing, and a large folder lists and finishes.
void folderFileTests(const Target& t) {
    const std::string tag = "download/files/" + t.id + ": ";
    // (The SFTP tree belongs to the server's user; that server also shows any other folder it may read.)
    const bool ownTree = t.proto != "sftp";
    const fs::path srcRoot = ownTree ? t.dir : fs::path(C.dir) / "nt-files-src";
    const std::string base = ownTree ? t.base : "sftp://" + t.host + ":" + std::to_string(t.port) + srcRoot.string();
    const fs::path src = srcRoot / "nt-files";
    const fs::path out = fs::path(C.dir) / "downloads" / (t.id + "-files");
    const fs::path dst = out / "nt-files";
    const std::string uri = base + "/nt-files";
    std::error_code ec;
    constexpr size_t kBig = 64u << 20;      // (big enough to catch a file in flight)
    constexpr long long kCatch = 8u << 20;  // (its .part must have grown this far)

    auto makeTree = [&]() {
        fs::remove_all(src, ec);
        fs::remove_all(out, ec);
        fs::create_directories(src / "sub", ec);
        const char* names[4] = {"a.bin", "b.bin", "c.bin", "sub/d.bin"};
        std::vector<char> block(1u << 20);
        for (int i = 0; i < 4; ++i) {
            std::ofstream f(src / names[i], std::ios::binary);
            for (size_t k = 0; k < kBig / block.size(); ++k) {
                for (size_t b = 0; b < block.size(); b += 64) block[b] = static_cast<char>(k * 31 + b / 64 + static_cast<size_t>(i) * 7);
                f.write(block.data(), static_cast<std::streamsize>(block.size()));
            }
        }
    };
    auto filesUnder = [&](const fs::path& root, bool parts) {
        std::vector<fs::path> v;
        std::error_code e;
        for (fs::recursive_directory_iterator it(root, e), end; !e && it != end; it.increment(e)) {
            std::error_code te;
            if (it->is_regular_file(te) && (it->path().extension() == ".part") == parts) v.push_back(it->path());
        }
        return v;
    };
    auto curJob = [&](Browser& b) -> const Browser::DownloadJob* {  // (nullptr once the run has ended)
        const int i = b.activeDownloadJob();
        return i >= 0 ? &b.downloadJobs()[static_cast<size_t>(i)] : nullptr;
    };
    auto jobOf = [&](Browser& b, const std::string& u) -> const Browser::DownloadJob* {
        for (const Browser::DownloadJob& j : b.downloadJobs()) {
            if (j.uri == u) return &j;
        }
        return nullptr;
    };
    auto fileIdx = [](const Browser::DownloadJob* j, const std::string& rel) {
        if (j == nullptr) return -1;
        for (int i = 0; i < static_cast<int>(j->files.size()); ++i) {
            if (j->files[static_cast<size_t>(i)].rel == rel) return i;
        }
        return -1;
    };
    int done = 0, active = 0, waiting = 0, paused = 0, stopped = 0;
    auto countStates = [&](Browser& b) {
        done = active = waiting = paused = stopped = 0;
        const Browser::DownloadJob* j = curJob(b);
        if (j == nullptr) return;
        for (const Browser::DownloadFile& f : j->files) {
            if (f.state == Browser::kFileDone) ++done;
            else if (f.state == Browser::kFileActive) ++active;
            else if (f.state == Browser::kFilePaused) ++paused;
            else if (f.state == Browser::kFileStopped) ++stopped;
            else ++waiting;
        }
    };
    // Waits for `rel` to be in `state` (its .part at least `partAtLeast` bytes when that is > 0):
    // the file's index, or -1.
    auto waitFile = [&](Browser& b, const std::string& rel, int state, long long partAtLeast, double timeout) {
        int found = -1;
        const bool ok = pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            const int i = fileIdx(j, rel);
            if (i < 0 || j->files[static_cast<size_t>(i)].state != state) return false;
            if (partAtLeast > 0) {
                std::error_code pe;
                const auto sz = fs::file_size(dst / (rel + ".part"), pe);
                if (pe || static_cast<long long>(sz) < partAtLeast) return false;
            }
            found = i;
            return true;
        }, timeout);
        return ok ? found : -1;
    };
    // Waits for one file to be in flight and returns its name inside the folder ("" on timeout).
    auto catchInFlight = [&](Browser& b, double timeout) {
        std::string rel;
        const bool ok = pumpUntil(b, [&] {
            if (!b.downloadActive()) return true;  // (the run ended: nothing left to catch, rel stays "")
            const Browser::DownloadJob* j = curJob(b);
            if (j == nullptr) return false;
            for (const Browser::DownloadFile& f : j->files) {
                if (f.state != Browser::kFileActive) continue;
                std::error_code pe;
                const auto sz = fs::file_size(dst / (f.rel + ".part"), pe);
                if (!pe && static_cast<long long>(sz) >= kCatch) {
                    rel = f.rel;
                    return true;
                }
            }
            return false;
        }, timeout);
        return ok ? rel : std::string();
    };
    // Catches a file in flight and pauses (stop=false) or stops (stop=true) it on its own row,
    // returning its name inside the folder once the row shows `landed` ("" when no command landed).
    // A command can lose the race with a file that finishes in the same instant — the row then shows
    // Done, and rightly so: nothing is left to stop. So it tries the next file in flight; a run whose
    // commands never land fails here.
    auto commandInFlight = [&](Browser& b, bool stop, int landed) {
        for (int attempt = 0; attempt < 6; ++attempt) {
            const std::string flying = catchInFlight(b, 30);
            if (flying.empty()) return std::string();
            const int xi = fileIdx(curJob(b), flying);
            if (xi < 0) continue;
            if (stop) b.stopFile(xi);
            else b.pauseFile(xi);
            const bool ok = pumpUntil(b, [&] {
                const Browser::DownloadJob* j = curJob(b);
                const int i = fileIdx(j, flying);
                if (i < 0) return false;
                const int st = j->files[static_cast<size_t>(i)].state;
                // (Done or failed at once: the file finished before the command was read — a miss.)
                return st == landed || st == Browser::kFileDone || st == Browser::kFileFailed;
            }, 3);
            const Browser::DownloadJob* j = curJob(b);
            const int i = fileIdx(j, flying);
            if (ok && i >= 0 && j->files[static_cast<size_t>(i)].state == landed) return flying;
        }
        return std::string();
    };
    auto waitRunEnd = [&](Browser& b, double timeout) {
        return pumpUntil(b, [&] {
            if (b.downloadActive() || b.hasQueuedDownloads()) return false;
            for (const Browser::DownloadJob& j : b.downloadJobs()) {
                if (j.state == 0 || j.state == 4) return false;
            }
            return true;
        }, timeout);
    };

    // 1. The files are listed up front; a waiting file paused on its row is passed over until it is
    //    resumed, and with only paused files left the folder waits (paused, not done).
    {
        makeTree();
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        const bool listed = pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            return j != nullptr && !j->listing && j->files.size() == 4;
        }, 60);
        bool rows = listed;
        if (const Browser::DownloadJob* j = curJob(b)) {
            for (const char* rel : {"a.bin", "b.bin", "c.bin", "sub/d.bin"}) rows = rows && fileIdx(j, rel) >= 0;
            const int di = fileIdx(j, "sub/d.bin");
            rows = rows && di >= 0 && j->files[static_cast<size_t>(di)].size == static_cast<long long>(kBig);
        } else {
            rows = false;
        }
        check(rows && b.downloadActive(), tag + "the folder's files (with sizes) are listed up front, while it downloads",
              listed ? std::to_string(curJob(b) ? curJob(b)->files.size() : 0) + " files" : "no listing");
        const std::string flying = catchInFlight(b, 60);
        int wi = -1;
        std::string wrel;
        if (!flying.empty()) {
            if (const Browser::DownloadJob* j = curJob(b)) {
                for (int i = 0; i < static_cast<int>(j->files.size()); ++i) {
                    if (j->files[static_cast<size_t>(i)].state == Browser::kFileWaiting) {
                        wi = i;
                        wrel = j->files[static_cast<size_t>(i)].rel;
                        break;
                    }
                }
            }
        }
        b.pauseFile(wi);
        const bool passedOver = wi >= 0 && waitFile(b, wrel, Browser::kFilePaused, 0, 10) == wi;
        check(!flying.empty() && passedOver, tag + "a waiting file paused on its row is passed over");
        // The others finish; with only the paused file left the folder waits, not done.
        const bool othersDone = pumpUntil(b, [&] {
            countStates(b);
            return done == 3 && active == 0 && waiting == 0 && paused == 1;
        }, 180);
        bool pausedOnly = othersDone && b.downloadActive();
        if (const Browser::DownloadJob* j = curJob(b)) {
            const dlmodel::FolderCount fc = dlmodel::countFolder(*j);
            pausedOnly = pausedOnly && j->state == 0 && dlmodel::folderRunState(*j, fc, false) == dlmodel::kFolderPausedOnly &&
                         dlmodel::folderDetail(*j, fc, false) == "Paused";
        } else {
            pausedOnly = false;
        }
        check(pausedOnly, tag + "only paused files left: the folder waits, paused, not done");
        b.resumeFile(wi);
        const bool ended = waitRunEnd(b, 180);
        const Browser::DownloadJob* jf = jobOf(b, uri);
        std::vector<std::string> diffs;
        if (ended && jf != nullptr && jf->state == 1) diffTrees(src, dst, "", diffs);
        check(ended && jf != nullptr && jf->state == 1 && diffs.empty() && filesUnder(dst, true).empty(),
              tag + "the resumed file is fetched and the folder completes whole", ended ? join(diffs) : "timeout");
    }

    // 1b. A file resumed on its row comes right after the running one, before the files that wait
    //     further down the list (not in another pass when everything else is done). The whole folder
    //     is paused while the command is given, so no file can finish in between.
    {
        makeTree();
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        // (Paused on its row: the second file of the list. Then the third runs and the fourth waits.)
        const bool listed = pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            return j != nullptr && !j->listing && j->files.size() == 4;
        }, 60);
        b.pauseFile(1);
        const bool third = listed && pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            return j == nullptr || (j->files[2].state == Browser::kFileActive && j->files[1].state == Browser::kFilePaused);
        }, 120);
        b.togglePause();
        b.resumeFile(1);
        pumpUntil(b, [&] { return curJob(b) != nullptr && curJob(b)->files[1].state == Browser::kFileWaiting; }, 5);
        const Browser::DownloadJob* jp = curJob(b);
        const bool set = third && jp != nullptr && jp->files[2].state == Browser::kFileActive && jp->files[1].state == Browser::kFileWaiting &&
                         jp->files[3].state == Browser::kFileWaiting && dlmodel::fileStateText(jp->files[1], 0) == "Next" && b.downloadHeld();
        b.pauseOrResumeDownload();
        int secondAt = -1, fourthAt = -1, step = 0;
        pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            if (j == nullptr) return true;
            ++step;
            if (secondAt < 0 && j->files[1].state != Browser::kFileWaiting) secondAt = step;
            if (fourthAt < 0 && j->files[3].state != Browser::kFileWaiting) fourthAt = step;
            return secondAt >= 0 && fourthAt >= 0;
        }, 120);
        check(set && secondAt > 0 && (fourthAt < 0 || secondAt < fourthAt),
              tag + "a file resumed on its row is fetched right after the running one",
              "second at " + std::to_string(secondAt) + ", fourth at " + std::to_string(fourthAt));
        const bool ended = waitRunEnd(b, 180);
        const Browser::DownloadJob* jf = jobOf(b, uri);
        std::vector<std::string> diffs;
        if (ended && jf != nullptr && jf->state == 1) diffTrees(src, dst, "", diffs);
        check(ended && jf != nullptr && jf->state == 1 && diffs.empty() && filesUnder(dst, true).empty(),
              tag + "the folder completes whole in the new order", ended ? join(diffs) : "timeout");
    }
    // 1c. Paused as a whole while the folder is still being read, and resumed with the same button.
    {
        makeTree();
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        b.pauseOrResumeDownload();
        const bool early = b.downloadPaused() && filesUnder(dst, false).empty() && filesUnder(dst, true).empty();
        const bool listed = pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            return j != nullptr && !j->listing && j->files.size() == 4;
        }, 60);
        pumpUntil(b, [] { return false; }, 0.5);  // (time in which a file would start)
        countStates(b);
        const bool held = listed && b.downloadHeld() && waiting == 4 && filesUnder(dst, true).empty();
        check(early && held, tag + "a folder paused while it is being read is read on, and no file starts");
        b.pauseOrResumeDownload();
        const bool goesOn = !b.downloadHeld() && !b.downloadPaused();
        const bool ended = waitRunEnd(b, 180);
        const Browser::DownloadJob* jf = jobOf(b, uri);
        std::vector<std::string> diffs;
        if (ended && jf != nullptr && jf->state == 1) diffTrees(src, dst, "", diffs);
        check(goesOn && ended && jf != nullptr && jf->state == 1 && diffs.empty(),
              tag + "resumed with the same button, it downloads whole", ended ? join(diffs) : "timeout");
    }
    // 1d. The player closes: the stop itself does not wait, the finished files stay, the unfinished
    //     one goes, and the wait afterwards is over at once.
    {
        makeTree();
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        const bool one = pumpUntil(b, [&] { return curJob(b) == nullptr || !filesUnder(dst, false).empty(); }, 60);
        const std::string flying = catchInFlight(b, 30);
        const auto ms = [](std::chrono::steady_clock::time_point t0) {
            return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        };
        const auto t0 = std::chrono::steady_clock::now();
        b.beginShutdownDownloads();
        const int told = ms(t0);
        // (No poll() meanwhile: the closing player does not either.)
        // (What the frames ask for meanwhile never waits for the files being removed.)
        int slowest = 0;
        for (int k = 0; k < 5000 && b.downloadActive(); ++k) {
            const auto t = std::chrono::steady_clock::now();
            b.downloadHeld();
            slowest = std::max(slowest, ms(t));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const bool over = !b.downloadActive();
        const auto t1 = std::chrono::steady_clock::now();
        b.shutdownDownloads();
        const int joined = ms(t1);
        check(one && !flying.empty() && over && told < 100 && joined < 100 && slowest < 100 && !filesUnder(dst, false).empty() && filesUnder(dst, true).empty(),
              tag + "closing: told to stop without waiting, finished files stay, the unfinished one goes",
              "told in " + std::to_string(told) + " ms, over after " + std::to_string(ms(t0)) + " ms");
    }

    // 2. The running file paused on its row: its .part stays, the next file starts, and a resume
    //    goes on where the part ends when the source has not changed (size and mtime re-read).
    {
        makeTree();
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        const std::string flying = commandInFlight(b, false, Browser::kFilePaused);
        const int xi = fileIdx(curJob(b), flying);
        const bool pausedOk = !flying.empty() && xi >= 0;
        long long partSize = 0;
        if (pausedOk) {
            std::error_code pe;
            const auto sz = fs::file_size(dst / (flying + ".part"), pe);
            if (!pe) partSize = static_cast<long long>(sz);
        }
        check(pausedOk && partSize >= kCatch, tag + "the running file paused on its row: its unfinished part stays",
              std::to_string(partSize >> 20) + " MB kept");
        const bool nextStarts = pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            if (j == nullptr) return false;
            for (const Browser::DownloadFile& f : j->files) {
                if (f.rel != flying && (f.state == Browser::kFileActive || f.state == Browser::kFileDone)) return true;
            }
            return false;
        }, 60);
        check(nextStarts, tag + "the running file paused: the next one starts");
        const bool othersDone = pumpUntil(b, [&] {
            countStates(b);
            return done == 3 && active == 0 && waiting == 0 && paused == 1;
        }, 180);
        // The source is rewritten: the same size, other bytes, the mtime the listing recorded. A
        // resume that re-checks size and mtime goes on at the part's end; one that does not starts
        // over (the result would be the new file from byte 0, not the old prefix plus the new tail).
        const Browser::DownloadJob* jb = curJob(b);
        const long long listedMtime = jb != nullptr && xi >= 0 ? jb->files[static_cast<size_t>(xi)].mtime : 0;
        const std::string v1 = flying.empty() ? std::string() : readFile(src / flying);
        std::string v2 = v1;
        for (char& ch : v2) ch = static_cast<char>(static_cast<unsigned char>(ch) ^ 0x5A);
        bool wrote = false;
        if (othersDone && listedMtime != 0 && v1.size() == kBig) {
            {
                std::ofstream f(src / flying, std::ios::binary | std::ios::trunc);
                f.write(v2.data(), static_cast<std::streamsize>(v2.size()));
                wrote = f.good();
            }
            struct timespec times[2] = {};
            times[0].tv_nsec = UTIME_OMIT;
            times[1].tv_sec = listedMtime;
            times[1].tv_nsec = 0;
            wrote = wrote && ::utimensat(AT_FDCWD, (src / flying).c_str(), times, 0) == 0;
        }
        b.resumeFile(xi);
        const bool ended = waitRunEnd(b, 180);
        const Browser::DownloadJob* jf = jobOf(b, uri);
        const std::string got = flying.empty() ? std::string() : readFile(dst / flying);
        const size_t ps = static_cast<size_t>(partSize);
        const bool prefixOld = got.size() == v1.size() && ps > 0 && got.compare(0, ps, v1, 0, ps) == 0;
        const bool tailNew = got.size() == v2.size() && ps > 0 && got.compare(ps, std::string::npos, v2, ps, std::string::npos) == 0;
        {
            struct stat st {};
            ::stat((src / flying).c_str(), &st);
            info(tag + "resume proof", "file " + flying + ", part " + std::to_string(partSize) + ", listed mtime " +
                 std::to_string(listedMtime) + ", stat mtime " + std::to_string(static_cast<long long>(st.st_mtime)) +
                 ", got==v2 " + (got == v2 ? "yes" : "no") + ", prefixOld " + (prefixOld ? "yes" : "no") +
                 ", tailNew " + (tailNew ? "yes" : "no") + ", got " + std::to_string(got.size()) + " of " + std::to_string(v2.size()));
        }
        check(wrote && ended && jf != nullptr && jf->state == 1 && prefixOld && tailNew && got != v2,
              tag + "a resumed file goes on where its part ends when the source is unchanged",
              !wrote ? "could not rewrite the source" : (ended ? "" : "timeout"));
    }

    // 3. A resume whose source has changed (size or mtime) starts from the beginning: the old part
    //    is not trusted.
    {
        makeTree();
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        const std::string flying = commandInFlight(b, false, Browser::kFilePaused);
        const int xi = fileIdx(curJob(b), flying);
        const bool pausedOk = !flying.empty() && xi >= 0;
        const bool othersDone = pumpUntil(b, [&] {
            countStates(b);
            return done == 3 && active == 0 && waiting == 0 && paused == 1;
        }, 180);
        const Browser::DownloadJob* jb = curJob(b);
        const long long listedMtime = jb != nullptr && xi >= 0 ? jb->files[static_cast<size_t>(xi)].mtime : 0;
        std::string v2 = flying.empty() ? std::string() : readFile(src / flying);
        for (char& ch : v2) ch = static_cast<char>(static_cast<unsigned char>(ch) ^ 0xA5);
        bool wrote = false;
        if (pausedOk && othersDone && listedMtime != 0 && !v2.empty()) {
            {
                std::ofstream f(src / flying, std::ios::binary | std::ios::trunc);
                f.write(v2.data(), static_cast<std::streamsize>(v2.size()));
                wrote = f.good();
            }
            struct timespec times[2] = {};
            times[0].tv_nsec = UTIME_OMIT;
            times[1].tv_sec = listedMtime + 10;  // (a different mtime: the source has changed)
            times[1].tv_nsec = 0;
            wrote = wrote && ::utimensat(AT_FDCWD, (src / flying).c_str(), times, 0) == 0;
        }
        b.resumeFile(xi);
        const bool ended = waitRunEnd(b, 180);
        check(wrote && ended && sameFile(dst / flying, src / flying),
              tag + "a resumed file whose source has changed starts from the beginning",
              !wrote ? "could not rewrite the source" : (ended ? "" : "timeout"));
    }

    // 4. A file stopped on its row loses only its unfinished part and is passed over; Resume brings
    //    it back; the folder ends done with the stopped files passed over ("3 of 4 files"), and a
    //    retry fetches only what is missing.
    {
        makeTree();
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        // A waiting file stopped on its row, then resumed: Resume brings it back. (Waiting files are
        // there as soon as the listing is in, so this part has no race with a transfer.)
        int yi = -1;
        std::string yrel;
        const bool listed = pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            if (j == nullptr || j->listing || j->files.size() != 4) return false;
            for (int i = 0; i < static_cast<int>(j->files.size()); ++i) {
                if (j->files[static_cast<size_t>(i)].state == Browser::kFileWaiting) {
                    yi = i;
                    yrel = j->files[static_cast<size_t>(i)].rel;
                    return true;
                }
            }
            return false;
        }, 30);
        b.stopFile(yi);
        const bool yStopped = listed && yi >= 0 && waitFile(b, yrel, Browser::kFileStopped, 0, 10) == yi;
        b.resumeFile(yi);
        // (Waiting is a moment, not a state to wait for: the thread takes the file up at once. Done or
        // active again is what "brought back" means.)
        const bool yBack = !yStopped || pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            const int i = fileIdx(j, yrel);
            if (i < 0) return false;
            const int st = j->files[static_cast<size_t>(i)].state;
            return st == Browser::kFileActive || st == Browser::kFileDone;
        }, 30);
        check(yStopped && yBack, tag + "a waiting file stopped on its row, and Resume brings it back");
        // The running file stopped on its row: only its unfinished part goes, and it is passed over.
        const std::string flying = commandInFlight(b, true, Browser::kFileStopped);
        const bool stoppedOk = !flying.empty();
        std::error_code pe;
        const bool partGone = flying.empty() || !fs::exists(dst / (flying + ".part"), pe);
        check(stoppedOk && partGone, tag + "a file stopped on its row: only its unfinished part goes");
        // The status line totals like the row: with a file stopped, the files that were not stopped
        // (3 x 64 MB), not the whole folder (4 x 64 MB) — the same percentage the row shows.
        bool lineTotal = false;
        if (stoppedOk) {
            lineTotal = pumpUntil(b, [&] {
                const Browser::DownloadJob* j = curJob(b);
                if (j == nullptr) return false;  // (the run ended before the line was read)
                const dlmodel::FolderCount fc = dlmodel::countFolder(*j);
                if (fc.stopped == 0) return false;
                return b.status().find("/192 MB") != std::string::npos;
            }, 10);
        }
        check(lineTotal, tag + "the status line totals the files that were not stopped, like the row");
        const bool ended = waitRunEnd(b, 180);
        const Browser::DownloadJob* jf = jobOf(b, uri);
        bool counts = ended && jf != nullptr && jf->state == 1 && jf->filesStopped == 1 && jf->filesDone == 3;
        if (counts) {
            const dlmodel::FolderCount fc = dlmodel::countFolder(*jf);
            counts = dlmodel::folderDetail(*jf, fc, false) == "3 of 4 files";
        }
        check(yStopped && counts && filesUnder(dst, false).size() == 3 && filesUnder(dst, true).empty(),
              tag + "stopped files are passed over: the folder is done, \"3 of 4 files\"",
              jf != nullptr ? std::to_string(jf->filesDone) + " done, " + std::to_string(jf->filesStopped) + " stopped" : "no job");
        // A retry fetches only what is missing: the finished files are not written again.
        std::map<std::string, ino_t> inodes;
        for (const fs::path& p : filesUnder(dst, false)) {
            struct stat st {};
            if (::stat(p.c_str(), &st) == 0) inodes[fs::relative(p, dst).string()] = st.st_ino;
        }
        int ji = -1;
        for (int i = 0; i < static_cast<int>(b.downloadJobs().size()); ++i) {
            if (b.downloadJobs()[static_cast<size_t>(i)].uri == uri) ji = i;
        }
        const bool retryOk = ji >= 0 && b.retryJob(ji);
        const bool reended = retryOk && waitRunEnd(b, 180);
        const Browser::DownloadJob* jr = jobOf(b, uri);
        bool same = reended && jr != nullptr && jr->state == 1;
        for (const auto& kv : inodes) {
            struct stat st {};
            same = same && ::stat((dst / kv.first).c_str(), &st) == 0 && st.st_ino == kv.second;
        }
        std::vector<std::string> diffs;
        if (same) diffTrees(src, dst, "", diffs);
        check(same && diffs.empty() && jr != nullptr && jr->filesStopped == 0,
              tag + "a retry fetches only what is missing", reended ? join(diffs) : "timeout");
    }

    // 5. Stop asks what happens to the finished files: Keep leaves them; Delete removes exactly
    //    what this run wrote, never a file that was there before, and the empty folders it made.
    for (int mode = 1; mode <= 2; ++mode) {
        makeTree();
        fs::create_directories(dst, ec);
        { std::ofstream f(dst / "keep me.txt"); f << "was here before\n"; }
        fs::copy_file(src / "a.bin", dst / "a.bin", ec);  // (whole already: not fetched again)
        struct stat stKeep {}, stA {};
        ::stat((dst / "keep me.txt").c_str(), &stKeep);
        ::stat((dst / "a.bin").c_str(), &stA);
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        const std::string flying = catchInFlight(b, 60);
        b.pauseFile(fileIdx(curJob(b), flying));  // (held mid-file while the others finish)
        // (Waited on the run's own state, not the filesystem: a file counts when the run has
        // recorded it, which is what a stop then decides about.)
        const bool newDone = pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            if (j == nullptr) return false;
            for (const Browser::DownloadFile& f : j->files) {
                if (f.state == Browser::kFileDone && !f.existed) return true;
            }
            return false;
        }, 180);
        const std::vector<fs::path> before = filesUnder(dst, false);
        b.stopDownload(mode);
        const bool ended = waitRunEnd(b, 60);
        const Browser::DownloadJob* jf = jobOf(b, uri);
        struct stat stKeep2 {}, stA2 {};
        ::stat((dst / "keep me.txt").c_str(), &stKeep2);
        ::stat((dst / "a.bin").c_str(), &stA2);
        bool kept = stKeep2.st_ino == stKeep.st_ino && stA2.st_ino == stA.st_ino && readFile(dst / "keep me.txt") == "was here before\n";
        const std::vector<fs::path> after = filesUnder(dst, false);
        std::vector<std::string> names;
        for (const fs::path& p : after) names.push_back(fs::relative(p, dst).string());
        if (mode == 1) {
            for (const fs::path& p : before) kept = kept && fs::exists(p, ec);
        } else {
            kept = kept && after.size() == 2 && !fs::exists(dst / "sub", ec);  // (its made folder, now empty)
            for (const fs::path& p : after) {
                const std::string n = p.filename().string();
                kept = kept && (n == "keep me.txt" || n == "a.bin");
            }
        }
        check(newDone && ended && jf != nullptr && jf->state == 3 && kept && filesUnder(dst, true).empty(),
              tag + (mode == 1 ? "Stop, Keep Files: the finished files stay, the half-loaded one goes"
                               : "Stop, Delete Files: only what this run wrote goes, never a file that was there"),
              ended ? std::to_string(before.size()) + " whole before, " + std::to_string(after.size()) + " after (" + join(names) + ")"
                    : "timeout");
    }

    // 6. A large folder: the whole list lands and the download completes. (Over SFTP a file is
    //    copied in the player's own process, so 1000 files; over SMB each file is an smbclient
    //    child, so fewer.)
    {
        const int many = t.proto == "sftp" ? 1000 : 100;
        const fs::path manySrc = srcRoot / "nt-many";
        const fs::path manyOut = fs::path(C.dir) / "downloads" / (t.id + "-many");
        const fs::path manyDst = manyOut / "nt-many";
        const std::string manyUri = base + "/nt-many";
        fs::remove_all(manySrc, ec);
        fs::remove_all(manyOut, ec);
        fs::create_directories(manySrc, ec);
        for (int i = 0; i < many; ++i) {
            std::ofstream f(manySrc / ("f" + std::to_string(i) + ".bin"), std::ios::binary);
            f << "file " << i << '\n';
        }
        Browser b;
        b.setDownloadDir(manyOut.string());
        const auto t0 = Clock::now();
        b.startDownload(manyUri, "nt-many", true);
        const bool listed = pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            return j != nullptr && !j->listing && static_cast<int>(j->files.size()) == many;
        }, 240);
        const double listSec = since(t0);
        const bool ended = waitRunEnd(b, t.proto == "sftp" ? 900 : 900);
        const double allSec = since(t0);
        const Browser::DownloadJob* jf = jobOf(b, manyUri);
        int whole = 0;
        std::error_code cec;
        for (fs::recursive_directory_iterator it(manyDst, cec), end; !cec && it != end; it.increment(cec)) {
            std::error_code te;
            if (it->is_regular_file(te) && it->path().extension() != ".part") ++whole;
        }
        info(tag + "large folder state", "ended " + std::to_string(ended) + ", dst exists " +
             std::to_string(fs::exists(manyDst, cec)) + ", whole " + std::to_string(whole) + ", state " +
             std::to_string(jf ? jf->state : -1) + ", localPath " + (jf ? jf->localPath : std::string("?")) +
             ", status " + b.status() + ", count err " + cec.message());
        check(listed && ended && jf != nullptr && jf->state == 1 && whole == many,
              tag + "a large folder (" + std::to_string(many) + " files) lists whole and downloads complete",
              std::to_string(whole) + " files, listed in " + std::to_string(listSec) + " s");
        info(tag + "large folder timing", std::to_string(many) + " files: listed in " + std::to_string(listSec) +
             " s, all downloaded in " + std::to_string(allSec) + " s");
        fs::remove_all(manySrc, ec);
        fs::remove_all(manyOut, ec);
    }

    // 7. A .part an earlier run left (a power-off, a crash, a pulled card, another server's folder
    //    of the same name) is not resumed: it may hold another file's bytes. The file is fetched
    //    from the beginning.
    {
        makeTree();
        fs::create_directories(dst, ec);
        {
            std::ofstream f(dst / "a.bin.part", std::ios::binary);
            const std::vector<char> junk(1u << 20, '\x7E');  // (not a.bin's own beginning)
            f.write(junk.data(), static_cast<std::streamsize>(junk.size()));
        }
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        const bool ended = waitRunEnd(b, 240);
        const Browser::DownloadJob* jf = jobOf(b, uri);
        check(ended && jf != nullptr && jf->state == 1 && sameFile(dst / "a.bin", src / "a.bin") &&
                  filesUnder(dst, true).empty(),
              tag + "a .part an earlier run left is not resumed: the file is fetched whole",
              ended ? "" : "timeout");
    }

    // 8. A file paused on its row and resumed (waiting again, its .part still on disk) loses that
    //    part when the file is stopped on its row, and when the folder is stopped. (The whole
    //    folder stays paused while the file waits, so the thread cannot pick it up again: the
    //    row's state at the stop is exactly "waiting".)
    for (int how = 0; how < 2; ++how) {  // 0: stop the file on its row, 1: stop the folder (Keep)
        makeTree();
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        const std::string flying = commandInFlight(b, false, Browser::kFilePaused);
        const int xi = fileIdx(curJob(b), flying);
        std::string why;
        bool ok = !flying.empty() && xi >= 0;
        if (!ok) why = "no file caught in flight";
        long long partSize = 0;
        if (ok) {
            std::error_code pe;
            const auto sz = fs::file_size(dst / (flying + ".part"), pe);
            if (!pe) partSize = static_cast<long long>(sz);
            ok = partSize > 0;
            if (!ok) why = "no part on disk";
        }
        int stateBeforeStop = -1;
        if (ok) {
            b.togglePause();   // (the whole folder paused: no waiting file is picked up)
            b.resumeFile(xi);  // (waiting again: its part is still on disk)
            ok = pumpUntil(b, [&] {
                const Browser::DownloadJob* j = curJob(b);
                const int i = fileIdx(j, flying);
                return i >= 0 && j->files[static_cast<size_t>(i)].state == Browser::kFileWaiting;
            }, 5);
            if (!ok) why = "the row never showed waiting";
            const Browser::DownloadJob* j = curJob(b);
            const int i = fileIdx(j, flying);
            stateBeforeStop = i >= 0 ? j->files[static_cast<size_t>(i)].state : -1;
        }
        std::error_code pe;
        const bool partThere = ok && fs::exists(dst / (flying + ".part"), pe);
        if (how == 0) {
            b.stopFile(xi);  // (waiting: the row changes here, in the caller's own thread)
            // (The list's copy of the rows is republished by poll(): wait for it to show the stop.)
            ok = ok && pumpUntil(b, [&] {
                const Browser::DownloadJob* j = curJob(b);
                const int i = fileIdx(j, flying);
                return i >= 0 && j->files[static_cast<size_t>(i)].state == Browser::kFileStopped;
            }, 5);
            if (!ok && why.empty()) why = "row " + std::to_string(stateBeforeStop) + " did not show stopped after stopFile";
        } else {
            b.stopDownload(1);  // (Keep Files)
            const Browser::DownloadJob* jf = jobOf(b, uri);
            ok = ok && waitRunEnd(b, 60) && jf != nullptr && jf->state == 3;
            if (!ok && why.empty()) why = "the run did not end stopped";
        }
        const bool partGone = !fs::exists(dst / (flying + ".part"), pe);
        const bool noParts = how == 0 || filesUnder(dst, true).empty();
        check(ok && partThere && partGone && noParts,
              tag + (how == 0 ? "a resumed file stopped on its row loses the part it left"
                              : "a resumed file's part goes when the folder is stopped"),
              why.empty() ? (partThere ? (partGone ? "" : "the part is still on disk") : "no part on disk") : why);
    }

    // 9. Empty folders on the server are downloaded too, and a Delete removes every folder the run
    //    made, at any depth (not just the deepest one of a create_directories).
    {
        // A tree with an empty folder, a nested empty one, and a file three levels down.
        fs::remove_all(src, ec);
        fs::remove_all(out, ec);
        fs::create_directories(src / "empty", ec);
        fs::create_directories(src / "one/two/empty2", ec);
        fs::create_directories(src / "one/two/three", ec);
        { std::ofstream f(src / "one/two/three/deep.bin", std::ios::binary); f << "deep\n"; }
        { std::ofstream f(src / "top.bin", std::ios::binary); f << "top\n"; }
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        const bool ended = waitRunEnd(b, 120);
        const Browser::DownloadJob* jf = jobOf(b, uri);
        const bool dirsThere = fs::is_directory(dst / "empty", ec) && fs::is_directory(dst / "one/two/empty2", ec) &&
                               fs::is_directory(dst / "one/two/three", ec);
        check(ended && jf != nullptr && jf->state == 1 && dirsThere && sameFile(dst / "top.bin", src / "top.bin") &&
                  sameFile(dst / "one/two/three/deep.bin", src / "one/two/three/deep.bin"),
              tag + "empty folders on the server are downloaded too", ended ? "" : "timeout");
    }
    {
        // The same idea with big files, stopped with Delete while a file is in flight: every folder
        // the run made goes, at any depth, and nothing of the run is left.
        fs::remove_all(src, ec);
        fs::remove_all(out, ec);
        fs::create_directories(src / "one/two/three", ec);
        {
            const std::vector<char> block(1u << 20, '\x33');
            for (const char* rel : {"one/two/three/deep.bin", "top.bin"}) {
                std::ofstream f(src / rel, std::ios::binary);
                for (size_t k = 0; k < kBig / block.size(); ++k) f.write(block.data(), static_cast<std::streamsize>(block.size()));
            }
        }
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        const bool flying = pumpUntil(b, [&] {
            const Browser::DownloadJob* j = curJob(b);
            if (j == nullptr) return false;
            for (const Browser::DownloadFile& f : j->files) {
                if (f.state != Browser::kFileActive) continue;
                std::error_code pe;
                const auto sz = fs::file_size(dst / (f.rel + ".part"), pe);
                if (!pe && static_cast<long long>(sz) >= kCatch) return true;
            }
            return false;
        }, 60);
        b.stopDownload(2);  // (Delete Files)
        const bool ended = waitRunEnd(b, 60);
        int left = 0;
        std::error_code le;
        for (fs::recursive_directory_iterator it(out, le), end; !le && it != end; it.increment(le)) ++left;
        check(flying && ended && left == 0 && !fs::exists(dst, ec),
              tag + "Stop, Delete Files: every folder the run made goes, at any depth",
              std::to_string(left) + " entries left under the download folder");
    }

    // 10. (SFTP: the copy runs in the player's own process.) With the whole folder paused, Stop on
    //     the running file still lands. (Over SMB the child is signalled, so it works there anyway.)
    if (t.proto == "sftp") {
        makeTree();
        Browser b;
        b.setDownloadDir(out.string());
        b.startDownload(uri, "nt-files", true);
        bool landed = false, partGone = false;
        for (int attempt = 0; attempt < 6 && !landed; ++attempt) {
            const std::string flying = catchInFlight(b, 30);
            if (flying.empty()) break;
            const int xi = fileIdx(curJob(b), flying);
            if (xi < 0) continue;
            b.togglePause();  // (the whole folder paused: the copy waits)
            nap(300);         // (let the copy settle into its wait)
            b.stopFile(xi);   // (the running file: a command, not a state change)
            const bool stopped = pumpUntil(b, [&] {
                const Browser::DownloadJob* j = curJob(b);
                const int i = fileIdx(j, flying);
                if (i < 0) return false;
                const int st = j->files[static_cast<size_t>(i)].state;
                return st == Browser::kFileStopped || st == Browser::kFileDone;  // (Done: the stop lost the race)
            }, 10);
            const Browser::DownloadJob* j = curJob(b);
            const int i = fileIdx(j, flying);
            if (stopped && i >= 0 && j->files[static_cast<size_t>(i)].state == Browser::kFileStopped) {
                std::error_code pe;
                landed = true;
                partGone = !fs::exists(dst / (flying + ".part"), pe);
            }
            b.togglePause();  // (unpause again: the next attempt, or a clean shutdown)
        }
        check(landed && partGone, tag + "with the whole folder paused, Stop on the running file still lands",
              landed ? "" : "no stop landed");
    }
    fs::remove_all(out, ec);
    fs::remove_all(src, ec);
}

void downloadTests(const Target& t) {
    const std::string tag = "download/" + t.id + ": ";
    const fs::path out = fs::path(C.dir) / "downloads" / t.id;
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    Browser b;
    b.setDownloadDir(out.string());
    navigate(b, t.root);
    std::string long210;
    for (const Node& n : readLocal(t.dir)) {
        if (n.name.rfind("very long name", 0) == 0) long210 = n.name;
    }
    std::vector<std::string> names = {"plain.mp4", "pad-30k.bin", long210};
    for (const std::string& n : oddNamesFor(t)) names.push_back(n);
    for (const std::string& name : names) {
        std::string why;
        const bool ok = download(b, t.base + "/" + name, name, false, why);
        check(ok && sameFile(out / name, t.dir / name) && !fs::exists(out / (name + ".part")), tag + "file " + (name.size() > 40 ? "(210-character name)" : name) + " arrives intact",
              ok ? "" : why);
    }
    // A folder: everything in it, nested, hidden files too, byte for byte.
    {
        std::string why;
        const bool ok = download(b, t.base + "/Download Me", "Download Me", true, why);
        std::vector<std::string> diffs;
        if (ok) diffTrees(t.dir / "Download Me", out / "Download Me", "", diffs);
        check(ok && diffs.empty(), tag + "folder (nested, hidden file, non-ASCII names) arrives intact", ok ? join(diffs) : why);
        check(ok && fs::exists(out / "Download Me/.dotfile"), tag + "the hidden file inside the folder is downloaded too");
    }
    // The size shown on the "download this folder?" confirmation. Only SMB folders are measured today.
    {
        long long want = 0;
        std::function<void(const fs::path&)> sum = [&](const fs::path& d) {
            for (const Node& n : readLocal(d)) {
                if (n.dir) sum(d / n.name);
                else want += n.size;
            }
        };
        sum(t.dir / "Download Me");
        Browser m;
        m.measureFolder(t.base + "/Download Me");
        pumpUntil(m, [&] { return !m.measuring(); }, 30);
        if (t.proto == "smb") {
            check(m.measuredSize() == want, tag + "the folder size shown before downloading is right", std::to_string(m.measuredSize()) + " of " + std::to_string(want));
        } else {
            info(tag + "folder size before downloading", "not measured for SFTP / WebDAV (measureFolder is SMB only): " + std::to_string(m.measuredSize()) + " reported, " + std::to_string(want) + " in the folder");
        }
    }
    // A file that is not there fails cleanly (no partial file left behind).
    {
        std::string why;
        const bool ok = download(b, t.base + "/no such file.bin", "no such file.bin", false, why);
        check(!ok && !fs::exists(out / "no such file.bin") && !fs::exists(out / "no such file.bin.part"),
              tag + "a file that is not there: the download fails and leaves nothing", why);
    }
    // The same file again: already complete, so it is kept (not written twice).
    {
        std::string why;
        const bool ok = download(b, t.base + "/plain.mp4", "plain.mp4", false, why);
        check(ok && sameFile(out / "plain.mp4", t.dir / "plain.mp4"), tag + "downloading a file that is already there still ends well", why);
    }
}

// A server that lists a name with ';' and a line break, then "!touch <marker> #": smbclient reads its
// commands line by line and would run the "!" line as a local shell command. The player must not
// pass such a name on (make_tree.sh creates the files, the "hostile" share lists them as they are).
void hostileNameTests() {
    const std::string tag = "download/hostile: ";
    const std::string base = "smb://" + C.smbHost + "/hostile";
    const fs::path marker = fs::current_path() / "nt-pwned-marker";  // (the name's "!touch nt-pwned-marker #")
    const fs::path out = fs::path(C.dir) / "downloads" / "hostile";
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    fs::remove(marker, ec);
    Browser b;
    b.setDownloadDir(out.string());
    navigate(b, base);
    std::string evil;
    bool fine = false;
    for (const Browser::Entry& e : rows(b)) {
        if (e.label.find('\n') != std::string::npos) evil = e.label;
        if (e.label == "fine.txt") fine = true;
    }
    check(fine, tag + "the share lists (fine.txt)", b.status());
    if (evil.empty()) {
        skip(tag + "a name with a line break is not downloaded and runs nothing", "this Samba shows no raw name with a line break");
        return;
    }
    std::string why;
    const bool ok = download(b, base + "/" + evil, evil, false, why);
    check(!ok && !fs::exists(marker), tag + "a file named \"x;<line break>!command #\": not downloaded, no command runs", why);
    const bool okDir = download(b, base + "/Folder", "Folder", true, why);
    (void)okDir;
    check(!fs::exists(marker), tag + "a folder holding such a file: no command runs");
    bool leftover = false;
    for (const auto& de : fs::recursive_directory_iterator(out, ec)) {
        if (de.path().filename().string().find('\n') != std::string::npos) leftover = true;
    }
    check(!leftover, tag + "nothing with that name is left in the download folder");
    std::string why2;
    const bool ok2 = download(b, base + "/fine.txt", "fine.txt", false, why2);
    check(ok2 && fs::exists(out / "fine.txt"), tag + "a normal file in the same share still downloads", why2);

    // A '"' in the name: smbclient cannot escape it, so 'x" "nt-quote-marker' would save the share's file
    // "x" as ./nt-quote-marker (in the directory smbclient runs in). Refused, with a status that says why.
    const fs::path quoteMarker = fs::current_path() / "nt-quote-marker";
    fs::remove(quoteMarker, ec);
    const std::string quoted = "x\" \"nt-quote-marker";
    bool listed = false;
    for (const Browser::Entry& e : rows(b)) listed = listed || e.label == quoted;
    if (!listed) {
        skip(tag + "a name with a double quote is refused", "this Samba does not list the name with '\"' as it is");
    } else {
        std::string whyQ;
        const bool okQ = download(b, base + "/" + quoted, quoted, false, whyQ);
        check(!okQ && !fs::exists(quoteMarker), tag + "a file named 'x\" \"nt-quote-marker': not downloaded, nothing written outside the download folder",
              whyQ + (fs::exists(quoteMarker) ? " (nt-quote-marker was written)" : ""));
        check(whyQ.find("cannot pass on safely") != std::string::npos, tag + "the status says the name cannot be downloaded", whyQ);
        bool any = false;
        for (const auto& de : fs::directory_iterator(out, ec)) any = any || de.path().filename().string().find('"') != std::string::npos;
        check(!any, tag + "nothing with a '\"' in its name is left in the download folder");
        fs::remove(quoteMarker, ec);
    }
    // A ';' name goes to smbclient on stdin: one with a '!' in it is refused, and one whose command line is
    // 1024 bytes or more (smbclient reads stdin in pieces and would split it into two commands).
    {
        std::string whyB;
        const bool okB = download(b, base + "/semi;bang!.txt", "semi;bang!.txt", false, whyB);
        check(!okB && whyB.find("cannot pass on safely") != std::string::npos, tag + "a name with ';' and '!' is refused", whyB);
        const std::string longPath = "/" + std::string(200, 'L') + "/" + std::string(200, 'M') + "/" + std::string(200, 'N') + "/" +
                                     std::string(200, 'O') + "/" + std::string(200, 'P') + "/long;name.txt";
        std::string whyL;
        const bool okL = download(b, base + longPath, "long;name.txt", false, whyL);
        check(!okL && whyL.find("cannot pass on safely") != std::string::npos,
              tag + "a ';' name whose smbclient command is over 1024 bytes is refused", whyL);
    }
}

// ---------------------------------------------------------------------------------------------
// 5b. Reading files the way playback does, failures, and everything at once
// ---------------------------------------------------------------------------------------------
// openRemoteMedia is what MediaEngine reads through (its own connection per file): the bytes must be
// the file's, in a straight read and after jumps (a seek in a video is a jump).
void rangeReadTests(const Target& t) {
    const std::string tag = "read/" + t.id + ": ";
    const fs::path local = t.dir / "Download Me/random.bin";
    const std::string want = readFile(local);
    std::string err;
    auto f = openRemoteMedia(t.base + "/Download Me/random.bin", err);
    if (!check(f != nullptr, tag + "open a 70000-byte file for reading", err)) return;
    check(f->size() == static_cast<int64_t>(want.size()), tag + "its size is known up front", std::to_string(f->size()));
    std::string got;
    std::vector<uint8_t> buf(5000);
    for (;;) {
        const int n = f->read(buf.data(), static_cast<int>(buf.size()));
        if (n <= 0) break;
        got.append(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
    }
    check(got == want, tag + "a straight read gives the file's bytes", std::to_string(got.size()) + " bytes");
    // Jumps: random places, short and long reads, near the end, back to the start.
    std::uint32_t seed = 12345;
    auto rnd = [&seed](std::uint32_t mod) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % mod; };
    int bad = 0, done = 0;
    std::vector<int64_t> spots = {0, 1, static_cast<int64_t>(want.size()) - 10, 65535, 65536, 32768};
    for (int i = 0; i < 40; ++i) spots.push_back(rnd(static_cast<std::uint32_t>(want.size() - 1)));
    for (const int64_t pos : spots) {
        const int len = static_cast<int>(1 + rnd(9000));
        if (!f->seek(pos)) { ++bad; continue; }
        std::string chunk;
        while (static_cast<int>(chunk.size()) < len) {
            std::vector<uint8_t> tmp(static_cast<std::size_t>(len) - chunk.size());
            const int n = f->read(tmp.data(), static_cast<int>(tmp.size()));
            if (n <= 0) break;
            chunk.append(reinterpret_cast<const char*>(tmp.data()), static_cast<std::size_t>(n));
        }
        const std::string expect = want.substr(static_cast<std::size_t>(pos), std::min<std::size_t>(len, want.size() - static_cast<std::size_t>(pos)));
        if (chunk != expect) ++bad;
        ++done;
    }
    check(bad == 0, tag + "46 jumps (start, end, 64 KiB edges, random) read the right bytes", std::to_string(bad) + " wrong of " + std::to_string(done));
    std::string e2;
    auto none = openRemoteMedia(t.base + "/Download Me/not here.bin", e2);
    check(none == nullptr && !e2.empty(), tag + "a file that is not there fails with a reason", e2);
}

// Nothing answering, or nothing there: a clear message, a prompt end, and never a sign-in question.
void failureTests() {
    struct Case {
        std::string name, uri;
    };
    const std::vector<Case> cases = {
        {"SMB server that does not answer", "smb://127.0.0.9/share"},
        {"SFTP port with nothing on it", "sftp://" + C.sshHost + ":2299/tmp"},
        {"WebDAV port with nothing on it", "dav://" + C.davHost + ":8099/"},
        {"SMB folder that is not there", target("smb-secure").base + "/no such folder"},
        {"SFTP folder that is not there", target("sftp").base + "/no such folder"},
        {"WebDAV folder that is not there", target("dav").base + "/no such folder"},
    };
    for (const Case& c : cases) {
        Browser b;
        const auto t0 = Clock::now();
        const bool landed = navigate(b, c.uri, 60);
        Browser::LoginNeed need;
        const bool asked = b.takeLoginNeed(need);
        check(landed && !b.lastScanOk() && !asked && !b.status().empty() && rows(b).empty() && since(t0) < 40,
              "fail: " + c.name + ": a message, no listing, no sign-in question", b.status() + " (" + std::to_string(since(t0)).substr(0, 4) + " s)");
    }
}

// Playing, downloading and browsing at the same moment, as in the player (libsmbclient is shared).
void concurrencyTests(const Target& t) {
    const std::string tag = "concurrent/" + t.id + ": ";
    const fs::path out = fs::path(C.dir) / "downloads" / (t.id + "-concurrent");
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    Browser b;
    b.setDownloadDir(out.string());
    navigate(b, t.root);
    MediaEngine e;
    e.setMuted(true);
    const bool opened = e.open(t.base + "/plain.mp4");
    if (!check(opened, tag + "a video opens while the folder is shown", e.lastError())) return;
    e.setPaused(false);
    b.startDownload(t.base + "/Download Me", "Download Me", true);
    VideoFrame f;
    uint64_t last = 0;
    int frames = 0, scans = 0, scanFails = 0;
    const auto t0 = Clock::now();
    while (since(t0) < 20 && (frames < 25 || scans < 12 || b.downloadActive() || b.hasQueuedDownloads())) {
        if (scans < 40) {
            const char* dirs[] = {"Old Stuff", "deep/a/b", "Movies A (1995)", "Tom & Jerry"};
            if (navigate(b, t.base + "/" + dirs[scans % 4], 20) && b.lastScanOk()) ++scans; else { ++scans; ++scanFails; }
        }
        if (e.latestFrame(f) && f.serial != last) { last = f.serial; ++frames; }
        std::string play;
        b.poll(play);
        nap(3);
    }
    pumpUntil(b, [&] { return !b.downloadActive() && !b.hasQueuedDownloads(); }, 30);
    std::vector<std::string> diffs;
    diffTrees(t.dir / "Download Me", out / "Download Me", "", diffs);
    check(frames >= 25 && scanFails == 0 && diffs.empty(),
          tag + "play + browse + folder download together: all three finish correctly",
          std::to_string(frames) + " frames, " + std::to_string(scans) + " folder reads (" + std::to_string(scanFails) + " failed), download " +
              (diffs.empty() ? "intact" : join(diffs)));
}

// ---------------------------------------------------------------------------------------------
// 6. Delete
// ---------------------------------------------------------------------------------------------
struct DelOut {
    bool started = false, ok = false;
    std::string why, msg;
};
DelOut deleteRow(Browser& b, const std::string& name) {
    DelOut o;
    const auto r = rows(b);
    const Browser::Entry* e = findRow(r, name);
    if (e == nullptr) {
        o.why = "no such row";
        return o;
    }
    const Browser::Entry copy = *e;
    o.started = b.startRemoteDelete(copy, o.why);
    if (!o.started) return o;
    bool priv = false;
    const bool got = pumpUntil(b, [&] { return b.takeRemoteDeleteResult(o.msg, o.ok, priv); }, 60);
    if (!got) o.msg = "timeout";
    // poll() rescans the folder again after a delete: wait for it.
    pumpUntil(b, [&] { return !b.isScanning(); }, 30);
    return o;
}

// The SMB folder delete as App drives it: the link check, the question, then the delete.
struct CheckedDel {
    bool checkStarted = false, checked = false;
    std::string why, question;
    DeleteCheckResult c;
    DelOut d;
};
CheckedDel deleteRowChecked(Browser& b, const std::string& name) {
    CheckedDel o;
    const auto r = rows(b);
    const Browser::Entry* e = findRow(r, name);
    if (e == nullptr) {
        o.why = "no such row";
        return o;
    }
    const Browser::Entry copy = *e;
    o.checkStarted = b.startDeleteCheck(copy, o.why);
    if (!o.checkStarted) return o;
    o.checked = pumpUntil(b, [&] { return b.deleteCheckState() == 2; }, 180);
    if (!o.checked) {
        o.why = "the check did not end";
        b.cancelDeleteCheck();
        return o;
    }
    o.c = b.deleteCheckResult();
    o.question = networkDeleteQuestion(copy.label, true, true, &o.c);
    o.d.started = b.startRemoteDelete(copy, o.d.why);
    if (!o.d.started) return o;
    bool priv = false;
    if (!pumpUntil(b, [&] { return b.takeRemoteDeleteResult(o.d.msg, o.d.ok, priv); }, 120)) o.d.msg = "timeout";
    pumpUntil(b, [&] { return !b.isScanning(); }, 30);
    return o;
}
std::string checkText(const CheckedDel& cd) {
    if (!cd.checkStarted) return "not started: " + cd.why;
    if (!cd.checked) return cd.why;
    return std::string(cd.c.ok ? "ok" : "error '" + cd.c.error + "'") + ", " + std::to_string(cd.c.items) + " items, kept " +
           std::to_string(cd.c.keptLinks) + " links (" + std::to_string(cd.c.keptLinkDirs) + " to folders) + " + std::to_string(cd.c.keptTargets) +
           " targets";
}

void deleteTests(const Target& t) {
    const std::string tag = "delete/" + t.id + ": ";
    Browser b;
    navigate(b, t.root);
    // A row that is not a share item cannot be deleted.
    {
        bool upRow = false;
        for (const Browser::Entry& e : b.entries()) {
            if (e.isBack) upRow = !b.isRemoteDeleteTarget(e);
        }
        check(upRow, tag + "the up row is never a delete target");
    }
    // A file.
    {
        const DelOut d = deleteRow(b, "Delete Me.txt");
        check(d.started && d.ok && !fs::exists(t.dir / "Delete Me.txt"), tag + "a file is deleted", d.started ? d.msg : d.why);
        check(d.msg == "Deleted \"Delete Me.txt\"", tag + "the message says what was deleted", d.msg);
        check(findRow(rows(b), "Delete Me.txt") == nullptr && findRow(rows(b), "Delete Me Too.mp4") != nullptr,
              tag + "the folder is read again: the file is gone from the list, its neighbour is not");
    }
    // Odd names: exactly that item goes, nothing else (an address that was escaped wrongly would hit another file).
    {
        std::vector<std::string> bad;
        std::string long210;
        for (const Node& n : readLocal(t.dir)) {
            if (n.name.rfind("very long name", 0) == 0) long210 = n.name;
        }
        std::vector<std::string> odd = oddNamesFor(t);
        odd.push_back(long210);
        for (const std::string& name : odd) {
            std::set<std::string> beforeNames;
            for (const Node& n : readLocal(t.dir)) beforeNames.insert(n.name);
            const DelOut d = deleteRow(b, name);
            std::set<std::string> afterNames;
            for (const Node& n : readLocal(t.dir)) afterNames.insert(n.name);
            beforeNames.erase(name);
            if (!d.ok || afterNames != beforeNames) bad.push_back(name.substr(0, 30) + ": " + (d.started ? d.msg : d.why));
        }
        check(bad.empty(), tag + "odd names (# % ' é 日本 210 characters): each delete removes exactly that file", join(bad));
    }
    // Folders with odd names, and a nested folder with hidden files.
    {
        std::vector<std::string> bad;
        for (const char* name : {"50% Off", "It's a dir", "Hash # Dir", "Ünïcode Dir 日本", "Tom & Jerry"}) {
            const DelOut d = deleteRow(b, name);
            if (!d.ok || fs::exists(t.dir / name)) bad.push_back(std::string(name) + ": " + (d.started ? d.msg : d.why));
        }
        check(bad.empty(), tag + "folders with odd names are deleted", join(bad));
        const DelOut d = deleteRow(b, "Delete Folder");
        check(d.ok && !fs::exists(t.dir / "Delete Folder"), tag + "a folder with 3 levels and hidden files/folders inside goes completely",
              d.ok ? "" : d.msg);
        check(findRow(rows(b), "Delete Folder") == nullptr, tag + "and is gone from the list");
    }
    // No permission: the folder is root-owned.
    {
        const std::string before = readFile(t.dir / "Locked (root owned)/protected.mp4");
        const DelOut d = deleteRow(b, "Locked (root owned)");
        const bool intact = fs::exists(t.dir / "Locked (root owned)/protected.mp4") && readFile(t.dir / "Locked (root owned)/protected.mp4") == before;
        // WebDAV: one DELETE for the folder; the server answers 207 (some items could not go).
        const bool wording = t.proto == "dav" ? contains(d.msg, "could not be deleted") : contains(d.msg, "no permission");
        check(d.started && !d.ok && wording && intact, tag + "no permission on a folder: refused with the right message, files intact", d.msg);
        Browser::LoginNeed need;
        check(!b.takeLoginNeed(need) && !SmbCredentialsManager::instance().loginRefused(t.root),
              tag + "no permission is not mistaken for a bad login (no sign-in asked, nothing blocked)");
        navigate(b, t.root);
        check(!rows(b).empty(), tag + "the share still lists after a refused delete");
        // The file itself, deleted from inside the folder: a plain "no permission" everywhere.
        Browser inner;
        navigate(inner, t.base + "/Locked (root owned)");
        const DelOut f = deleteRow(inner, "protected.mp4");
        check(f.started && !f.ok && contains(f.msg, "no permission") && fs::exists(t.dir / "Locked (root owned)/protected.mp4"),
              tag + "no permission on a file: the permission message, file intact", f.msg);
        Browser::LoginNeed need2;
        check(!inner.takeLoginNeed(need2) && !SmbCredentialsManager::instance().loginRefused(t.root),
              tag + "... and still not mistaken for a bad login");
    }
    // A symlink to a folder inside a folder that is deleted.
    if (t.hasLinks) {
        auto count = [&] {
            int n = 0;
            for (const char* f : {"target1.txt", "target2.txt", "inner/inner.txt"}) n += fs::exists(t.dir / "Link Target Dir" / f) ? 1 : 0;
            return n;
        };
        const bool notesBefore = fs::exists(t.dir / "notes.txt");
        // SMB: as App does, the folder is checked for links first (then deleted keeping them).
        const CheckedDel cd = t.proto == "smb" ? deleteRowChecked(b, "Link Holder") : CheckedDel{};
        const DelOut d = t.proto == "smb" ? cd.d : deleteRow(b, "Link Holder");
        const bool holderGone = !fs::exists(fs::symlink_status(t.dir / "Link Holder"));
        const int left = count();
        std::string left2;
        {
            std::error_code lec;
            for (fs::directory_iterator it(t.dir / "Link Holder", lec), end; !lec && it != end; it.increment(lec)) {
                const bool link = fs::is_symlink(it->symlink_status());
                left2 += (left2.empty() ? "" : ", ") + it->path().filename().string() + (link ? (fs::exists(it->path()) ? " (link)" : " (link, now dangling)") : "");
            }
            if (left2.empty()) left2 = "nothing";
            left2 += fs::exists(t.dir / "Link Target Dir") ? "; 'Link Target Dir' itself still exists" : "; 'Link Target Dir' itself is gone";
        }
        if (t.proto == "sftp") {
            check(d.ok && holderGone && left == 3 && fs::exists(t.dir / "notes.txt") && notesBefore,
                  tag + "a symlink to a folder is removed, never followed: the folder it points to is intact", d.msg + "; target files left: " + std::to_string(left) + "/3");
        } else {
            // "link to folder" points at a folder beside Link Holder: found by its id. "link to file" has the id,
            // size and date of notes.txt: only a "maybe" (a hard link looks the same), deleted normally.
            check(cd.checked && cd.c.ok && cd.c.keptLinks == 1 && cd.c.keptLinkDirs == 1 && cd.c.items == 3,
                  tag + "Link Holder: the check finds the link to a folder (3 items)", checkText(cd));
            check(contains(cd.question, "\"Link Holder/\" and 3 items in it are deleted permanently.\nThis folder contains 1 link to another folder. It is "
                                        "kept, so what it points to is not deleted.\n1 file appears twice under different names (a link or a second name of the same file). "
                                        "Both names are kept.\n" + std::string(kSmbLinkWarning)),
                  tag + "Link Holder: the question says so", cd.question);
            check(d.ok && d.msg == "Deleted, except 2 items (kept)" && left == 3 && fs::exists(t.dir / "Link Target Dir"),
                  tag + "Link Holder: deleted except the link; the folder it points to is intact", d.msg + "; target files left: " + std::to_string(left) + "/3");
            check(!fs::exists(t.dir / "Link Holder/real.txt") && !holderGone, tag + "Link Holder: its file is deleted, the folder stays (it holds the link)",
                  left2);
            // (Owner decision: a same-file name is kept too: Samba deletes the file a deleted file symlink points to.)
            check(notesBefore && fs::exists(t.dir / "notes.txt") && left2.find("link to file") != std::string::npos,
                  tag + "Link Holder: the file link (a 'maybe') survives with the file it points to",
                  left2 + (fs::exists(t.dir / "notes.txt") ? "; notes.txt intact" : "; notes.txt deleted"));
            info(tag + "symlink to a folder / file inside a deleted folder (behaviour)",
                 std::string("delete ") + (d.ok ? "ok: " + d.msg : "failed: " + d.msg) + "; 'Link Holder' " + (holderGone ? "gone" : "still there") +
                     "; files left in the link's target folder: " + std::to_string(left) + " of 3; the file the file-link pointed to: " +
                     (fs::exists(t.dir / "notes.txt") ? "intact" : "DELETED") + "; left in 'Link Holder': " + left2);
        }
    }
    // Refused while a download reads it / refused download while it is being deleted. Both are decided
    // before any poll(), so the outcome does not depend on timing.
    {
        const fs::path out = fs::path(C.dir) / "downloads" / (t.id + "-guard");
        std::error_code ec;
        fs::remove_all(out, ec);
        fs::create_directories(out, ec);
        Browser g;
        g.setDownloadDir(out.string());
        navigate(g, t.root);
        g.startDownload(t.base + "/pad-30k.bin", "pad-30k.bin", false);
        g.startDownload(t.base + "/pad-1k.bin", "pad-1k.bin", false);  // the second one waits in the queue
        const auto r = rows(g);
        const Browser::Entry* queued = findRow(r, "pad-1k.bin");
        std::string why;
        const bool refused = queued && !g.startRemoteDelete(*queued, why);
        check(refused && contains(why, "being downloaded") && fs::exists(t.dir / "pad-1k.bin"),
              tag + "delete is refused while a download of it is running or queued", why);
        // The folder holding it too.
        const Browser::Entry* top = findRow(r, "Download Me");
        std::string why2;
        g.startDownload(t.base + "/Download Me", "Download Me", true);
        const bool refused2 = top && !g.startRemoteDelete(*top, why2);
        check(refused2 && contains(why2, "being downloaded"), tag + "delete of a folder is refused while it is queued for download", why2);
        pumpUntil(g, [&] { return !g.downloadActive() && !g.hasQueuedDownloads(); }, 60);
        // Now the other way round.
        const auto rowsNow = rows(g);
        const Browser::Entry* pad = findRow(rowsNow, "pad-5.bin");
        std::string why3;
        const bool started = pad && g.startRemoteDelete(*pad, why3);
        const unsigned jobsBefore = static_cast<unsigned>(g.downloadJobs().size());
        g.startDownload(t.base + "/pad-5.bin", "pad-5.bin", false);
        check(started && g.downloadJobs().size() == jobsBefore && contains(g.status(), "being deleted"),
              tag + "a download of an item that is being deleted is not started",
              std::string("pad=") + (pad ? "row" : "none") + " started=" + (started ? "1" : "0") + " why=" + why3 + " jobs " +
                  std::to_string(jobsBefore) + "->" + std::to_string(g.downloadJobs().size()) + " status=" + g.status() + " onNet=" + (g.onNetwork() ? "1" : "0") + " loc=" + g.currentLocation() + " rows=" + std::to_string(rows(g).size()) + (pad ? std::string(" inShare=") + (pad->inShare ? "1" : "0") : ""));
        std::string msg;
        bool ok = false, priv = false;
        pumpUntil(g, [&] { return g.takeRemoteDeleteResult(msg, ok, priv); }, 30);
        pumpUntil(g, [&] { return !g.isScanning(); }, 30);
        // One at a time.
        const auto rowsAgain = rows(g);
        const Browser::Entry* a = findRow(rowsAgain, "pad-1k.bin");
        const Browser::Entry* c = findRow(rowsAgain, "pad-30k.bin");
        std::string w1, w2;
        const bool s1 = a && g.startRemoteDelete(*a, w1);
        const bool s2 = c && !g.startRemoteDelete(*c, w2);
        check(s1 && s2 && contains(w2, "Wait until"), tag + "only one delete runs at a time",
              std::string("first=") + (a ? "row" : "none") + "/" + (s1 ? "started " : "refused ") + w1 + "; second=" + (c ? "row" : "none") + " " + w2);
        pumpUntil(g, [&] { return g.takeRemoteDeleteResult(msg, ok, priv); }, 30);
        pumpUntil(g, [&] { return !g.isScanning(); }, 30);
    }
    skip(tag + "refused while the file is playing", "that check lives in App::deleteNetworkEntry (needs the screens): not reachable headlessly");
}

// The read-only share: every delete is "no permission".
// ---------------------------------------------------------------------------------------------
// Symlinks over SMB: what smbScanLinks (the detector) can see on each Samba setup. The tree comes from
// make_tree.sh ("Symlink lab"); the servers from servers.sh (LINK_VARIANTS). See README "Symlinks over SMB".
// ---------------------------------------------------------------------------------------------
struct LinkVariant { const char* id; int port; bool followYes; bool wideAllowed; bool smb1; const char* what; };

void linkTests() {
    // (share "links": follow symlinks = yes; "nofollow": follow symlinks = no; "wide": wide links = yes;
    //  a wide link is only shown when the server also allows insecure wide links)
    const LinkVariant variants[] = {
        {"default", 445, true, false, false, "Samba defaults (Synology / QNAP / TrueNAS / Linux)"},
        {"unix3", 4451, true, false, false, "smb3 unix extensions = yes"},
        {"wide", 4452, true, true, false, "allow insecure wide links = yes"},
        {"unix3wide", 4454, true, true, false, "smb3 unix extensions + insecure wide links"},
        {"smb1", 4453, true, false, true, "SMB1 only server (unix extensions)"},
    };
    const std::atomic<bool> never{false};
    auto addr = [&](int port, const std::string& share, const char* folder) {
        return "smb://" + C.smbHost + ":" + std::to_string(port) + "/" + share + "/" + folder;  // (share = "<variant>-links" ...)
    };
    auto sum = [](const SmbLinkScan& r) {
        return std::string(r.ok ? "ok" : "error '" + r.error + "'") + ", " + std::to_string(r.items) + " items, " + std::to_string(r.folders) +
               " folders, " + std::to_string(r.links) + " links (" + std::to_string(r.linksByInode) + " by id, " + std::to_string(r.linksByAttr) +
               " by attribute), " + std::to_string(r.maybeLinks) + " maybe (" + std::to_string(r.maybeFiles) + " files, " +
               std::to_string(r.maybePaths.size()) + " names)";
    };
    for (const LinkVariant& v : variants) {
        for (const char* share : {"links", "nofollow", "wide"}) {
            const std::string tag = std::string("links/") + v.id + "/" + share + ": ";
            const bool follow = std::strcmp(share, "nofollow") != 0;
            const bool wideShown = !std::strcmp(share, "wide") && v.wideAllowed;
            // the folder without links: nothing found, 3 entries, on every setup
            {
                const SmbLinkScan r = smbScanLinks(addr(v.port, std::string(v.id) + "-" + share, "plain"), never);
                check(r.ok && r.items == 3 && r.folders == 1 && r.links == 0 && r.maybeLinks == 0, tag + "folder without links: none found", sum(r));
            }
            const SmbLinkScan r = smbScanLinks(addr(v.port, std::string(v.id) + "-" + share, "withlinks"), never, v.smb1 ? 400 : 0);
            if (v.smb1) {
                // No file ids over SMB1 (libsmbclient makes one from the name) and Samba lists every link as
                // what it points to: a loop is followed until the limit, nothing is flagged.
                if (follow) check(!r.ok && r.links == 0, tag + "SMB1: links not detectable (the loop only ends at the size limit)", sum(r));
                else check(r.ok && r.links == 0 && r.items == 6 && r.maybeLinks == 0, tag + "SMB1: links not listed; no ids, so even the hard link pair is not noticed", sum(r));
                continue;
            }
            if (!follow) {
                // Samba hides the links altogether: 6 entries, only the hard link pair is "maybe"
                check(r.ok && r.links == 0 && r.items == 6 && r.maybeLinks == 1, tag + "follow symlinks = no: links are not listed, so not detectable", sum(r));
                continue;
            }
            // Visible links: link_dir (or realdir), loop, link_sibling (a folder beside this one), and realdir/sub/up (a link to its own parent)
            // are found by their folder id; link_far (a folder elsewhere in the share) is not; hidden ones
            // (dangling, loopA, loopB; link_out_* unless wide links are on) are not listed.
            const int items = wideShown ? 16 : 13;
            const int maybe = wideShown ? 3 : 2;  // real.txt = hardlink.txt = link_file (+ secret.txt = link_out_file)
            check(r.ok && r.links == 4 && r.linksByInode == 4 && r.linksByAttr == 0, tag + "links to folders found by id (4 of 5 visible; link_far is not detectable)", sum(r));
            check(r.ok && r.items == items && r.maybeLinks == maybe, tag + "items and same-file ids", sum(r));
            // the names of a same-file pair inside the folder are both to be kept (real.txt + hardlink.txt, link_file: three names, one file)
            {
                auto has = [&](const std::string& n2) {
                    for (const std::string& p : r.keepPaths) if (p.size() > n2.size() && p.compare(p.size() - n2.size() - 1, std::string::npos, "/" + n2) == 0) return true;
                    return false;
                };
                check(r.ok && r.maybePaths.size() >= 2 && has("hardlink.txt"), tag + "same-file names are in the keep list", sum(r));
            }
        }
    }
    // Windows-like: the server marks reparse points (junction, symlink) with attribute 0x400. Samba never does,
    // so make_tree.sh stores the attribute as a DOS attribute on two plain entries.
    {
        const std::string tag = "links/reparse-attribute: ";
        if (fs::exists(fs::path(C.dir) / "data" / "smb-reparse" / "NO-XATTR")) {
            skip(tag + "found by attribute", "no user xattrs on this file system");
        } else {
            const SmbLinkScan r = smbScanLinks(addr(445, "reparse", "winfolder"), never);
            check(r.ok && r.links == 2 && r.linksByAttr == 2 && r.items == 5, tag + "entries with the reparse-point attribute are links", sum(r));
        }
    }
    // The ordinary test share: Link Holder has a link to a folder and one to a file, both in the folder above
    {
        const std::string tag = "links/default/guest: ";
        const SmbLinkScan r = smbScanLinks("smb://" + C.smbHost + "/guest/Link Holder", never);
        check(r.ok && r.links == 1 && r.maybeLinks == 1 && r.items == 3, tag + "Link Holder: both links found through the parent folder's ids", sum(r));
        check(r.ok && r.maybeFiles == 1 && r.maybePaths.size() == 1 && !r.keepPaths.empty(), tag + "Link Holder: the file link (the name beside the folder is not ours) is kept", sum(r));
        const SmbLinkScan top = smbScanLinks("smb://" + C.smbHost + "/guest/Many Files", never);
        check(top.ok && top.links == 0 && top.items == 300, tag + "300 files, no links", sum(top));
    }
    // Cancel, errors, the lock
    {
        const std::atomic<bool> stopped{true};
        const SmbLinkScan r = smbScanLinks(addr(445, "default-links", "withlinks"), stopped);
        check(!r.ok && r.stopped, "links/cancel: a walk that is stopped ends at once", sum(r));
        const SmbLinkScan missing = smbScanLinks(addr(445, "default-links", "no such folder"), never);
        check(!missing.ok && !missing.stopped && !missing.error.empty(), "links/missing folder: an error, not 'no links'", sum(missing));
        std::mutex& lk = smbGlobalLock();
        const bool free = lk.try_lock();
        if (free) lk.unlock();
        check(free, "links/lock: the SMB lock is not held after a walk");
    }
}

void readOnlyShareTests() {
    const Target& t = target("smb-locked");
    const std::string tag = "delete/" + t.id + ": ";
    Browser b;
    navigate(b, t.root);
    const DelOut f = deleteRow(b, "notes.txt");
    check(f.started && !f.ok && contains(f.msg, "no permission") && fs::exists(t.dir / "notes.txt"),
          tag + "read-only share: deleting a file says no permission", f.msg);
    const DelOut d = deleteRow(b, "Old Stuff");
    check(d.started && !d.ok && contains(d.msg, "no permission") && fs::exists(t.dir / "Old Stuff/old notes.txt"),
          tag + "read-only share: deleting a folder says no permission, nothing is removed", d.msg);
    check(!rows(b).empty() && b.lastScanOk(), tag + "the share lists fine afterwards");
}

// ---------------------------------------------------------------------------------------------
// 7. The network list
// ---------------------------------------------------------------------------------------------
void networkListTests() {
    Browser b;
    const auto t0 = Clock::now();
    b.openNetwork();
    const bool done = pumpUntil(b, [&] { return !b.isScanning() && b.entries().size() > 1; }, 90);
    const double secs = since(t0);
    if (!check(done, "network list: opens", std::to_string(secs).substr(0, 4) + " s")) return;
    int configured = 0;
    bool addRow = false, deletable = false;
    for (const Browser::Entry& e : b.entries()) {
        if (e.path == "smb://__add_share__") addRow = true;
        if (b.isRemoteDeleteTarget(e)) deletable = true;
        for (const Target& t : gTargets) {
            if (t.id == "smb-locked" || t.id == "smb-guest") continue;
            if (contains(e.label, "(" + t.host + ")") || contains(e.label, "(" + t.host + "/")) ++configured;
        }
    }
    check(addRow, "network list: has the '+ Add Network Share' row");
    check(configured >= 3, "network list: lists the saved shares (SMB, SFTP, WebDAV)", std::to_string(configured) + " found");
    check(!deletable, "network list: no row (server, share, add button) is a delete target");
    // Entering a saved share from the list.
    int idx = -1;
    for (std::size_t i = 0; i < b.entries().size(); ++i) {
        if (contains(b.entries()[i].label, "(" + C.sshHost + ")")) idx = static_cast<int>(i);
    }
    bool entered = false;
    if (idx >= 0) {
        b.setSelected(idx);
        std::string play;
        const unsigned serial = b.scanSerial();
        entered = b.activate(play) == Browser::Result::Navigated && pumpUntil(b, [&] { return b.scanSerial() != serial && !b.isScanning(); }, 30) && !rows(b).empty();
    }
    check(entered, "network list: a saved SFTP share opens from the list");
}

// ---------------------------------------------------------------------------------------------
// 8. Thumbnails of network files (ThumbnailCache::requestRemote, driven the way App does: every
//    listed video is asked for each frame, the visible ones with high priority)
// ---------------------------------------------------------------------------------------------
fs::path thumbDir() { return fs::path(std::getenv("HOME")) / ".cache/pixelvr/thumbs"; }
void clearThumbDir() {
    std::error_code ec;
    fs::remove_all(thumbDir(), ec);
    fs::create_directories(thumbDir(), ec);
}
// Runs a command without a shell; as root when the harness has sudo (the served copies belong to the
// test user).
bool runAsRoot(std::vector<std::string> args) {
    if (geteuid() != 0) args.insert(args.begin(), {"sudo", "-n"});
    const pid_t pid = fork();
    if (pid == 0) {
        std::vector<char*> argv;
        for (std::string& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        const int nul = ::open("/dev/null", O_WRONLY);
        ::dup2(nul, 1);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

struct ThumbGot {
    bool pic = false, meta = false;
    ThumbnailCache::MediaMeta m;
    std::vector<uint8_t> rgba;
};
// A real picture: testsrc has colour bars and a moving pattern, never one flat colour.
bool realPicture(const std::vector<uint8_t>& rgba) {
    if (rgba.size() != static_cast<std::size_t>(ThumbnailCache::kWidth) * ThumbnailCache::kHeight * 4) return false;
    int lo = 255, hi = 0;
    std::set<uint32_t> colours;
    for (std::size_t i = 0; i < rgba.size(); i += 4 * 97) {
        const int y = (rgba[i] * 3 + rgba[i + 1] * 6 + rgba[i + 2]) / 10;
        lo = std::min(lo, y);
        hi = std::max(hi, y);
        colours.insert((rgba[i] >> 4) << 8 | (rgba[i + 1] >> 4) << 4 | (rgba[i + 2] >> 4));
    }
    return hi - lo > 80 && colours.size() > 6;
}
// Asks for every file (like App each frame) until all have a thumbnail and their info, or time is up.
std::map<std::string, ThumbGot> fetchThumbs(ThumbnailCache& tc, const std::vector<Browser::Entry>& files, double timeoutSec,
                                            bool high = true, const std::function<void()>& meanwhile = {}) {
    std::map<std::string, ThumbGot> got;
    const auto t0 = Clock::now();
    while (since(t0) < timeoutSec) {
        bool all = true;
        for (const Browser::Entry& e : files) {
            ThumbGot& g = got[e.path];
            if (g.pic && g.meta) continue;
            tc.requestRemote(e.path, e.size, e.mtime, high);
            if (!g.pic) g.pic = tc.get(e.path, g.rgba);
            if (!g.meta) g.meta = tc.getMeta(e.path, g.m);
            all = all && g.pic && g.meta;
        }
        if (meanwhile) meanwhile();
        if (all) break;
        nap(20);
    }
    return got;
}
// The videos of a folder as listed (names Samba shows as 8.3 stand-ins left out: see smbHidesName).
std::vector<Browser::Entry> videoRows(Browser& b, const std::string& uri) {
    std::vector<Browser::Entry> out;
    if (!navigate(b, uri)) return out;
    for (const Browser::Entry& e : rows(b)) {
        if (e.isVideo && !e.isDir && !looksMangled(e.label)) out.push_back(e);
    }
    return out;
}
std::string metaText(const ThumbGot& g) {
    std::ostringstream d;
    d << g.m.width << "x" << g.m.height << ", " << g.m.durationSec << " s, " << g.m.fps << " fps, picture " << (g.pic ? "yes" : "no");
    return d.str();
}

// Every video in the share's top folder (h264 mp4, hevc mkv, moov at the end, the odd names) and in
// "Long Clips": a picture and its duration / resolution; what each costs over the network.
void thumbTests(const Target& t, std::vector<std::string>& costLines) {
    const std::string tag = "thumbs/" + t.id + ": ";
    clearThumbDir();
    Browser b;
    const std::vector<Browser::Entry> top = videoRows(b, t.root);
    if (!check(top.size() >= 10, tag + "the top folder lists its videos", std::to_string(top.size()) + " videos")) return;
    if (t.proto == "smb") info(tag + "names with \" * ? are not tested over SMB", "Samba shows them as 8.3 stand-ins (as for play)");
    ThumbnailCache tc;
    const auto t0 = Clock::now();
    auto got = fetchThumbs(tc, top, 120);
    const double took = since(t0);
    std::vector<std::string> bad;
    for (const Browser::Entry& e : top) {
        const ThumbGot& g = got[e.path];
        if (!(g.pic && g.meta && realPicture(g.rgba) && g.m.width == 320 && g.m.height == 240 && std::abs(g.m.durationSec - 3.0) < 0.3 &&
              std::abs(g.m.fps - 25.0) < 0.5)) {
            bad.push_back(e.label + ": " + metaText(g));
        }
    }
    check(bad.empty(), tag + "a thumbnail with a real picture, 320x240, 3 s, 25 fps for each of the " + std::to_string(top.size()) + " videos in the top folder",
          bad.empty() ? std::to_string(took).substr(0, 4) + " s for all" : join(bad, 4));
    for (const char* name : {"moov at end.mp4", "Tom & Jerry.mkv"}) {
        const Browser::Entry* e = findRow(top, name);
        const bool ok = e && got[e->path].pic && realPicture(got[e->path].rgba);
        check(ok, tag + name + ": thumbnail made" + (std::string(name) == "moov at end.mp4" ? " (index at the end: one more jump)" : " (hevc mkv)"));
    }
    // Cards the browser shows: the same picture for the same address
    {
        const Browser::Entry* e = findRow(top, "plain.mp4");
        std::vector<uint8_t> again;
        check(e && tc.get(e->path, again) && again == got[e->path].rgba, tag + "get() hands the picture out again (card refresh)");
    }

    // The bigger files: few reads per thumbnail
    Browser lb;
    const std::vector<Browser::Entry> longs = videoRows(lb, t.base + "/Long Clips");
    if (!check(longs.size() == 4, tag + "Long Clips lists 4 videos", std::to_string(longs.size()))) return;
    for (const Browser::Entry& e : longs) {
        // One at a time, so each one's cost is its own.
        const auto g = fetchThumbs(tc, {e}, 60);
        const ThumbGot& r = g.at(e.path);
        ThumbnailCache::NetItem it;
        const bool have = tc.netItem(e.path, it);
        const bool is4k = contains(e.label, "4k");
        const int w = is4k ? 3840 : 1280, h = is4k ? 2160 : 720;
        const double dur = is4k ? 20.0 : 40.0;
        std::ostringstream d;
        d << it.bytes / 1024 << " KiB of " << it.fileSize / 1024 << " KiB (" << std::fixed << std::setprecision(1)
          << (it.fileSize > 0 ? 100.0 * it.bytes / it.fileSize : 0) << "%), " << std::setprecision(2) << it.seconds << " s, " << it.seeks << " jumps";
        check(r.pic && r.meta && realPicture(r.rgba) && r.m.width == w && r.m.height == h && std::abs(r.m.durationSec - dur) < 0.5,
              tag + e.label + ": thumbnail, " + std::to_string(w) + "x" + std::to_string(h) + ", " + std::to_string(static_cast<int>(dur)) + " s", metaText(r));
        // The header and one keyframe: a small part of the file (the 3 s files above are read whole).
        check(have && it.result == 1 && it.bytes > 0 && it.bytes < it.fileSize / 5, tag + e.label + ": reads a small part of the file", d.str());
        costLines.push_back(t.id + " " + e.label + ": " + d.str());
    }
    // An mkv without cues (no index): seeking ~10% in would read through a tenth of the file; over the
    // network the first keyframe is taken instead.
    {
        Browser nb;
        const std::vector<Browser::Entry> nc = videoRows(nb, t.base + "/No Cues");
        if (check(nc.size() == 1, tag + "No Cues lists its video", std::to_string(nc.size()))) {
            const auto g = fetchThumbs(tc, nc, 60);
            const ThumbGot& r = g.at(nc[0].path);
            ThumbnailCache::NetItem it;
            const bool have = tc.netItem(nc[0].path, it);
            std::ostringstream d;
            d << it.bytes / 1024 << " KiB of " << it.fileSize / 1024 << " KiB (" << std::fixed << std::setprecision(1)
              << (it.fileSize > 0 ? 100.0 * it.bytes / it.fileSize : 0) << "%), " << std::setprecision(2) << it.seconds << " s, " << it.seeks << " jumps";
            // (A seek ~10% in reads through 10% of the file and more; the first keyframe is read twice, and
            // SFTP drains the requests it had in flight when the reader jumps back to it.)
            check(have && it.result == 1 && r.pic && realPicture(r.rgba) && r.m.width == 1280 && it.bytes * 40 < it.fileSize * 3,
                  tag + "an mkv without cues: the first keyframe, under 7.5% of the file read", d.str() + "; " + metaText(r));
            costLines.push_back(t.id + " no cues.mkv: " + d.str());
        }
    }
    // Made before: from the disk next time (a new cache, as after a restart), nothing over the network.
    ThumbnailCache again;
    auto got2 = fetchThumbs(again, top, 30);
    int same = 0;
    for (const Browser::Entry& e : top) same += got2[e.path].pic && got2[e.path].rgba == got[e.path].rgba ? 1 : 0;
    const ThumbnailCache::NetStats st = again.netStats();
    check(same == static_cast<int>(top.size()) && st.opened == 0 && st.fromDisk == static_cast<int>(top.size()),
          tag + "after a restart all come from the disk cache, nothing is opened on the share",
          std::to_string(same) + " same pictures, " + std::to_string(st.opened) + " opened, " + std::to_string(st.fromDisk) + " from disk");
}

// The file changes on the share (other content, size and date; then only the date): a new thumbnail.
void thumbChangeTests(const Target& t) {
    const std::string tag = "thumbs/" + t.id + ": ";
    const fs::path file = t.dir / "Thumb Change/change me.mp4";
    ThumbnailCache tc;
    Browser b;
    std::vector<Browser::Entry> v = videoRows(b, t.base + "/Thumb Change");
    if (!check(v.size() == 1, tag + "Thumb Change lists its video")) return;
    auto g1 = fetchThumbs(tc, v, 30);
    const ThumbGot first = g1[v[0].path];
    check(first.pic && first.m.width == 320, tag + "changed file: the first thumbnail (320x240)", metaText(first));
    const std::size_t filesBefore = std::distance(fs::directory_iterator(thumbDir()), fs::directory_iterator());
    // Replaced by the 720p clip (as a copy over it on the NAS would): other size, other date.
    runAsRoot({"cp", (t.dir / "Long Clips/long h264.mp4").string(), file.string()});
    v = videoRows(b, t.base + "/Thumb Change");
    if (!check(v.size() == 1 && v[0].size != static_cast<long long>(fs::file_size(t.dir / "Movies A (1995)/Film.mp4")),
               tag + "changed file: the listing shows the new size")) return;
    const int madeBefore = tc.netStats().made;
    auto g2 = fetchThumbs(tc, v, 30);
    const ThumbGot second = g2[v[0].path];
    check(second.pic && second.m.width == 1280 && second.m.height == 720 && second.rgba != first.rgba && tc.netStats().made == madeBefore + 1,
          tag + "changed file (content, size, date): a new thumbnail and resolution", metaText(second));
    const std::size_t filesAfter = std::distance(fs::directory_iterator(thumbDir()), fs::directory_iterator());
    check(filesAfter == filesBefore, tag + "changed file: the old thumbnail is removed from the disk cache",
          std::to_string(filesBefore) + " files before, " + std::to_string(filesAfter) + " after");
    // Only the date (same bytes): made again too.
    runAsRoot({"touch", "-d", "2021-03-03 10:00:00 UTC", file.string()});
    v = videoRows(b, t.base + "/Thumb Change");
    const int made2 = tc.netStats().made;
    const int opened2 = tc.netStats().opened;
    auto g3 = fetchThumbs(tc, v, 30);
    check(g3[v[0].path].pic && tc.netStats().made == made2 + 1 && tc.netStats().opened == opened2 + 1,
          tag + "only the date changed: the file is read again for a new thumbnail");
}

// A refused login is never sent again for thumbnails; a missing one is never tried; after a sign-in
// they come.
void thumbLoginTests(const Target& t) {
    const std::string tag = "thumbs/" + t.id + ": ";
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    clearThumbDir();
    Browser b;
    const std::vector<Browser::Entry> top = videoRows(b, t.root);  // (listed with the right login)
    std::vector<Browser::Entry> some;
    for (const char* n : {"plain.mp4", "Tom & Jerry.mkv", "moov at end.mp4", "with space.mp4"}) {
        if (const Browser::Entry* e = findRow(top, n)) some.push_back(*e);
    }
    if (!check(some.size() == 4, tag + "login: four videos listed to ask for")) return;
    // (a) user name, no password: nothing is opened on the share (SFTP: one try, which may use a key;
    //     no password is sent, and after it fails nothing more)
    {
        ThumbnailCache tc;
        creds.addOrUpdateShare(shareFor(t, "", false));
        const int before = failedLogins(t);
        auto g = fetchThumbs(tc, some, 4);
        int pics = 0;
        for (auto& kv : g) pics += kv.second.pic ? 1 : 0;
        const int maxOpened = t.proto == "sftp" ? 1 : 0;
        check(pics == 0 && tc.netStats().opened <= maxOpened && failedLogins(t) == before,
              tag + (t.proto == "sftp" ? "login missing: no thumbnail, one key try at most, no password sent"
                                       : "login missing: no thumbnail, nothing opened or sent"),
              std::to_string(tc.netStats().opened) + " opened, " + std::to_string(failedLogins(t) - before) + " failed logins");
    }
    // (b) a wrong saved password: tried once at most, then never again
    {
        ThumbnailCache tc;
        creds.addOrUpdateShare(shareFor(t, "definitely-wrong-password", true));
        const int before = failedLogins(t);
        auto g = fetchThumbs(tc, some, 3);
        const int afterFirst = failedLogins(t);
        g = fetchThumbs(tc, some, 4);  // asked again every frame, as App does
        const int afterMore = failedLogins(t);
        int pics = 0;
        for (auto& kv : g) pics += kv.second.pic ? 1 : 0;
        ThumbnailCache::NetItem it;
        check(pics == 0 && afterFirst - before <= 1, tag + "wrong saved password: no thumbnail, at most one try",
              std::to_string(afterFirst - before) + " failed logins, " + std::to_string(tc.netStats().opened) + " opened");
        check(afterMore == afterFirst && tc.netStats().opened <= 1, tag + "wrong saved password: never sent again (7 s of asking for 4 files)",
              std::to_string(afterMore - afterFirst) + " more failed logins");
        int remembered = 0;
        for (const Browser::Entry& e : some) remembered += tc.netItem(e.path, it) && it.result == 3 ? 1 : 0;
        check(remembered == 4, tag + "wrong saved password: each file remembered as failed",
              std::to_string(remembered) + " of 4");
        // (c) signed in again: they come without anything else being done
        saveLogin(t);
        auto ok = fetchThumbs(tc, some, 40);
        int good = 0;
        for (auto& kv : ok) good += kv.second.pic && realPicture(kv.second.rgba) ? 1 : 0;
        check(good == 4, tag + "after the right login is saved, the thumbnails come", std::to_string(good) + " of 4");
    }
}

// What a folder card's mosaic should hold, from the served copy: pictures and videos directly in it,
// in name order, up to 4 (the largest video is one of them). Empty for a folder without one.
std::vector<std::string> expectedFolderMembers(const fs::path& dir, std::string* mainOut = nullptr) {
    struct M {
        std::string name;
        uintmax_t size = 0;
    };
    std::vector<M> media;
    std::error_code ec;
    for (const auto& c : fs::directory_iterator(dir, ec)) {
        const std::string n = c.path().filename().string();
        if (n.empty() || n[0] == '.' || c.is_directory(ec) || (!isPictureFile(n) && !isVideoFile(n))) continue;
        media.push_back({n, c.file_size(ec)});
    }
    std::string main;
    uintmax_t best = 0;
    for (const M& m : media) {
        if (m.size > best) {
            best = m.size;
            main = m.name;
        }
    }
    std::sort(media.begin(), media.end(), [](const M& a, const M& b) { return a.name < b.name; });
    std::vector<std::string> names;
    for (const M& m : media) {
        if (names.size() >= 4) break;
        names.push_back(m.name);
    }
    if (!main.empty() && names.size() == 4 && std::find(names.begin(), names.end(), main) == names.end()) names.back() = main;
    if (mainOut) *mainOut = main;
    return names;
}
// A cell of the mosaic holds that member's picture: the average colour of a grid of points in the cell
// against the same points in the member's thumbnail (a centred crop, as the cache composes it). Mean
// colours rather than single pixels: the test patterns have sharp edges and noise.
bool mosaicCellIsMember(const std::vector<uint8_t>& mosaic, int count, int i, const std::vector<uint8_t>& member) {
    if (member.size() != static_cast<std::size_t>(ThumbnailCache::kWidth) * ThumbnailCache::kHeight * 4) return true;
    int x = 0, y = 0, w = 0, h = 0;
    ThumbnailCache::mosaicCell(count, i, x, y, w, h);
    const double cellAspect = static_cast<double>(w) / h;
    const double srcAspect = static_cast<double>(ThumbnailCache::kWidth) / ThumbnailCache::kHeight;
    int cropW = ThumbnailCache::kWidth, cropH = ThumbnailCache::kHeight, offX = 0, offY = 0;
    if (cellAspect < srcAspect) {
        cropW = std::clamp(static_cast<int>(std::lround(ThumbnailCache::kHeight * cellAspect)), 1, ThumbnailCache::kWidth);
        offX = (ThumbnailCache::kWidth - cropW) / 2;
    } else if (cellAspect > srcAspect) {
        cropH = std::clamp(static_cast<int>(std::lround(ThumbnailCache::kWidth / cellAspect)), 1, ThumbnailCache::kHeight);
        offY = (ThumbnailCache::kHeight - cropH) / 2;
    }
    long long a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
    int n = 0;
    for (int gy = 0; gy < 8; ++gy) {
        for (int gx = 0; gx < 8; ++gx) {
            // The member's side is the very box of source pixels the cache averaged into this mosaic pixel
            // (single pixels differ wherever a sharp edge of the test pattern falls in that box: fitted 4:3
            // thumbnails put the bar edges right on the sample grid).
            const int px = w * (2 * gx + 1) / 16, py = h * (2 * gy + 1) / 16;
            const int cx = x + px, cy = y + py;
            const int sx0 = offX + px * cropW / w, sx1 = std::max(offX + (px + 1) * cropW / w, sx0 + 1);
            const int sy0 = offY + py * cropH / h, sy1 = std::max(offY + (py + 1) * cropH / h, sy0 + 1);
            long long box[3] = {0, 0, 0};
            int bn = 0;
            for (int sy = sy0; sy < sy1; ++sy) {
                for (int sx = sx0; sx < sx1; ++sx) {
                    const uint8_t* pm = &member[(static_cast<std::size_t>(sy) * ThumbnailCache::kWidth + sx) * 4];
                    for (int k = 0; k < 3; ++k) box[k] += pm[k];
                    ++bn;
                }
            }
            const uint8_t* pc = &mosaic[(static_cast<std::size_t>(cy) * ThumbnailCache::kWidth + cx) * 4];
            for (int k = 0; k < 3; ++k) {
                a[k] += pc[k];
                b[k] += box[k] / bn;
            }
            ++n;
        }
    }
    const long long d = std::llabs(a[0] / n - b[0] / n) + std::llabs(a[1] / n - b[1] / n) + std::llabs(a[2] / n - b[2] / n);
    return d <= 45;
}

// A cell of the mosaic holds a member's picture (not the flat gap colour the empty cells keep).
bool mosaicCellFilled(const std::vector<uint8_t>& rgba, int count, int i) {
    int x = 0, y = 0, w = 0, h = 0;
    ThumbnailCache::mosaicCell(count, i, x, y, w, h);
    long long diff = 0;
    int n = 0;
    for (int gy = 1; gy < 6; ++gy) {
        for (int gx = 1; gx < 6; ++gx) {
            const int px = x + w * gx / 6, py = y + h * gy / 6;
            const uint8_t* p = &rgba[(static_cast<std::size_t>(py) * ThumbnailCache::kWidth + px) * 4];
            diff += std::abs(p[0] - 20) + std::abs(p[1] - 22) + std::abs(p[2] - 28);
            ++n;
        }
    }
    return diff / n > 30;
}

// Network folder cards: a mosaic of up to 4 pictures / videos directly in the folder (its largest video
// among them, which also gives the card's resolution), one listing, none for a folder without any;
// remembered on disk until the folder's date changes.
void thumbFolderTests(const Target& t) {
    const std::string tag = "thumbs/" + t.id + ": folder card: ";
    clearThumbDir();
    Browser b;
    if (!navigate(b, t.root)) return;
    std::vector<Browser::Entry> folders;
    for (const Browser::Entry& e : rows(b)) {
        if (e.isDir && e.inShare) folders.push_back(e);
    }
    // What each should show, from the served copy.
    std::map<std::string, std::vector<std::string>> expect;  // folder -> member names
    std::map<std::string, std::string> mainVideo;
    for (const Browser::Entry& f : folders) {
        std::string label = f.label;
        if (!label.empty() && label.back() == '/') label.pop_back();
        expect[f.path] = expectedFolderMembers(t.dir / label, &mainVideo[f.path]);
    }
    // Asks every folder (as App does each frame) until each one with media has all its cells filled and
    // the picture has been steady for a moment, or time is up.
    auto ask = [&](ThumbnailCache& tc, double secs) {
        std::map<std::string, ThumbGot> got;
        const auto t0 = Clock::now();
        auto filledFor = Clock::now();
        bool wasFilled = false;
        while (since(t0) < secs) {
            bool all = true;
            for (const Browser::Entry& f : folders) {
                ThumbGot& g = got[f.path];
                tc.requestRemoteFolder(f.path, f.mtime, true);
                if (tc.get(f.path, g.rgba)) g.pic = true;  // (the mosaic grows as members arrive)
                if (!g.meta) g.meta = tc.getMeta(f.path, g.m);
                const std::vector<std::string>& want = expect[f.path];
                if (want.empty()) {
                    all = all && !g.pic && !g.meta;
                    continue;
                }
                bool full = g.pic && g.meta;
                if (full) {
                    for (std::size_t i = 0; i < want.size() && full; ++i) {
                        full = mosaicCellFilled(g.rgba, static_cast<int>(want.size()), static_cast<int>(i));
                    }
                }
                all = all && full;
            }
            if (all) {
                if (!wasFilled) {
                    wasFilled = true;
                    filledFor = Clock::now();
                } else if (since(filledFor) > 0.4) {
                    break;  // (a moment steady: every member is in)
                }
            } else {
                wasFilled = false;
            }
            nap(20);
        }
        return got;
    };
    ThumbnailCache tc;
    auto got = ask(tc, 90);
    std::vector<std::string> bad;
    int withMedia = 0;
    for (const Browser::Entry& f : folders) {
        const std::vector<std::string>& want = expect[f.path];
        const ThumbGot& g = got[f.path];
        const std::string shows = tc.remoteFolderVideo(f.path);
        if (want.empty()) {
            if (g.pic || g.meta || !shows.empty()) bad.push_back(f.label + ": a picture, but no video in it");
            continue;
        }
        ++withMedia;
        std::string why;
        if (!g.pic) why = "no picture";
        else if (!g.meta) why = "no info";
        else if (!realPicture(g.rgba)) why = "flat picture";
        else if (!endsWith(shows, "/" + mainVideo[f.path])) why = "shows " + shows;
        for (std::size_t i = 0; i < want.size() && why.empty(); ++i) {
            if (!mosaicCellFilled(g.rgba, static_cast<int>(want.size()), static_cast<int>(i))) why = "cell " + std::to_string(i) + " empty";
        }
        // The cell holds that member's own thumbnail (the same picture, cropped the same way).
        for (std::size_t i = 0; i < want.size() && why.empty(); ++i) {
            std::vector<uint8_t> m;
            if (!tc.get(f.path + "/" + want[i], m)) continue;
            if (!mosaicCellIsMember(g.rgba, static_cast<int>(want.size()), static_cast<int>(i), m)) {
                why = "cell " + std::to_string(i) + " is not " + want[i];
            }
        }
        // A layout with a spare cell (3 members in a 2x2): it stays the empty background.
        if (why.empty() && want.size() == 3 && mosaicCellFilled(g.rgba, 3, 3)) why = "the spare cell is filled";
        if (!why.empty()) bad.push_back(f.label + ": " + std::to_string(want.size()) + " members, " + why + ", " + metaText(g) + ", shows " + shows);
    }
    check(bad.empty() && withMedia >= 5, tag + std::to_string(withMedia) + " folders show a mosaic of their largest video with up to 3 more, " +
                                             std::to_string(folders.size() - withMedia) + " without media show none", join(bad, 4));
    const Browser::Entry* lc = findRow(folders, "Long Clips");
    check(lc && got[lc->path].m.width == 3840 && got[lc->path].m.height == 2160, tag + "Long Clips's mosaic carries its 4K video's resolution",
          lc ? metaText(got[lc->path]) : "");
    const int listed = tc.netStats().listed;
    ask(tc, 2);
    check(listed == static_cast<int>(folders.size()) && tc.netStats().listed == listed, tag + "one listing per folder, not repeated (2 s more of asking)",
          std::to_string(listed) + " listings for " + std::to_string(folders.size()) + " folders, then " + std::to_string(tc.netStats().listed - listed));
    // The file's own card uses the same thumbnail (the folder listing and the browser's agree on size and date).
    if (const Browser::Entry* m = findRow(folders, "Movies A (1995)")) {
        Browser mb;
        const std::vector<Browser::Entry> v = videoRows(mb, m->path);
        const int opened = tc.netStats().opened;
        auto g = fetchThumbs(tc, v, 20);
        check(v.size() == 1 && g[v[0].path].pic && tc.netStats().opened == opened, tag + "the video's own card then comes from the disk, nothing opened",
              std::to_string(tc.netStats().opened - opened) + " opened");
    }
    // After a restart: no listing and nothing opened (the folders' dates are the same).
    ThumbnailCache again;
    auto got2 = ask(again, 30);
    int same = 0;
    for (const Browser::Entry& f : folders) same += !expect[f.path].empty() && got2[f.path].pic && got2[f.path].rgba == got[f.path].rgba ? 1 : 0;
    check(same == withMedia && again.netStats().listed == 0 && again.netStats().opened == 0,
          tag + "after a restart: from the disk, no listing, nothing opened",
          std::to_string(same) + " same, " + std::to_string(again.netStats().listed) + " listings, " + std::to_string(again.netStats().opened) + " opened");
    // A folder's mosaic that leaves the memory (the cache cap) is made again from its disk entry: the
    // card must not stay empty for the rest of the session (its note was already used).
    if (const Browser::Entry* m = findRow(folders, "Mosaic Three")) {
        const std::vector<uint8_t>& kept = got2[m->path].rgba;
        const int listed0 = again.netStats().listed, opened0 = again.netStats().opened;
        again.evictForTest(m->path);
        bool back = false;
        std::vector<uint8_t> rgba;
        const auto t0 = Clock::now();
        while (since(t0) < 10) {
            again.requestRemoteFolder(m->path, m->mtime, true);
            if (again.get(m->path, rgba)) {
                back = true;
                break;
            }
            nap(20);
        }
        check(back && rgba == kept && again.netStats().listed == listed0 && again.netStats().opened == opened0,
              tag + "a folder card evicted from memory is made again from the disk (no listing, nothing opened)",
              std::to_string(again.netStats().listed - listed0) + " listings, " +
                  std::to_string(again.netStats().opened - opened0) + " opened");
    }
    // A bigger video added to a folder (its date changes): listed again, the mosaic has both members.
    runAsRoot({"cp", "-p", (t.dir / "Long Clips/long 4k.mp4").string(), (t.dir / "Thumb Change/bigger clip.mp4").string()});
    runAsRoot({"touch", (t.dir / "Thumb Change").string()});
    navigate(b, t.root);
    folders.clear();
    for (const Browser::Entry& e : rows(b)) {
        if (e.isDir && e.inShare && e.label.rfind("Thumb Change", 0) == 0) folders.push_back(e);
    }
    if (!check(folders.size() == 1, tag + "Thumb Change listed again")) return;
    expect[folders[0].path] = expectedFolderMembers(t.dir / "Thumb Change", &mainVideo[folders[0].path]);
    auto got3 = ask(again, 30);
    const ThumbGot& g3 = got3[folders[0].path];
    int cells = 0;
    for (std::size_t i = 0; i < expect[folders[0].path].size(); ++i) {
        cells += g3.pic && mosaicCellFilled(g3.rgba, static_cast<int>(expect[folders[0].path].size()), static_cast<int>(i)) ? 1 : 0;
    }
    check(g3.pic && g3.m.width == 3840 && endsWith(again.remoteFolderVideo(folders[0].path), "/bigger clip.mp4") &&
              again.netStats().listed == 1 && cells == 2,
          tag + "a bigger video added (the folder's date changed): listed again, both in the mosaic",
          metaText(g3) + ", " + std::to_string(cells) + " cells, " + std::to_string(again.netStats().listed) + " listings");
}

// While a network video plays with its cushion the thumbnails come (SMB ones too, from the same server) and the
// video plays on; without a cushion (opening, a seek, a slow link) nothing is read, but what was made before still
// comes from the disk.
void thumbPlaybackTests() {
    const std::string tag = "thumbs/playback: ";
    const Target& src = target(gTargets.front().id);
    clearThumbDir();
    std::vector<Browser::Entry> files;
    for (const Target& t : gTargets) {
        if (t.id == "smb-locked") continue;
        Browser b;
        for (const Browser::Entry& e : videoRows(b, t.root)) {
            if (e.label == "plain.mp4" || e.label == "Tom & Jerry.mkv") files.push_back(e);
        }
    }
    const int all = static_cast<int>(files.size());
    const auto smb = std::count_if(files.begin(), files.end(), [](const Browser::Entry& x) { return x.path.rfind("smb://", 0) == 0; });
    const auto shown = [&](ThumbnailCache& tc) {
        int n = 0;
        for (const Browser::Entry& x : files) {
            std::vector<uint8_t> px;
            n += tc.get(x.path, px) ? 1 : 0;
        }
        return n;
    };
    check(!netplay::busy() && netplay::backgroundMayRead(), tag + "no network video open: not busy, thumbnails may read");
    MediaEngine e;
    e.setMuted(true);
    if (!check(e.open(src.base + "/Long Clips/long h264.mp4"), tag + "a 40 s network video opens (" + src.id + ")", e.lastError())) return;
    e.setPaused(false);
    VideoFrame f;
    auto watch = [&] { e.latestFrame(f); };
    const auto tp = Clock::now();
    while ((e.position() < 0.3 || !netplay::backgroundMayRead()) && since(tp) < 10) watch(), nap(5);
    check(netplay::busy() && netplay::backgroundMayRead(), tag + "it plays with its cushion: busy, and thumbnails may read");
    {
        ThumbnailCache tc;
        const auto t0 = Clock::now();
        const double p0 = e.position();
        double worst = 0.0, last = p0;  // the longest the picture stood still
        auto moved = Clock::now();
        auto g = fetchThumbs(tc, files, 30, true, [&] {
            watch();
            const double p = e.position();
            if (p != last) last = p, moved = Clock::now();
            worst = std::max(worst, since(moved));
        });
        const double took = since(t0), played = e.position() - p0;
        check(shown(tc) == all && smb > 0, tag + "the thumbnails come while it plays, SMB ones too (" + std::to_string(smb) + ")",
              std::to_string(shown(tc)) + " of " + std::to_string(all) + " in " + std::to_string(took) + " s");
        check(std::fabs(played - took) < 0.4 && worst < 0.4, tag + "and the video plays on meanwhile",
              std::to_string(played) + " s played in " + std::to_string(took) + " s, longest still " + std::to_string(worst) + " s");
        // A seek: no cushion until it is read ahead again, then thumbnails again.
        e.seek(20.0);
        const auto ts = Clock::now();
        while (since(ts) < 5 && (!netplay::backgroundMayRead() || std::fabs(e.position() - 20.0) > 3.0)) watch(), nap(5);
        check(netplay::backgroundMayRead(), tag + "after a seek the cushion is back");
    }
    // Paused: the same.
    e.setPaused(true);
    clearThumbDir();
    {
        ThumbnailCache tc;
        fetchThumbs(tc, files, 30, true, watch);
        check(shown(tc) == all, tag + "paused: the thumbnails come", std::to_string(shown(tc)) + " of " + std::to_string(all));
    }
    e.close();
    check(!netplay::busy() && netplay::backgroundMayRead() && netplay::openStreams() == 0, tag + "closed: nothing counted any more");
    // A stream without a cushion: those made before come from the disk, nothing is read from a share.
    netplay::streamOpened();
    check(!netplay::backgroundMayRead(), tag + "a stream that has just opened has no cushion");
    {
        ThumbnailCache tc;
        const auto t0 = Clock::now();
        while (since(t0) < 5 && shown(tc) < all) fetchThumbs(tc, files, 0.2, true);
        check(shown(tc) == all && tc.netStats().opened == 0, tag + "no cushion: thumbnails made before come from the disk",
              std::to_string(shown(tc)) + " of " + std::to_string(all) + ", " + std::to_string(tc.netStats().opened) + " opened");
    }
    clearThumbDir();
    {
        ThumbnailCache tc;
        const auto t0 = Clock::now();
        while (since(t0) < 3) fetchThumbs(tc, files, 0.2, true);
        const int before = tc.netStats().opened;
        check(before == 0 && shown(tc) == 0, tag + "no cushion: nothing is read from a share (3 s)", std::to_string(before) + " opened");
        netplay::cushionOn();
        fetchThumbs(tc, files, 30, true);
        check(shown(tc) == all, tag + "once it has one they come", std::to_string(shown(tc)) + " of " + std::to_string(all));
        netplay::cushionOff();
    }
    netplay::streamClosed();
    // A network video starting while a thumbnail is being made: it stops at its next read (not counted
    // as a failure) and is made once the video is gone. (Caught by watching for the worker to open the
    // file; a thumbnail that finishes before is simply tried again with another cache.)
    {
        const Target& big = target(gTargets.front().id);
        Browser lb;
        const std::vector<Browser::Entry> longs = videoRows(lb, big.base + "/Long Clips");
        const Browser::Entry* k4 = findRow(longs, "long 4k.mp4");
        bool caught = false, cameAfter = false, notFailed = true;
        for (int attempt = 0; k4 && attempt < 8 && !caught; ++attempt) {
            clearThumbDir();
            ThumbnailCache ti;
            ti.requestRemote(k4->path, k4->size, k4->mtime, true);
            const auto t0 = Clock::now();
            while (ti.netStats().opened == 0 && since(t0) < 5) std::this_thread::yield();
            netplay::streamOpened();  // (what MediaEngine's read-ahead reports when a network video opens)
            const auto t1 = Clock::now();
            ThumbnailCache::NetItem it;
            while (!ti.netItem(k4->path, it) && since(t1) < 10) nap(2);
            caught = it.result == 4;
            notFailed = notFailed && ti.netStats().failed == 0;
            if (caught) {
                // Still asked for while the video is open: nothing more is read.
                const int opened = ti.netStats().opened;
                for (int i = 0; i < 50; ++i) {
                    ti.requestRemote(k4->path, k4->size, k4->mtime, true);
                    netplay::noteRead();
                    nap(20);
                }
                caught = ti.netStats().opened == opened;
            }
            netplay::streamClosed();
            if (caught) {
                auto g = fetchThumbs(ti, {*k4}, 30);
                cameAfter = g[k4->path].pic;
            }
        }
        if (!k4) skip(tag + "a thumbnail being made stops when a network video starts", "Long Clips not listed");
        else check(caught && cameAfter && notFailed, tag + "a thumbnail being made stops when a network video starts, and is made after it",
                   std::string(caught ? "stopped" : "never caught in the middle") + (cameAfter ? ", made afterwards" : "") + (notFailed ? "" : ", counted as failed"));
    }
}

// A thumbnail that is cut short by a jump in the playing video goes on from what it had read.
void thumbResumeTests() {
    const std::string tag = "thumbs/resume: ";
    for (const char* id : {"smb-secure", "sftp", "dav"}) {
        const auto t = std::find_if(gTargets.begin(), gTargets.end(), [&](const Target& x) { return x.id == id; });
        if (t == gTargets.end()) continue;
        Browser lb;
        const std::vector<Browser::Entry> longs = videoRows(lb, t->base + "/Long Clips");
        const Browser::Entry* k4 = findRow(longs, "long 4k.mp4");
        if (!k4) {
            skip(tag + id, "Long Clips not listed");
            continue;
        }
        int64_t whole = 0;
        std::vector<uint8_t> want;
        {
            clearThumbDir();
            ThumbnailCache tc;
            fetchThumbs(tc, {*k4}, 30);
            ThumbnailCache::NetItem it;
            if (tc.netItem(k4->path, it)) whole = it.bytes;
            tc.get(k4->path, want);
        }
        int64_t first = 0, rest = 0;
        bool same = false;
        for (int attempt = 0; attempt < 40 && first == 0; ++attempt) {
            clearThumbDir();
            ThumbnailCache tc;
            tc.requestRemote(k4->path, k4->size, k4->mtime, true);
            const auto t0 = Clock::now();
            while (tc.netStats().opened == 0 && since(t0) < 5) std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1 + attempt));
            netplay::streamOpened();
            ThumbnailCache::NetItem it;
            for (const auto t1 = Clock::now(); !tc.netItem(k4->path, it) && since(t1) < 10;) nap(1);
            netplay::streamClosed();
            if (it.result != 4 || it.bytes <= 0) continue;
            first = it.bytes;
            fetchThumbs(tc, {*k4}, 30);
            std::vector<uint8_t> px;
            same = tc.get(k4->path, px) && px == want;
            if (tc.netItem(k4->path, it)) rest = it.bytes;
        }
        check(first > 0 && same && whole > 0 && first + rest <= whole + (64 << 10), tag + id + ": cut short, it goes on where it was",
              std::to_string(first / 1024) + " KiB, then " + std::to_string(rest / 1024) + "; in one go " + std::to_string(whole / 1024));
    }
}

// A video that is still opening is dropped for another one (quick taps on the filmstrip), at any moment of its open:
// the engine is free again soon, nothing stays counted, and the next video opens and plays.
void dropOpenTests(const Target& t) {
    const std::string tag = "play/" + t.id + ": ";
    const std::string first = t.base + "/Long Clips/long 4k.mp4", second = t.base + "/Long Clips/long h264.mp4";
    MediaEngine e;
    e.setMuted(true);
    int dropped = 0, rounds = 0, cancelled = 0;
    bool plays = true, counted = true;
    double slowest = 0.0;
    std::string why;
    for (const int ms : {0, 3, 8, 15, 25, 40, 70, 120}) {
        e.resetAbort();
        bool ok = false;
        std::thread opener([&] { ok = e.open(first); });
        nap(ms);
        const auto t0 = Clock::now();
        const bool drop = e.withdrawOpen();
        opener.join();
        ++rounds;
        dropped += drop ? 1 : 0;
        cancelled += drop && !ok ? 1 : 0;
        slowest = std::max(slowest, since(t0));
        e.close();
        counted = counted && netplay::openStreams() == 0;
        e.resetAbort();
        if (!e.open(second)) {
            plays = false;
            why = e.lastError();
            continue;
        }
        e.setPaused(false);
        VideoFrame f;
        const auto t1 = Clock::now();
        while (e.position() < 0.2 && since(t1) < 8) e.latestFrame(f), nap(5);
        plays = plays && e.position() >= 0.2 && e.width() > 0;
        e.close();
    }
    check(dropped > 0 && cancelled > 0 && slowest < 2.0, tag + "a video that is still opening is dropped at once",
          std::to_string(dropped) + " of " + std::to_string(rounds) + " dropped, " + std::to_string(cancelled) + " while reading, slowest " +
              std::to_string(slowest) + " s");
    check(plays && counted, tag + "and the next one opens and plays", why);
}

// The worker's queue: a queued file nobody asks for any more (the folder was left) is dropped after 10 s;
// an unreadable file is not read again until it changes; the SSH connection kept for the next SFTP
// thumbnail is closed after 20 s without work.
int sshDisconnects() {
    nap(250);
    std::ifstream in(C.sshLog);
    std::string line;
    int n = 0;
    while (std::getline(in, line)) n += contains(line, "Close session: user " + C.user + " ") ? 1 : 0;
    return n;
}
void thumbQueueTests(bool withSftp) {
    const std::string tag = "thumbs/queue: ";
    const Target& d = target("dav");
    {
        clearThumbDir();
        Browser b;
        const std::vector<Browser::Entry> top = videoRows(b, d.root);
        const Browser::Entry* left = findRow(top, "plain.mp4");
        const Browser::Entry* still = findRow(top, "with space.mp4");
        if (check(left && still, tag + "two videos listed")) {
            ThumbnailCache tc;
            netplay::streamOpened();  // (the worker waits: a network video "plays")
            tc.requestRemote(left->path, left->size, left->mtime);
            const auto t0 = Clock::now();
            while (since(t0) < 11) {
                tc.requestRemote(still->path, still->size, still->mtime);  // (still listed: asked every frame)
                netplay::noteRead();
                nap(50);
            }
            netplay::streamClosed();
            auto g = fetchThumbs(tc, {*still}, 20, false);
            nap(500);
            std::vector<uint8_t> px;
            check(g[still->path].pic && !tc.get(left->path, px) && tc.netStats().opened == 1,
                  tag + "a queued file not asked for in 10 s (folder left) is dropped; one still listed is made",
                  std::to_string(tc.netStats().opened) + " opened");
        }
    }
    {
        const fs::path junk = fs::path(C.dir) / "not-a-video.bin";
        std::ofstream(junk) << std::string(200000, 'x');
        const fs::path file = d.dir / "not a video.mp4";
        runAsRoot({"cp", junk.string(), file.string()});
        runAsRoot({"chmod", "644", file.string()});
        Browser b;
        std::vector<Browser::Entry> v;
        auto list = [&] {
            v.clear();
            navigate(b, d.root);
            for (const Browser::Entry& e : rows(b)) {
                if (e.label == "not a video.mp4") v.push_back(e);
            }
        };
        list();
        if (check(v.size() == 1, tag + "an unreadable file is listed")) {
            ThumbnailCache tc;
            fetchThumbs(tc, v, 3);
            ThumbnailCache::NetItem it;
            const bool failed = tc.netItem(v[0].path, it) && it.result == 3 && tc.netStats().failed == 1;
            fetchThumbs(tc, v, 2);
            check(failed && tc.netStats().opened == 1, tag + "an unreadable file: tried once, not again while it is the same (5 s of asking)",
                  std::to_string(tc.netStats().opened) + " opened");
            runAsRoot({"touch", "-d", "2022-02-02 10:00:00 UTC", file.string()});
            list();
            if (v.size() == 1) fetchThumbs(tc, v, 3);
            check(v.size() == 1 && tc.netStats().opened == 2, tag + "an unreadable file that changed is tried again",
                  std::to_string(tc.netStats().opened) + " opened");
        }
        runAsRoot({"rm", "-f", file.string()});
        std::error_code ec;
        fs::remove(junk, ec);
    }
    if (withSftp) {
        const Target& s = target("sftp");
        saveLogin(s);
        clearThumbDir();
        Browser b;
        std::vector<Browser::Entry> three = videoRows(b, s.root);
        if (three.size() > 3) three.resize(3);
        remoteDropIdleConns();  // (one kept by an earlier check)
        const int before = sshDisconnects();
        ThumbnailCache tc;
        auto g = fetchThumbs(tc, three, 30);
        int pics = 0;
        for (auto& kv : g) pics += kv.second.pic ? 1 : 0;
        const int afterWork = sshDisconnects();
        nap(23000);
        const int afterIdle = sshDisconnects();
        check(pics == 3 && afterWork == before && afterIdle == before + 1,
              tag + "SFTP: the connection kept for the next thumbnail is closed after 20 s without work",
              std::to_string(afterWork - before) + " closed while working, " + std::to_string(afterIdle - afterWork) + " after 23 s idle");
    }
}

// A server on 127.0.0.1 that stops answering: `http` serves `file` over HTTP ranges (HEAD, GET) up to byte
// `stallAt` (a range reaching past it is answered short), and a request from there on gets no answer until
// it is stopped; without `http` it takes the
// connection and never answers at all (an SMB server that hangs). Stopped, every connection closes.
struct StallServer {
    bool http = false;
    std::string file;
    int64_t stallAt = 0;
    int headDelayMs = 0;  // a HEAD is answered this late (a slow connect / login)
    int trickleBps = 0;   // bodies are sent at this many bytes a second (a very slow link)
    int port = 0;
    int lfd = -1;
    std::atomic<bool> stop{false};
    std::atomic<int> conns{0};
    std::atomic<int> stalled{0};  // requests held
    std::mutex mu;
    std::vector<int> fds;
    std::vector<std::thread> threads;
    std::thread acceptor;

    bool start() {
        lfd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        if (lfd < 0 || ::bind(lfd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(lfd, 16) != 0 ||
            ::getsockname(lfd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
            return false;
        }
        port = ntohs(a.sin_port);
        acceptor = std::thread([this] {
            while (!stop.load()) {
                pollfd p{lfd, POLLIN, 0};
                if (::poll(&p, 1, 100) <= 0) continue;
                const int fd = ::accept(lfd, nullptr, nullptr);
                if (fd < 0) continue;
                ++conns;
                std::lock_guard<std::mutex> lk(mu);
                fds.push_back(fd);
                threads.emplace_back([this, fd] { serve(fd); });
            }
        });
        return true;
    }
    void hang() {
        ++stalled;
        while (!stop.load()) nap(20);
    }
    bool sendAll(int fd, const char* p, std::size_t n) {
        while (n > 0) {
            const ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL);
            if (w <= 0) return false;
            p += w;
            n -= static_cast<std::size_t>(w);
        }
        return true;
    }
    void serve(int fd) {
        if (!http) return hang();
        std::ifstream in(file, std::ios::binary);
        in.seekg(0, std::ios::end);
        const int64_t size = static_cast<int64_t>(in.tellg());
        std::string req;
        char buf[4096];
        while (!stop.load()) {
            const std::size_t end = req.find("\r\n\r\n");
            if (end == std::string::npos) {
                pollfd p{fd, POLLIN, 0};
                if (::poll(&p, 1, 100) <= 0) continue;
                const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
                if (r <= 0) return;
                req.append(buf, static_cast<std::size_t>(r));
                continue;
            }
            const std::string head = req.substr(0, end);
            req.erase(0, end + 4);
            int64_t from = 0, to = size - 1;
            bool ranged = false;
            if (const std::size_t r = head.find("Range: bytes="); r != std::string::npos) {
                ranged = true;
                from = std::atoll(head.c_str() + r + 13);
                const std::size_t dash = head.find('-', r + 13);
                if (dash != std::string::npos && std::isdigit(static_cast<unsigned char>(head[dash + 1]))) {
                    to = std::min<int64_t>(size - 1, std::atoll(head.c_str() + dash + 1));
                }
            }
            if (from >= stallAt && head.rfind("HEAD", 0) != 0) return hang();
            // (A range past the stall is answered short, as a server may: the reader asks again from there.)
            to = std::min(to, stallAt - 1);
            ranged = ranged || to < size - 1;
            std::ostringstream h;
            if (head.rfind("HEAD", 0) == 0 && headDelayMs > 0) {
                const auto t0 = std::chrono::steady_clock::now();
                while (!stop.load() && std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(headDelayMs)) nap(10);
            }
            if (head.rfind("HEAD", 0) == 0) {
                h << "HTTP/1.1 200 OK\r\nContent-Length: " << size << "\r\nAccept-Ranges: bytes\r\n\r\n";
                if (!sendAll(fd, h.str().data(), h.str().size())) return;
                continue;
            }
            h << (ranged ? "HTTP/1.1 206 Partial Content\r\n" : "HTTP/1.1 200 OK\r\n") << "Content-Length: " << (to - from + 1)
              << "\r\nAccept-Ranges: bytes\r\n";
            if (ranged) h << "Content-Range: bytes " << from << "-" << to << "/" << size << "\r\n";
            h << "\r\n";
            if (!sendAll(fd, h.str().data(), h.str().size())) return;
            in.clear();
            in.seekg(from);
            for (int64_t pos = from; pos <= to;) {
                const int64_t piece = trickleBps > 0 ? std::max(1, trickleBps / 10) : static_cast<int64_t>(sizeof(buf));
                const int64_t n = std::min<int64_t>(std::min<int64_t>(static_cast<int64_t>(sizeof(buf)), piece), to - pos + 1);
                in.read(buf, n);
                if (stop.load() || !sendAll(fd, buf, static_cast<std::size_t>(n))) return;
                pos += n;
                if (trickleBps > 0) nap(100);
            }
        }
    }
    // Gone: every connection ends and new ones are refused (a reader trying again fails at once).
    void end() {
        stop.store(true);
        if (acceptor.joinable()) acceptor.join();
        if (lfd >= 0) ::close(lfd);
        lfd = -1;
        std::lock_guard<std::mutex> lk(mu);
        for (int fd : fds) ::shutdown(fd, SHUT_RDWR);
    }
    ~StallServer() {
        end();
        for (std::thread& t : threads) t.join();
        for (int fd : fds) ::close(fd);
    }
};

// A network video whose server stops sending: while it waits for data (a read that does not come back,
// then the decoder waiting on an empty buffer) it is still buffering, so no thumbnail starts.
void thumbStallTests() {
    const std::string tag = "thumbs/stall: ";
    const Target& src = target(gTargets.front().id);
    std::vector<Browser::Entry> files;
    {
        Browser b;
        for (const Browser::Entry& e : videoRows(b, target("dav").root)) {
            if (e.label == "plain.mp4" || e.label == "Tom & Jerry.mkv") files.push_back(e);
        }
    }
    // The hook itself: a read in progress is busy however long it takes.
    {
        netplay::streamOpened();
        netplay::waitBegin();
        nap(3300);
        const bool during = netplay::busy();
        netplay::waitEnd();
        const bool justAfter = netplay::busy();
        netplay::streamClosed();
        check(during && justAfter && !netplay::busy(), tag + "netplay::busy() holds through a read that takes 3.3 s");
    }
    clearThumbDir();
    StallServer srv;
    srv.http = true;
    srv.file = (src.dir / "Long Clips" / "long h264.mp4").string();
    srv.stallAt = 1'500'000;  // (about 4 s of the video, header included)
    if (!check(fs::exists(srv.file) && srv.start(), tag + "a server that stops after 1.5 MB starts")) return;
    MediaEngine e;
    e.setMuted(true);
    if (!check(e.open("dav://127.0.0.1:" + std::to_string(srv.port) + "/stall.mp4"), tag + "a network video opens from it", e.lastError())) return;
    e.setPaused(false);
    VideoFrame f;
    auto watch = [&] { e.latestFrame(f); };
    ThumbnailCache tc;
    const auto t0 = Clock::now();
    bool busyAll = true;
    while (since(t0) < 12) {
        fetchThumbs(tc, files, 0.2, true, watch);
        busyAll = busyAll && netplay::busy() && !netplay::backgroundMayRead();
    }
    check(busyAll && tc.netStats().opened == 0, tag + "the server stops sending (a stalled read, then an empty buffer): busy, nothing fetched in 12 s",
          std::string(busyAll ? "busy" : "went idle") + ", " + std::to_string(tc.netStats().opened) + " opened");
    srv.end();  // (the server goes: the stalled read ends, the video can close)
    e.close();
    auto g = fetchThumbs(tc, files, 30);
    int after = 0;
    for (auto& kv : g) after += kv.second.pic ? 1 : 0;
    check(after == static_cast<int>(files.size()), tag + "closed: the thumbnails come", std::to_string(after) + " of " + std::to_string(files.size()));
}

// A network video that takes a while to open (a slow connect / login: the server answers its first
// request after 2.5 s): it counts as busy from before the open, so no thumbnail starts meanwhile (and one
// being made gives way); a failed open leaves nothing counted.
void thumbOpeningTests() {
    const std::string tag = "thumbs/opening: ";
    const Target& src = target(gTargets.front().id);
    std::vector<Browser::Entry> files;
    {
        Browser b;
        for (const Browser::Entry& e : videoRows(b, target("dav").root)) {
            if (e.label == "plain.mp4" || e.label == "Tom & Jerry.mkv") files.push_back(e);
        }
    }
    clearThumbDir();
    StallServer srv;
    srv.http = true;
    srv.file = (src.dir / "Long Clips" / "long h264.mp4").string();
    srv.stallAt = 1LL << 40;  // (never stalls)
    srv.headDelayMs = 2500;
    if (!check(fs::exists(srv.file) && srv.start(), tag + "a server that answers after 2.5 s starts")) return;
    ThumbnailCache tc;
    MediaEngine e;
    e.setMuted(true);
    std::atomic<bool> done{false};
    bool opened = false;
    std::thread opener([&] {
        opened = e.open("dav://127.0.0.1:" + std::to_string(srv.port) + "/slow.mp4");
        done.store(true);
    });
    const auto t0 = Clock::now();
    while (srv.conns.load() == 0 && since(t0) < 5) nap(5);
    bool busyAll = true;
    while (!done.load() && since(t0) < 2.2) {
        fetchThumbs(tc, files, 0.1, true);
        busyAll = busyAll && netplay::busy();
    }
    const int fetched = tc.netStats().opened;
    opener.join();
    check(busyAll && fetched == 0, tag + "while a network video opens (2.5 s): busy, nothing fetched",
          std::string(busyAll ? "busy" : "not busy") + ", " + std::to_string(fetched) + " opened");
    check(opened && netplay::openStreams() == 1, tag + "it opens and counts as one stream", e.lastError() + ", " + std::to_string(netplay::openStreams()));
    e.close();
    check(netplay::openStreams() == 0 && !netplay::busy(), tag + "closed: no stream counted", std::to_string(netplay::openStreams()));
    // A failed open (nothing listens there): nothing stays counted.
    {
        MediaEngine bad;
        const bool ok = bad.open("dav://127.0.0.1:1/none.mp4");
        check(!ok && netplay::openStreams() == 0 && !netplay::busy(), tag + "a failed open leaves no stream counted",
              std::to_string(netplay::openStreams()));
    }
    srv.end();
}

// Local and network thumbnails side by side: network cards do not wait behind local files nobody asks for
// any more (a local folder that was left), visible local cards still go first, and the two workers never
// decode at the same time.
void thumbLocalTests() {
    const std::string tag = "thumbs/local: ";
    const Target& src = target(gTargets.front().id);
    const fs::path k4 = src.dir / "Long Clips" / "long 4k.mp4";
    const fs::path dir = fs::path(C.dir) / "local-clips";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    constexpr int kN = 400;  // (~25 s of local decoding here)
    std::vector<std::string> locals;
    for (int i = 0; i < kN; ++i) {
        const fs::path l = dir / ("k" + std::to_string(i) + ".mp4");
        fs::create_symlink(k4, l, ec);
        locals.push_back(l.string());
    }
    std::vector<Browser::Entry> files;
    {
        Browser b;
        for (const Browser::Entry& e : videoRows(b, target("dav").root)) {
            if (e.label == "plain.mp4" || e.label == "Tom & Jerry.mkv") files.push_back(e);
        }
    }
    if (!check(fs::exists(k4) && files.size() == 2, tag + "local copies of the 4K clip and two network videos")) return;
    clearThumbDir();
    {
        ThumbnailCache tc;
        for (const std::string& l : locals) tc.request(l);  // (asked for once: a folder that was left)
        const auto t0 = Clock::now();
        auto g = fetchThumbs(tc, files, 40);
        const double took = since(t0);
        int pics = 0;
        for (auto& kv : g) pics += kv.second.pic ? 1 : 0;
        const int madeThen = tc.netStats().localMade;
        check(pics == 2 && took < 5, tag + "network cards do not wait behind " + std::to_string(kN) + " local files asked for once",
              std::to_string(took).substr(0, 4) + " s, " + std::to_string(madeThen) + " local made by then");
        while (since(t0) < 13 && tc.netStats().localMade + tc.netStats().localDropped < kN) nap(100);
        const ThumbnailCache::NetStats st = tc.netStats();
        check(st.localDropped > 0 && st.localMade < kN, tag + "queued local files not asked for in 10 s are dropped",
              std::to_string(st.localMade) + " made, " + std::to_string(st.localDropped) + " dropped");
        check(st.maxDecodes == 1, tag + "a local and a network thumbnail are never decoded at the same time", std::to_string(st.maxDecodes) + " at once");
    }
    clearThumbDir();
    {
        // Visible local cards (asked for each frame with high priority): the network worker waits for them.
        ThumbnailCache tc;
        const std::vector<std::string> visible(locals.begin(), locals.begin() + 12);
        int madeAtFirstOpen = -1;
        const auto t0 = Clock::now();
        while (since(t0) < 40) {
            for (const std::string& l : visible) tc.request(l, true);
            for (const Browser::Entry& e : files) tc.requestRemote(e.path, e.size, e.mtime, true);
            const ThumbnailCache::NetStats st = tc.netStats();
            if (madeAtFirstOpen < 0 && st.opened > 0) madeAtFirstOpen = st.localMade;
            std::vector<uint8_t> px;
            if (st.made == 2 && st.localMade == 12) break;
            nap(15);
        }
        const ThumbnailCache::NetStats st = tc.netStats();
        check(madeAtFirstOpen == 12 && st.made == 2, tag + "12 visible local cards first, then the network ones",
              std::to_string(madeAtFirstOpen) + " local made when the first network file was opened");
        check(st.maxDecodes == 1, tag + "never two decodes at once (visible local cards)", std::to_string(st.maxDecodes) + " at once");
    }
    // A big local backlog that is still listed (asked for each frame) and network cards: they take turns,
    // one decode at a time.
    clearThumbDir();
    {
        ThumbnailCache tc;
        const auto t0 = Clock::now();
        bool netDone = false;
        while (since(t0) < 40 && !netDone) {
            for (const std::string& l : locals) tc.request(l);
            for (const Browser::Entry& e : files) tc.requestRemote(e.path, e.size, e.mtime);
            netDone = tc.netStats().made == 2;
            nap(15);
        }
        const ThumbnailCache::NetStats st = tc.netStats();
        check(netDone && st.localMade < kN && st.maxDecodes == 1, tag + "a listed local backlog: network cards get their turn, one decode at a time",
              std::to_string(since(t0)).substr(0, 4) + " s, " + std::to_string(st.localMade) + " local made meanwhile, " + std::to_string(st.maxDecodes) + " at once");
    }
    fs::remove_all(dir, ec);
    clearThumbDir();
}

// A server so slow that a thumbnail runs past its deadline: given up, tried again once after the retry
// wait, then left alone until the file changes (deadline and retry shortened for the test).
void thumbDeadlineTests() {
    const std::string tag = "thumbs/deadline: ";
    const Target& src = target(gTargets.front().id);
    StallServer srv;
    srv.http = true;
    srv.file = (src.dir / "Long Clips" / "long 4k.mp4").string();
    srv.stallAt = 1LL << 40;
    srv.trickleBps = 100'000;
    if (!check(fs::exists(srv.file) && srv.start(), tag + "a server that sends 100 kB/s starts")) return;
    const std::string uri = "dav://127.0.0.1:" + std::to_string(srv.port) + "/slow 4k.mp4";
    const long long size = static_cast<long long>(fs::file_size(srv.file));
    clearThumbDir();
    ThumbnailCache tc;
    tc.setNetTimingForTest(2500, 1500);
    auto askUntil = [&](long long mtime, double sec, const std::function<bool()>& done) {
        const auto t0 = Clock::now();
        while (since(t0) < sec && !done()) {
            tc.requestRemote(uri, size, mtime, true);
            nap(20);
        }
        return since(t0);
    };
    const double first = askUntil(1, 20, [&] { return tc.netStats().failed >= 1; });
    ThumbnailCache::NetItem it;
    tc.netItem(uri, it);
    check(tc.netStats().failed == 1 && it.result == 3 && first < 8, tag + "a thumbnail past its deadline is given up (counted as failed)",
          std::to_string(first).substr(0, 4) + " s, result " + std::to_string(it.result));
    const double second = askUntil(1, 20, [&] { return tc.netStats().failed >= 2; });
    check(tc.netStats().opened == 2 && second >= 1.0, tag + "it is tried again after the retry wait", std::to_string(tc.netStats().opened) + " opened");
    askUntil(1, 5, [] { return false; });
    check(tc.netStats().opened == 2, tag + "past the deadline twice at the same size and date: not tried again (5 s of asking)",
          std::to_string(tc.netStats().opened) + " opened");
    askUntil(2, 10, [&] { return tc.netStats().opened >= 3; });
    check(tc.netStats().opened == 3, tag + "changed (other date): tried again", std::to_string(tc.netStats().opened) + " opened");
    tc.setNetTimingForTest(30'000, 5 * 60'000);
}

// The decode slot the two workers share: a network step that waits for a long local decode is not
// charged for the wait (deadline), a network step never holds the slot while it waits for the server (a
// visible local card would wait for a stalled one), and a file in which nothing counts as a keyframe
// still gets its picture. (The long local decode: a named pipe the local worker reads from until the
// test closes it.)
void thumbSlotTests() {
    const std::string tag = "thumbs/slot: ";
    const Target& src = target(gTargets.front().id);
    const fs::path noIdr = fs::path(C.dir) / "media" / "noidr.ts";
    const fs::path k4 = src.dir / "Long Clips" / "long 4k.mp4";
    std::vector<Browser::Entry> files;
    {
        Browser b;
        for (const Browser::Entry& e : videoRows(b, target("dav").root)) {
            if (e.label == "plain.mp4") files.push_back(e);
        }
    }
    if (!check(fs::exists(noIdr) && fs::exists(k4) && files.size() == 1, tag + "the no-keyframe TS, the 4K clip and a network video")) return;
    std::error_code ec;

    // 1. A long local decode while a network thumbnail waits for the slot (deadline 2.5 s, the local
    // decode 6 s).
    {
        const fs::path fifo = fs::path(C.dir) / "slow-local.mp4";
        fs::remove(fifo, ec);
        const bool made = ::mkfifo(fifo.c_str(), 0600) == 0;
        const int holder = made ? ::open(fifo.c_str(), O_RDWR | O_CLOEXEC) : -1;  // (readers block, never see EOF)
        if (check(holder >= 0, tag + "a named pipe as a slow local file")) {
            clearThumbDir();
            ThumbnailCache tc;
            tc.setNetTimingForTest(2500, 60'000);
            tc.request(fifo.string());  // (a background file: the network worker starts meanwhile)
            nap(300);
            const auto t0 = Clock::now();
            bool closed = false;
            double took = -1;
            while (since(t0) < 20) {
                if (!closed && since(t0) > 6) {
                    ::close(holder);
                    closed = true;
                }
                tc.requestRemote(files[0].path, files[0].size, files[0].mtime, true);
                const ThumbnailCache::NetStats st = tc.netStats();
                if (st.made + st.failed > 0) {
                    took = since(t0);
                    break;
                }
                nap(20);
            }
            if (!closed) ::close(holder);
            // (A reader still blocked in open() gets EOF now.)
            for (int i = 0; i < 5; ++i) {
                const int w = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
                if (w >= 0) ::close(w);
                nap(20);
            }
            const ThumbnailCache::NetStats st = tc.netStats();
            check(st.made == 1 && st.failed == 0 && took >= 5.5,
                  tag + "a network thumbnail waiting 6 s for a local decode is not past its 2.5 s deadline",
                  std::to_string(st.made) + " made, " + std::to_string(st.failed) + " failed after " + std::to_string(took).substr(0, 4) + " s");
        }
        fs::remove(fifo, ec);
    }

    // 2. A server that stalls while FFmpeg probes a TS (no duration in its header: the probe reads on, and
    // to the end for the duration); meanwhile a visible local card comes.
    {
        StallServer srv;
        srv.http = true;
        srv.file = noIdr.string();
        srv.stallAt = 400'000;
        if (check(srv.start(), tag + "a server that stalls 400 kB into a TS starts")) {
            const std::string uri = "dav://127.0.0.1:" + std::to_string(srv.port) + "/stall probe.ts";
            const long long size = static_cast<long long>(fs::file_size(noIdr));
            const fs::path dir = fs::path(C.dir) / "local-slot";
            fs::remove_all(dir, ec);
            fs::create_directories(dir, ec);
            const std::string local = (dir / "visible.mp4").string();
            fs::create_symlink(k4, local, ec);
            clearThumbDir();
            ThumbnailCache tc;
            tc.setNetTimingForTest(10'000, 60'000);
            auto t0 = Clock::now();
            while (since(t0) < 8 && srv.stalled.load() == 0) {
                tc.requestRemote(uri, size, 1, true);
                nap(20);
            }
            const bool stalled = srv.stalled.load() > 0;
            nap(300);
            t0 = Clock::now();
            std::vector<uint8_t> px;
            double took = -1;
            while (since(t0) < 15) {
                tc.request(local, true);
                tc.requestRemote(uri, size, 1, true);
                if (tc.get(local, px)) {
                    took = since(t0);
                    break;
                }
                nap(15);
            }
            const ThumbnailCache::NetStats st = tc.netStats();
            check(stalled && took >= 0 && took < 3 && st.made == 0 && st.failed == 0,
                  tag + "a visible local card does not wait for a server stalled during the stream probe",
                  std::string(stalled ? "" : "never stalled, ") + std::to_string(took).substr(0, 4) + " s, network: " +
                      std::to_string(st.made) + " made, " + std::to_string(st.failed) + " failed meanwhile");
            check(st.maxDecodes == 1, tag + "still one decode at a time", std::to_string(st.maxDecodes) + " at once");
            srv.end();
        }
        fs::remove_all(fs::path(C.dir) / "local-slot", ec);
    }

    // 3. Nothing in it counts as a keyframe (I pictures that are not IDR, no recovery point): a picture
    // all the same, local and over the network.
    {
        clearThumbDir();
        ThumbnailCache tc;
        std::vector<uint8_t> px;
        const auto t0 = Clock::now();
        bool got = false;
        while (since(t0) < 15 && !(got = tc.get(noIdr.string(), px))) {
            tc.request(noIdr.string(), true);
            nap(15);
        }
        check(got && px.size() == static_cast<size_t>(ThumbnailCache::kWidth) * ThumbnailCache::kHeight * 4,
              tag + "a local TS without keyframes gets a thumbnail", std::to_string(since(t0)).substr(0, 4) + " s");
        StallServer srv;
        srv.http = true;
        srv.file = noIdr.string();
        srv.stallAt = 1LL << 40;
        if (check(srv.start(), tag + "a server for the TS without keyframes starts")) {
            const std::string uri = "dav://127.0.0.1:" + std::to_string(srv.port) + "/no keyframes.ts";
            const long long size = static_cast<long long>(fs::file_size(noIdr));
            const auto t1 = Clock::now();
            bool netGot = false;
            while (since(t1) < 30 && !netGot) {
                tc.requestRemote(uri, size, 1, true);
                netGot = tc.get(uri, px);
                if (!netGot && tc.netStats().failed > 0) break;
                nap(20);
            }
            ThumbnailCache::NetItem it;
            tc.netItem(uri, it);
            check(netGot, tag + "over the network too",
                  std::to_string(it.seconds).substr(0, 4) + " s, " + std::to_string(it.bytes / 1024) + " KiB of " +
                      std::to_string(size / 1024) + ", result " + std::to_string(it.result));
            srv.end();
        }
    }
    clearThumbDir();
}

// The disk cache: network thumbnails not shown for 30 days go, and all of them together stay under 1 GB
// (the least recently shown go first); local ones keep their own rules. (Fake entries: sparse files.)
void thumbDiskTests() {
    const std::string tag = "thumbs/disk: ";
    const Target& d = target("dav");
    clearThumbDir();
    std::vector<Browser::Entry> files;
    {
        Browser b;
        for (const Browser::Entry& e : videoRows(b, d.root)) {
            if (e.label == "plain.mp4") files.push_back(e);
        }
    }
    if (!check(files.size() == 1, tag + "a network video listed")) return;
    {
        ThumbnailCache tc;
        fetchThumbs(tc, files, 30);
    }
    std::string metaTemplate;
    for (const auto& de : fs::directory_iterator(thumbDir())) {
        if (de.path().extension() == ".meta") metaTemplate = readFile(de.path());
    }
    const std::string& uri = files[0].path;
    if (!check(metaTemplate.size() > uri.size() && endsWith(metaTemplate, uri), tag + "a network thumbnail's record names its address")) return;
    const std::string header = metaTemplate.substr(0, metaTemplate.size() - uri.size());
    const fs::path td = thumbDir();
    const auto now = fs::file_time_type::clock::now();
    auto fake = [&](const std::string& name, const std::string& source, fs::file_time_type when) {
        const fs::path rgba = td / (name + ".rgba");
        std::ofstream(rgba).close();
        fs::resize_file(rgba, static_cast<std::uintmax_t>(ThumbnailCache::kWidth) * ThumbnailCache::kHeight * 4);
        std::ofstream(td / (name + ".meta"), std::ios::binary) << header << source;
        fs::last_write_time(rgba, when);
        fs::last_write_time(td / (name + ".meta"), when);
    };
    using namespace std::chrono_literals;
    constexpr int kN = 3300;  // x 324 KiB: ~1.02 GiB
    for (int i = 0; i < kN; ++i) fake("nt-cap-" + std::to_string(i), uri + "/" + std::to_string(i), now - std::chrono::minutes(kN - i));
    fake("nt-old-net", uri + "/old", now - 40 * 24h);
    fake("nt-old-local", (target("dav").dir / "plain.mp4").string(), now - 40 * 24h);
    {
        ThumbnailCache tc;  // (the worker prunes the cache once at its start)
        const auto t0 = Clock::now();
        while (since(t0) < 30 && fs::exists(td / "nt-cap-0.rgba")) nap(50);
        nap(500);
    }
    std::uintmax_t netBytes = 0;
    int caps = 0;
    for (const auto& de : fs::directory_iterator(td)) {
        const std::string n = de.path().filename().string();
        if (n.rfind("nt-old-local", 0) == 0) continue;
        if (de.path().extension() == ".rgba" || de.path().extension() == ".meta" || de.path().extension() == ".dir") netBytes += fs::file_size(de.path());
        if (n.rfind("nt-cap-", 0) == 0 && de.path().extension() == ".rgba") ++caps;
    }
    check(!fs::exists(td / "nt-old-net.rgba") && !fs::exists(td / "nt-old-net.meta"), tag + "a network thumbnail not shown for 40 days is removed");
    check(fs::exists(td / "nt-old-local.rgba"), tag + "a local one of the same age stays (its file is there)");
    check(netBytes <= (1ull << 30) && !fs::exists(td / "nt-cap-0.rgba") && fs::exists(td / ("nt-cap-" + std::to_string(kN - 1) + ".rgba")) && caps > kN - 200,
          tag + "network thumbnails over 1 GB: the least recently shown are removed down to 1 GB",
          std::to_string(netBytes >> 20) + " MB left, " + std::to_string(caps) + " of " + std::to_string(kN) + " kept");
    clearThumbDir();
}

// A folder card's note (which video it shows) older than a day is listed again: a folder's date does not
// change when a file in it is replaced in place.
void thumbFolderRelistTests() {
    const std::string tag = "thumbs/folder note: ";
    const Target& d = target("dav");
    clearThumbDir();
    Browser b;
    navigate(b, d.root);
    const std::vector<Browser::Entry> top = rows(b);
    const Browser::Entry* folder = findRow(top, "Long Clips");
    if (!check(folder != nullptr, tag + "Long Clips is listed")) return;
    const Browser::Entry f = *folder;
    auto card = [&](ThumbnailCache& tc) {
        const auto t0 = Clock::now();
        std::vector<uint8_t> px;
        while (since(t0) < 30 && !tc.get(f.path, px)) {
            tc.requestRemoteFolder(f.path, f.mtime, true);
            nap(20);
        }
        return !px.empty();
    };
    {
        ThumbnailCache tc;
        check(card(tc) && tc.netStats().listed == 1, tag + "the folder card is made (one listing)");
    }
    fs::path note;
    for (const auto& de : fs::directory_iterator(thumbDir())) {
        if (de.path().extension() == ".dir") note = de.path();
    }
    std::vector<std::string> lines;
    {
        std::ifstream in(note);
        std::string l;
        while (std::getline(in, l)) lines.push_back(l);
    }
    // "2", when it was listed, the largest video, its size and date, the member count, then each
    // member's name, size and date (3 lines each).
    const long long members = lines.size() >= 6 ? std::atoll(lines[5].c_str()) : -1;
    if (!check(lines.size() == static_cast<std::size_t>(6 + 3 * (members < 0 ? 0 : members)) && members > 0 && !lines[2].empty(),
               tag + "the note holds when it was listed, the largest video and its members", std::to_string(lines.size()) + " lines")) {
        return;
    }
    {
        ThumbnailCache tc;
        check(card(tc) && tc.netStats().listed == 0, tag + "a note from today: no listing after a restart");
    }
    const long long now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    // An older note (the video, its size and date, when it was listed) is still used: one member, no
    // listing. The mosaic itself is on the disk under the folder's date.
    {
        const std::string videoLine = lines[2], sizeLine = lines[3], mtimeLine = lines[4];
        {
            std::ofstream out(note, std::ios::trunc);
            out << videoLine << "\n" << sizeLine << "\n" << mtimeLine << "\n" << now << "\n";
        }
        ThumbnailCache tc;
        const bool made = card(tc);
        check(made && tc.netStats().listed == 0 && tc.remoteFolderVideo(f.path) == videoLine,
              tag + "an older note (the video only) is still used, no listing",
              std::to_string(tc.netStats().listed) + " listings, shows " + tc.remoteFolderVideo(f.path));
    }
    lines[1] = std::to_string(now - 2 * 24 * 3600);
    {
        std::ofstream out(note, std::ios::trunc);
        for (const std::string& l : lines) out << l << "\n";
    }
    {
        ThumbnailCache tc;
        const bool made = card(tc);
        const int listed = tc.netStats().listed;
        check(made && listed == 1, tag + "a note listed 2 days ago: the folder is listed again", std::to_string(listed) + " listings");
    }
    clearThumbDir();
}

// Forwards TCP to a server and, once `holdAfter` bytes came back from it, stops passing anything on (a
// link that stalls in the middle of a transfer).
struct HoldProxy {
    std::string toHost;
    int toPort = 0;
    int64_t holdAfter = 0;
    int port = 0;
    int lfd = -1;
    std::atomic<bool> stop{false};
    std::atomic<bool> held{false};
    std::atomic<int64_t> back{0};
    std::atomic<int64_t> fwd{0};  // bytes the client sent (client -> server)
    int delayMs = 0;              // each client chunk waits this long before it is passed on (a slow link)
    std::vector<std::thread> threads;
    std::mutex mu;
    std::vector<int> fds;
    bool start() {
        lfd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        if (lfd < 0 || ::bind(lfd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(lfd, 8) != 0 ||
            ::getsockname(lfd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
            return false;
        }
        port = ntohs(a.sin_port);
        threads.emplace_back([this] {
            while (!stop.load()) {
                pollfd p{lfd, POLLIN, 0};
                if (::poll(&p, 1, 100) <= 0) continue;
                const int c = ::accept(lfd, nullptr, nullptr);
                if (c < 0) continue;
                const int s = ::socket(AF_INET, SOCK_STREAM, 0);
                sockaddr_in t{};
                t.sin_family = AF_INET;
                t.sin_port = htons(static_cast<uint16_t>(toPort));
                ::inet_pton(AF_INET, toHost.c_str(), &t.sin_addr);
                if (::connect(s, reinterpret_cast<sockaddr*>(&t), sizeof(t)) != 0) {
                    ::close(c);
                    ::close(s);
                    continue;
                }
                std::lock_guard<std::mutex> lk(mu);
                fds.push_back(c);
                fds.push_back(s);
                threads.emplace_back([this, c, s] { pump(c, s); });
            }
        });
        return true;
    }
    void pump(int c, int s) {
        char buf[16384];
        while (!stop.load()) {
            pollfd p[2] = {{c, POLLIN, 0}, {s, held.load() ? static_cast<short>(0) : static_cast<short>(POLLIN), 0}};
            if (::poll(p, 2, 100) <= 0) continue;
            if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                const ssize_t n = ::recv(c, buf, sizeof(buf), 0);
                if (n <= 0) return;
                if (delayMs > 0) nap(delayMs);
                fwd += n;
                if (!held.load() && ::send(s, buf, static_cast<std::size_t>(n), MSG_NOSIGNAL) != n) return;
            }
            if (!held.load() && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
                const ssize_t n = ::recv(s, buf, sizeof(buf), 0);
                if (n <= 0) return;
                if (::send(c, buf, static_cast<std::size_t>(n), MSG_NOSIGNAL) != n) return;
                if ((back += n) >= holdAfter && holdAfter > 0) held.store(true);
            }
        }
    }
    ~HoldProxy() {
        stop.store(true);
        {
            std::lock_guard<std::mutex> lk(mu);
            for (int fd : fds) ::shutdown(fd, SHUT_RDWR);
        }
        for (std::thread& t : threads) t.join();
        for (int fd : fds) ::close(fd);
        if (lfd >= 0) ::close(lfd);
    }
};

// The player quits while a thumbnail's read is stalled (the server stops sending): it does not wait for
// curl's 30 s low-speed limit (WebDAV) or the SSH connection's 15 s per wait (SFTP).
void thumbQuitTests(bool withSftp) {
    const std::string tag = "thumbs/quit: ";
    const Target& src = target(gTargets.front().id);
    const fs::path k4 = src.dir / "Long Clips" / "long 4k.mp4";
    clearThumbDir();
    {
        StallServer srv;
        srv.http = true;
        srv.file = k4.string();
        srv.stallAt = 300'000;
        if (check(fs::exists(k4) && srv.start(), tag + "a WebDAV server that stops after 300 kB starts")) {
            auto tc = std::make_unique<ThumbnailCache>();
            tc->requestRemote("dav://127.0.0.1:" + std::to_string(srv.port) + "/stall.mp4", static_cast<long long>(fs::file_size(k4)), 1, true);
            const auto t0 = Clock::now();
            while (srv.stalled.load() == 0 && since(t0) < 10) nap(10);
            nap(500);
            const auto t1 = Clock::now();
            tc.reset();
            const double took = since(t1);
            check(srv.stalled.load() > 0 && took < 3, tag + "WebDAV: quitting while a thumbnail's read is stalled takes a second or two",
                  std::to_string(took).substr(0, 5) + " s");
        }
    }
    if (withSftp) {
        const Target& s = target("sftp");
        HoldProxy px;
        px.toHost = s.host;
        px.toPort = s.port;
        px.holdAfter = 200'000;
        if (check(px.start(), tag + "a TCP relay to the SFTP server that stalls after 200 kB starts")) {
            SmbShare login = shareFor(s, C.pass, true);
            login.host = "127.0.0.1";
            login.port = px.port;
            login.name = login.id = "127.0.0.1:" + std::to_string(px.port);
            SmbCredentialsManager::instance().addOrUpdateShare(login);
            // The served path: the target's address with the relay's host and port.
            std::string path = s.base.substr(s.base.find('/', 7));
            const std::string uri = "sftp://127.0.0.1:" + std::to_string(px.port) + path + "/Long Clips/long 4k.mp4";
            auto tc = std::make_unique<ThumbnailCache>();
            tc->requestRemote(uri, static_cast<long long>(fs::file_size(k4)), 1, true);
            const auto t0 = Clock::now();
            while (!px.held.load() && since(t0) < 15) nap(10);
            nap(500);
            const auto t1 = Clock::now();
            tc.reset();
            const double took = since(t1);
            check(px.held.load() && took < 9, tag + "SFTP: quitting while a thumbnail's read is stalled takes seconds, not the connection's 15 s",
                  std::to_string(took).substr(0, 5) + " s");
            SmbCredentialsManager::instance().deleteShare("127.0.0.1", "", "sftp", px.port);
        }
    }
    clearThumbDir();
}

// An SMB server that takes the connection and never answers: a thumbnail (or folder card) gives up after
// the short background timeout, so it holds the SMB lock (playback, the browser) and the player's exit for
// seconds, not libsmbclient's 20 s per wait; it counts as a network failure, not tried again at once.
void thumbHungServerTests() {
    const std::string tag = "thumbs/hung server: ";
    StallServer srv;
    if (!check(srv.start(), tag + "a server that never answers starts")) return;
    const std::string share = "smb://127.0.0.1:" + std::to_string(srv.port) + "/hung";
    {
        ThumbnailCache tc;
        const auto t0 = Clock::now();
        tc.requestRemote(share + "/a.mp4", 1000, 1, true);
        while (tc.netStats().opened == 0 && since(t0) < 5) nap(5);
        while (srv.conns.load() == 0 && since(t0) < 5) nap(5);
        nap(200);
        const auto t1 = Clock::now();
        double waited = 0;
        {
            std::lock_guard<std::mutex> smb(smbGlobalLock());  // (what playback's open or the browser waits for)
            waited = since(t1);
        }
        ThumbnailCache::NetItem it;
        while (!tc.netItem(share + "/a.mp4", it) && since(t0) < 30) nap(20);
        const double total = since(t0);
        check(srv.conns.load() >= 1 && waited < 8, tag + "a thumbnail open holds the SMB lock for seconds at most",
              std::to_string(srv.conns.load()) + " connections, the lock waited for " + std::to_string(waited) + " s");
        check(it.result == 3 && total < 12, tag + "the open gives up within the short timeout, counted as failed",
              "result " + std::to_string(it.result) + " after " + std::to_string(total) + " s");
        const int conns = srv.conns.load();
        for (int i = 0; i < 100; ++i) {
            tc.requestRemote(share + "/a.mp4", 1000, 1, true);
            nap(20);
        }
        check(srv.conns.load() == conns && tc.netStats().opened == 1, tag + "a network failure is not tried again at once (2 s of asking)",
              std::to_string(tc.netStats().opened) + " opened");
        // A folder card: the listing gives up the same way.
        const auto t2 = Clock::now();
        tc.requestRemoteFolder(share + "/folder", 1, true);
        while (tc.netStats().listed == 0 && since(t2) < 5) nap(5);
        tc.requestRemote(share + "/c.mp4", 1000, 1, false);  // (opened once the folder is done: one at a time)
        while (tc.netStats().opened < 2 && since(t2) < 30) {
            tc.requestRemoteFolder(share + "/folder", 1, true);
            tc.requestRemote(share + "/c.mp4", 1000, 1, false);
            nap(20);
        }
        const double listing = since(t2);
        check(tc.netStats().listed == 1 && tc.remoteFolderVideo(share + "/folder").empty() && listing < 12,
              tag + "a folder card's listing gives up within the short timeout", std::to_string(listing) + " s");
    }
    // Beside a playing stream (with its cushion) the SMB lock is gone for a moment only, and once: the server is then
    // left alone, whatever else is asked of it, until nothing plays any more.
    {
        netplay::smbServerAnswered(share);
        netplay::streamOpened();
        netplay::cushionOn();
        ThumbnailCache tc;
        const int before = srv.conns.load();
        const auto t0 = Clock::now();
        double longest = 0;
        while (since(t0) < 8) {
            for (const char* n : {"/d1.mp4", "/d2.mp4", "/d3.mp4"}) tc.requestRemote(share + n, 1000, 1, true);
            tc.requestRemoteFolder(share + "/folder2", 1, true);
            const auto t1 = Clock::now();
            { std::lock_guard<std::mutex> smb(smbGlobalLock()); }
            longest = std::max(longest, since(t1));
            nap(20);
        }
        const auto st = tc.netStats();
        check(srv.conns.load() > before && st.opened + st.listed == 1 && longest < 2.5,
              tag + "beside a playing stream one short try, then the server is left alone",
              std::to_string(st.opened + st.listed) + " tries, the lock waited for " + std::to_string(longest) + " s at most");
        netplay::cushionOff();
        netplay::streamClosed();
        const auto t2 = Clock::now();
        while (tc.netStats().opened + tc.netStats().listed < 2 && since(t2) < 10) {
            for (const char* n : {"/d1.mp4", "/d2.mp4", "/d3.mp4"}) tc.requestRemote(share + n, 1000, 1, true);
            nap(20);
        }
        check(tc.netStats().opened + tc.netStats().listed >= 2, tag + "nothing plays any more: asked again");
        netplay::smbServerAnswered(share);
    }
    // The player quits while a thumbnail waits for the server: it does not wait 20 s per try.
    {
        auto tc = std::make_unique<ThumbnailCache>();
        const int before = srv.conns.load();
        tc->requestRemote(share + "/b.mp4", 1000, 1, true);
        const auto t0 = Clock::now();
        while (srv.conns.load() == before && since(t0) < 5) nap(5);
        const auto t1 = Clock::now();
        tc.reset();
        check(srv.conns.load() > before && since(t1) < 8, tag + "quitting while a thumbnail waits for the server takes seconds at most",
              std::to_string(since(t1)) + " s");
    }
}

// Vault shares (in a child process of its own: a vault share stays private until the program ends).
// The WebDAV server, the SMB login share and the SFTP server become vault shares; locked, nothing is asked
// for; unlocked, thumbnails are made and stored encrypted; locked again, nothing is left in memory;
// nothing about them is logged.
// Lines in the server's own log that a connection or request leaves (any try reaching the server).
int serverHits(const Target& t) {
    nap(250);  // (a moment for the server to write its line)
    std::ifstream in(t.proto == "smb" ? C.smbLog : t.proto == "sftp" ? C.sshLog : C.davLog);
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        if (t.proto == "dav") ++n;
        else if (t.proto == "smb") n += contains(line, "Auth:") ? 1 : 0;
        else n += contains(line, "Connection from") || contains(line, "Accepted") || contains(line, "Failed") ? 1 : 0;
    }
    return n;
}
// SSH logins the server accepted for the test user.
int sshLogins() {
    nap(250);
    std::ifstream in(C.sshLog);
    std::string line;
    int n = 0;
    while (std::getline(in, line)) n += contains(line, "Accepted password for " + C.user + " ") ? 1 : 0;
    return n;
}
// Unlocking (VaultManager makes or opens vault.key in the scratch HOME and opens the vault's share list)
// and locking (it closes the shares and drops the key; App clears the vault's thumbnails).
bool vaultUnlock() {
    VaultManager::instance().unlock();
    return vaultcrypto::hasKey() && SmbCredentialsManager::instance().vaultSharesOpen();
}
void vaultLock(ThumbnailCache& tc) {
    VaultManager::instance().lock();
    tc.clearPrivateThumbs();
}
int filesIn(const fs::path& d) {
    std::error_code ec;
    int n = 0;
    for (const auto& e : fs::directory_iterator(d, ec)) n += e.is_regular_file() ? 1 : 0;
    return n;
}

void vaultShareTests(const Target& t) {
    const std::string tag = "thumbs/vault/" + t.id + ": ";
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    VaultManager& vm = VaultManager::instance();
    if (!check(vaultUnlock(), tag + "the vault's share list opens")) return;
    SmbShare s = shareFor(t, C.pass, true);
    s.vault = true;
    if (!check(creds.addOrUpdateShare(s) && SmbCredentialsManager::isVaultShareUri(t.root), tag + "the server is a vault share")) return;
    Browser b;
    const std::vector<Browser::Entry> files = videoRows(b, t.root);
    if (!check(files.size() >= 10, tag + "the vault share lists its videos", std::to_string(files.size()) + " (" + b.status() + ")")) return;
    clearThumbDir();
    const fs::path vdir = vm.thumbsDir();
    std::error_code ec;
    fs::remove_all(vdir, ec);

    ThumbnailCache tc;
    vaultLock(tc);
    const int hitsBefore = serverHits(t);
    auto g0 = fetchThumbs(tc, files, 3);
    nap(300);
    int pics = 0;
    for (auto& kv : g0) pics += kv.second.pic || kv.second.meta ? 1 : 0;
    check(pics == 0 && tc.netStats().opened == 0 && serverHits(t) == hitsBefore, tag + "locked: nothing asked for, nothing sent to the server",
          std::to_string(tc.netStats().opened) + " opened, " + std::to_string(serverHits(t) - hitsBefore) + " requests or connections");

    if (!check(vaultUnlock(), tag + "unlocked again")) return;
    const int loginsBefore = sshLogins();
    auto g1 = fetchThumbs(tc, files, 90);
    int good = 0;
    for (auto& kv : g1) good += kv.second.pic && kv.second.meta && realPicture(kv.second.rgba) ? 1 : 0;
    check(good == static_cast<int>(files.size()), tag + "unlocked: thumbnails and info for the vault share", std::to_string(good) + " of " + std::to_string(files.size()));
    if (t.proto == "sftp") {
        // (Outside the vault one SSH connection serves one thumbnail after the other.)
        const int logins = sshLogins() - loginsBefore;
        check(logins >= tc.netStats().opened && tc.netStats().opened == static_cast<int>(files.size()),
              tag + "no SSH connection kept for the next thumbnail on a vault share (one login per file)",
              std::to_string(logins) + " logins for " + std::to_string(tc.netStats().opened) + " files");
    }
    // Stored encrypted, in the vault's folder; nothing in the normal cache.
    int inCache = 0, inVault = 0, plain = 0;
    for (const auto& e : fs::directory_iterator(thumbDir(), ec)) {
        inCache += e.path().extension() == ".rgba" || e.path().extension() == ".meta" ? 1 : 0;
    }
    const std::size_t thumbBytes = static_cast<std::size_t>(ThumbnailCache::kWidth) * ThumbnailCache::kHeight * 4;
    for (const auto& e : fs::directory_iterator(vdir, ec)) {
        if (e.path().extension() != ".rgba") continue;
        ++inVault;
        const std::string data = readFile(e.path());
        for (auto& kv : g1) {
            if (data.size() == thumbBytes || contains(data, std::string(kv.second.rgba.begin(), kv.second.rgba.begin() + 4096))) ++plain;
        }
    }
    check(inCache == 0, tag + "nothing in the normal thumbnail cache", std::to_string(inCache) + " files");
    check(inVault == static_cast<int>(files.size()) && plain == 0, tag + "stored encrypted in the vault's thumbnail folder",
          std::to_string(inVault) + " pictures, " + std::to_string(plain) + " readable");
    bool namesHidden = true;
    for (const auto& e : fs::directory_iterator(vdir, ec)) {
        for (const Browser::Entry& f : files) {
            if (contains(e.path().filename().string(), std::to_string(std::hash<std::string>{}(f.path)))) namesHidden = false;
        }
    }
    check(namesHidden, tag + "file names in the vault's folder do not come from the address alone");

    // A folder card in the vault share: its pointer to the video is encrypted too.
    Browser fb;
    navigate(fb, t.root);
    const std::vector<Browser::Entry> top = rows(fb);
    const Browser::Entry* lc = findRow(top, "Long Clips");
    {
        ThumbGot fg;
        const auto f0 = Clock::now();
        while (lc && !(fg.pic && fg.meta) && since(f0) < 30) {
            tc.requestRemoteFolder(lc->path, lc->mtime, true);
            if (!fg.pic) fg.pic = tc.get(lc->path, fg.rgba);
            if (!fg.meta) fg.meta = tc.getMeta(lc->path, fg.m);
            nap(20);
        }
        int dirs = 0, readable = 0;
        for (const auto& e : fs::directory_iterator(vdir, ec)) {
            if (e.path().extension() != ".dir") continue;
            ++dirs;
            const std::string data = readFile(e.path());
            readable += contains(data, "://") || contains(data, "long 4k") ? 1 : 0;
        }
        check(lc && fg.pic && fg.m.width == 3840 && dirs == 1 && readable == 0 && !tc.remoteFolderVideo(lc->path).empty(),
              tag + "a folder card in the vault share: shown, its note encrypted",
              std::string(lc ? "" : "Long Clips not listed; ") + metaText(fg) + "; " + std::to_string(dirs) + " notes, " + std::to_string(readable) + " readable");
    }

    vaultLock(tc);
    int left = 0;
    for (const Browser::Entry& f : files) {
        std::vector<uint8_t> px;
        ThumbnailCache::MediaMeta m;
        left += (tc.get(f.path, px) || tc.getMeta(f.path, m)) ? 1 : 0;
    }
    ThumbnailCache::NetItem it;
    check(left == 0 && !tc.netItem(files[0].path, it), tag + "locked again: no picture, info or record left in memory", std::to_string(left));
    if (lc) {
        std::vector<uint8_t> px;
        ThumbnailCache::MediaMeta m;
        check(!tc.get(lc->path, px) && !tc.getMeta(lc->path, m) && !tc.netItem(lc->path, it) && tc.remoteFolderVideo(lc->path).empty(),
              tag + "locked again: the folder card's picture, info, record and video are gone from memory");
    }
    const int opened = tc.netStats().opened, listed = tc.netStats().listed;
    const int hitsLocked = serverHits(t);
    fetchThumbs(tc, files, 2);
    for (int i = 0; lc && i < 20; ++i) {
        tc.requestRemoteFolder(lc->path, lc->mtime, true);
        nap(20);
    }
    check(tc.netStats().opened == opened && tc.netStats().listed == listed && serverHits(t) == hitsLocked,
          tag + "locked again: asking (files and the folder card) does nothing");

    if (!check(vaultUnlock(), tag + "unlocked once more")) return;
    ThumbnailCache tc2;
    auto g2 = fetchThumbs(tc2, files, 30);
    int same = 0;
    for (const Browser::Entry& f : files) same += g2[f.path].pic && g2[f.path].rgba == g1[f.path].rgba ? 1 : 0;
    check(same == static_cast<int>(files.size()) && tc2.netStats().opened == 0, tag + "unlocked after a restart: from the encrypted cache, nothing opened",
          std::to_string(same) + " same, " + std::to_string(tc2.netStats().opened) + " opened");
    vaultLock(tc2);
}

// The vault locked while one of its thumbnails is being made (the server holds the read): nothing of it
// is kept, in memory or on the disk, and it is not counted as failed.
void vaultInFlightTest() {
    const std::string tag = "thumbs/vault: ";
    if (!check(vaultUnlock(), tag + "unlocked for the in-flight check")) return;
    StallServer srv;
    srv.http = true;
    srv.file = (target("dav").dir / "Long Clips" / "long h264.mp4").string();
    srv.stallAt = 100'000;  // (the header, then the picture's read waits)
    if (!check(fs::exists(srv.file) && srv.start(), tag + "a vault WebDAV server that holds reads starts")) return;
    SmbShare s;
    s.protocol = "dav";
    s.host = "127.0.0.1";
    s.port = srv.port;
    s.name = s.id = "127.0.0.1 stall";
    s.vault = true;
    const std::string uri = "dav://127.0.0.1:" + std::to_string(srv.port) + "/stall.mp4";
    if (!check(SmbCredentialsManager::instance().addOrUpdateShare(s) && SmbCredentialsManager::isVaultShareUri(uri),
               tag + "it is a vault share")) {
        return;
    }
    const fs::path vdir = VaultManager::instance().thumbsDir();
    const int filesBefore = filesIn(vdir);
    std::error_code ec;
    ThumbnailCache tc;
    tc.requestRemote(uri, static_cast<long long>(fs::file_size(srv.file, ec)), 1, true);
    const auto t0 = Clock::now();
    while (srv.stalled.load() == 0 && since(t0) < 10) nap(5);
    const bool held = srv.stalled.load() > 0;
    vaultLock(tc);
    srv.end();  // (the held read fails now)
    while (tc.netStats().interrupted + tc.netStats().failed + tc.netStats().made == 0 && since(t0) < 20) nap(10);
    nap(200);
    std::vector<uint8_t> px;
    ThumbnailCache::MediaMeta m;
    ThumbnailCache::NetItem it;
    const ThumbnailCache::NetStats st = tc.netStats();
    check(held && st.interrupted == 1 && st.failed == 0 && st.made == 0, tag + "locked while a thumbnail is being made: it stops, not counted as failed",
          std::string(held ? "held" : "never held") + "; " + std::to_string(st.interrupted) + " interrupted, " + std::to_string(st.failed) + " failed");
    check(!tc.get(uri, px) && !tc.getMeta(uri, m) && !tc.netItem(uri, it) && filesIn(vdir) == filesBefore,
          tag + "locked while a thumbnail is being made: nothing of it in memory or on the disk",
          std::to_string(filesIn(vdir) - filesBefore) + " new files");
}

// Downloads from a vault share (run in the vault child): they write into the vault's own download
// folder, never the normal one; the per-file rows work as elsewhere; a stop that keeps finished
// files encrypts them into the vault, so no plain copy is left; locked, no row, word or file of
// them stays. Retry (second review, finding 2): refused only when files of the job were really
// stored in the vault (Keep) — a stop that stored nothing (Delete, or nothing had finished)
// retries, into the vault's download folder as it is now.
void vaultDownloadTests(const Target& t) {
    const std::string tag = "download/vault/" + t.id + ": ";
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    VaultManager& vm = VaultManager::instance();
    if (!check(vaultUnlock(), tag + "the vault is open")) return;
    SmbShare s = shareFor(t, C.pass, true);
    s.vault = true;
    if (!check(creds.addOrUpdateShare(s) && SmbCredentialsManager::isVaultShareUri(t.root), tag + "the server is a vault share")) return;
    // A tree of its own (the SFTP server shows any folder its user may read). The SMB trees belong
    // to the server's user, so the folder is made as root and opened for writing, as elsewhere.
    const bool ownTree = t.proto != "sftp";
    const fs::path srcRoot = ownTree ? t.dir : fs::path(C.dir) / "nt-vault-src";
    const std::string base = ownTree ? t.base : "sftp://" + t.host + ":" + std::to_string(t.port) + srcRoot.string();
    const fs::path src = srcRoot / "nt-vault";
    const std::string uri = base + "/nt-vault";
    std::error_code ec;
    constexpr size_t kSize = 32u << 20;
    auto removeSrc = [&]() {
        if (ownTree) runAsRoot({"rm", "-rf", src.string()});
        else fs::remove_all(src, ec);
    };
    removeSrc();
    bool treeOk = true;
    if (ownTree) {
        treeOk = runAsRoot({"mkdir", "-p", src.string()}) && runAsRoot({"chmod", "777", src.string()});
    } else {
        fs::create_directories(src, ec);
    }
    if (treeOk) {
        std::vector<char> block(1u << 20, '\x5A');
        for (int i = 0; i < 3; ++i) {
            std::ofstream f(src / ("v" + std::to_string(i) + ".bin"), std::ios::binary);
            for (size_t k = 0; k < kSize / block.size(); ++k) f.write(block.data(), static_cast<std::streamsize>(block.size()));
        }
        if (ownTree) treeOk = runAsRoot({"chown", "-R", C.user + ":" + C.user, src.string()});
    }
    for (int i = 0; i < 3 && treeOk; ++i) {  // (a tree that was not really written must not pass vacuously)
        std::error_code sez;
        const uintmax_t sz = fs::file_size(src / ("v" + std::to_string(i) + ".bin"), sez);
        treeOk = !sez && sz == static_cast<uintmax_t>(kSize);
    }
    if (!check(treeOk, tag + "the served folder holds its three files")) {
        removeSrc();
        return;
    }
    if (!check(SmbCredentialsManager::isVaultShareUri(uri), tag + "the folder is inside the vault share")) {
        removeSrc();
        return;
    }
    const fs::path plain = fs::path(C.dir) / "downloads" / "vault-plain";
    fs::remove_all(plain, ec);
    fs::create_directories(plain, ec);
    const fs::path incoming = vm.incomingDir();
    auto plainFilesUnder = [&](const fs::path& root) {
        int n = 0;
        std::error_code e;
        for (fs::recursive_directory_iterator it(root, e), end; !e && it != end; it.increment(e)) {
            std::error_code te;
            if (it->is_regular_file(te)) ++n;
        }
        return n;
    };
    auto countEncrypted = [&]() {
        int n = 0;
        std::error_code e;
        for (fs::recursive_directory_iterator it(vm.vaultDir(), e), end; !e && it != end; it.increment(e)) {
            std::error_code te;
            if (it->is_regular_file(te) && it->path().extension() == vaultcrypto::kExtension) ++n;
        }
        return n;
    };
    // Waits until one file is done and another is in flight (its .part at least 4 MB), so a stop
    // has both a finished file and a half-loaded one to decide about.
    auto readyToStop = [&](Browser& b) {
        return pumpUntil(b, [&] {
            const int i = b.activeDownloadJob();
            if (i < 0) return false;
            const Browser::DownloadJob& j = b.downloadJobs()[static_cast<size_t>(i)];
            int finished = 0;
            bool flying = false;
            for (const Browser::DownloadFile& f : j.files) {
                finished += f.state == Browser::kFileDone ? 1 : 0;
                if (f.state != Browser::kFileActive) continue;
                std::error_code pe;
                const auto sz = fs::file_size(fs::path(j.localPath) / (f.rel + ".part"), pe);
                flying = flying || (!pe && sz >= 4u << 20);
            }
            return finished >= 1 && flying;
        }, 120);
    };
    const int encryptedBefore = countEncrypted();
    for (int mode = 1; mode <= 2; ++mode) {
        if (mode == 2 && !check(vaultUnlock(), tag + "the vault is open again")) break;
        Browser b;
        b.setDownloadDir(plain.string());  // (a vault share never writes here)
        b.startDownload(uri, "nt-vault", true);
        const bool listed = pumpUntil(b, [&] {
            const int i = b.activeDownloadJob();
            if (i < 0) return false;
            const Browser::DownloadJob& j = b.downloadJobs()[static_cast<size_t>(i)];
            return !j.listing && j.files.size() == 3;
        }, 60);
        const int ai = b.activeDownloadJob();
        Browser::DownloadJob j0;
        if (ai >= 0) j0 = b.downloadJobs()[static_cast<size_t>(ai)];
        const std::string inc = incoming.string();
        const bool inIncoming = !inc.empty() && !j0.localPath.empty() && j0.localPath.compare(0, inc.size(), inc) == 0;
        if (mode == 1) {
            check(listed && j0.intoVault && inIncoming, tag + "a vault share downloads into the vault's own folder, listed like any folder",
                  j0.intoVault ? "into the vault" : "NOT into the vault");
            check(plainFilesUnder(plain) == 0, tag + "nothing is written to the normal download folder");
            // The per-file rows work as elsewhere: a waiting file paused on its row is passed over.
            int wi = -1;
            if (ai >= 0) {
                const Browser::DownloadJob& j = b.downloadJobs()[static_cast<size_t>(ai)];
                for (int i = 0; i < static_cast<int>(j.files.size()); ++i) {
                    if (j.files[static_cast<size_t>(i)].state == Browser::kFileWaiting) {
                        wi = i;
                        break;
                    }
                }
            }
            b.pauseFile(wi);
            bool pausedOk = false;
            if (wi >= 0) {
                pausedOk = pumpUntil(b, [&] {
                    const int i = b.activeDownloadJob();
                    if (i < 0) return false;
                    const Browser::DownloadJob& j = b.downloadJobs()[static_cast<size_t>(i)];
                    return wi < static_cast<int>(j.files.size()) && j.files[static_cast<size_t>(wi)].state == Browser::kFilePaused;
                }, 10);
            }
            check(pausedOk, tag + "a file of a vault download can be paused on its own row");
            b.resumeFile(wi);
        }
        const bool ready = readyToStop(b);
        b.stopDownload(mode);
        pumpUntil(b, [&] { return !b.downloadActive(); }, 60);
        // Keep: the finished files are encrypted into the vault (the background pass), so no plain
        // copy is left in its download folder. Delete: nothing of the run is left at all.
        const bool clean = pumpUntil(b, [&] { return !vm.migrating() && plainFilesUnder(incoming) == 0; }, 240);
        const bool inVault = mode == 2 || countEncrypted() > encryptedBefore;
        check(ready && clean && inVault && plainFilesUnder(plain) == 0,
              tag + (mode == 1 ? "Stop, Keep Files: the finished files are encrypted into the vault, no plain copy left"
                               : "Stop, Delete Files: nothing of the run is left, no plain copy anywhere"),
              std::to_string(plainFilesUnder(incoming)) + " plain files left in the vault's download folder");
        // Retry (second review, finding 2): refused only when files of this job were really stored
        // in the vault. Keep encrypted them into it, so a retry cannot tell what is missing and
        // would fetch everything again into the vault a second time. Delete removed the run's
        // files and folders and stored nothing, so the row offers its retry and retryJob takes it:
        // it fetches what is missing — everything — once, into the vault's download folder as it
        // is now.
        int ji = -1;
        for (int i = 0; i < static_cast<int>(b.downloadJobs().size()); ++i) {
            if (b.downloadJobs()[static_cast<size_t>(i)].uri == uri) ji = i;
        }
        if (mode == 1) {
            check(ji >= 0 && !dlmodel::jobRetryable(b.downloadJobs()[static_cast<size_t>(ji)]) && !b.retryJob(ji),
                  tag + "a vault download whose files went into the vault is not retried");
        } else {
            const bool retried = ji >= 0 && dlmodel::jobRetryable(b.downloadJobs()[static_cast<size_t>(ji)]) && b.retryJob(ji);
            check(retried, tag + "a vault download that stored nothing retries", b.status());
            if (retried) {
                // The retry re-fetches from the share; stop it again (Delete) so no run is left
                // behind, whenever in its first file the stop lands (a retry that completed settles
                // into the vault, which also leaves nothing plain here).
                b.stopDownload(2);
                check(pumpUntil(b, [&] { return !b.downloadActive() && !vm.migrating() && plainFilesUnder(incoming) == 0; }, 240),
                      tag + "the retried run leaves nothing plain in the vault's download folder");
            }
        }
        // Locked: no row, no word, no file of the download is left.
        vm.lock();
        b.forgetPrivate();
        if (mode == 1) {
            check(b.downloadJobs().empty() && b.status().empty(), tag + "locked: no download row or status word about it is left");
            check(plainFilesUnder(incoming) == 0, tag + "locked: the vault's download folder holds nothing plain");
        }
    }
    // Second review, finding 2, the single-file case: a vault file stopped before it finished
    // stored nothing (a single-file stop never settles), so its row offers the retry and retryJob
    // takes it, into the vault's download folder as it is now.
    if (check(vaultUnlock(), tag + "the vault is open for the single-file stop")) {
        Browser b;
        b.setDownloadDir(plain.string());
        b.startDownload(uri + "/v0.bin", "v0.bin", false);
        const bool flying = pumpUntil(b, [&] { return b.downloadActive(); }, 60);
        b.stopDownload(1);  // Keep Files: nothing had finished, so nothing is stored
        const bool ended = pumpUntil(b, [&] { return !b.downloadActive() && !vm.migrating(); }, 120);
        int ji = -1;
        for (int i = 0; i < static_cast<int>(b.downloadJobs().size()); ++i) {
            if (b.downloadJobs()[static_cast<size_t>(i)].uri == uri + "/v0.bin") ji = i;
        }
        const bool retried = flying && ended && ji >= 0 && dlmodel::jobRetryable(b.downloadJobs()[static_cast<size_t>(ji)]) && b.retryJob(ji);
        check(retried, tag + "a single vault file stopped before it finished retries", b.status());
        if (retried) {
            b.stopDownload(2);  // (stop the retried run again, so no run is left behind)
            pumpUntil(b, [&] { return !b.downloadActive() && !vm.migrating() && plainFilesUnder(incoming) == 0; }, 240);
        }
        vm.lock();
        b.forgetPrivate();
    }
    removeSrc();
    fs::remove_all(plain, ec);
}

void vaultThumbTests(const std::string& ownLog) {
    std::error_code mk;
    fs::create_directories(fs::path(std::getenv("HOME")) / ".config/pixelvr", mk);  // (the player's settings folder)
    for (const char* id : {"dav", "smb-secure", "sftp"}) vaultShareTests(target(id));
    vaultInFlightTest();
    for (const char* id : {"smb-secure", "sftp"}) vaultDownloadTests(target(id));

    const std::string text = readFile(ownLog);
    std::vector<std::string> found;
    for (const std::string& w : {std::string("Thumbnail"), C.davHost, C.smbHost, C.sshHost, std::string("dav://"), std::string("smb://"),
                                 std::string("sftp://"), std::string("plain.mp4"), std::string("Tom & Jerry"), std::string("stall.mp4")}) {
        if (contains(text, w)) found.push_back(w);
    }
    check(found.empty(), "thumbs/vault: the log says nothing about the vault shares' thumbnails, names or addresses",
          found.empty() ? std::to_string(text.size()) + " bytes of log" : join(found));
    // (Unlocking wrote the recovery note next to the program, as the player does: not left in the build folder.)
    std::error_code rec;
    fs::remove(VaultManager::instance().recoveryFile(), rec);
    fs::remove(fs::path(VaultManager::instance().recoveryFile()).parent_path(), rec);
}

pid_t spawnVaultChild(const std::string& self, const std::string& conf, const std::string& logFile) {
    const pid_t pid = fork();
    if (pid == 0) {
        const int fd = ::open(logFile.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
        ::dup2(fd, 2);
        execl(self.c_str(), self.c_str(), "--vault-thumbs", "--conf", conf.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    return pid;
}

// ---------------------------------------------------------------------------------------------
// 9. Logs
// ---------------------------------------------------------------------------------------------
void probeSweep() {
    // A short sweep over every protocol with every kind of call that logs names: list, open, download, delete.
    for (const Target& t : gTargets) {
        if (t.id == "smb-locked") continue;
        saveLogin(t);
        Browser b;
        const fs::path out = fs::path(C.dir) / "downloads" / ("probe-" + t.id);
        std::error_code ec;
        fs::remove_all(out, ec);
        fs::create_directories(out, ec);
        b.setDownloadDir(out.string());
        navigate(b, t.root);
        navigate(b, t.base + "/Old Stuff");
        navigate(b, t.root);
        playOnce(t.base + "/plain.mp4");
        std::string why;
        download(b, t.base + "/plain.mp4", "plain.mp4", false, why);
        deleteRow(b, "Probe Delete Me.txt");
    }
}

pid_t spawnProbe(const std::string& self, const std::string& conf, const std::string& logFile) {
    const pid_t pid = fork();
    if (pid == 0) {
        setenv("PIXELVR_LOG_DETAILED", "1", 1);
        const int fd = ::open(logFile.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
        ::dup2(fd, 2);
        const int nul = ::open("/dev/null", O_WRONLY);
        ::dup2(nul, 1);
        execl(self.c_str(), self.c_str(), "--probe", "--conf", conf.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    return pid;
}

void logTests(const std::string& defaultLog, const std::string& detailedLog, bool thumbsRan) {
    const std::string text = readFile(defaultLog);
    {
        // (Only something in a build made with sanitizers: tools/nettest/README.md, "Sanitizers".)
        std::string first;
        for (const char* marker : {"AddressSanitizer", "ThreadSanitizer", "runtime error:", "LeakSanitizer"}) {
            const auto at = text.find(marker);
            if (at != std::string::npos) first = text.substr(at, 160);
        }
        check(first.empty(), "log/sanitizers: no AddressSanitizer / ThreadSanitizer / UBSan report in the player log", first);
    }
    check(text.size() > 2000, "log/default: the log of the whole run was captured", std::to_string(text.size()) + " bytes");
    std::set<std::string> names;
    collectNames(target("smb-guest").dir, names);
    for (const char* n : {"Delete Me.txt", "Delete Folder", "Locked (root owned)"}) names.insert(n);  // (some are gone by now)
    names.insert(std::string("very long name very long name"));
    names.insert(std::string("Filme & Mehr"));  // (a share name)
    // Names long enough to be told from ordinary log words ("deep", "Subs" and one-letter files are not).
    std::vector<std::string> leaked;
    int checked = 0;
    for (const std::string& n : names) {
        if (n.size() < 7) continue;
        ++checked;
        if (contains(text, n)) leaked.push_back(n.substr(0, 40));
    }
    check(leaked.empty(), "log/default: none of the " + std::to_string(checked) + " file and folder names appears in the log", join(leaked, 10));
    if (thumbsRan) {
        check(contains(text, "Thumbnail generated for"), "log/default: network thumbnails were logged, so the name check above covers them");
    }
    std::vector<std::string> hosts;
    for (const std::string& h : {C.smbHost, C.sshHost, C.sshHost2, C.davHost}) {
        if (contains(text, h)) hosts.push_back(h);
    }
    check(hosts.empty(), "log/default: none of the host addresses appears in the log", join(hosts));
    check(!contains(text, C.user), "log/default: the user name does not appear in the log");
    check(!contains(text, C.pass) && !contains(text, "definitely-wrong-password") && !contains(text, "another-wrong-password"), "log/default: no password (right or wrong) appears in the log");
    check(!contains(text, "/tmp/pvr-nettest/data") && !contains(text, C.dir + "/data"), "log/default: no path of the served folders appears in the log");

    const std::string dtext = readFile(detailedLog);
    check(dtext.size() > 500, "log/detailed: the log of the PIXELVR_LOG_DETAILED=1 sweep was captured", std::to_string(dtext.size()) + " bytes");
    std::vector<std::string> missing;
    for (const std::string& h : {C.smbHost, C.sshHost, C.davHost}) {
        if (!contains(dtext, h)) missing.push_back("host " + h);
    }
    for (const char* n : {"plain.mp4", "Probe Delete Me.txt", "Old Stuff"}) {
        if (!contains(dtext, n)) missing.push_back(std::string("name ") + n);
    }
    check(missing.empty(), "log/detailed: with detailed logs the hosts and names are written", join(missing));
    check(!contains(dtext, C.pass), "log/detailed: even then, no password appears");
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// The SMB folder delete: its question and the link check before it (Browser::startDeleteCheck,
// networkDeleteQuestion), driven the way App does: check, question, then startRemoteDelete.
// ---------------------------------------------------------------------------------------------
// The texts, word for word, and which deletes get the check.
void deleteQuestionTests() {
    const std::string tag = "delete/question: ";
    const std::string w = kSmbLinkWarning;
    check(w == "Links on the server can't always be detected: what they point to is deleted too.", tag + "the SMB folder line, word for word", w);
    const std::string file = networkDeleteQuestion("a.mp4", false, true, nullptr);
    check(file == "\"a.mp4\" is deleted permanently.", tag + "an SMB file: unchanged, no link line", file);
    const std::string other = networkDeleteQuestion("Folder/", true, false, nullptr);
    check(other == "\"Folder/\" and everything in it are deleted permanently.", tag + "an SFTP / WebDAV folder: unchanged, no link line", other);
    DeleteCheckResult c;
    c.ok = true;
    c.items = 1234;
    const std::string plain = networkDeleteQuestion("Folder/", true, true, &c);
    check(plain == "\"Folder/\" and 1,234 items in it are deleted permanently.\n" + w, tag + "an SMB folder: how many items, and the line", plain);
    c.keptLinks = c.keptLinkDirs = 2;
    const std::string two = networkDeleteQuestion("Folder/", true, true, &c);
    check(two == "\"Folder/\" and 1,234 items in it are deleted permanently.\nThis folder contains 2 links to other folders. They are kept, so what "
                 "they point to is not deleted.\n" + w,
          tag + "links found: said, and that they are kept", two);
    c.keptMaybe = 3;
    const std::string maybe3 = networkDeleteQuestion("Folder/", true, true, &c);
    check(contains(maybe3, "contains 2 links to other folders. They are kept, so what they point to is not deleted.\n3 files appear twice under different "
                           "names (a link or a second name of the same file). They are kept.\n" + w) && maybe3.size() > w.size(),
          tag + "same-file names: said, before the always-line", maybe3);
    c.keptMaybe = 1;
    const std::string maybe1 = networkDeleteQuestion("Folder/", true, true, &c);
    check(contains(maybe1, "\n1 file appears twice under different names (a link or a second name of the same file). Both names are kept.\n" + w),
          tag + "one file with two names: singular text", maybe1);
    c.keptMaybe = 0;
    c.keptLinks = c.keptLinkDirs = 1;
    c.items = 1;
    const std::string one = networkDeleteQuestion("Folder/", true, true, &c);
    check(one == "\"Folder/\" and 1 item in it are deleted permanently.\nThis folder contains 1 link to another folder. It is kept, so what it "
                 "points to is not deleted.\n" + w,
          tag + "one link, one item", one);
    DeleteCheckResult e;
    e.ok = true;
    const std::string empty = networkDeleteQuestion("Folder/", true, true, &e);
    check(empty == "\"Folder/\" (empty) is deleted permanently.\n" + w, tag + "an empty folder", empty);
    DeleteCheckResult f;
    f.error = "too many entries";
    const std::string failed = networkDeleteQuestion("Folder/", true, true, &f);
    check(failed == "\"Folder/\" and everything in it are deleted permanently. It could not be checked for links (too many entries).\n" + w,
          tag + "a check that failed: said, the delete is still offered", failed);
    // Which rows get the check: SMB folders only.
    std::vector<std::string> bad;
    for (const Target& t : gTargets) {
        Browser b;
        if (!navigate(b, t.root)) continue;
        for (const Browser::Entry& r : rows(b)) {
            if (!r.inShare) continue;
            const bool want = t.proto == "smb" && r.isDir;
            if (Browser::needsDeleteCheck(r) != want) bad.push_back(t.id + ": " + r.label);
        }
    }
    check(bad.empty(), tag + "the check (and the line) is for SMB folders only: not files, not SFTP / WebDAV", join(bad, 4));
}

// The delete lab (make_tree.sh link_lab, one copy per Samba variant and share kind): withlinks/ is
// checked and deleted the way App does. See README "Symlinks over SMB" for what each setup shows.
void linkDeleteTests() {
    const LinkVariant variants[] = {
        {"default", 445, true, false, false, "Samba defaults"},
        {"unix3", 4451, true, false, false, "smb3 unix extensions = yes"},
        {"wide", 4452, true, true, false, "allow insecure wide links = yes"},
        {"unix3wide", 4454, true, true, false, "smb3 unix extensions + insecure wide links"},
        {"smb1", 4453, true, false, true, "SMB1 only server"},
    };
    const std::string w = kSmbLinkWarning;
    const fs::path data = fs::path(C.dir) / "data";
    for (const LinkVariant& v : variants) {
        for (const char* kind : {"links", "nofollow", "wide"}) {
            const std::string tag = std::string("delete/links/") + v.id + "/" + kind + ": ";
            const fs::path lab = data / "smb-dellab" / (std::string(v.id) + "-" + kind);
            const fs::path out = data / "smb-dellab-outside" / (std::string(v.id) + "-" + kind);
            const bool follow = std::strcmp(kind, "nofollow") != 0;
            const bool wideShown = !std::strcmp(kind, "wide") && v.wideAllowed;
            Browser b;
            const std::string root = "smb://" + C.smbHost + ":" + std::to_string(v.port) + "/" + v.id + "-dl-" + kind;
            if (!check(navigate(b, root) && findRow(rows(b), "withlinks") != nullptr, tag + "the share lists withlinks")) continue;
            auto has = [&](const fs::path& p) { return fs::exists(p); };
            auto state = [&] {
                std::string s;
                auto add = [&](const char* what, bool there) { s += std::string(s.empty() ? "" : ", ") + what + (there ? " there" : " GONE"); };
                add("plain/ (sibling)", has(lab / "plain/a.txt") && has(lab / "plain/sub/b.txt"));
                add("realdir/in.txt", has(lab / "withlinks/realdir/in.txt"));
                add("realdir/sub/deep.txt", has(lab / "withlinks/realdir/sub/deep.txt"));
                add("far_target/f.txt", has(lab / "other/far_target/f.txt"));
                add("outside/secret.txt", has(out / "secret.txt"));
                add("withlinks/", has(lab / "withlinks"));
                return s;
            };
            const CheckedDel cd = deleteRowChecked(b, "withlinks");
            check(cd.checked && cd.question.size() > w.size() && endsWith(cd.question, "\n" + w), tag + "the question carries the link line",
                  cd.checked ? cd.question : cd.why);
            if (v.smb1 && follow) {
                // No file ids over SMB1: nothing is detected; the loop makes the walk end at the size limit.
                check(cd.checked && cd.c.keptLinks == 0, tag + "SMB1: no link is detected (no file ids)", checkText(cd));
                check(cd.d.started && cd.d.msg != "timeout", tag + "SMB1: the delete ends", cd.d.msg);
                check(has(out / "secret.txt"), tag + "SMB1: the folder outside the share is intact (Samba hides links out of the share)", state());
                info(tag + "SMB1: what the delete did (links followed, not detectable)", checkText(cd) + "; " + cd.d.msg + "; " + state());
                continue;
            }
            if (!follow) {
                check(cd.c.ok && cd.c.keptLinks == 0 && cd.c.items == 6, tag + "follow symlinks = no: links not listed, none found, 6 items", checkText(cd));
                check(contains(cd.question, "and 6 items in it") && !contains(cd.question, "This folder contains"), tag + "the question: 6 items, no link note",
                      cd.question);
                // (It stops at the first folder holding a hidden link: realdir/sub, which holds "up". Which
                // entry of realdir the walk reaches first is the server's listing order — readdir order,
                // not sorted — so either in.txt or sub/deep.txt is what got deleted before it stopped;
                // both are correct, so require that it deleted one of them, not a fixed one.)
                check(cd.d.started && !cd.d.ok && contains(cd.d.msg, "not empty") &&
                          (!has(lab / "withlinks/realdir/in.txt") || !has(lab / "withlinks/realdir/sub/deep.txt")) &&
                          has(lab / "plain/a.txt") && has(lab / "other/far_target/f.txt") && has(out / "secret.txt"),
                      tag + "the delete stops at the hidden links ('the folder is not empty'); nothing they point to is touched", cd.d.msg + "; " + state());
                continue;
            }
            const int items = wideShown ? 16 : 13;
            if (wideShown) {
                // Samba with insecure wide links refuses to remove any link to a folder ("Not a directory") after
                // its contents went: the delete stops at the first undetectable one it meets (link_far or
                // link_out_dir: listing order, which depends on the file system), having emptied it.
                check(cd.c.ok && cd.c.keptLinks == 3 && cd.c.keptTargets == 1 && cd.c.items == items, tag + "the check: 3 links kept, 16 items", checkText(cd));
                check(contains(cd.question, "This folder contains 3 links to other folders. They are kept, so what they point to is not deleted.\n"
                                            "2 files appear twice under different names (a link or a second name of the same file). They are kept.\n"),
                      tag + "the question names the links and the same-file names", cd.question);
                check(cd.d.started && !cd.d.ok && contains(cd.d.msg, "a link on the server could not be removed"),
                      tag + "the delete stops at a link Samba will not remove: 'a link on the server could not be removed'", cd.d.msg);
                check(has(lab / "plain/a.txt") && has(lab / "withlinks/realdir/in.txt") && has(lab / "withlinks/realdir/sub/deep.txt"),
                      tag + "the links found are kept: what they point to is intact", state());
                check(!has(lab / "other/far_target/f.txt") || !has(out / "secret.txt"),
                      tag + "what the undetectable link it stopped at points to IS deleted (link_far or, outside the share, link_out_dir; documented)", state());
                info(tag + "insecure wide links: what the delete did", cd.d.msg + "; " + state());
                continue;
            }
            if (wideShown) {
                // Samba with insecure wide links refuses to remove any link to a folder ("Not a directory") after
                // its contents went: the delete stops at the first undetectable one it meets (link_far or
                // link_out_dir: listing order, which depends on the file system), having emptied it.
                check(cd.c.ok && cd.c.keptLinks == 3 && cd.c.keptTargets == 1 && cd.c.items == items, tag + "the check: 3 links kept, 16 items", checkText(cd));
                check(contains(cd.question, "This folder contains 3 links to other folders. They are kept, so what they point to is not deleted.\n"
                                            "2 files appear twice under different names (a link or a second name of the same file). They are kept.\n"),
                      tag + "the question names the links and the same-file names", cd.question);
                check(cd.d.started && !cd.d.ok && contains(cd.d.msg, "a link on the server could not be removed"),
                      tag + "the delete stops at a link Samba will not remove: 'a link on the server could not be removed'", cd.d.msg);
                check(has(lab / "plain/a.txt") && has(lab / "withlinks/realdir/in.txt") && has(lab / "withlinks/realdir/sub/deep.txt"),
                      tag + "the links found are kept: what they point to is intact", state());
                check(!has(lab / "other/far_target/f.txt") || !has(out / "secret.txt"),
                      tag + "what the undetectable link it stopped at points to IS deleted (link_far or, outside the share, link_out_dir; documented)", state());
                info(tag + "insecure wide links: what the delete did", cd.d.msg + "; " + state());
                continue;
            }
            check(cd.c.ok && cd.c.keptLinks == 3 && cd.c.keptLinkDirs == 3 && cd.c.keptTargets == 1 && cd.c.keptMaybe == 1 && cd.c.keptMaybeNames == 3 && cd.c.items == items,
                  tag + "the check: 3 links kept (loop, link_sibling, link_dir / realdir with its pair), " + std::to_string(items) + " items",
                  checkText(cd));
            check(contains(cd.question, "\"withlinks/\" and " + std::to_string(items) + " items in it are deleted permanently.\nThis folder contains 3 links to "
                                        "other folders. They are kept, so what they point to is not deleted.\n1 file appears twice under different names "
                                        "(a link or a second name of the same file). Both names are kept.\n"),
                  tag + "the question names the items and the links", cd.question);
            check(cd.d.ok && cd.d.msg == "Deleted, except 6 items (kept)",
                  tag + "the result: 'Deleted, except 6 items (kept)' (3 links, 3 names of one file)", cd.d.msg);
            check(has(lab / "plain/a.txt") && has(lab / "plain/sub/b.txt"), tag + "the sibling folder a link points to is intact", state());
            check(has(lab / "withlinks/realdir/in.txt") && has(lab / "withlinks/realdir/sub/deep.txt"),
                  tag + "the folder inside that a link points to stays with it", state());
            check(has(lab / "withlinks/real.txt") && has(lab / "withlinks/hardlink.txt"), tag + "a file and its hard link / file link: all names are kept", state());
            check(has(lab / "withlinks"), tag + "withlinks/ stays (it holds the kept links)", state());
            check(!has(lab / "other/far_target/f.txt"),
                  tag + "link_far (a folder elsewhere in the share: not detectable): what it points to IS deleted (documented)", state());
            check(has(out / "secret.txt"), tag + "the folder outside the share is intact (Samba hides links out of the share)", state());
        }
    }
}

// Cancel while the check walks a folder (through a relay that delays every request): the walk stops,
// nothing more goes to the server, no delete starts.
void deleteCancelTests() {
    const std::string tag = "delete/cancel: ";
    HoldProxy px;
    px.toHost = C.smbHost;
    px.toPort = 445;
    px.delayMs = 15;
    if (!check(px.start(), tag + "a slow TCP relay to Samba starts")) return;
    const std::string root = "smb://127.0.0.1:" + std::to_string(px.port) + "/cancel-lab";
    Browser b;
    if (!check(navigate(b, root, 60) && findRow(rows(b), "Many Folders") != nullptr, tag + "the share lists through the relay")) return;
    const auto r = rows(b);
    const Browser::Entry e = *findRow(r, "Many Folders");
    std::string why;
    const auto t0 = Clock::now();
    const bool started = b.startDeleteCheck(e, why);
    const double startTook = since(t0);
    check(started && b.deleteCheckState() == 1 && startTook < 0.2, tag + "the check runs in the background (startDeleteCheck returns at once)",
          why + " " + std::to_string(startTook).substr(0, 5) + " s");
    // Refused meanwhile: a second check, a delete of the folder being checked.
    std::string why2, why3;
    check(b.startDeleteCheck(e, why2) && b.deleteCheckState() == 1, tag + "asking again while it is checked: the same check goes on", why2);
    check(!b.startRemoteDelete(e, why3) && contains(why3, "checked"), tag + "the delete waits for its check", why3);
    pumpUntil(b, [&] { return b.deleteCheckProgress() >= 6; }, 20);
    const int at = b.deleteCheckProgress();
    b.cancelDeleteCheck();
    const auto t1 = Clock::now();
    const bool ended = pumpUntil(b, [&] { return !b.deleteCheckRunning(); }, 10);
    const double took = since(t1);
    const int64_t sent = px.fwd.load();
    pumpUntil(b, [] { return false; }, 1.5);  // (as App: polled every frame meanwhile)
    const int64_t later = px.fwd.load();
    check(ended && took < 2 && at < 160, tag + "Cancel ends the walk after the request it is on",
          std::to_string(at) + " of 160 entries seen, ended " + std::to_string(took).substr(0, 5) + " s after Cancel");
    check(later == sent, tag + "after Cancel nothing more is sent to the server", std::to_string(later - sent) + " bytes in the 1.5 s after the walk ended");
    check(b.deleteCheckState() == 0 && !b.remoteDeleteActive(), tag + "no delete starts, no result is left");
    int dirs = 0;
    std::error_code ec;
    for (const auto& d : fs::directory_iterator(fs::path(C.dir) / "data/smb-cancel/Many Folders", ec)) dirs += d.is_directory() && fs::exists(d.path() / "x.txt") ? 1 : 0;
    check(dirs == 80, tag + "the folder is intact", std::to_string(dirs) + " of 80");
    // A new check after the cancelled one, to the end: the 160 entries, no links.
    std::string why4;
    const bool again = pumpUntil(b, [&] { return b.startDeleteCheck(e, why4); }, 5);
    const bool done = again && pumpUntil(b, [&] { return b.deleteCheckState() == 2; }, 60);
    check(done && b.deleteCheckResult().ok && b.deleteCheckResult().items == 160 && b.deleteCheckResult().keptLinks == 0,
          tag + "checked again afterwards: 160 items, no links", done ? std::to_string(b.deleteCheckResult().items) + " items" : why4);
    b.cancelDeleteCheck();
}

// Hidden files on SMB are what the server marks hidden (FILE_ATTRIBUTE_HIDDEN), in the browser and in the
// network folder card. Shares dots-hidden (hide dot files = yes, Samba's default) and dots-shown (= no);
// both hide "hidden by name.txt" (hide files) and dosattr.txt / "attr hidden.mkv" (stored attribute).
void hiddenAttrTests() {
    const bool xattr = !fs::exists(fs::path(C.dir) / "data/smb-dots/NO-XATTR");
    for (const char* share : {"dots-hidden", "dots-shown"}) {
        const bool dotsShown = !std::strcmp(share, "dots-shown");
        const std::string tag = std::string("list/hidden/") + share + ": ";
        Browser b;
        if (!check(navigate(b, "smb://" + C.smbHost + "/" + share), tag + "lists")) continue;
        std::set<std::string> names;
        for (const Browser::Entry& e : rows(b)) {
            std::string n = e.label;
            if (!n.empty() && n.back() == '/') n.pop_back();
            names.insert(n);
        }
        std::set<std::string> want = {"visible.txt", "Clips"};
        if (dotsShown) want.insert({".dotfile.txt", ".dotdir"});
        if (!xattr) want.insert("dosattr.txt");
        check(names == want, tag + (dotsShown ? "dot-files the server does not mark hidden are listed; " : "dot-files (marked hidden by the server) are not listed; ") +
                                 "'hide files' and the stored hidden attribute hide the others",
              join(std::vector<std::string>(names.begin(), names.end()), 10));
        const std::vector<Browser::Entry> listed = rows(b);
        if (const Browser::Entry* f = findRow(listed, "visible.txt")) {
            check(f->size == 2 && f->mtime > 0 && f->inShare, tag + "size and date come with the listing", std::to_string(f->size) + " bytes, " + std::to_string(f->mtime));
        }
        Browser c;
        navigate(c, "smb://" + C.smbHost + "/" + share + "/Clips");
        std::set<std::string> clips;
        for (const Browser::Entry& e : rows(c)) clips.insert(e.label);
        std::set<std::string> wantClips = {"plain.mp4"};
        if (dotsShown) wantClips.insert(".dotbig.mkv");
        if (!xattr) wantClips.insert("attr hidden.mkv");
        check(clips == wantClips, tag + "Clips: the videos the server shows", join(std::vector<std::string>(clips.begin(), clips.end()), 10));
    }
    if (!xattr) skip("list/hidden: the stored hidden attribute", "no user xattrs on this file system");
}

void thumbHiddenTests() {
    const bool xattr = !fs::exists(fs::path(C.dir) / "data/smb-dots/NO-XATTR");
    for (const char* share : {"dots-hidden", "dots-shown"}) {
        const bool dotsShown = !std::strcmp(share, "dots-shown");
        const std::string tag = std::string("thumbs/hidden/") + share + ": ";
        clearThumbDir();
        ThumbnailCache tc;
        const std::string folder = "smb://" + C.smbHost + "/" + share + "/Clips";
        std::string shows;
        const auto t0 = Clock::now();
        std::vector<uint8_t> rgba;
        while (since(t0) < 30) {
            tc.requestRemoteFolder(folder, 1, true);
            shows = tc.remoteFolderVideo(folder);
            if (!shows.empty() && tc.get(folder, rgba)) break;
            nap(20);
        }
        const std::string want = dotsShown ? ".dotbig.mkv" : (xattr ? "plain.mp4" : "attr hidden.mkv");
        check(endsWith(shows, "/" + want), tag + "the folder card shows the largest video the server does not hide (" + want + ")", shows);
    }
}

// Pictures on a share: listed as pictures, decoded in full (EXIF turn, GIF frames), thumbnails with the
// right size, and a broken/oversized read fails without a name in the error.
// Play Folder's movie folders on a share (docs/PICTURE_VIEWER.md 10.1): "Movie Shelf" holds four folders with
// one movie each (a subtitle, an .nfo, a poster, a Subs folder), four that are not movie folders, and two
// loose videos. The playlist a folder card gets is the movies in the browser's order, the same with the
// browser's rows as without them, in all six sort orders; its keys are the listing's size and date (the
// filmstrip's thumbnail keys); the chosen folder is listed first under a cap; a cancel is quick; and the
// SMB connection is made once for all the folders.
void movieFolderTests(const Target& t) {
    const std::string tag = "movies/" + t.id + ": ";
    const std::string shelf = t.base + "/Movie Shelf";
    const fs::path disk = t.dir / "Movie Shelf";
    struct Item {
        std::string label, path;
        long long mtime = 0, size = 0;
    };
    auto stamp = [](const fs::path& p) {  // (seconds since the epoch, as a server lists them)
        std::error_code ec;
        const auto ft = fs::last_write_time(p, ec);
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(
                                          std::chrono::clock_cast<std::chrono::system_clock>(ft).time_since_epoch())
                                          .count());
    };
    // What the served copy holds: the four movie folders (their movie's size, the folder's date) and the two loose files.
    const std::vector<std::pair<std::string, std::string>> movieDirs = {
        {"Alpha (1999)", "Alpha.mp4"}, {"Beta & Co", "Beta.mkv"}, {"Gamma", "gamma.mp4"}, {"Gamma 2", "gamma two.mp4"}};
    std::vector<Item> dirItems, fileItems;
    bool treeOk = fs::is_directory(disk);
    for (const auto& m : movieDirs) {
        const fs::path f = disk / m.first / m.second;
        std::error_code ec;
        treeOk = treeOk && fs::is_regular_file(f, ec);
        dirItems.push_back({m.first + "/", shelf + "/" + m.first + "/" + m.second, stamp(disk / m.first),
                            treeOk ? static_cast<long long>(fs::file_size(f, ec)) : 0});
    }
    for (const char* n : {"loose.mp4", "aaa loose.mkv"}) {
        std::error_code ec;
        treeOk = treeOk && fs::is_regular_file(disk / n, ec);
        fileItems.push_back({n, shelf + "/" + n, stamp(disk / n), treeOk ? static_cast<long long>(fs::file_size(disk / n, ec)) : 0});
    }
    if (!check(treeOk, tag + "the Movie Shelf is in the served copy")) return;
    // The browser's order, as the share shows it: folders (no size on a share: ties in Largest fall to the
    // name), then files; `rev` flips the key only.
    auto expected = [&](int mode, bool rev) {
        auto order = [mode, rev](bool dirs) {
            return [mode, rev, dirs](const Item& a, const Item& b) {
                if (mode == 1 && a.mtime != b.mtime) return rev ? a.mtime < b.mtime : a.mtime > b.mtime;
                if (mode == 2 && !dirs && a.size != b.size) return rev ? a.size < b.size : a.size > b.size;
                if (mode == 0 && rev) return b.label < a.label;
                return a.label < b.label;
            };
        };
        std::vector<Item> d = dirItems, f = fileItems;
        std::stable_sort(d.begin(), d.end(), order(true));
        std::stable_sort(f.begin(), f.end(), order(false));
        std::vector<std::string> out;
        for (const Item& i : d) out.push_back(i.path);
        for (const Item& i : f) out.push_back(i.path);
        return out;
    };
    auto fromBrowser = [&](const Browser& b, const std::string& folder) {  // (the App's own copy)
        std::vector<FolderMediaEntry> out;
        copyBrowsedFolderRows(b.currentLocation(), folder, b.entries(), out);
        return out;
    };
    auto join = [](const std::vector<std::string>& v) {
        std::string s;
        for (const std::string& p : v) s += p.substr(p.rfind('/') + 1) + " | ";
        return s;
    };
    const char* const names[3] = {"Name", "Newest", "Largest"};
    Browser b;
    if (!navigate(b, shelf)) {
        check(false, tag + "the Movie Shelf opens");
        return;
    }
    const std::string chosen = shelf + "/Gamma 2";
    for (int mode = 0; mode < 3; ++mode) {
        for (bool rev : {false, true}) {
            const std::string what = std::string(names[mode]) + (rev ? " reversed" : "");
            const std::vector<std::string> want = expected(mode, rev);
            RemoteFolderLister lister;
            PlayFolderRequest req;
            req.dir = chosen;
            req.sortMode = mode;
            req.sortRev = rev;
            PlayFolderPlan noRows = planPlayFolder(req, makeFolderLister(lister));
            b.setSortMode(mode, rev);
            req.haveRows = true;
            req.rows = fromBrowser(b, shelf);
            PlayFolderPlan withRows = planPlayFolder(req, makeFolderLister(lister));
            check(noRows.ok && noRows.groups.videos == want && noRows.start == shelf + "/Gamma 2/gamma two.mp4",
                  tag + what + ": a movie folder's card, the folder listed (no rows): the movies in the browser's order, starting with its own",
                  noRows.ok ? "got " + join(noRows.groups.videos) : "not ok");
            check(withRows.ok && withRows.groups.videos == want && withRows.start == noRows.start,
                  tag + what + ": ... and with the browser's rows (the share's own order): the same playlist",
                  withRows.ok ? "got " + join(withRows.groups.videos) : "not ok");
        }
    }
    // Keys: what the listing says, for every video (the filmstrip's network thumbnail key).
    {
        RemoteFolderLister lister;
        PlayFolderRequest req;
        req.dir = chosen;
        PlayFolderPlan plan = planPlayFolder(req, makeFolderLister(lister));
        int right = 0, all = 0;
        for (const std::vector<Item>* v : {&dirItems, &fileItems}) {
            for (const Item& i : *v) {
                ++all;
                const std::string rel = i.path.substr(shelf.size() + 1);
                for (const FolderMediaEntry& k : plan.keys) {
                    if (k.path == i.path && k.size == i.size && k.mtime == stamp(disk / rel)) ++right;
                }
            }
        }
        check(right == all, tag + "the plan's keys: every movie's size and date as listed, the movies inside folders included",
              std::to_string(right) + " of " + std::to_string(all));
        check(plan.movieFolders == 4 && plan.dirsLooked == 8 && plan.dirsSkipped == 0,
              tag + "of the 8 folders 4 are movie folders (two videos, pictures, a .webm clip and an empty one are not)",
              std::to_string(plan.movieFolders) + " of " + std::to_string(plan.dirsLooked));
    }
    // The shelf's own card: its movie folders' movies, then its two files (no pictures), played as a playlist.
    {
        RemoteFolderLister lister;
        PlayFolderRequest req;
        req.dir = shelf;
        PlayFolderPlan plan = planPlayFolder(req, makeFolderLister(lister));
        check(plan.ok && plan.groups.videos == expected(0, false) && plan.groups.pictures.empty() && plan.start.empty() &&
                  folderPlayChoice(plan.groups) == FolderPlayChoice::Videos,
              tag + "Play Folder on the shelf's card: the four movies and the two files as one playlist", join(plan.groups.videos));
    }
    // A video file: the browsed folder's playlist, starting at that file.
    {
        b.setSortMode(0, false);
        RemoteFolderLister lister;
        PlayFolderRequest req;
        req.file = shelf + "/loose.mp4";
        req.haveRows = true;
        req.rows = fromBrowser(b, shelf);
        PlayFolderPlan plan = planPlayFolder(req, makeFolderLister(lister));
        check(plan.ok && plan.groups.videos == expected(0, false) && plan.start == req.file,
              tag + "Play Folder on a movie file: the same playlist, starting at that file", join(plan.groups.videos));
    }
    // A cap: the chosen folder first, then the first in the order; the rest left out.
    {
        RemoteFolderLister lister;
        PlayFolderRequest req;
        req.dir = shelf;  // (a parent: all its folders are candidates)
        req.limits.maxDirs = 3;
        PlayFolderPlan plan = planPlayFolder(req, makeFolderLister(lister));
        check(plan.ok && plan.dirsLooked == 3 && plan.dirsSkipped == 5 && plan.movieFolders >= 1 && plan.movieFolders <= 3,
              tag + "a cap of 3 folders: three looked into, the other five left out, what was found kept",
              std::to_string(plan.dirsLooked) + " looked, " + std::to_string(plan.dirsSkipped) + " left out, " +
                  std::to_string(plan.movieFolders) + " movie folders");
        PlayFolderRequest one;
        one.dir = chosen;
        one.limits.maxDirs = 1;
        one.haveRows = true;
        one.rows = fromBrowser(b, shelf);
        plan = planPlayFolder(one, makeFolderLister(lister));
        check(plan.ok && plan.dirsLooked == 1 && plan.start == shelf + "/Gamma 2/gamma two.mp4" &&
                  std::find(plan.groups.videos.begin(), plan.groups.videos.end(), plan.start) != plan.groups.videos.end(),
              tag + "a cap of 1: the folder Play Folder was chosen on is still looked into and plays");
    }
    // A cancel is quick: the lister is asked once more, then the job ends without waiting for the rest.
    {
        RemoteFolderLister lister;
        std::atomic<int> calls{0};
        const std::function<bool()> cancelled = [&] { return calls.load() >= 2; };
        FolderLister inner = makeFolderLister(lister, cancelled);
        FolderLister counting = [&](const std::string& d, std::vector<FolderMediaEntry>& o, std::string& e) {
            ++calls;
            return inner(d, o, e);
        };
        PlayFolderRequest req;
        req.dir = shelf;
        const auto t0 = Clock::now();
        PlayFolderPlan plan = planPlayFolder(req, counting, cancelled);
        check(plan.cancelled && calls.load() <= 3 && since(t0) < 3.0, tag + "a cancel ends the job at once (no more folders are asked for)",
              std::to_string(calls.load()) + " listings, " + std::to_string(since(t0)).substr(0, 5) + " s");
        std::vector<RemoteEntry> r;
        std::string err;
        const bool ok = listRemoteFolder(shelf, r, err, [] { return true; });
        check(!ok && err == kRemoteListCancelled, tag + "listRemoteFolder with a cancel already given does not even start");
        if (shelf.rfind("smb://", 0) != 0) {
            // sftp / WebDAV: a cancel is also asked inside the listing (between entries; about once a second
            // while a WebDAV request waits), so it ends there and not only before the next folder. The
            // request may be answered before curl asks (loopback): then the listing simply completes.
            r.clear();
            std::string rerr;
            const auto t1 = Clock::now();
            const bool rok = remoteList(shelf, r, rerr, [] { return true; });
            const bool sftp = shelf.rfind("sftp://", 0) == 0;
            check((!rok && rerr == "cancelled") || (!sftp && rok), tag + "remoteList with a cancel that is true ends as cancelled",
                  std::string(rok ? "listed" : rerr) + ", " + std::to_string(since(t1)).substr(0, 5) + " s");
            r.clear();
            const bool again = remoteList(shelf, r, rerr, [] { return false; });
            check(again && !r.empty(), tag + "... and the same server lists fine right after (the connection is not left broken)");
        }
    }
    // The connection: listing the 8 folders through one RemoteFolderLister against one connect each.
    {
        const std::vector<std::string> dirs = {"Alpha (1999)", "Beta & Co", "Gamma", "Gamma 2", "Double Feature", "Poster Wall", "Clip Box", "Nothing Here"};
        double sharedSecs = 0, plainSecs = 0;
        int got = 0;
        for (int round = 0; round < 3; ++round) {
            RemoteFolderLister lister;
            auto t0 = Clock::now();
            for (const std::string& d : dirs) {
                std::vector<RemoteEntry> r;
                std::string err;
                if (lister.list(shelf + "/" + d, r, err)) ++got;
            }
            sharedSecs += since(t0);
            t0 = Clock::now();
            for (const std::string& d : dirs) {
                std::vector<RemoteEntry> r;
                std::string err;
                listRemoteFolder(shelf + "/" + d, r, err);
            }
            plainSecs += since(t0);
        }
        check(got == 24, tag + "one RemoteFolderLister lists all 8 folders (3 rounds)", std::to_string(got) + " of 24");
        info(tag + "8 folder listings, 3 rounds", "kept connection " + std::to_string(sharedSecs / 3).substr(0, 5) + " s, a connection each " +
                                                     std::to_string(plainSecs / 3).substr(0, 5) + " s");
    }
}

void musicTests(const Target& t) {
    const std::string tag = "music/" + t.id + ": ";
    Browser b;
    const std::vector<Browser::Entry> rows = videoRows(b, t.base + "/Music");
    if (!check(rows.size() == 5, tag + "the Music folder lists 3 tracks, broken.mp3 and a playlist", std::to_string(rows.size()))) return;
    const Browser::Entry* e1 = findRow(rows, "01 track.mp3");
    const Browser::Entry* e2 = findRow(rows, "02 track.flac");
    const Browser::Entry* e3 = findRow(rows, "03 track.ogg");
    const Browser::Entry* eb = findRow(rows, "broken.mp3");
    const Browser::Entry* list = findRow(rows, "queue.pls");
    if (!check(e1 && e2 && e3 && eb && list, tag + "all 5 Music entries found")) return;

    std::string readError;
    const auto parsed = readPlaylistFile(list->path, {}, &readError);
    if (check(parsed.ok && parsed.entries.size() == 4 &&
                  parsed.entries[0].path == t.base + "/Music/missing.mp3" && parsed.entries[1].path == e1->path &&
                  parsed.entries[1].title == "First playable track" && parsed.entries[2].path == e1->path &&
                  parsed.entries[3].path == e3->path,
              tag + "share PLS resolves relative tracks in numeric order and keeps duplicates", readError)) {
        MediaEngine missing;
        const auto& first = parsed.entries.front().path;
        const bool opened = missing.open(first);
        const std::string why = missing.lastError();
        check(!opened && why == kRemoteNotFoundError && classifyMusicOpenFailure(first, why) == MusicOpenFailure::Skip,
              tag + "a missing first playlist track produces a skippable share error", why);
    }

    struct Want { const Browser::Entry* e; const char* title; };
    const Want wants[] = {{e1, "Track One"}, {e2, "Track Two"}, {e3, "Track Three"}};
    for (const Want& w : wants) {
        AudioTags tags;
        const bool ok = probeRemoteAudioTags(w.e->path, tags);
        check(ok && tags.title == w.title && tags.artist == "Share Artist" && tags.album == "Share Album" &&
                  tags.duration > 1.5 && tags.duration < 2.5,
              tag + "probeRemoteAudioTags reads " + w.e->label);
    }
    {
        AudioTags bad;
        check(!probeRemoteAudioTags(eb->path, bad), tag + "probeRemoteAudioTags fails cleanly on broken.mp3");
    }
    {
        MusicQueue q;
        q.set({e1->path, e2->path, e3->path}, 1);
        const auto t0 = Clock::now();
        while (since(t0) < 10.0) {
            if (q.track(0).probed && q.track(1).probed && q.track(2).probed) break;
            nap(20);
        }
        check(q.track(0).title == "Track One" && q.track(1).title == "Track Two" && q.track(2).title == "Track Three" &&
                  q.track(1).artist == "Share Artist" && q.totalDuration() > 4.5,
              tag + "MusicQueue probes all 3 share tracks in background");
    }
    {
        // Stage 3 adds queue rows while playback may own the network share. The detached add worker must
        // wait and retry after playback releases it, and one result must tag duplicate live rows too.
        struct StreamGuard {
            bool open = true;
            StreamGuard() {
                netplay::streamOpened();
                netplay::waitBegin();
            }
            void close() {
                if (!open) return;
                netplay::waitEnd();
                netplay::streamClosed();
                open = false;
            }
            ~StreamGuard() { close(); }
        } guard;
        AudioTags currentTags;
        currentTags.title = "Track One";
        MusicQueue q;
        q.set({e1->path}, 0, &currentTags);
        q.addTracks({e2->path, e2->path});
        nap(300);
        const bool waited = !q.track(1).probed && !q.track(2).probed;
        guard.close();
        const auto t0 = Clock::now();
        while (since(t0) < 10.0 && (!q.track(1).probed || !q.track(2).probed)) nap(20);
        check(waited && q.track(1).title == "Track Two" && q.track(2).title == "Track Two" &&
                  q.track(1).probed && q.track(2).probed,
              tag + "added queue rows retry a busy share probe and tag duplicate paths");
    }
    {
        netplay::streamOpened();
        netplay::waitBegin();
        AudioTags skipped;
        bool interrupted = false;
        const bool ok = probeRemoteAudioTags(e1->path, skipped, [] { return netplay::busy(); }, &interrupted);
        netplay::waitEnd();
        netplay::streamClosed();
        AudioTags resumed;
        bool interruptedAfter = false;
        const bool okAfter = probeRemoteAudioTags(e1->path, resumed, [] { return netplay::busy(); }, &interruptedAfter);
        check(!ok && interrupted && okAfter && !interruptedAfter && resumed.title == "Track One",
              tag + "probeRemoteAudioTags yields when netplay::busy() and succeeds once idle");
    }
    if (t.id == "smb-guest") {
        // SMB tag probe must also wait while an SMB stream is open even after netplay::busy() clears (> 3 s idle),
        // matching ThumbnailCache's SMB-lock rule.
        struct StreamGuard {
            bool open = false;
            StreamGuard() {
                netplay::streamOpened();
                open = true;
            }
            void close() {
                if (open) {
                    netplay::streamClosed();
                    open = false;
                }
            }
            ~StreamGuard() { close(); }
        } guard;
        nap(3200);
        const bool idleWithOpenStream = !netplay::busy() && netplay::openStreams() > 0;
        AudioTags firstTags;
        firstTags.title = "Track One";
        MusicQueue q;
        q.set({e1->path, e2->path}, 0, &firstTags);
        nap(400);
        const bool waitedWhileOpen = !q.track(1).probed;
        guard.close();
        const auto t0 = Clock::now();
        while (since(t0) < 5.0) {
            if (q.track(1).probed) break;
            nap(20);
        }
        check(idleWithOpenStream && waitedWhileOpen && q.track(1).probed && q.track(1).title == "Track Two",
              tag + "SMB MusicQueue probe waits while netplay::openStreams() > 0 even when !busy()");
    }
}

// The library index over a real share (app/music_index): added, read, unchanged, waiting for playback.
void musicIndexTests(const Target& t) {
    const std::string tag = "music/" + t.id + ": index: ";
    const std::string dir = C.dir + "/music-index-" + t.id;
    std::error_code ec;
    fs::remove_all(dir, ec);
    std::atomic<int> reads{0};
    MusicIndex::Options o;
    o.configDir = dir + "/config";
    o.cacheDir = dir + "/cache";
    o.defaultRoots = {dir + "/none"};
    o.readTags = [&reads](const std::string& p, AudioTags& out, const std::function<bool()>& cancelled) {
        ++reads;
        bool interrupted = false;
        if (probeRemoteAudioTags(p, out, cancelled, &interrupted)) return MusicRead::Ok;
        return interrupted ? MusicRead::Interrupted : MusicRead::NoAudio;
    };
    MusicIndex index(std::move(o));
    index.start();
    netplay::streamOpened();
    netplay::waitBegin();
    const bool added = index.addRoot(t.base + "/Music") == MusicRootCheck::Ok;
    nap(700);
    const bool waited = added && index.progress().waiting && index.progress().folders == 0;
    netplay::waitEnd();
    netplay::streamClosed();
    const bool done = index.waitIdleForTest(std::chrono::seconds(30));
    auto snap = index.snapshot();
    check(waited && done, tag + "the scan waits while playback uses the network, then runs");
    const MusicLibrary& lib = *snap->library;
    check(lib.size() == 3 && lib.albums().size() == 1 && lib.albums()[0].title == "Share Album" && lib.albums()[0].artist == "Share Artist" &&
              lib.search("track two").tracks.size() == 1 && snap->roots.size() == 2 && snap->roots[1].state == MusicRootState::Ready,
          tag + "3 tracks in one album, broken.mp3 left out", std::to_string(lib.size()));
    const int first = reads;
    index.rescan();
    index.waitIdleForTest(std::chrono::seconds(30));
    check(first == 4 && reads - first == 1 && index.snapshot()->library->size() == 3, tag + "a rescan opens only broken.mp3 again",
          std::to_string(first) + " then " + std::to_string(reads - first));
}

void pictureTests(const Target& t) {
    const std::string tag = "pictures/" + t.id + ": ";
    Browser b;
    const std::vector<Browser::Entry> pics = videoRows(b, t.base + "/Pictures");
    if (!check(pics.size() == 5, tag + "the Pictures folder lists its 4 pictures and the clip", std::to_string(pics.size()))) return;
    bool allPics = true;
    for (const Browser::Entry& e : pics) allPics = allPics && (isPictureFile(e.label) || isWebClipFile(e.label));
    check(allPics, tag + "every row is a picture or a web clip");
    {   // The slideshow's own list (pictures and .webm clips) against the picture-only one.
        const Browser::Entry* pic = findRow(pics, "plain.jpg");
        const std::vector<std::string> all = pic ? collectFolderMedia(pic->path, FolderMediaKind::PicturesAndClips, b)
                                                 : std::vector<std::string>();
        const std::vector<std::string> only = pic ? collectFolderMedia(pic->path, FolderMediaKind::Pictures, b)
                                                  : std::vector<std::string>();
        const Browser::Entry* clip = findRow(pics, "clip.webm");
        const bool hasClip = clip && std::find(all.begin(), all.end(), clip->path) != all.end();
        const bool clipOut = clip && std::find(only.begin(), only.end(), clip->path) == only.end();
        check(all.size() == 5 && only.size() == 4 && hasClip && clipOut,
              tag + "the slideshow lists the web clip with the pictures; the picture-only list does not (" +
                  std::to_string(all.size()) + " / " + std::to_string(only.size()) + ")");
    }
    if (const Browser::Entry* clip = findRow(pics, "clip.webm")) {
        // The clip opens through the video path a slideshow uses (MediaEngine), with frames.
        const PlayOut o = playOnce(clip->path, false);
        check(o.opened && o.w == 320 && o.h == 240 && o.duration > 1.5 && o.frames >= 5,
              tag + "clip.webm in the picture folder opens as a video (320x240, " + std::to_string(o.duration).substr(0, 4) +
                  " s, " + std::to_string(o.frames) + " frames)",
              o.opened ? "" : o.err);
    }
    auto decode = [&](const char* name, PictureDecodeOptions o, DecodedPicture& out) {
        const Browser::Entry* e = findRow(pics, name);
        if (!e) return false;
        o.nameHint = e->label;
        return decodePicture(e->path, o, out);
    };
    {
        DecodedPicture d;
        const bool ok = decode("plain.jpg", {}, d);
        check(ok && d.width == 320 && d.height == 240 && d.frames.size() == 1 && !d.animated, tag + "plain.jpg: decoded 320x240, one frame",
              std::to_string(d.width) + "x" + std::to_string(d.height));
    }
    {
        DecodedPicture d;
        const bool ok = decode("turned (6).jpg", {}, d);
        check(ok && d.width == 240 && d.height == 320 && d.exifOrientation == 6, tag + "EXIF orientation 6: shown upright, 240x320",
              std::to_string(d.width) + "x" + std::to_string(d.height) + " exif " + std::to_string(d.exifOrientation));
    }
    {
        DecodedPicture d;
        PictureDecodeOptions o;
        o.extraQuarterTurnsCw = 1;
        const bool ok = decode("plain.jpg", o, d);
        check(ok && d.width == 240 && d.height == 320, tag + "plain.jpg turned a quarter: 240x320");
    }
    {
        DecodedPicture d;
        const bool ok = decode("shot.png", {}, d);
        check(ok && d.width == 320 && d.height == 240, tag + "shot.png: decoded 320x240");
    }
    {
        DecodedPicture d;
        const bool ok = decode("loop.gif", {}, d);
        check(ok && d.animated && d.frames.size() == 3 && d.width == 320, tag + "loop.gif: 3 frames",
              std::to_string(d.frames.size()) + " frames, " + std::to_string(d.width) + " wide");
    }
    {   // the thumbnails
        clearThumbDir();
        ThumbnailCache tc;
        auto got = fetchThumbs(tc, pics, 60);
        std::vector<std::string> bad;
        for (const Browser::Entry& e : pics) {
            if (!isPictureFile(e.label)) continue;  // (the .webm clip is a video card, not a still)
            const ThumbGot& g = got[e.path];
            const bool turned = contains(e.label, "turned");
            const int w = turned ? 240 : 320, h = turned ? 320 : 240;
            if (!(g.pic && g.meta && realPicture(g.rgba) && g.m.width == w && g.m.height == h && g.m.durationSec == 0.0))
                bad.push_back(e.label + ": " + metaText(g));
        }
        check(bad.empty(), tag + "a thumbnail with a real picture and the upright size for each picture", bad.empty() ? "" : join(bad, 4));
    }
    {   // a file that is not a picture, under a picture name: a plain failure
        DecodedPicture d;
        const Browser::Entry* e = findRow(pics, "plain.jpg");
        PictureDecodeOptions o;
        std::atomic<bool> cancel{true};
        o.cancel = &cancel;
        const bool ok = e && decodePicture(e->path, o, d);
        check(!ok && d.errorKind == PictureErrorKind::Cancelled, tag + "a cancelled read stops at once", std::to_string(static_cast<int>(d.errorKind)));
        check(d.error.find("Pictures") == std::string::npos && d.error.find(".jpg") == std::string::npos, tag + "the error text carries no name");
    }
}

// ---------------------------------------------------------------------------------------------
// 9b. Turned pictures kept for good (docs/PICTURE_VIEWER.md 6.5): the JPEG orientation writer over each
//     protocol, the player's own memory with the thumbnails that follow it.
// ---------------------------------------------------------------------------------------------

// The orientation (1..8) a JPEG's bytes carry: the one the planner finds nothing to change for. 0 = none.
int jpegOrientationOf(const std::string& bytes) {
    for (int o = 1; o <= 8; ++o) {
        const JpegOrientationPlan p = planJpegOrientation(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), o);
        if (p.kind == JpegOrientationPlan::Kind::NoChange) return o;
    }
    return 0;
}
// From the first start-of-scan marker on: what the writer must never touch.
std::string scanBytesOf(const std::string& bytes) {
    const std::size_t at = bytes.find("\xff\xda");
    return at == std::string::npos ? std::string() : bytes.substr(at);
}
long long diskMtime(const fs::path& p) {
    struct stat st{};
    return ::stat(p.c_str(), &st) == 0 ? static_cast<long long>(st.st_mtime) : -1;
}
void setDiskMtime(const fs::path& p, long long secs) {
    timespec ts[2] = {{static_cast<time_t>(secs), 0}, {static_cast<time_t>(secs), 0}};
    ::utimensat(AT_FDCWD, p.c_str(), ts, 0);
}
bool leftoverTemp(const fs::path& dir) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().filename().string().find(".pvtmp") != std::string::npos) return true;
    }
    return false;
}

void playlistWriteTests(const Target& t) {
    using SaveResult = PlaylistStore::SaveResult;
    const std::string tag = "playlist save/" + t.id + ": ";
    const fs::path directory = t.dir / "Playlist Write Test";
    const fs::path staged = fs::path(C.dir) / "playlist-write-fixture.txt";
    const std::string base = t.base + "/Playlist Write Test/";
    if (!check(runAsRoot({"mkdir", "-p", directory.string()}) &&
                  runAsRoot({"chmod", "777", directory.string()}), tag + "create the served test folder")) return;
    auto stageFile = [&](const fs::path& dest, const std::string& bytes, const char* mode) {
        std::ofstream(staged) << bytes;
        return runAsRoot({"cp", staged.string(), dest.string()}) &&
               runAsRoot({"chown", C.user + ":" + C.user, dest.string()}) &&
               runAsRoot({"chmod", mode, dest.string()});
    };
    const std::string m3u = "#EXTM3U\n#EXTINF:42,First\n../Music/01 track.mp3\n"
                            "#EXTINF:24,Duplicate\n#EXTVLCOPT:http-user-agent=Share Test\n../Music/01 track.mp3\n"
                            "../Music/02 track.flac\n";
    const std::string pls = "[playlist]\nFile1=../Music/01 track.mp3\nTitle1=First\nLength1=42\n"
                            "File2=../Music/01 track.mp3\nTitle2=Duplicate\nLength2=24\nCustom2=Share Test\n"
                            "File3=../Music/02 track.flac\nNumberOfEntries=3\nVersion=2\n";
    PlaylistStore store;
    for (const std::string ext : {"m3u", "m3u8", "pls"}) {
        const auto disk = directory / ("Mix." + ext);
        const auto uri = base + disk.filename().string();
        if (!check(stageFile(disk, ext == "pls" ? pls : m3u, "666"), tag + ext + " fixture is served")) continue;
        struct stat before{}, after{};
        ::stat(disk.c_str(), &before);
        auto original = readPlaylistFile(uri).entries;
        if (!check(original.size() == 3 && original.front().path == t.base + "/Music/01 track.mp3",
                   tag + ext + " reads relative paths from the share")) continue;
        std::swap(original[0], original[1]);
        original.pop_back();
        // A local absolute track must remain local when the playlist itself lives on the share.
        original.push_back({"/media/local song.mp3", "Local track", "12"});
        const auto result = store.saveFile(uri, original);
        ::stat(disk.c_str(), &after);
        check(result == SaveResult::Saved && readPlaylistFile(uri).entries == original,
              tag + ext + " writes back in row order with duplicate metadata and a local track", std::to_string(static_cast<int>(result)));
        const std::string written = readFile(disk);
        check(before.st_ino != after.st_ino && !leftoverTemp(directory) &&
                  written.rfind(ext == "pls" ? "[playlist]" : "#EXTM3U", 0) == 0 &&
                  contains(written, "../Music/01 track.mp3") && contains(written, "file:///media/local%20song.mp3") &&
                  contains(written, ext == "pls" ? "Custom1=Share Test\n"
                                                : "#EXTINF:24,Duplicate\n#EXTVLCOPT:http-user-agent=Share Test\n"),
              tag + ext + " keeps relative paths and entry options on replacement and cleans the temporary file");
    }

    const fs::path readOnly = directory / "Read Only";
    const bool protectedFixture = runAsRoot({"mkdir", "-p", readOnly.string()}) &&
        stageFile(readOnly / "Mix.m3u8", m3u, "444") && runAsRoot({"chmod", "555", readOnly.string()});
    if (check(protectedFixture, tag + "create a playlist in a read-only location")) {
        const auto result = store.saveFile(base + "Read Only/Mix.m3u8", {{t.base + "/Music/03 track.ogg", {}, {}}});
        // mod_dav_fs returns HTTP 500 for a file-system permission denial.
        const bool refused = result == SaveResult::ReadOnly || (t.proto == "dav" && result == SaveResult::WriteFailed);
        check(refused && readFile(readOnly / "Mix.m3u8") == m3u && !leftoverTemp(readOnly),
              tag + "read-only playlist stays intact", std::to_string(static_cast<int>(result)));
    }

    if (t.proto != "dav") {
        const fs::path restricted = directory / "No Rename";
        const bool fixture = runAsRoot({"mkdir", "-p", restricted.string()}) &&
            stageFile(restricted / "Mix.m3u8", m3u, "666") && runAsRoot({"chmod", "555", restricted.string()});
        if (check(fixture, tag + "create a writable playlist in a directory that rejects temporary files")) {
            const std::string uri = base + "No Rename/Mix.m3u8";
            const std::vector<PlaylistEntry> shorter = {{t.base + "/Music/03 track.ogg", {}, {}}};
            const auto result = store.saveFile(uri, shorter);
            check(result == SaveResult::Saved && readPlaylistFile(uri).entries == shorter && !leftoverTemp(restricted),
                  tag + "in-place overwrite truncates old rows when the share disallows a replacement",
                  std::to_string(static_cast<int>(result)));
        }
    }

    const std::string linked = base + "Mix.m3u8";
    const bool added = store.editLink(linked, false) == PlaylistStore::LinkResult::Updated;
    auto available = [&](bool expected) {
        const auto library = store.library();
        return std::any_of(library.begin(), library.end(), [&](const auto& entry) {
            return entry.path == linked && entry.linked && entry.available == expected;
        });
    };
    check(added && available(true), tag + "external share link is listed as available");
    check(runAsRoot({"rm", (directory / "Mix.m3u8").string()}) && available(false),
          tag + "a missing share playlist stays listed as unavailable");
    store.editLink(linked, true);
    runAsRoot({"rm", "-rf", directory.string()});
}

const char* writeName(OrientationWrite w) {
    switch (w) {
        case OrientationWrite::Written: return "written";
        case OrientationWrite::NoChange: return "no change";
        case OrientationWrite::Refused: return "refused";
        case OrientationWrite::ReadOnly: return "read-only";
        case OrientationWrite::Changed: return "changed";
        case OrientationWrite::Busy: return "busy";
        case OrientationWrite::Network: return "network";
        case OrientationWrite::Login: return "login";
        case OrientationWrite::Failed: return "failed";
    }
    return "?";
}
constexpr long long kTurnDate = 1551693600;  // 2019-03-04 10:00:00 UTC

// The served "Turn Test" folder of a target (made here, so nothing else in the tree changes), owned by the
// test user the servers act as and open to everybody: returns its local path, or an empty path when it cannot be made.
fs::path makeTurnFolder(const Target& t) {
    const fs::path dir = t.dir / "Turn Test";
    const fs::path media = fs::path(C.dir) / "media";
    std::error_code ec;
    if (!fs::exists(media / "pic.jpg", ec) || !fs::exists(media / "pic6.jpg", ec)) return {};
    bool ok = runAsRoot({"rm", "-rf", dir.string()}) && runAsRoot({"mkdir", dir.string()});
    const struct { const char* from; const char* to; } files[] = {
        {"pic.jpg", "plain.jpg"}, {"pic6.jpg", "tagged.jpg"}, {"pic.jpg", "changed.jpg"}, {"pic.jpg", "busy.jpg"},
        {"pic.jpg", "thumb.jpg"}, {"pic.jpg", "service.jpg"}, {"pic.png", "shot.png"},
    };
    for (const auto& f : files) {
        ok = ok && runAsRoot({"cp", (media / f.from).string(), (dir / f.to).string()}) &&
             runAsRoot({"touch", "-d", "@" + std::to_string(kTurnDate), (dir / f.to).string()});
    }
    // (a guest of a public share is not the owner: it goes by the "other" bits, as the rest of that share)
    ok = ok && runAsRoot({"chown", "-R", C.user + ":" + C.user, dir.string()}) && runAsRoot({"chmod", "-R", "a+rwX", dir.string()});
    return ok ? dir : fs::path();
}
void removeTurnFolder(const fs::path& dir) { runAsRoot({"rm", "-rf", dir.string()}); }

void turnTests(const Target& t) {
    const std::string tag = "turn/" + t.id + ": ";
    const fs::path dir = makeTurnFolder(t);
    if (dir.empty()) {
        skip(tag + "turn tests", "the test folder could not be made");
        return;
    }
    Browser b;
    if (!navigate(b, t.base + "/Turn Test")) {
        check(false, tag + "the Turn Test folder lists");
        return;
    }
    const std::vector<Browser::Entry> list = rows(b);
    auto row = [&](const char* name) { return findRow(list, name); };
    const bool dav = t.proto == "dav";
    // An anonymous guest (the two public shares) cannot set the date of a file it just made: Samba creates it
    // with its "create mask" (0744) and a guest gets no say over the times of it. The write itself works.
    const bool guest = t.proto == "smb" && !t.needsLogin;
    auto bytesOf = [&](const char* name) { return readFile(dir / name); };
    auto decode = [&](const Browser::Entry& e, DecodedPicture& d) {
        PictureDecodeOptions o;
        o.nameHint = e.label;
        return decodePicture(e.path, o, d);
    };

    {   // A JPEG without an Exif block: a segment is added (a rewrite of the file).
        const Browser::Entry* e = row("plain.jpg");
        if (!check(e != nullptr, tag + "plain.jpg is listed")) return;
        const std::string before = bytesOf("plain.jpg");
        const OrientationWriteResult r = writePictureOrientation(e->path, 6, e->size, e->mtime);
        const std::string after = bytesOf("plain.jpg");
        check(r.status == OrientationWrite::Written, tag + "no Exif block: the orientation is written", writeName(r.status));
        check(jpegOrientationOf(after) == 6, tag + "the file on the server now says orientation 6", std::to_string(jpegOrientationOf(after)));
        check(after.size() > before.size() && after.size() - before.size() < 64 && scanBytesOf(after) == scanBytesOf(before),
              tag + "only a small header grew: the picture data is byte for byte the same",
              std::to_string(before.size()) + " -> " + std::to_string(after.size()));
        if (!dav && !guest) check(diskMtime(dir / "plain.jpg") == kTurnDate, tag + "the modification time is kept", std::to_string(diskMtime(dir / "plain.jpg")));
        else info(tag + "the modification time of a rewritten file is not kept here", dav ? "a PUT sets it" : "an anonymous guest cannot set times (Samba's create mask)");
        check(r.size == static_cast<long long>(after.size()) && (r.mtime == diskMtime(dir / "plain.jpg") || (guest && r.mtime == -1)),
              tag + "the result carries the file's new size and date", std::to_string(r.size) + " / " + std::to_string(r.mtime));
        check(!leftoverTemp(dir), tag + "no temporary file is left behind");
        DecodedPicture d;
        const bool ok = decode(*e, d);
        check(ok && d.exifOrientation == 6 && d.width == 240 && d.height == 320, tag + "read back through the decoder: orientation 6, shown 240x320",
              std::to_string(d.width) + "x" + std::to_string(d.height) + " exif " + std::to_string(d.exifOrientation));
    }
    {   // A JPEG with the tag (6): the two bytes are changed in place, the file keeps its size.
        const Browser::Entry* e = row("tagged.jpg");
        if (check(e != nullptr, tag + "tagged.jpg is listed")) {
            const std::string before = bytesOf("tagged.jpg");
            const OrientationWriteResult r = writePictureOrientation(e->path, 8, e->size, e->mtime);
            const std::string after = bytesOf("tagged.jpg");
            check(r.status == OrientationWrite::Written, tag + "tagged: the orientation is written", writeName(r.status));
            check(jpegOrientationOf(after) == 8 && after.size() == before.size() && scanBytesOf(after) == scanBytesOf(before),
                  tag + "tagged: orientation 8, same size, same picture data");
            if (!dav) check(diskMtime(dir / "tagged.jpg") == kTurnDate, tag + "tagged: the modification time is kept");
            check(!leftoverTemp(dir), tag + "tagged: no temporary file is left behind");
            // The same again, as the player does with the stamps the first write reported: nothing to do.
            const OrientationWriteResult again = writePictureOrientation(e->path, 8, r.size, r.mtime);
            check(again.status == OrientationWrite::NoChange, tag + "the same orientation again: nothing to write", writeName(again.status));
            // And back to the original, still with the reported stamps.
            const OrientationWriteResult back = writePictureOrientation(e->path, 6, r.size, r.mtime);
            check(back.status == OrientationWrite::Written && bytesOf("tagged.jpg") == before, tag + "turned back: the file is byte for byte the first one",
                  writeName(back.status));
        }
    }
    {   // A file somebody changed since the player saw it: nothing is written.
        const Browser::Entry* e = row("changed.jpg");
        if (check(e != nullptr, tag + "changed.jpg is listed")) {
            const std::string before = bytesOf("changed.jpg");
            const OrientationWriteResult wrongSize = writePictureOrientation(e->path, 6, e->size + 1, e->mtime);
            const OrientationWriteResult wrongDate = writePictureOrientation(e->path, 6, e->size, e->mtime - 7);
            check(wrongSize.status == OrientationWrite::Changed, tag + "another size than the player saw: refused as changed", writeName(wrongSize.status));
            check(wrongDate.status == OrientationWrite::Changed, tag + "another date than the player saw: refused as changed", writeName(wrongDate.status));
            check(bytesOf("changed.jpg") == before && diskMtime(dir / "changed.jpg") == kTurnDate && !leftoverTemp(dir),
                  tag + "a refused write leaves the file, its date and the folder as they were");
        }
    }
    {   // Never while a network video is open: Busy, untouched; written once it is closed.
        const Browser::Entry* e = row("busy.jpg");
        if (check(e != nullptr, tag + "busy.jpg is listed")) {
            const std::string before = bytesOf("busy.jpg");
            netplay::streamOpened();
            const OrientationWriteResult during = writePictureOrientation(e->path, 3, e->size, e->mtime);
            netplay::streamClosed();
            check(during.status == OrientationWrite::Busy && bytesOf("busy.jpg") == before, tag + "a network video is open: nothing is written (busy)", writeName(during.status));
            const OrientationWriteResult after = writePictureOrientation(e->path, 3, e->size, e->mtime);
            check(after.status == OrientationWrite::Written && jpegOrientationOf(bytesOf("busy.jpg")) == 3, tag + "the video closed: written", writeName(after.status));
        }
    }
    {   // Not a JPEG: the writer does not touch it (the player keeps the orientation itself).
        const Browser::Entry* e = row("shot.png");
        if (check(e != nullptr, tag + "shot.png is listed")) {
            const std::string before = bytesOf("shot.png");
            const OrientationWriteResult r = writePictureOrientation(e->path, 6, e->size, e->mtime);
            check(r.status == OrientationWrite::Refused && bytesOf("shot.png") == before, tag + "a PNG is refused and left alone", writeName(r.status));
        }
    }
    {   // The whole service: turned, flushed, written by its worker, the player's entry gone.
        const Browser::Entry* e = row("service.jpg");
        if (check(e != nullptr, tag + "service.jpg is listed")) {
            const fs::path pub = fs::path(C.dir) / ("turn-" + t.id + ".tsv"), vlt = fs::path(C.dir) / ("turn-" + t.id + ".vault");
            std::error_code ec;
            fs::remove(pub, ec);
            fs::remove(vlt, ec);
            PictureOrientationService svc(pub.string(), vlt.string());
            svc.load();
            svc.turned(e->path, 6, 1, e->size, e->mtime);
            check(svc.target(e->path, e->size, e->mtime) == 6 && svc.pending(e->path), tag + "service: a turned picture is remembered at once");
            svc.flush(e->path);
            const bool idle = svc.waitIdleForTest(60000);
            PictureOrientationService::Event ev;
            bool written = false;
            while (svc.poll(ev)) written = written || ev.kind == PictureOrientationService::EventKind::Written;
            check(idle && written && jpegOrientationOf(bytesOf("service.jpg")) == 6, tag + "service: the worker wrote it, and said so");
            check(svc.target(e->path, e->size, e->mtime) == 0 && svc.target(e->path) == 0, tag + "service: the file carries it now, the entry is gone");
            check(!leftoverTemp(dir), tag + "service: no temporary file is left behind");
            svc.shutdown();
        }
    }
    {   // Thumbnails follow the orientation, and again once it is forgotten.
        const Browser::Entry* e = row("thumb.jpg");
        if (check(e != nullptr, tag + "thumb.jpg is listed")) {
            clearThumbDir();
            std::mutex mu;
            int remembered = 0;
            long long askedSize = -2, askedMtime = -2;
            ThumbnailCache tc;
            tc.setOrientationLookup([&](const std::string& path, long long size, long long mtime) {
                std::lock_guard<std::mutex> lk(mu);
                if (path != e->path) return 0;
                askedSize = size;
                askedMtime = mtime;
                return remembered;
            });
            const std::vector<Browser::Entry> one{*e};
            auto first = fetchThumbs(tc, one, 60);
            const ThumbGot& g0 = first[e->path];
            check(g0.pic && g0.meta && g0.m.width == 320 && g0.m.height == 240 && realPicture(g0.rgba), tag + "thumbnail: upright as the file is, 320x240", metaText(g0));
            {
                std::lock_guard<std::mutex> lk(mu);
                remembered = 6;
            }
            tc.invalidate(e->path, e->size, e->mtime);
            auto turned = fetchThumbs(tc, one, 60);
            const ThumbGot& g1 = turned[e->path];
            check(g1.pic && g1.meta && g1.m.width == 240 && g1.m.height == 320 && realPicture(g1.rgba), tag + "thumbnail: turned at once after invalidate, 240x320", metaText(g1));
            {
                std::lock_guard<std::mutex> lk(mu);
                check(askedSize == e->size && askedMtime == e->mtime, tag + "thumbnail: the lookup is asked with the listing's size and date",
                      std::to_string(askedSize) + " / " + std::to_string(askedMtime));
                remembered = 0;
            }
            tc.invalidate(e->path, e->size, e->mtime);
            auto undone = fetchThumbs(tc, one, 60);
            const ThumbGot& g2 = undone[e->path];
            check(g2.pic && g2.meta && g2.m.width == 320 && g2.m.height == 240, tag + "thumbnail: forgotten, upright again", metaText(g2));
        }
    }
    removeTurnFolder(dir);
}

// A read-only share: refused cleanly (the player keeps the orientation itself and says so quietly).
void turnReadOnlyTests() {
    const Target& t = target("smb-locked");
    const std::string tag = "turn/" + t.id + ": ";
    const fs::path dir = makeTurnFolder(t);
    if (dir.empty()) {
        skip(tag + "turn tests", "the test folder could not be made");
        return;
    }
    Browser b;
    if (!navigate(b, t.root + "/Turn Test")) {
        check(false, tag + "the Turn Test folder lists");
        return;
    }
    const std::vector<Browser::Entry> list = rows(b);
    for (const char* name : {"plain.jpg", "tagged.jpg"}) {
        const Browser::Entry* e = findRow(list, name);
        if (!check(e != nullptr, tag + name + " is listed")) continue;
        const std::string before = readFile(dir / name);
        const OrientationWriteResult r = writePictureOrientation(e->path, 3, e->size, e->mtime);
        check(r.status == OrientationWrite::ReadOnly, tag + name + ": read-only share is refused", writeName(r.status));
        check(readFile(dir / name) == before && diskMtime(dir / name) == kTurnDate && !leftoverTemp(dir),
              tag + name + ": the file, its date and the folder are as they were");
    }
    if (const Browser::Entry* e = findRow(list, "service.jpg")) {
        const fs::path pub = fs::path(C.dir) / "turn-locked.tsv", vlt = fs::path(C.dir) / "turn-locked.vault";
        std::error_code ec;
        fs::remove(pub, ec);
        fs::remove(vlt, ec);
        PictureOrientationService svc(pub.string(), vlt.string());
        svc.load();
        svc.turned(e->path, 6, 1, e->size, e->mtime);
        svc.flush(e->path);
        const bool idle = svc.waitIdleForTest(60000);
        PictureOrientationService::Event ev;
        bool readOnly = false;
        while (svc.poll(ev)) readOnly = readOnly || ev.kind == PictureOrientationService::EventKind::ReadOnly;
        check(idle && readOnly, tag + "service: a read-only share ends as the 'kept in the player' notice");
        check(svc.target(e->path, e->size, e->mtime) == 6 && !svc.pending(e->path), tag + "service: the player keeps the orientation, no more tries");
        svc.shutdown();
    }
    removeTurnFolder(dir);
}

// A server of our own that speaks just enough WebDAV for the orientation writer: GET / HEAD of one file
// (with an ETag and a Last-Modified, or without), and a PUT with its preconditions checked and recorded.
struct FakeDav {
    std::string body;                                       // the served file
    std::string etag;                                       // "" = none (weak ones start with W/)
    std::string lastModified = "Mon, 04 Mar 2019 10:00:00 GMT";
    std::string newLastModified = "Tue, 05 Mar 2019 11:00:00 GMT";  // after an accepted PUT
    int getStatus = 200;
    int putStatus = 204;          // the answer to a PUT whose preconditions hold
    bool changeBeforePut = false;  // the file changes between the GET and the PUT
    bool allowTemporary = false;
    int port = 0;
    int lfd = -1;
    std::atomic<bool> stop{false};
    std::atomic<int> gets{0}, puts{0};
    std::mutex mu;
    std::string putIfMatch, putIfUnmodified, putBody;  // what the last PUT carried
    std::string temporaryBody;
    std::vector<int> fds;
    std::vector<std::thread> threads;
    std::thread acceptor;

    bool start() {
        lfd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        if (lfd < 0 || ::bind(lfd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(lfd, 8) != 0 ||
            ::getsockname(lfd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
            return false;
        }
        port = ntohs(a.sin_port);
        acceptor = std::thread([this] {
            while (!stop.load()) {
                pollfd p{lfd, POLLIN, 0};
                if (::poll(&p, 1, 100) <= 0) continue;
                const int fd = ::accept(lfd, nullptr, nullptr);
                if (fd < 0) continue;
                std::lock_guard<std::mutex> lk(mu);
                fds.push_back(fd);
                threads.emplace_back([this, fd] { serve(fd); });
            }
        });
        return true;
    }
    std::string uri(const std::string& name = "pic.jpg") const { return "dav://127.0.0.1:" + std::to_string(port) + "/" + name; }
    static std::string headerOf(const std::string& head, const std::string& name) {
        std::string low = head;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const std::size_t at = low.find("\r\n" + name + ":");
        if (at == std::string::npos) return "";
        const std::size_t from = at + 3 + name.size();
        const std::size_t end = head.find("\r\n", from);
        std::string v = head.substr(from, end == std::string::npos ? std::string::npos : end - from);
        while (!v.empty() && v.front() == ' ') v.erase(0, 1);
        return v;
    }
    bool sendAll(int fd, const std::string& s) {
        std::size_t off = 0;
        while (off < s.size()) {
            const ssize_t w = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
            if (w <= 0) return false;
            off += static_cast<std::size_t>(w);
        }
        return true;
    }
    std::string reply(int status, const std::string& extra, const std::string& payload, bool withBody) {
        std::ostringstream h;
        h << "HTTP/1.1 " << status << " X\r\nContent-Length: " << payload.size() << "\r\n" << extra << "\r\n";
        return h.str() + (withBody ? payload : std::string());
    }
    void serve(int fd) {
        std::string req;
        char buf[8192];
        while (!stop.load()) {
            const std::size_t end = req.find("\r\n\r\n");
            if (end == std::string::npos) {
                pollfd p{fd, POLLIN, 0};
                if (::poll(&p, 1, 100) <= 0) continue;
                const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
                if (r <= 0) return;
                req.append(buf, static_cast<std::size_t>(r));
                continue;
            }
            const std::string head = req.substr(0, end + 2);  // (keeps the last line's CRLF for headerOf)
            const std::string method = head.substr(0, head.find(' '));
            const auto targetStart = method.size() + 1;
            const bool temporary = contains(head.substr(targetStart, head.find(' ', targetStart) - targetStart), ".pvtmp");
            const long long clen = std::atoll(headerOf("\r\n" + head, "content-length").c_str());
            if (req.size() < end + 4 + static_cast<std::size_t>(clen)) {
                pollfd p{fd, POLLIN, 0};
                if (::poll(&p, 1, 100) <= 0) continue;
                const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
                if (r <= 0) return;
                req.append(buf, static_cast<std::size_t>(r));
                continue;
            }
            const std::string payload = req.substr(end + 4, static_cast<std::size_t>(clen));
            req.erase(0, end + 4 + static_cast<std::size_t>(clen));
            const std::string full = "\r\n" + head;
            std::string out;
            {
                std::lock_guard<std::mutex> lk(mu);
                std::string meta = "Accept-Ranges: bytes\r\n";
                if (!lastModified.empty()) meta += "Last-Modified: " + lastModified + "\r\n";
                if (!etag.empty()) meta += "ETag: " + etag + "\r\n";
                if (method == "GET" || method == "HEAD") {
                    if (method == "GET") ++gets;
                    if (getStatus != 200) out = reply(getStatus, "", "", false);
                    else out = reply(200, meta, body, method == "GET");
                } else if (method == "PUT" && temporary && allowTemporary) {
                    temporaryBody = payload;
                    out = reply(201, "", "", false);
                } else if (method == "DELETE" && temporary && allowTemporary) {
                    temporaryBody.clear();
                    out = reply(204, "", "", false);
                } else if (method == "PUT") {
                    ++puts;
                    putIfMatch = headerOf(full, "if-match");
                    putIfUnmodified = headerOf(full, "if-unmodified-since");
                    const bool stale = changeBeforePut || (!putIfMatch.empty() && putIfMatch != etag) ||
                                       (!putIfUnmodified.empty() && putIfUnmodified != lastModified);
                    if (stale) {
                        out = reply(412, "", "", false);
                    } else if (putStatus != 204 && putStatus != 200 && putStatus != 201) {
                        out = reply(putStatus, "", "", false);
                    } else {
                        putBody = payload;
                        body = payload;
                        lastModified = newLastModified;
                        if (!etag.empty()) etag = "\"after\"";
                        out = reply(putStatus, "", "", false);
                    }
                } else {
                    out = reply(405, "", "", false);
                }
            }
            if (!sendAll(fd, out)) return;
        }
    }
    ~FakeDav() {
        stop.store(true);
        if (acceptor.joinable()) acceptor.join();
        if (lfd >= 0) ::close(lfd);
        {
            std::lock_guard<std::mutex> lk(mu);
            for (int fd : fds) ::shutdown(fd, SHUT_RDWR);
        }
        for (std::thread& th : threads) th.join();
        for (int fd : fds) ::close(fd);
    }
};

void playlistDavFallbackTest() {
    FakeDav server;
    server.body = "#EXTM3U\nold.mp3\n";
    server.etag = "\"before\"";
    server.allowTemporary = true;  // accepts the sibling upload but does not support MOVE
    if (!check(server.start(), "playlist save/DAV fallback: start loopback server")) return;
    const auto uri = server.uri("playlist.m3u8");
    const auto result = PlaylistStore{}.saveFile(uri, {{server.uri("new.mp3"), "New row", "22"}});
    std::lock_guard lock(server.mu);
    check(result == PlaylistStore::SaveResult::Saved && server.temporaryBody.empty() &&
              server.putIfMatch == "\"before\"" && server.body == "#EXTM3U\n#EXTINF:22,New row\nnew.mp3\n",
          "playlist save/DAV fallback: rejected MOVE cleans the sibling and conditionally overwrites the original");
}

// The WebDAV writer's preconditions and answers, against a server that can be told to misbehave.
void turnDavFakeTests() {
    const std::string tag = "turn/dav-fake: ";
    const std::string jpeg = readFile(fs::path(C.dir) / "media" / "pic.jpg");
    const std::string jpeg6 = readFile(fs::path(C.dir) / "media" / "pic6.jpg");
    if (jpeg.empty() || jpeg6.empty()) {
        skip(tag + "turn tests", "no sample pictures");
        return;
    }
    const long long date = 1551693600;  // = the server's first Last-Modified
    {   // A strong ETag: the PUT is conditional on it; the new header is the old one with the tag added.
        FakeDav s;
        s.body = jpeg;
        s.etag = "\"v1\"";
        if (!check(s.start(), tag + "the server starts")) return;
        const OrientationWriteResult r = writePictureOrientation(s.uri(), 6, static_cast<long long>(jpeg.size()), date);
        std::lock_guard<std::mutex> lk(s.mu);
        check(r.status == OrientationWrite::Written && s.puts == 1, tag + "strong ETag: written with one PUT", writeName(r.status));
        check(s.putIfMatch == "\"v1\"" && s.putIfUnmodified.empty(), tag + "strong ETag: the PUT carries If-Match with that tag", s.putIfMatch + " / " + s.putIfUnmodified);
        check(jpegOrientationOf(s.putBody) == 6 && scanBytesOf(s.putBody) == scanBytesOf(jpeg), tag + "strong ETag: the body says 6, the picture data is the same");
        check(r.size == static_cast<long long>(s.putBody.size()) && r.mtime == date + 90000, tag + "strong ETag: the result has the new size and the server's new date",
              std::to_string(r.size) + " / " + std::to_string(r.mtime));
    }
    {   // No ETag (or a weak one): If-Unmodified-Since with the date it was read at.
        for (const char* tagText : {"", "W/\"weak\""}) {
            FakeDav s;
            s.body = jpeg;
            s.etag = tagText;
            if (!check(s.start(), tag + "the server starts")) return;
            const OrientationWriteResult r = writePictureOrientation(s.uri(), 8, static_cast<long long>(jpeg.size()), date);
            std::lock_guard<std::mutex> lk(s.mu);
            const std::string what = std::string(tagText[0] ? "weak ETag" : "no ETag") + ": ";
            check(r.status == OrientationWrite::Written, tag + what + "written", writeName(r.status));
            check(s.putIfMatch.empty() && s.putIfUnmodified == "Mon, 04 Mar 2019 10:00:00 GMT", tag + what + "the PUT carries If-Unmodified-Since only", s.putIfMatch + " / " + s.putIfUnmodified);
        }
    }
    {   // Neither an ETag nor a Last-Modified: nothing to make the PUT conditional on, so none is sent.
        FakeDav s;
        s.body = jpeg;
        s.lastModified.clear();
        if (!check(s.start(), tag + "the server starts")) return;
        const OrientationWriteResult r = writePictureOrientation(s.uri(), 6, static_cast<long long>(jpeg.size()), date);
        std::lock_guard<std::mutex> lk(s.mu);
        check(r.status == OrientationWrite::Refused && s.puts == 0 && s.body == jpeg,
              tag + "no ETag and no date: refused, no unconditional PUT", writeName(r.status));
    }
    {   // The file changed between the read and the write: 412, nothing written, said as changed.
        FakeDav s;
        s.body = jpeg;
        s.etag = "\"v1\"";
        s.changeBeforePut = true;
        if (!check(s.start(), tag + "the server starts")) return;
        const OrientationWriteResult r = writePictureOrientation(s.uri(), 6, static_cast<long long>(jpeg.size()), date);
        std::lock_guard<std::mutex> lk(s.mu);
        check(r.status == OrientationWrite::Changed && s.body == jpeg, tag + "a file changed meanwhile (412): refused as changed, untouched", writeName(r.status));
    }
    {   // The player saw another size or date: no PUT is even tried.
        FakeDav s;
        s.body = jpeg;
        s.etag = "\"v1\"";
        if (!check(s.start(), tag + "the server starts")) return;
        const OrientationWriteResult a = writePictureOrientation(s.uri(), 6, static_cast<long long>(jpeg.size()) + 5, date);
        const OrientationWriteResult b = writePictureOrientation(s.uri(), 6, static_cast<long long>(jpeg.size()), date + 60);
        check(a.status == OrientationWrite::Changed && b.status == OrientationWrite::Changed && s.puts == 0,
              tag + "another size or date than the player saw: refused, no PUT sent", std::string(writeName(a.status)) + ", " + writeName(b.status));
    }
    {   // A file that already says it, a file that is not a JPEG, a file that is gone: no PUT.
        FakeDav s;
        s.body = jpeg6;
        if (!check(s.start(), tag + "the server starts")) return;
        const OrientationWriteResult same = writePictureOrientation(s.uri(), 6, static_cast<long long>(jpeg6.size()), date);
        { std::lock_guard<std::mutex> lk(s.mu); s.body = "GIF89a not a jpeg"; }
        const OrientationWriteResult notJpeg = writePictureOrientation(s.uri(), 6, -1, -1);
        { std::lock_guard<std::mutex> lk(s.mu); s.getStatus = 404; }
        const OrientationWriteResult gone = writePictureOrientation(s.uri(), 6, -1, -1);
        check(same.status == OrientationWrite::NoChange && notJpeg.status == OrientationWrite::Refused && gone.status == OrientationWrite::Changed && s.puts == 0,
              tag + "already so / not a JPEG / gone: no change, refused, changed, and no PUT",
              std::string(writeName(same.status)) + ", " + writeName(notJpeg.status) + ", " + writeName(gone.status));
    }
    {   // Refused and failing servers.
        const struct { int code; OrientationWrite want; } cases[] = {
            {403, OrientationWrite::ReadOnly}, {405, OrientationWrite::ReadOnly}, {423, OrientationWrite::ReadOnly}, {500, OrientationWrite::Network},
        };
        for (const auto& c : cases) {
            FakeDav s;
            s.body = jpeg;
            s.etag = "\"v1\"";
            s.putStatus = c.code;
            if (!check(s.start(), tag + "the server starts")) return;
            const OrientationWriteResult r = writePictureOrientation(s.uri(), 6, -1, -1);
            std::lock_guard<std::mutex> lk(s.mu);
            check(r.status == c.want && r.size == -1 && s.body == jpeg, tag + "a PUT answered " + std::to_string(c.code) + ": " + writeName(c.want) + ", nothing changed", writeName(r.status));
        }
    }
    {   // A server that is not there: a network error to try again, never a name in the text.
        FakeDav s;
        if (!check(s.start(), tag + "the server starts")) return;
        const std::string addr = s.uri();
        s.stop.store(true);
        if (s.acceptor.joinable()) s.acceptor.join();
        ::close(s.lfd);
        s.lfd = -1;
        const OrientationWriteResult r = writePictureOrientation(addr, 6, -1, -1);
        check(r.status == OrientationWrite::Network, tag + "a server that is gone: a network error (tried again later)", writeName(r.status));
    }
}

int main(int argc, char** argv) {
    std::string confFile;
    bool probe = false;
    bool vaultChild = false;  // --vault-thumbs: the vault-share thumbnail checks (run as a child)
    std::set<std::string> only;  // --only login,list,sort,play,download,dlfiles,robust,thumbs,pictures,music,movies,turn,links,delete,logs
    std::set<std::string> targets;  // --targets smb-guest,smb-secure,smb-locked,sftp,dav (default: all)
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--conf") && i + 1 < argc) confFile = argv[++i];
        else if (!std::strcmp(argv[i], "--targets") && i + 1 < argc) {
            std::stringstream ss(argv[++i]);
            std::string part;
            while (std::getline(ss, part, ',')) targets.insert(part);
        } else if (!std::strcmp(argv[i], "--only") && i + 1 < argc) {
            std::stringstream ss(argv[++i]);
            std::string part;
            while (std::getline(ss, part, ',')) only.insert(part);
        }
        else if (!std::strcmp(argv[i], "--probe")) probe = true;
        else if (!std::strcmp(argv[i], "--vault-thumbs")) vaultChild = true;
        else {
            std::fprintf(stderr, "usage: net_test [--conf <file>] [--only login,list,sort,play,download,dlfiles,robust,thumbs,pictures,music,movies,turn,links,delete,logs] [--probe]\n");
            return 100;
        }
    }
    if (confFile.empty()) confFile = std::string(std::getenv("NT_DIR") ? std::getenv("NT_DIR") : "/tmp/pvr-nettest") + "/conf/nettest.conf";
    if (!loadConf(confFile)) {
        std::fprintf(stderr, "net_test: cannot read %s (run tools/nettest/servers.sh start first)\n", confFile.c_str());
        return 100;
    }
    makeTargets();
    if (!targets.empty() && !probe) {
        gTargets.erase(std::remove_if(gTargets.begin(), gTargets.end(), [&](const Target& t) { return !targets.count(t.id); }), gTargets.end());
    }

    // The network traffic of this test is all on loopback: no proxy of the environment gets in the way.
    for (const char* v : {"http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"}) unsetenv(v);
    setenv("NO_PROXY", "*", 1);
    setenv("no_proxy", "*", 1);
    // A scratch HOME (set before the credentials manager or the browser first reads it).
    const fs::path home = fs::path(C.dir) / (probe ? "home-probe" : vaultChild ? "home-vault" : "home-run");
    std::error_code ec;
    fs::remove_all(home, ec);
    fs::create_directories(home, ec);
    setenv("HOME", home.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (home / ".config").c_str(), 1);
    setenv("XDG_CACHE_HOME", (home / ".cache").c_str(), 1);
    setenv("XDG_DATA_HOME", (home / ".local/share").c_str(), 1);
    fs::create_directories(fs::path(C.dir) / "downloads", ec);
    // libsmbclient reads $HOME/.smb/smb.conf: only this scratch HOME lets it speak SMB1 (to the one server
    // that offers nothing else, for the "links" checks). The player's own default is SMB2 and newer.
    fs::create_directories(home / ".smb", ec);
    { std::ofstream sc(home / ".smb" / "smb.conf"); sc << "[global]\n   client min protocol = NT1\n"; }

    const std::string defaultLog = (fs::path(C.dir) / "player-default.log").string();
    const std::string detailedLog = (fs::path(C.dir) / "player-detailed.log").string();
    if (!probe && !vaultChild) {
        // The player's log goes to stderr: keep all of it for the privacy checks at the end.
        const int fd = ::open(defaultLog.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_APPEND, 0600);
        ::dup2(fd, 2);
    }
    if (probe) {
        probeSweep();
        return 0;
    }
    if (vaultChild) {
        // (stderr, the player's log, was pointed at player-vault.log by the parent.)
        vaultThumbTests((fs::path(C.dir) / "player-vault.log").string());
        std::ofstream(fs::path(C.dir) / "vault-counts") << gPass << " " << gFail << "\n";
        return 0;
    }

    const auto t0 = Clock::now();
    std::printf("net_test: SMB %s, SFTP %s:%d, WebDAV %s:%d, tree %s\n", C.smbHost.c_str(), C.sshHost.c_str(), C.sshPort, C.davHost.c_str(), C.davPort,
                (C.dir + "/data").c_str());

    auto want = [&](const char* name) { return only.empty() || only.count(name) != 0; };
    auto section = [&](const char* name, const char* title, const std::function<void()>& body) {
        if (!want(name)) return;
        std::printf("\n== %s ==\n", title);
        const auto s0 = Clock::now();
        body();
        std::printf("   (%s: %.1f s)\n", name, since(s0));
    };
    // The same four servers for the checks that need a login or a real file system.
    std::vector<const char*> four;
    for (const char* id : {"smb-guest", "smb-secure", "sftp", "dav"}) {
        if (targets.empty() || targets.count(id)) four.push_back(id);
    }
    std::vector<const char*> five = four;  // plus the share with the odd name (not sorted, not stressed)
    if (targets.empty() || targets.count("smb-odd")) five.push_back("smb-odd");
    auto have = [&](const char* id) { return targets.empty() || targets.count(id) != 0; };

    // 1. logins (first: they leave the shares saved, as the share editor would)
    section("login", "logins and host keys", [&] {
        if (have("sftp")) sftpHostKeyTests();
        for (const char* id : {"smb-secure", "sftp", "dav"}) {
            if (have(id)) loginTests(target(id));
        }
        if (have("sftp")) sftpFirstUseCheck();
        savedFileCheck();
    });
    if (!want("login")) {
        for (const char* id : {"smb-secure", "sftp", "dav"}) {
            if (have(id)) saveLogin(target(id));
        }
    }
    if (have("smb-secure")) saveLogin(target("smb-secure"));  // (a saved share for the rest)
    section("list", "listing", [&] {
        for (const Target& t : gTargets) listingTests(t);
        networkListTests();
        if (have("smb-dots")) hiddenAttrTests();
    });
    section("sort", "sorting", [&] {
        for (const char* id : four) sortTests(target(id));
        if (have("smb-guest")) specialPagePrefsTests(target("smb-guest"));
    });
    section("play", "playback", [&] {
        for (const char* id : five) playTests(target(id));
        for (const char* id : four) dropOpenTests(target(id));
    });
    section("download", "downloads", [&] {
        for (const char* id : five) downloadTests(target(id));
        bigFileMemoryTest();
        for (const char* id : {"smb-guest", "sftp"}) {
            if (have(id)) folderWhileDownloadingTests(target(id));
        }
        if (have("smb-guest")) hostileNameTests();
    });
    // (Its own section: --only dlfiles runs just these, for developing the Downloads list.)
    section("dlfiles", "the Downloads list's file rows", [&] {
        for (const char* id : {"smb-guest", "sftp"}) {
            if (have(id)) folderFileTests(target(id));
        }
    });
    section("robust", "reading, failures, everything at once", [&] {
        for (const char* id : four) rangeReadTests(target(id));
        if (have("smb-secure") && have("sftp") && have("dav")) failureTests();
        for (const char* id : four) concurrencyTests(target(id));
    });
    // Before delete (that removes videos from the top folders).
    section("thumbs", "thumbnails of network files", [&] {
        std::vector<std::string> cost;
        for (const char* id : five) thumbTests(target(id), cost);
        for (const char* id : four) thumbChangeTests(target(id));
        for (const char* id : five) thumbFolderTests(target(id));
        for (const char* id : {"smb-secure", "sftp", "dav"}) {
            if (have(id)) thumbLoginTests(target(id));
        }
        thumbPlaybackTests();
        thumbResumeTests();
        if (have("dav")) thumbStallTests();
        if (have("dav")) thumbOpeningTests();
        if (have("dav")) thumbLocalTests();
        if (have("dav")) thumbDeadlineTests();
        if (have("dav")) thumbSlotTests();
        if (have("dav")) thumbDiskTests();
        if (have("dav")) thumbFolderRelistTests();
        if (have("dav")) thumbQuitTests(have("sftp"));
        thumbHungServerTests();
        if (have("smb-dots")) thumbHiddenTests();
        if (have("dav")) thumbQueueTests(have("sftp"));
        for (const std::string& line : cost) info("thumbs/cost: " + line.substr(0, line.find(':')), line.substr(line.find(':') + 2));
        if (have("dav")) {
            char self[4096];
            const ssize_t n = ::readlink("/proc/self/exe", self, sizeof(self) - 1);
            self[n > 0 ? n : 0] = '\0';
            std::error_code ec;
            fs::remove(fs::path(C.dir) / "vault-counts", ec);
            const pid_t pid = spawnVaultChild(self, confFile, (fs::path(C.dir) / "player-vault.log").string());
            int status = 0;
            ::waitpid(pid, &status, 0);
            int p = 0, f = -1;
            std::ifstream(fs::path(C.dir) / "vault-counts") >> p >> f;
            if (f < 0) check(false, "thumbs/vault: the vault child ran to the end", "exit status " + std::to_string(status));
            gPass += p;
            gFail += std::max(0, f);
        }
    });
    section("pictures", "pictures on shares", [&] {
        for (const char* id : five) pictureTests(target(id));
    });
    section("music", "music playlists and tags on shares", [&] {
        for (const char* id : four) musicTests(target(id));
        for (const char* id : four) musicIndexTests(target(id));
        for (const char* id : four) playlistWriteTests(target(id));
        if (have("dav")) playlistDavFallbackTest();
    });
    section("movies", "Play Folder: movie folders on shares", [&] {
        for (const char* id : five) movieFolderTests(target(id));
    });
    section("turn", "turned pictures kept in the file or the player", [&] {
        for (const char* id : five) turnTests(target(id));
        if (have("smb-locked")) turnReadOnlyTests();
        turnDavFakeTests();
    });
    section("links", "symlinks over SMB (smbScanLinks)", [&] {
        if (have("smb-links")) linkTests();
    });

    section("delete", "delete", [&] {
        for (const char* id : five) deleteTests(target(id));
        if (have("smb-locked")) readOnlyShareTests();
        deleteQuestionTests();
        if (have("smb-links")) linkDeleteTests();
        if (have("smb-cancel")) deleteCancelTests();
    });

    // The detailed-log sweep runs as a child with PIXELVR_LOG_DETAILED=1, after all the other work (so
    // the default log is complete and contains nothing of it).
    section("logs", "logs", [&] {
        char self[4096];
        const ssize_t n = ::readlink("/proc/self/exe", self, sizeof(self) - 1);
        self[n > 0 ? n : 0] = '\0';
        const pid_t pid = spawnProbe(self, confFile, detailedLog);
        int status = 0;
        ::waitpid(pid, &status, 0);
        logTests(defaultLog, detailedLog, want("thumbs"));
    });

    std::printf("\n== summary: %d passed, %d failed, %d known, %d skipped, %d info (%.0f s) ==\n", gPass, gFail, gKnown, gSkip, gInfo, since(t0));
    return gFail > 99 ? 99 : gFail;
}
