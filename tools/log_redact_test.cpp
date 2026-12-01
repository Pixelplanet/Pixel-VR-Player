// Checks the default-mode log net (util/logging.cpp): what a line looks like with Detailed Logs off
// and on. Development tool, never released. Prints each case; exits 1 on a mismatch.
//
//   log_redact_test 2>/dev/null   (the log lines themselves go to stderr)

#include "util/logging.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

namespace {

// Captures what log::write prints to stderr for one line (without the time and level prefix).
std::string logged(const std::string& line) {
    std::fflush(stderr);
    int fds[2];
    if (pipe(fds) != 0) return "?";
    const int saved = dup(2);
    dup2(fds[1], 2);
    PIXELVR_LOG_INFO("%s", line.c_str());
    std::fflush(stderr);
    dup2(saved, 2);
    close(saved);
    close(fds[1]);
    std::string out;
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0) out.append(buf, static_cast<std::size_t>(n));
    close(fds[0]);
    const std::size_t at = out.find("INFO  ");
    if (at != std::string::npos) out = out.substr(at + 6);
    while (!out.empty() && out.front() == ' ') out.erase(0, 1);
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

int failures = 0;

void expect(const std::string& in, const std::string& want) {
    const std::string got = logged(in);
    const bool ok = got == want;
    if (!ok) ++failures;
    std::printf("%s  %s\n      -> %s\n", ok ? "ok  " : "FAIL", in.c_str(), got.c_str());
    if (!ok) std::printf("      want %s\n", want.c_str());
}

}  // namespace

int main() {
    const std::string home = std::getenv("HOME") ? std::getenv("HOME") : "/home/x";
    pixelvr::log::set_detailed(false);
    std::printf("-- Detailed Logs off --\n");
    expect("Loaded " + home + "/Videos/My Film.mkv on screen 1", "Loaded <hidden>");
    expect("Opening '" + home + "/Videos/a b.mp4' for reading", "Opening '<hidden>' for reading");
    expect("Plex: GET http://192.168.1.5:32400/library?X-Plex-Token=abc failed", "Plex: GET <hidden>");
    expect("smb open (//nas/share/film.mkv) failed: denied", "smb open (<hidden>) failed: denied");
    expect("Card on /run/media/deck/SD/x.mp4", "Card on <hidden>");
    expect("Font atlas from /usr/share/fonts/a.ttf", "Font atlas from /usr/share/fonts/a.ttf");
    expect("Vault combo step matched", "");
    expect("Opening '" + home + "/Videos/Bob's Film.mp4' for reading", "Opening '<hidden>' for reading");
    expect("open (" + home + "/Videos/Film (1995).mkv) failed", "open (<hidden>) failed");
    expect("x	/home/someone/Videos/a.mkv", "x	<hidden>");
    expect("Deleted share for host '(private)'", "Deleted share for host '<hidden>'");
    expect("decode 60.1 fps, 8192x4096 hevc", "decode 60.1 fps, 8192x4096 hevc");
    std::printf("-- Detailed Logs on --\n");
    pixelvr::log::set_detailed(true);
    expect("Loaded " + home + "/Videos/My Film.mkv on screen 1", "Loaded " + home + "/Videos/My Film.mkv on screen 1");
    expect("Vault combo step matched", "Vault combo step matched");
    std::printf("%s\n", failures == 0 ? "all ok" : "FAILURES");
    return failures == 0 ? 0 : 1;
}
