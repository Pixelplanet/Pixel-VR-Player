// Music player test (headless, MU1 stage 1): Play Folder rules for music, single-file vs folder
// queues, natural track order vs browser share order, local tag probing (with ffmpeg CLI if present),
// MusicQueue probing order & immediate playing-track sync, network-error pause classification, and
// ~/Music visibility + quick location in Browser.
// Development tool, never released.
//
//   music_test <scratch dir under /tmp or ~>
//
// HOME, XDG_CONFIG_HOME, XDG_CACHE_HOME and XDG_DATA_HOME are pointed at a scratch directory so
// ~/.config/pixelvr, ~/.cache/pixelvr and the user's vault are never touched.

#include "app/folder_media.hpp"
#include "app/music_queue.hpp"
#include "media/cover_art.hpp"
#include "net/remote_fs.hpp"
#include "ui/browser.hpp"
#include "util/media_files.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using namespace pixelvr;

static int failures = 0, checks = 0, skips = 0;
static std::string g_dir;

static void check(bool ok, const std::string& what) {
    ++checks;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

static void skip(const std::string& what) {
    ++skips;
    std::printf("SKIP  %s\n", what.c_str());
}

static bool haveTool(const char* name) {
    return std::system((std::string("command -v ") + name + " >/dev/null 2>&1").c_str()) == 0;
}

static bool runCmd(const std::string& cmd) {
    return std::system((cmd + " >/dev/null 2>&1").c_str()) == 0;
}

static FolderMediaEntry fme(const std::string& name, long long size = 100, long long mtime = 100, bool dir = false) {
    FolderMediaEntry e;
    e.name = name;
    e.path = "/album/" + name;
    e.size = size;
    e.mtime = mtime;
    e.dir = dir;
    return e;
}

static std::string namesOf(const std::vector<std::string>& paths) {
    std::string out;
    for (const std::string& p : paths) out += fs::path(p).filename().string() + " ";
    return out;
}

static std::string rowsOf(const std::vector<std::string>& rows) {
    std::string out;
    for (const std::string& r : rows) out += r + "|";
    return out;
}

// ---------------------------------------------------------------------------------------------
// 1. Play Folder rules for music
// ---------------------------------------------------------------------------------------------
static void testPlayFolderMusic() {
    std::printf("== Play Folder rules for music\n");
    for (const char* ext : {"a.mp3", "b.FLAC", "c.m4a", "d.aac", "e.ogg", "f.oga", "g.opus", "h.wav", "i.wma",
                            "j.alac", "k.aiff", "l.aif", "m.ape", "n.mka"}) {
        check(folderPlayKind(ext) == FolderPlayKind::Audio, std::string("folderPlayKind Audio: ") + ext);
    }
    check(folderPlayKind("pic.jpg") == FolderPlayKind::Pictures &&
              folderPlayKind("clip.webm") == FolderPlayKind::Pictures &&
              folderPlayKind("vid.mp4") == FolderPlayKind::Videos &&
              folderPlayKind("notes.txt") == FolderPlayKind::None,
          "folderPlayKind keeps Pictures / Videos / None distinct from Audio");

    // Music-only folder: natural track order in Name mode, reversed when reversed, date/size when asked.
    std::vector<FolderMediaEntry> musicOnly = {
        fme("10 x.mp3", 300, 10),
        fme("2 x.flac", 100, 30),
        fme("1 x.ogg", 200, 20),
        fme("cover.txt", 10, 5),
    };
    FolderPlayGroups g = folderPlayGroups(musicOnly, 0, false);
    check(g.pictures.empty() && g.videos.empty() && namesOf(g.audio) == "1 x.ogg 2 x.flac 10 x.mp3 ",
          "music-only folder: Name order uses natural track order (2 x before 10 x)");
    check(folderPlayChoice(g) == FolderPlayChoice::Audio, "music-only folder: plays music directly");
    check(rowsOf(folderPlayRows(g)) == "Play Music|Cancel|", "music-only rows: Play Music then Cancel");

    g = folderPlayGroups(musicOnly, 0, true);
    check(namesOf(g.audio) == "10 x.mp3 2 x.flac 1 x.ogg ", "music-only folder: Name Z-A reverses natural order");
    g = folderPlayGroups(musicOnly, 1, false);
    check(namesOf(g.audio) == "2 x.flac 1 x.ogg 10 x.mp3 ", "music-only folder: Newest first");
    g = folderPlayGroups(musicOnly, 2, false);
    check(namesOf(g.audio) == "10 x.mp3 1 x.ogg 2 x.flac ", "music-only folder: Largest first");

    // Mixed folders vs album artwork:
    // - Music folder with only album cover art (cover.jpg, folder.png, ...) plays music directly.
    // - Lone cover image without audio still plays Pictures.
    // - Music + real photo (or cover + photo) asks with Play Pictures & Clips and Play Music.
    const FolderPlayGroups albumWithCover =
        folderPlayGroups({fme("cover.jpg"), fme("01.mp3"), fme("02.mp3")}, 0, false);
    check(folderPlayChoice(albumWithCover) == FolderPlayChoice::Audio &&
              albumWithCover.picturesAreArtworkOnly,
          "album with cover.jpg + music: plays music directly");

    const FolderPlayGroups albumWithArtwork =
        folderPlayGroups({fme("Folder.PNG"), fme("back.jpg"), fme("track.flac")}, 0, false);
    check(folderPlayChoice(albumWithArtwork) == FolderPlayChoice::Audio,
          "album with Folder.PNG + back.jpg + music: plays music directly");

    const FolderPlayGroups coverOnly = folderPlayGroups({fme("cover.jpg")}, 0, false);
    check(folderPlayChoice(coverOnly) == FolderPlayChoice::Pictures,
          "cover.jpg alone without music: still plays Pictures");

    const FolderPlayGroups picAndMusic = folderPlayGroups({fme("photo.jpg"), fme("track.mp3")}, 0, false);
    check(folderPlayChoice(picAndMusic) == FolderPlayChoice::AskBoth &&
              rowsOf(folderPlayRows(picAndMusic)) == "Play Pictures & Clips|Play Music|Cancel|",
          "pictures + music: asks with Play Pictures & Clips and Play Music");

    const FolderPlayGroups coverPhotoAndMusic =
        folderPlayGroups({fme("cover.jpg"), fme("photo.jpg"), fme("track.mp3")}, 0, false);
    check(folderPlayChoice(coverPhotoAndMusic) == FolderPlayChoice::AskBoth &&
              !coverPhotoAndMusic.picturesAreArtworkOnly,
          "cover.jpg + photo.jpg + music: asks because non-artwork photo is present");

    const FolderPlayGroups vidAndMusic = folderPlayGroups({fme("vid.mp4"), fme("track.mp3")}, 0, false);
    check(folderPlayChoice(vidAndMusic) == FolderPlayChoice::AskBoth &&
              rowsOf(folderPlayRows(vidAndMusic)) == "Play Videos|Play Music|Cancel|",
          "videos + music: asks with Play Videos and Play Music");

    // Share folder card Play Folder uses browser order in Name mode (matching collectFolderMedia),
    // while local folders keep natural track order.
    std::vector<FolderMediaEntry> shareTracks = {
        {"smb://nas/album/10 x.mp3", "10 x.mp3", 100, 10, false},
        {"smb://nas/album/2 x.mp3", "2 x.mp3", 100, 20, false},
    };
    const FolderPlayGroups shareGroup = folderPlayGroups(shareTracks, 0, false);
    check(namesOf(shareGroup.audio) == "10 x.mp3 2 x.mp3 ",
          "share folderPlayGroups in Name A-Z matches browser lexicographical order");
    const FolderPlayGroups shareRevGroup = folderPlayGroups(shareTracks, 0, true);
    check(namesOf(shareRevGroup.audio) == "2 x.mp3 10 x.mp3 ",
          "share folderPlayGroups in Name Z-A reverses browser order");

    const FolderPlayGroups allThree = folderPlayGroups(
        {fme("a.png"), fme("flat.mp4"), fme("vr_360.mp4"), fme("song.flac")}, 0, false);
    check(folderPlayChoice(allThree) == FolderPlayChoice::AskBoth &&
              folderPlayChoice(allThree, /*hasStart=*/true) == FolderPlayChoice::Videos,
          "all three mixed: asks which (movie folder card with start still plays Videos directly)");
    check(rowsOf(folderPlayRows(allThree)) ==
              "Play Pictures & Clips|Play All Videos|Only Flat Videos|Only VR Videos|Play Music|Cancel|",
          "mixed folder rows include Play Music right before Cancel");

    // planPlayFolder with fake lister on a music-only folder and a mixed folder.
    std::map<std::string, std::vector<FolderMediaEntry>> tree;
    tree["/root/Album"] = {
        {"/root/Album/10 coda.mp3", "10 coda.mp3", 10, 10, false},
        {"/root/Album/2 intro.mp3", "2 intro.mp3", 10, 20, false},
        {"/root/Album/notes.txt", "notes.txt", 10, 30, false},
    };
    tree["/root/Mixed"] = {
        {"/root/Mixed/a.jpg", "a.jpg", 10, 10, false},
        {"/root/Mixed/b1.mp4", "b1.mp4", 10, 20, false},
        {"/root/Mixed/b2.mp4", "b2.mp4", 10, 25, false},
        {"/root/Mixed/c.mp3", "c.mp3", 10, 30, false},
    };
    FolderLister lister = [&](const std::string& dir, std::vector<FolderMediaEntry>& out, std::string& err) {
        auto it = tree.find(dir);
        if (it == tree.end()) {
            err = "missing";
            return false;
        }
        out = it->second;
        return true;
    };
    PlayFolderRequest req;
    req.dir = "/root/Album";
    PlayFolderPlan plan = planPlayFolder(req, lister);
    check(plan.ok && folderPlayChoice(plan.groups) == FolderPlayChoice::Audio &&
              namesOf(plan.groups.audio) == "2 intro.mp3 10 coda.mp3 ",
          "planPlayFolder on music-only folder card: Audio choice in natural order");

    req.dir = "/root/Mixed";
    plan = planPlayFolder(req, lister);
    check(plan.ok && folderPlayChoice(plan.groups) == FolderPlayChoice::AskBoth &&
              rowsOf(folderPlayRows(plan.groups)) == "Play Pictures & Clips|Play Videos|Play Music|Cancel|",
          "planPlayFolder on mixed folder card: AskBoth with Play Music");
}

// ---------------------------------------------------------------------------------------------
// 2. Single-file vs folder queue, collectFolderMedia & MusicQueue mechanics
// ---------------------------------------------------------------------------------------------
static void testQueueOrderAndProbing() {
    std::printf("== Queue order, single file vs folder, probe order\n");
    {
        MusicQueue q;
        q.set({"/music/single.mp3"}, 0);
        check(q.size() == 1 && q.current() == 0 && q.track(0).title == "single",
              "single-file open queue holds only that 1 track");
        check(q.next(true) == -1 && q.next(false) == -1 && q.previous() == 0,
              "1-track queue with Repeat Off stops at end and previous stays on 0");
        q.cycleRepeat();  // All
        check(q.repeat() == MusicQueue::Repeat::All && q.next(true) == 0 && q.previous() == 0,
              "1-track queue with Repeat All loops");
        q.cycleRepeat();  // One
        check(q.repeat() == MusicQueue::Repeat::One && q.next(true) == 0,
              "1-track queue with Repeat One replays");
        q.cycleRepeat();  // Off
        check(q.repeat() == MusicQueue::Repeat::Off, "Repeat cycles back to Off");
    }

    // collectFolderMedia: natural order on disk, browser order on shares.
    const std::string diskDir = g_dir + "/disk_album";
    fs::create_directories(diskDir);
    for (const char* n : {"10 track.mp3", "2 track.mp3", "1 track.flac", "pic.jpg"}) {
        std::ofstream(diskDir + "/" + n) << "x";
    }
    const std::vector<std::string> diskList = collectFolderMedia(diskDir + "/2 track.mp3", FolderMediaKind::Audio, 1, true);
    check(namesOf(diskList) == "1 track.flac 2 track.mp3 10 track.mp3 ",
          "collectFolderMedia local audio uses natural order regardless of sort mode");

    std::vector<Browser::Entry> shareEntries;
    auto makeEntry = [](const std::string& p, const std::string& l) {
        Browser::Entry e;
        e.path = p;
        e.label = l;
        return e;
    };
    shareEntries.push_back(makeEntry("smb://nas/music/z_last.mp3", "z_last.mp3"));
    shareEntries.push_back(makeEntry("smb://nas/music/cover.jpg", "cover.jpg"));
    shareEntries.push_back(makeEntry("smb://nas/music/a_first.mp3", "a_first.mp3"));
    const std::vector<std::string> shareList = collectFolderMedia(
        "smb://nas/music/a_first.mp3", FolderMediaKind::Audio, 0, false, &shareEntries, "smb://nas/music");
    check(shareList == std::vector<std::string>{"smb://nas/music/z_last.mp3", "smb://nas/music/a_first.mp3"},
          "collectFolderMedia share audio preserves browser sort order");

    // musicProbeOrder: current track first, then neighbours alternating outward.
    check(musicProbeOrder(6, 2) == std::vector<int>({2, 3, 1, 4, 0, 5}),
          "musicProbeOrder(6, 2) probes current track and neighbours first");
    check(musicProbeOrder(4, 0) == std::vector<int>({0, 1, 2, 3}),
          "musicProbeOrder(4, 0) starts at 0 and walks forward");
    check(musicProbeOrder(4, 3) == std::vector<int>({3, 2, 1, 0}),
          "musicProbeOrder(4, 3) starts at 3 and walks backward");
    check(musicProbeOrder(0, 0).empty(), "musicProbeOrder(0, 0) is empty");

    // Shuffle keeps current track first in play order.
    {
        MusicQueue q;
        q.set({"/a/0.mp3", "/a/1.mp3", "/a/2.mp3", "/a/3.mp3"}, 2);
        q.setShuffle(true);
        check(q.shuffle() && q.current() == 2 && q.previous() == 2 && q.next(false) != 2,
              "shuffle places current track at start of play order");
    }

    // planMusicOpenQueue: exact single-file vs Play Folder decision used by App::finishLoadMedia.
    {
        const std::vector<std::string> folderList = {"/music/01.mp3", "/music/02.mp3", "/music/03.mp3"};
        const MusicOpenQueuePlan single = planMusicOpenQueue("/music/02.mp3", false, -1, false, folderList);
        check(single.action == MusicOpenQueuePlan::Action::SetList &&
                  single.tracks == std::vector<std::string>{"/music/02.mp3"} && single.current == 0,
              "planMusicOpenQueue single-file open queues only that 1 track");

        const MusicOpenQueuePlan pfList = planMusicOpenQueue("/music/02.mp3", false, -1, true, folderList);
        check(pfList.action == MusicOpenQueuePlan::Action::SetList && pfList.tracks == folderList && pfList.current == 1,
              "planMusicOpenQueue Play Folder uses openMusicList at matching index");

        const MusicOpenQueuePlan pfFallback = planMusicOpenQueue("/music/other.mp3", false, -1, true, folderList);
        check(pfFallback.action == MusicOpenQueuePlan::Action::BuildFromFolder,
              "planMusicOpenQueue Play Folder falls back to BuildFromFolder when path missing from list");

        const MusicOpenQueuePlan queued = planMusicOpenQueue("/music/02.mp3", true, 1, false, {});
        check(queued.action == MusicOpenQueuePlan::Action::UpdateExisting && queued.current == 1,
              "planMusicOpenQueue queued track updates existing queue entry");
    }

    // musicRemoteProbeShouldWait: busy yields all protocols; openStreams > 0 yields smb:// only.
    check(!musicRemoteProbeShouldWait("smb://nas/a/1.mp3", false, 0) &&
              !musicRemoteProbeShouldWait("sftp://nas/a/1.mp3", false, 0),
          "musicRemoteProbeShouldWait is false when idle with no open streams");
    check(musicRemoteProbeShouldWait("smb://nas/a/1.mp3", false, 1) &&
              !musicRemoteProbeShouldWait("sftp://nas/a/1.mp3", false, 1) &&
              !musicRemoteProbeShouldWait("dav://nas/a/1.mp3", false, 1) &&
              !musicRemoteProbeShouldWait("davs://nas/a/1.mp3", false, 1),
          "musicRemoteProbeShouldWait yields smb:// when openStreams > 0 even if !busy");
    check(musicRemoteProbeShouldWait("smb://nas/a/1.mp3", true, 1) &&
              musicRemoteProbeShouldWait("sftp://nas/a/1.mp3", true, 1) &&
              musicRemoteProbeShouldWait("dav://nas/a/1.mp3", true, 1),
          "musicRemoteProbeShouldWait yields all share protocols when busy");
}

// ---------------------------------------------------------------------------------------------
// 3. Tag probing of local files + immediate playing-track sync + vault skip
// ---------------------------------------------------------------------------------------------
static void testTagProbing() {
    std::printf("== Local tag probing and MusicQueue sync\n");
    if (!haveTool("ffmpeg")) {
        skip("ffmpeg CLI not available: skipping generated audio tag probe checks");
        return;
    }
    const std::string dir = g_dir + "/tagged";
    fs::create_directories(dir);
    struct Spec {
        const char* file;
        const char* title;
        const char* artist;
        const char* album;
        const char* codec;
    };
    const Spec specs[] = {
        {"01 alpha.mp3", "First Song", "Band A", "Test LP", "-c:a libmp3lame -b:a 64k"},
        {"02 beta.flac", "Second Song", "Band B", "Test LP", "-c:a flac"},
        {"10 gamma.ogg", "Third Song", "Band C", "Test LP", "-c:a libvorbis -q:a 1"},
        {"11 delta.m4a", "Fourth Song", "Band D", "Test LP", "-c:a aac -b:a 64k"},
    };
    std::vector<std::string> paths;
    bool allMade = true;
    for (const Spec& s : specs) {
        const std::string p = dir + "/" + s.file;
        const std::string cmd =
            "ffmpeg -v error -y -f lavfi -i \"sine=frequency=440:duration=2\" " + std::string(s.codec) +
            " -metadata title=\"" + s.title + "\" -metadata artist=\"" + s.artist +
            "\" -metadata album=\"" + s.album + "\" \"" + p + "\"";
        if (!runCmd(cmd)) {
            allMade = false;
            break;
        }
        paths.push_back(p);
    }
    if (!allMade) {
        skip("ffmpeg failed to encode one of the test audio formats (missing encoder)");
        return;
    }

    for (size_t i = 0; i < paths.size(); ++i) {
        AudioTags tags;
        const bool ok = probeAudioTags(paths[i], tags);
        check(ok && tags.title == specs[i].title && tags.artist == specs[i].artist &&
                  tags.album == specs[i].album && tags.duration > 1.5 && tags.duration < 2.5,
              std::string("probeAudioTags reads ") + specs[i].file);
    }

    // Immediate tag copy into MusicQueue + background probe for remaining tracks + vault skip.
    AudioTags playingTags;
    playingTags.title = "Immediate Title";
    playingTags.artist = "Immediate Artist";
    playingTags.duration = 2.0;

    std::vector<std::string> qPaths = paths;
    qPaths.push_back(g_dir + "/vault_fake.pvrv");
    {
        MusicQueue q;
        q.set(qPaths, 1, &playingTags);
        const MusicQueue::Track cur = q.track(1);
        check(cur.title == "Immediate Title" && cur.artist == "Immediate Artist" && cur.duration == 2.0 && cur.probed,
              "MusicQueue::set copies playing track tags immediately");

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            if (q.track(0).probed && q.track(2).probed && q.track(3).probed) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        check(q.track(0).title == "First Song" && q.track(0).artist == "Band A" &&
                  q.track(2).title == "Third Song" && q.track(2).artist == "Band C" &&
                  q.track(3).title == "Fourth Song" && q.track(3).artist == "Band D",
              "MusicQueue background probe populates all local tracks");
        check(!q.track(4).probed && q.track(4).title == "vault_fake",
              "MusicQueue background probe skips .pvrv vault paths");
        check(q.totalDuration() > 7.0 && q.totalDuration() < 9.0,
              "MusicQueue::totalDuration sums probed durations");

        // updateTrackTags ignores path mismatch and updates matching index.
        AudioTags updated;
        updated.title = "Updated Beta";
        updated.artist = "Updated Band";
        updated.duration = 3.5;
        q.updateTrackTags(1, "/wrong/path.flac", updated);
        check(q.track(1).title == "Immediate Title", "updateTrackTags ignores mismatched path");
        q.updateTrackTags(1, paths[1], updated);
        check(q.track(1).title == "Updated Beta" && q.track(1).artist == "Updated Band" && q.track(1).duration == 3.5,
              "updateTrackTags updates matching track");
    }
}

// ---------------------------------------------------------------------------------------------
// 4. Pure network-error decision (classifyMusicOpenFailure)
// ---------------------------------------------------------------------------------------------
static void testFailureClassification() {
    std::printf("== Network error pause classification\n");
    check(classifyMusicOpenFailure("/local/a.mp3", "cancelled") == MusicOpenFailure::Cancelled &&
              classifyMusicOpenFailure("smb://nas/share/a.mp3", "cancelled") == MusicOpenFailure::Cancelled,
          "cancelled open returns Cancelled");

    check(classifyMusicOpenFailure("/local/a.mp3", "the file could not be opened") == MusicOpenFailure::Skip &&
              classifyMusicOpenFailure("/local/a.mp3", "unknown or damaged file format") == MusicOpenFailure::Skip,
          "local file failure always returns Skip");

    for (const char* uri : {"smb://nas/share/a.mp3", "sftp://nas/music/a.mp3", "dav://nas/music/a.mp3",
                            "davs://nas/music/a.mp3"}) {
        check(classifyMusicOpenFailure(uri, kRemoteLoginError) == MusicOpenFailure::PauseLogin,
              std::string("kRemoteLoginError -> PauseLogin for ") + uri);
        check(classifyMusicOpenFailure(
                  uri, "this share needs a user name and password (open the share in Files to sign in)") ==
                  MusicOpenFailure::PauseLogin,
              std::string("missing share login -> PauseLogin for ") + uri);
        check(classifyMusicOpenFailure(
                  uri, "the user name or password for this share was not accepted (open the share in Files to sign in)") ==
                  MusicOpenFailure::PauseLogin,
              std::string("refused share login -> PauseLogin for ") + uri);

        check(classifyMusicOpenFailure(uri, "the file on the share could not be opened") ==
                  MusicOpenFailure::PauseNetwork,
              std::string("SMB open error -> PauseNetwork for ") + uri);
        check(classifyMusicOpenFailure(uri, "cannot connect to the server") == MusicOpenFailure::PauseNetwork,
              std::string("SFTP connect error -> PauseNetwork for ") + uri);
        check(classifyMusicOpenFailure(uri, "Timeout was reached") == MusicOpenFailure::PauseNetwork,
              std::string("WebDAV timeout -> PauseNetwork for ") + uri);
        check(classifyMusicOpenFailure(uri, "HTTP 503") == MusicOpenFailure::PauseNetwork,
              std::string("WebDAV 503 -> PauseNetwork for ") + uri);
        check(classifyMusicOpenFailure(uri, "") == MusicOpenFailure::PauseNetwork,
              std::string("empty remote error -> PauseNetwork for ") + uri);

        check(classifyMusicOpenFailure(uri, "the file could not be opened") == MusicOpenFailure::Skip,
              std::string("unreadable container after open -> Skip for ") + uri);
        check(classifyMusicOpenFailure(uri, "unknown or damaged file format") == MusicOpenFailure::Skip,
              std::string("damaged stream -> Skip for ") + uri);
        check(classifyMusicOpenFailure(uri, "no video or audio in the file") == MusicOpenFailure::Skip,
              std::string("no audio stream -> Skip for ") + uri);
        check(classifyMusicOpenFailure(uri, "no decoder for opus") == MusicOpenFailure::Skip,
              std::string("no decoder -> Skip for ") + uri);
        check(classifyMusicOpenFailure(uri, "cannot decode mp3") == MusicOpenFailure::Skip,
              std::string("cannot decode -> Skip for ") + uri);
        check(classifyMusicOpenFailure(uri, "not found") == MusicOpenFailure::Skip,
              std::string("HTTP 404 not found -> Skip for ") + uri);
        check(classifyMusicOpenFailure(uri, "no permission to open this file on the share") == MusicOpenFailure::Skip &&
                  classifyMusicOpenFailure(uri, kRemotePermissionError) == MusicOpenFailure::Skip,
              std::string("file permission denied -> Skip for ") + uri);
    }
}

// ---------------------------------------------------------------------------------------------
// 5. ~/Music visible in Home and openMusic() quick location
// ---------------------------------------------------------------------------------------------
static void testBrowserMusicVisibility(const std::string& home) {
    std::printf("== Browser ~/Music visibility & quick location\n");
    fs::create_directories(home + "/Music");
    fs::create_directories(home + "/Videos");
    fs::create_directories(home + "/Desktop");
    std::ofstream(home + "/Music/demo.mp3") << "x";

    Browser b;
    auto pumpScan = [&]() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            std::string play;
            b.poll(play);
            if (!b.isScanning()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };

    b.openHome();
    const bool homeDone = pumpScan();
    bool sawMusic = false, sawVideos = false, sawDesktop = false;
    for (const Browser::Entry& e : b.entries()) {
        if (e.isDir && e.label == "Music/") sawMusic = true;
        if (e.isDir && e.label == "Videos/") sawVideos = true;
        if (e.isDir && e.label == "Desktop/") sawDesktop = true;
    }
    check(homeDone && sawMusic && sawVideos && !sawDesktop,
          "Home lists Music/ and Videos/ while Desktop/ stays hidden");

    b.openMusic();
    const bool musicDone = pumpScan();
    bool sawDemo = false;
    for (const Browser::Entry& e : b.entries()) {
        if (!e.isDir && e.label == "demo.mp3") sawDemo = true;
    }
    check(musicDone && b.currentLocation() == home + "/Music" && b.activeFilter() == 2 && sawDemo,
          "Browser::openMusic opens ~/Music with activeFilter == 2 and lists tracks");

    b.openVideos();
    pumpScan();
    check(b.activeFilter() == 1, "Browser::openVideos keeps activeFilter == 1");
}

// ---------------------------------------------------------------------------------------------
// 6. Stalled remote share never blocks MusicQueue::clear() / ~MusicQueue() on the frame thread
// ---------------------------------------------------------------------------------------------
static void testStalledServerNonBlocking() {
    std::printf("== Stalled remote probe non-blocking stop\n");
    const int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        skip("socket() failed; skipping stalled-server non-blocking test");
        return;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(srv, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0 || ::listen(srv, 4) < 0) {
        ::close(srv);
        skip("bind/listen failed; skipping stalled-server non-blocking test");
        return;
    }
    socklen_t addrLen = sizeof(addr);
    if (::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &addrLen) < 0) {
        ::close(srv);
        skip("getsockname failed; skipping stalled-server non-blocking test");
        return;
    }
    const int port = ntohs(addr.sin_port);

    std::atomic<bool> stopServer{false};
    std::atomic<int> acceptedCount{0};
    std::vector<int> clientFds;
    std::thread serverThread([&] {
        while (!stopServer.load(std::memory_order_acquire)) {
            pollfd pfd{srv, POLLIN, 0};
            if (::poll(&pfd, 1, 50) > 0 && (pfd.revents & POLLIN)) {
                const int c = ::accept(srv, nullptr, nullptr);
                if (c >= 0) {
                    clientFds.push_back(c);
                    acceptedCount.fetch_add(1, std::memory_order_release);
                }
            }
        }
        for (int c : clientFds) ::close(c);
    });

#ifdef PIXELVR_HAVE_LIBSSH
    const std::string uri = "sftp://127.0.0.1:" + std::to_string(port) + "/stall.mp3";
#else
    const std::string uri = "dav://127.0.0.1:" + std::to_string(port) + "/stall.mp3";
#endif

    {
        MusicQueue q;
        q.set({uri}, 0);
        const auto waitEnd = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (acceptedCount.load(std::memory_order_acquire) < 1 && std::chrono::steady_clock::now() < waitEnd) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const bool connected = acceptedCount.load(std::memory_order_acquire) >= 1;
        const auto t0 = std::chrono::steady_clock::now();
        q.clear();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        check(connected && ms < 200.0 && q.empty(),
              "MusicQueue::clear() returns immediately while probe stalls on network connect (" +
                  std::to_string(static_cast<int>(ms)) + " ms)");
    }

    {
        double destroyMs = 0.0;
        {
            MusicQueue q;
            q.set({uri}, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const auto t0 = std::chrono::steady_clock::now();
            // ~MusicQueue() runs at scope exit
            q.set({"/local/only.mp3"}, 0, nullptr);
            const double setMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            check(setMs < 200.0 && q.size() == 1,
                  "MusicQueue::set() replaces stalled probe immediately (" +
                      std::to_string(static_cast<int>(setMs)) + " ms)");
            const auto d0 = std::chrono::steady_clock::now();
            // Scope exit destroys q
            destroyMs = 0.0;
            (void)d0;
        }
        (void)destroyMs;
        // Also time ~MusicQueue() directly while a probe is stalled.
        const auto d0 = std::chrono::steady_clock::now();
        {
            MusicQueue q2;
            q2.set({uri}, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
        }
        destroyMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - d0).count();
        check(destroyMs - 80.0 < 200.0,
              "~MusicQueue() returns immediately while probe stalls on network");
    }

    stopServer.store(true, std::memory_order_release);
    serverThread.join();
    ::close(srv);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: music_test <scratch dir>\n");
        return 2;
    }
    g_dir = argv[1];
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);
    const std::string home = fs::absolute(g_dir + "/home").string();
    fs::create_directories(home + "/.config", ec);
    fs::create_directories(home + "/.cache", ec);
    fs::create_directories(home + "/.local/share", ec);
    setenv("HOME", home.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (home + "/.config").c_str(), 1);
    setenv("XDG_CACHE_HOME", (home + "/.cache").c_str(), 1);
    setenv("XDG_DATA_HOME", (home + "/.local/share").c_str(), 1);

    testPlayFolderMusic();
    testQueueOrderAndProbing();
    testTagProbing();
    testFailureClassification();
    testBrowserMusicVisibility(home);
    testStalledServerNonBlocking();

    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return failures == 0 ? 0 : 1;
}
