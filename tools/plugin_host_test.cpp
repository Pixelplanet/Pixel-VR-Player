// Drives PluginHost with synthetic screens (no VR, no video) against the
// example plugin and a few broken test plugins, then checks what the example
// plugin received. Development tool, never part of a release.
//
//   plugin_host_test <build>/plugins/example
//
// Runs in a throw-away $HOME under /tmp.

#include "plugins/plugin_host.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using pixelvr::PluginAppSnapshot;
using pixelvr::PluginHost;
using pixelvr::PluginScreenSnapshot;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

void writeFile(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}

std::string readFile(const fs::path& p) {
    std::ifstream f(p);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

int countOf(const std::string& hay, const std::string& needle) {
    int n = 0;
    for (size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + 1)) ++n;
    return n;
}

int findPlugin(const PluginHost& host, const std::string& id) {
    for (size_t i = 0; i < host.plugins().size(); ++i) {
        if (host.plugins()[i].id == id) return static_cast<int>(i);
    }
    return -1;
}

// A plugin that writes far more than fits into a frame, next to one that says a little, and some with very long lines.
void busyPlugins() {
    char tmpl[] = "/tmp/pvrplugbusy.XXXXXX";
    const char* tmp = mkdtemp(tmpl);
    if (!tmp) return check(false, "a temporary folder");
    setenv("HOME", tmp, 1);
    const fs::path plugins = PluginHost::pluginsDir();
    const auto add = [&](const std::string& id, const std::string& program, const std::string& permissions = "") {
        writeFile(plugins / id / "plugin.json", R"({"id":")" + id + R"(","name":")" + id +
                  R"(","api":1,"exec":["python3","-u","run.py"],"permissions":["playback","control")" + permissions + "]}");
        writeFile(plugins / id / "run.py", "import json, sys, time\n"
                  "def send(o): sys.stdout.write(json.dumps(o) + '\\n')\n"
                  "send({'type': 'hello', 'api': 1})\n" + program);
    };
    constexpr int kControls = 3000;
    // Ends right after its last line: nothing of what it wrote may be lost.
    add("test.busy", "for line in sys.stdin:\n"
                     "    m = json.loads(line)\n"
                     "    if m['type'] != 'media.open': continue\n"
                     "    out = []\n"
                     "    for i in range(" + std::to_string(kControls) + "):\n"
                     "        out += ['{\"type\":\"status\",\"text\":\"%s\"}\\n' % ('x' * 200)] * 10\n"
                     "        out.append(json.dumps({'type': 'control', 'id': i, 'screen': 0, 'media': m['media'],"
                     " 'do': 'seek', 'position': i}) + '\\n')\n"
                     "    sys.stdout.write(''.join(out))\n"
                     "    sys.stdout.flush()\n"
                     "    sys.exit(0)\n");
    add("test.calm", "for i in range(100000):\n"
                     "    send({'type': 'status', 'text': 'calm %d' % i})\n"
                     "    time.sleep(0.02)\n");
    add("test.fits", "send({'type': 'status', 'text': 'C' * 1000000})\ntime.sleep(60)\n");
    add("test.long", "send({'type': 'status', 'text': 'B' * 1500000})\nsend({'type': 'status', 'text': 'after'})\ntime.sleep(60)\n");
    // Lines that are allowed to be that long, but would take many frames' time to read: as many values as fit. The
    // largest timeline that is used is still taken, one with too many values is not.
    add("test.many", "send({'type': 'status', 'text': 'largest'})\n"
                     "send({'type': 'ui.timeline', 'screen': 0, 'media': 'm1', 'tracks': [{'id': 'h', 'label': 'x', 'segments':"
                     " [[i * 250, i * 250 + 250, 0.5] for i in range(4000)]}]})\n"
                     "send({'type': 'status', 'text': 'too many', 'a': [0] * 20000})\n"
                     "for i in range(8):\n"
                     "    for one in ('0', '[]', '{}', '\"\"', '1.2345678901234567890123456789e-300'):\n"
                     "        sys.stdout.write('{\"type\":\"status\",\"text\":\"too many\",\"a\":[' +"
                     " ','.join([one] * (1000000 // (len(one) + 1))) + ']}\\n')\n"
                     "send({'type': 'status', 'text': 'through'})\n"
                     "sys.stdout.flush()\n"
                     "time.sleep(60)\n", ",\"ui\"");
    writeFile(fs::path(tmp) / ".config/pixelvr/plugins.json",
              R"({"plugins":{"test.busy":{"enabled":true},"test.calm":{"enabled":true},"test.many":{"enabled":true},)"
              R"("test.fits":{"enabled":true},"test.long":{"enabled":true}}})");
    PluginHost host;
    host.init();
    std::vector<PluginScreenSnapshot> screens(1);
    screens[0].kind = PluginScreenSnapshot::Kind::Video;
    screens[0].path = "/tmp/x/Clip.mp4";
    screens[0].fileName = "Clip.mp4";
    screens[0].source = "local";
    screens[0].duration = 1e6;
    PluginAppSnapshot app;
    const int busy = findPlugin(host, "test.busy"), calm = findPlugin(host, "test.calm");
    const int fits = findPlugin(host, "test.fits"), lng = findPlugin(host, "test.long"), many = findPlugin(host, "test.many");
    if (busy < 0 || calm < 0 || fits < 0 || lng < 0 || many < 0) return check(false, "the busy test's plugins");
    int next = 0, calmSeen = 0, most = 0;
    bool inOrder = true, longRead = false, longStopped = false, fitted = false;
    bool manyRead = false, manyThrough = false, timeline = false;
    double longest = 0.0;
    std::string calmLast;
    const auto from = std::chrono::steady_clock::now();
    const auto since = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count(); };
    while (since() < 60.0 && (next < kControls || !fitted || !longStopped || !manyThrough)) {
        const double t = since();
        host.update(screens, app);
        longest = std::max(longest, since() - t);
        PluginHost::ControlCommand c;
        const int before = next;
        while (next < kControls && host.takeControl(c)) inOrder = inOrder && c.position == next++;
        most = std::max(most, next - before);
        const std::string& s = host.plugins()[calm].status;
        if (next > 0 && next < kControls && s != calmLast) {
            calmLast = s;
            ++calmSeen;
        }
        const std::string& l = host.plugins()[lng].status;
        longRead = longRead || l == "after" || l[0] == 'B';
        longStopped = longStopped || host.plugins()[lng].crashes > 0;
        fitted = fitted || host.plugins()[fits].status == std::string(120, 'C');
        manyRead = manyRead || host.plugins()[many].status == "too many";
        manyThrough = manyThrough || host.plugins()[many].status == "through";
        timeline = timeline || (host.plugins()[many].heat.count(0) && host.plugins()[many].heat.at(0).segments.size() == 4000);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    check(next == kControls && inOrder, "every line of a busy plugin arrives, in order, also when it ends at once (" +
                                            std::to_string(next) + " of " + std::to_string(kControls) + ")");
    check(most <= 20 && longest < 0.05,  // (one control in 11 lines)
          "a busy plugin does not hold the frame: at most " + std::to_string(most * 11) + " lines and " +
              std::to_string(static_cast<int>(longest * 1000.0)) + " ms at once");
    check(calmSeen >= 10, "the plugin next to it is still heard (" + std::to_string(calmSeen) + " times)");
    check(fitted, "a line just under 1 MiB is read");
    check(longStopped && !longRead, "a longer one is not, also when it is complete: the plugin is restarted");
    check(timeline && manyThrough && !manyRead, "lines with too many values are left out, the largest timeline and what comes after is not");
    host.shutdownAll();
    fs::remove_all(tmp);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <build>/plugins/example\n", argv[0]);
        return 2;
    }
    const fs::path exampleSrc = fs::absolute(argv[1]);
    busyPlugins();
    char tmpl[] = "/tmp/pvrplugtest.XXXXXX";
    const char* tmp = mkdtemp(tmpl);
    if (!tmp) return 2;
    setenv("HOME", tmp, 1);
    const fs::path plugins = PluginHost::pluginsDir();
    fs::create_directories(plugins);
    fs::copy(exampleSrc, plugins / "example", fs::copy_options::recursive);
    // The same program twice more, both allowed to use vault videos; one manifest declines them for good.
    for (const char* name : {"granted", "never"}) {
        fs::copy(exampleSrc, plugins / name, fs::copy_options::recursive);
        std::string m = readFile(exampleSrc / "plugin.json");
        const std::string id = "\"org.pixelvr.example\"";
        const size_t at = m.find(id);
        check(at != std::string::npos, "the example manifest has its id");
        if (at == std::string::npos) return 1;
        m.replace(at, id.size(), std::string("\"test.") + name + "\"" + (name[0] == 'n' ? ",\"neverVault\":true" : ""));
        writeFile(plugins / name / "plugin.json", m);
    }
    writeFile(plugins / "crash/plugin.json",
              R"({"id":"test.crash","name":"Crash","api":1,"exec":["sh","run.sh"],"permissions":["playback"]})");
    writeFile(plugins / "crash/run.sh", "exit 3\n");
    writeFile(plugins / "silent/plugin.json",
              R"({"id":"test.silent","name":"Silent","api":1,"exec":["sh","run.sh"],"permissions":[]})");
    writeFile(plugins / "silent/run.sh", "exec sleep 30\n");
    writeFile(plugins / "future/plugin.json", R"({"id":"test.future","name":"Future","api":2,"exec":["x"]})");
    writeFile(fs::path(tmp) / ".config/pixelvr/plugins.json",
              R"({"plugins":{"org.pixelvr.example":{"enabled":true,"vault":false,"settings":{"verbose":"1"}},)"
              R"("test.granted":{"enabled":true,"vault":true,"settings":{"verbose":"1"}},)"
              R"("test.never":{"enabled":true,"vault":true,"settings":{"verbose":"1"}},)"
              R"("test.crash":{"enabled":true},"test.silent":{"enabled":true},"test.future":{"enabled":true}}})");

    check(PluginHost::sanitizePath("smb://u:p@nas/share/a.mkv") == "smb://nas/share/a.mkv", "sanitizePath drops credentials");
    check(PluginHost::sanitizePath("https://h:32400/x/file.mkv?X-Plex-Token=t") == "https://h:32400/x/file.mkv",
          "sanitizePath drops the query");
    check(PluginHost::sanitizePath("/home/a@b/c.mkv") == "/home/a@b/c.mkv", "sanitizePath keeps local paths");

    check(pixelvr::pluginStallAfter(0.0).count() == 500 && pixelvr::pluginStallAfter(60.0).count() == 500 &&
              pixelvr::pluginStallAfter(2.0).count() == 1500 && pixelvr::pluginStallAfter(0.01).count() == 5000,
          "a stall is reported after half a second, later for very few frames per second");

    check(PluginHost::appNewEnough("", "v1.30.0") && PluginHost::appNewEnough("1.30.0", "v1.30.0") &&
              PluginHost::appNewEnough("1.9.2", "v1.30.0") && PluginHost::appNewEnough("9.0", "dev") &&
              !PluginHost::appNewEnough("1.31.0", "v1.30.0") && !PluginHost::appNewEnough("2.0", "1.30.5"),
          "a plugin can ask for a newer player");

    // An older version left the settings (a password can be among them) readable by everyone.
    const fs::path cfgFile = fs::path(tmp) / ".config/pixelvr/plugins.json";
    const auto mode = [&] { return fs::status(cfgFile).permissions() & fs::perms::mask; };
    const auto open644 = fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read;
    writeFile(cfgFile.string() + ".tmp", "left behind");
    fs::permissions(cfgFile, open644);
    fs::permissions(cfgFile.string() + ".tmp", open644);
    const mode_t mask = umask(0);

    PluginHost host;
    host.init();
    check(mode() == (fs::perms::owner_read | fs::perms::owner_write), "plugins.json from before is closed to others");
    check(host.plugins().size() == 6, "found 6 plugins");
    const int ex = findPlugin(host, "org.pixelvr.example");
    const int fut = findPlugin(host, "test.future");
    check(ex >= 0, "example plugin found");
    check(fut >= 0 && host.plugins()[fut].status == "needs a newer Pixel VR Player", "api 2 plugin is refused");
    if (ex < 0) return 1;

    std::vector<PluginScreenSnapshot> screens(2);
    screens[0].selected = screens[0].audio = true;
    PluginAppSnapshot app;
    app.vaultUnlocked = true;
    std::vector<std::string> notices;
    std::vector<PluginHost::ControlCommand> controls;
    bool sawGauge = false;
    const auto t0 = std::chrono::steady_clock::now();
    auto runUntil = [&](double sec, const std::function<void(double)>& step) {
        for (;;) {
            const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (t >= sec) break;
            if (step) step(t);
            host.update(screens, app);
            std::string n;
            while (host.takeNotice(n)) notices.push_back(n);
            PluginHost::ControlCommand c;
            while (host.takeControl(c)) controls.push_back(c);
            if (host.plugins()[ex].gaugeValue >= 0.0f) sawGauge = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(11));
        }
    };

    runUntil(0.8, nullptr);
    check(host.plugins()[ex].pid > 0 && host.plugins()[ex].status == "Waiting for a video", "example running, status set");

    PluginScreenSnapshot& v = screens[0];
    v.kind = PluginScreenSnapshot::Kind::Video;
    // Port 1 on localhost: the sidecar listing fails at once instead of waiting on the network.
    v.path = "sftp://user:secret@127.0.0.1:1/share/Movies/Test Movie.mkv";
    v.fileName = "Test Movie.mkv";
    v.title = "Test Movie";
    v.source = "sftp";
    v.duration = 120.0;
    runUntil(1.2, nullptr);
    double playFrom = 0.0, playAt = 1.2;
    v.playing = true;
    runUntil(2.2, [&](double t) { v.position = playFrom + (t - playAt); });
    playFrom = 60.0;  // seek while playing
    playAt = 2.2;
    runUntil(3.2, [&](double t) { v.position = playFrom + (t - playAt); });
    check(std::abs(host.plugins()[ex].gaugeValue - (61.0 / 120.0)) < 0.02, "gauge follows the extrapolated clock (~61 s of 120)");
    v.buffering = true;  // no new pictures: the position stands still
    runUntil(3.3, nullptr);
    v.buffering = false;
    v.seeking = true;    // a jump too short to be seen in the position
    runUntil(3.4, nullptr);
    v.seeking = false;
    runUntil(3.45, nullptr);
    v.playing = false;
    v.ended = true;
    screens[1].kind = PluginScreenSnapshot::Kind::Video;  // a vault video on the second screen
    screens[1].path = "/tmp/vault/secret-file.mp4";
    screens[1].fileName = "secret-file.mp4";
    screens[1].source = "local";
    screens[1].isPrivate = true;
    runUntil(3.6, nullptr);
    app.worn = false;
    runUntil(4.0, nullptr);
    screens[0] = PluginScreenSnapshot{};
    screens[0].selected = screens[0].audio = true;
    runUntil(4.6, nullptr);
    host.activateSetting(ex, 2);  // "Say hello"
    host.activateSetting(ex, 1);  // gauge: Seconds
    check(mode() == (fs::perms::owner_read | fs::perms::owner_write), "plugins.json is written for the user only");
    umask(mask);
    runUntil(5.0, nullptr);
    // A local file with a sidecar the example plugin asks for ("{base}.txt").
    const fs::path media = fs::path(tmp) / "media";
    writeFile(media / "Clip One.mp4", "not a real video");
    writeFile(media / "Clip One.txt", "hello sidecar");
    writeFile(media / "Clip One.funscript", "{}");
    writeFile(media / "Other.txt", "unrelated");
    screens[0].kind = PluginScreenSnapshot::Kind::Video;
    screens[0].path = (media / "Clip One.mp4").string();
    screens[0].fileName = "Clip One.mp4";
    screens[0].source = "local";
    screens[0].duration = 30.0;
    runUntil(5.8, nullptr);
    check(host.plugins()[ex].status == "Read Clip One.txt (13 bytes)", "sidecar listed and read through files.read");
    {
        const std::vector<float>& bins = host.heatBins(0, 10);
        check(bins.size() == 10 && std::abs(bins[0] - 0.2f) < 0.01f && std::abs(bins[9] - 0.9f) < 0.01f,
              "timeline heat track binned over the duration");
        std::string label;
        float value = -1.0f;
        check(host.gauge(label, value) && value >= 0.0f, "gauge available to the renderer");
    }
    host.activateSetting(ex, 3);  // "Pause the video"
    runUntil(7.0, nullptr);
    check(controls.size() == 1 && controls[0].screen == 0 && controls[0].action == "pause", "control request reaches the app");

    // Installing a .pvrplugin over the running copy (which lives under another folder name).
    const std::string pkg = std::string(tmp) + "/example.pvrplugin";
    const std::string tarCmd = "tar -czf '" + pkg + "' -C '" + exampleSrc.parent_path().string() + "' '" +
                               exampleSrc.filename().string() + "'";
    check(std::system(tarCmd.c_str()) == 0, "package built with tar");
    std::string msg;
    // Installing and removing go on inside update(), as in the player: until the result, and the longest update().
    double longest = 0.0;
    const auto result = [&](std::string& message) {
        bool ok = false;
        message.clear();
        for (int k = 0; k < 800; ++k) {
            const auto from = std::chrono::steady_clock::now();
            host.update(screens, app);
            longest = std::max(longest, std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count());
            if (host.takeResult(message, ok)) return ok;
            std::this_thread::sleep_for(std::chrono::milliseconds(11));
        }
        message = "no result after 8 s";
        return false;
    };
    host.install(pkg);
    const bool installed = result(msg);
    check(installed && msg.rfind("Updated ", 0) == 0, "install replaces the running plugin: " + msg);
    int copies = 0;
    for (const auto& p : host.plugins()) copies += p.id == "org.pixelvr.example" ? 1 : 0;
    check(copies == 1, "no duplicate after the install");
    fs::create_directories(fs::path(tmp) / "bad/notaplugin");
    writeFile(fs::path(tmp) / "bad/notaplugin/readme.txt", "x");
    const std::string badCmd = "tar -czf '" + std::string(tmp) + "/bad.pvrplugin' -C '" + tmp + "/bad' notaplugin";
    std::system(badCmd.c_str());
    host.install(std::string(tmp) + "/bad.pvrplugin");
    host.install(std::string(tmp) + "/media/Clip One.txt");  // (waits its turn)
    check(!result(msg) && msg.find("one plugin folder") != std::string::npos, "a package without plugin.json is refused");
    check(!result(msg) && msg.find("not a valid") != std::string::npos, "a non-archive is refused");
    runUntil(8.5, nullptr);
    {
        // A plugin that ignores the stop message and SIGTERM: its update and its removal take the full 3 s until
        // it is killed, and no frame waits for that.
        const auto pack = [&](const std::string& version) {
            writeFile(fs::path(tmp) / "deaf/deaf/plugin.json",
                      R"({"id":"test.deaf","name":"Deaf","version":")" + version + R"(","api":1,"exec":["sh","run.sh"],"permissions":[]})");
            writeFile(fs::path(tmp) / "deaf/deaf/run.sh",
                      "trap '' TERM\necho '{\"type\":\"hello\",\"api\":1,\"name\":\"Deaf\",\"version\":\"1\"}'\nwhile :; do sleep 0.1; done\n");
            const std::string file = std::string(tmp) + "/deaf-" + version + ".pvrplugin";
            std::system(("tar -czf '" + file + "' -C '" + tmp + "/deaf' deaf").c_str());
            PluginHost::PackageInfo info;  // (the plugin pages have read it before anything is pressed)
            check(host.probePackage(file, info) && info.version == version, "the package says its version: " + info.version);
            return file;
        };
        const std::string v1 = pack("1.0"), v2 = pack("1.1");
        longest = 0.0;
        host.install(v1);
        check(host.busy("test.deaf") == "Installing...", "a new plugin: Installing...");
        check(result(msg) && msg == "Installed Deaf 1.0. Turn it on with its switch." && host.busy("test.deaf").empty(), msg);
        host.setEnabled(findPlugin(host, "test.deaf"), true);
        const auto now = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
        runUntil(now() + 0.5, nullptr);
        const int old = host.plugins()[findPlugin(host, "test.deaf")].pid;
        check(old > 0, "it runs");
        host.install(v2);
        check(host.busy("test.deaf") == "Updating...", "its update: Updating...");
        double from = now();
        check(result(msg) && msg == "Updated Deaf to 1.1.", msg);
        check(now() - from > 1.5, "... it had to be killed first");
        runUntil(now() + 0.5, nullptr);
        const PluginHost::Plugin& p = host.plugins()[findPlugin(host, "test.deaf")];
        check(p.version == "1.1" && p.enabled && p.pid > 0 && p.pid != old, "the new version runs");
        host.uninstall(findPlugin(host, "test.deaf"));
        check(host.busy("test.deaf") == "Removing...", "Removing...");
        check(result(msg) && msg == "Removed Deaf." && findPlugin(host, "test.deaf") < 0 && !fs::exists(plugins / "test.deaf"), msg);
        check(longest < 0.1, "no update() took long: at most " + std::to_string(static_cast<int>(longest * 1000.0)) + " ms");
        bool staging = false;
        for (const auto& e : fs::directory_iterator(plugins)) staging = staging || e.path().filename().string()[0] == '.';
        check(!staging, "nothing of an install is left");
        // The player closes while a plugin is being removed: it goes all the same.
        host.install(v1);
        result(msg);
        host.setEnabled(findPlugin(host, "test.deaf"), true);
        runUntil(now() + 0.3, nullptr);
        host.uninstall(findPlugin(host, "test.deaf"));
    }
    const int ex2 = findPlugin(host, "org.pixelvr.example");
    check(ex2 >= 0 && host.plugins()[ex2].pid > 0 && host.plugins()[ex2].helloDone, "the plugin is running again after the update");

    const int crash = findPlugin(host, "test.crash");
    const int silent = findPlugin(host, "test.silent");
    check(crash >= 0 && host.plugins()[crash].crashes >= 2, "crashing plugin is restarted with backoff");
    check(silent >= 0 && host.plugins()[silent].status == "Not responding", "silent plugin is stopped after 5 s");
    check(sawGauge, "gauge received");
    bool openedNotice = false, helloNotice = false;
    for (const std::string& n : notices) {
        openedNotice = openedNotice || n == "Example plugin: Opened Test Movie.mkv";
        helloNotice = helloNotice || n == "Example plugin: Hello from the example plugin";
    }
    check(openedNotice, "notice for the opened file");
    check(helloNotice, "action reached the plugin (hello notice)");

    host.shutdownAll();
    check(!fs::exists(plugins / "test.deaf"), "a removal the player's end cut short is finished");
    check(std::all_of(host.plugins().begin(), host.plugins().end(), [](const PluginHost::Plugin& p) { return p.pid <= 0; }),
          "all plugins stopped on shutdown");

    const std::string log = readFile(fs::path(tmp) / ".local/share/pixelvr/plugin-data/org.pixelvr.example/events.log");
    check(countOf(log, "\"type\":\"hello\"") == 2, "hello once per start (first start + after the update)");
    check(log.find("\"type\":\"screens\"") != std::string::npos, "screens received");
    check(log.find("\"fileName\":\"Test Movie.mkv\"") != std::string::npos, "media.open with the file name");
    check(log.find("secret") == std::string::npos, "no credentials and no vault file name reach the plugin");
    check(log.find("\"content\":\"video\"") != std::string::npos && log.find("\"vault\":false") != std::string::npos,
          "media.open says what it is");
    check(log.find("\"apiMinor\":1") != std::string::npos, "plugin API 1.1");
    check(log.find("\"buffering\":true") != std::string::npos && log.find("\"reason\":\"buffer\"") != std::string::npos,
          "waiting for data is reported");
    check(log.find("\"seeking\":true") != std::string::npos && log.find("\"reason\":\"ready\"") != std::string::npos,
          "a running jump and its end are reported");
    check(log.find("\"ended\":true") != std::string::npos, "the end of the file is reported");
    const std::string granted = readFile(fs::path(tmp) / ".local/share/pixelvr/plugin-data/test.granted/events.log");
    const std::string never = readFile(fs::path(tmp) / ".local/share/pixelvr/plugin-data/test.never/events.log");
    check(granted.find("secret-file.mp4") != std::string::npos && granted.find("\"vault\":true") != std::string::npos,
          "with the permission a vault video comes with its name, marked as from the vault");
    check(!never.empty() && never.find("secret") == std::string::npos && never.find("\"vault\":true") == std::string::npos &&
              never.find("\"private\":true") != std::string::npos,
          "neverVault: no vault video, even with the permission");
    check(log.find("\"path\"") == std::string::npos, "no path without the playback.path permission");
    check(log.find("\"reason\":\"play\"") != std::string::npos, "play state");
    check(log.find("\"reason\":\"seek\"") != std::string::npos, "seek detected");
    check(log.find("\"reason\":\"pause\"") != std::string::npos, "pause state");
    check(countOf(log, "\"reason\":\"tick\"") >= 4, "periodic ticks while playing");
    check(log.find("\"private\":true") != std::string::npos, "vault video announced as private");
    check(log.find("\"worn\":false") != std::string::npos, "headset-off state");
    check(log.find("\"type\":\"media.close\",\"screen\":0") != std::string::npos, "media.close");
    check(log.find("\"gauge\":1") != std::string::npos, "settings change received");
    check(log.find("\"type\":\"action\"") != std::string::npos, "action received");
    check(log.find("\"type\":\"shutdown\"") != std::string::npos, "shutdown received");
    check(log.find("\"sidecars\":[\"Clip One.txt\"]") != std::string::npos, "only matching sidecars are offered");
    check(log.find("Other.txt") == std::string::npos && log.find("Clip One.funscript") == std::string::npos,
          "files outside the plugin's patterns stay hidden");
    check(log.find("\"text\":\"hello sidecar\"") != std::string::npos, "sidecar content delivered");
    const std::string cfg = readFile(fs::path(tmp) / ".config/pixelvr/plugins.json");
    check(cfg.find("\"gauge\":\"1\"") != std::string::npos, "setting saved to plugins.json");

    std::printf("%s (%d failure%s); test home: %s\n", failures ? "FAILED" : "ALL PASSED", failures,
                failures == 1 ? "" : "s", tmp);
    if (!failures) fs::remove_all(tmp);
    return failures ? 1 : 0;
}
