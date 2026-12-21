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

#include "app/app.hpp"
#include "app/folder_media.hpp"
#include "app/music_queue.hpp"
#include "gfx/dock_layout.hpp"
#include "app/playlist_store.hpp"
#include "media/cover_art.hpp"
#include "media/folder_cover.hpp"
#include "media/folder_scan.hpp"
#include "media/lyrics.hpp"
#include "media/media_engine.hpp"
#include "util/logging.hpp"
#include "net/remote_fs.hpp"
#include "ui/browser.hpp"
#include "ui/button_labels.hpp"
#include "ui/settings_menu.hpp"
#include "util/media_files.hpp"

#ifdef PIXELVR_HAVE_MEDIA
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
#endif

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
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

    // An album's playlist file is no video (isVideoFile keeps .m3u8 for HLS): a music-only folder with
    // "Album.m3u8" asked "Play Videos" / "Play Music", and both played the same tracks.
    check(folderPlayKind("Album.m3u8") == FolderPlayKind::None && folderPlayKind("mix.m3u") == FolderPlayKind::None &&
              folderPlayKind("radio.pls") == FolderPlayKind::None && isVideoFile("hls.m3u8") &&
              !isFolderVideoFile("Album.m3u8") && isFolderVideoFile("vid.mp4"),
          "playlist files: no Play Folder group of their own; .m3u8 stays a video for HLS");
    const FolderPlayGroups albumWithPlaylist = folderPlayGroups(
        {fme("01 a.flac"), fme("02 b.flac"), fme("Album.m3u8"), fme("Album.m3u"), fme("cover.jpg")}, 0, false);
    check(albumWithPlaylist.videos.empty() && albumWithPlaylist.audio.size() == 2 &&
              folderPlayChoice(albumWithPlaylist) == FolderPlayChoice::Audio,
          "album + .m3u8 / .m3u + cover.jpg: plays music directly (no Play Videos)");
    {
        FolderMediaEntry movie;
        check(!movieFolderVideo({fme("01 a.flac"), fme("Album.m3u8"), fme("cover.jpg")}, movie),
              "album folder with one .m3u8: not a movie folder");
    }
    const FolderPlayGroups albumScans = folderPlayGroups(
        {fme("01.mp3"), fme("02.mp3"), fme("cd.jpg"), fme("Disc 2.png"), fme("cover (1).jpg"), fme("inlay.jpg"),
         fme("Booklet 03.jpg"), fme("AlbumArt_{1234-ABCD}_Large.jpg")},
        0, false);
    check(albumScans.picturesAreArtworkOnly && folderPlayChoice(albumScans) == FolderPlayChoice::Audio,
          "album scans (cd, disc 2, cover (1), inlay, booklet, AlbumArt_{GUID}_Large) + music: plays music");
    const FolderPlayGroups photoScans = folderPlayGroups(
        {fme("scan0001.jpg"), fme("Scan 12.jpg"), fme("scan_0042.jpg"), fme("track.mp3")}, 0, false);
    check(!photoScans.picturesAreArtworkOnly && folderPlayChoice(photoScans) == FolderPlayChoice::AskBoth,
          "scanned photos (scan0001, Scan 12, scan_0042) + music: the slideshow stays a choice");
    const FolderPlayGroups vidMusicCover =
        folderPlayGroups({fme("cover.jpg"), fme("vid.mp4"), fme("track.mp3")}, 0, false);
    check(folderPlayChoice(vidMusicCover) == FolderPlayChoice::AskBoth &&
              rowsOf(folderPlayRows(vidMusicCover)) == "Play Videos|Play Music|Cancel|",
          "videos + music + cover.jpg: asks Videos / Music, no row for the cover");
    const FolderPlayGroups vidCover = folderPlayGroups({fme("cover.jpg"), fme("vid.mp4")}, 0, false);
    check(rowsOf(folderPlayRows(vidCover)) == "Play Pictures & Clips|Play Videos|Cancel|",
          "videos + a picture without music: the picture stays a choice");
    const FolderPlayGroups clipAndMusic = folderPlayGroups({fme("intro.webm"), fme("track.mp3")}, 0, false);
    check(folderPlayChoice(clipAndMusic) == FolderPlayChoice::AskBoth &&
              rowsOf(folderPlayRows(clipAndMusic)) == "Play Pictures & Clips|Play Music|Cancel|",
          "a clip + music: asks (a clip is never artwork)");
    // Every row the question offers matches a group that is there, and the choice asks only with 2+ rows.
    for (const auto& gr : {albumWithPlaylist, albumScans, photoScans, vidMusicCover, vidCover, clipAndMusic, picAndMusic,
                           vidAndMusic, coverPhotoAndMusic, albumWithCover}) {
        const std::vector<std::string> rows = folderPlayRows(gr);
        bool rowsMatch = true;
        for (const std::string& r : rows) {
            if (r == "Play Pictures & Clips") rowsMatch = rowsMatch && !gr.pictures.empty();
            if (r == "Play Videos" || r == "Play All Videos") rowsMatch = rowsMatch && !gr.videos.empty();
            if (r == "Play Music") rowsMatch = rowsMatch && !gr.audio.empty();
        }
        const bool asks = folderPlayChoice(gr) == FolderPlayChoice::AskBoth;
        check(rowsMatch && asks == (rows.size() > 2),
              "Play Folder rows match the folder's groups and the question comes only with a real choice");
    }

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

    // netplay::backgroundShareLookupShouldWait (the late folder-cover / sidecar-.lrc lookup):
    // the same rule as the tag probe: busy yields everywhere; on smb:// any open stream yields,
    // the lookup's own track's included (an SMB lookup connects under the SMB lock).
    using netplay::backgroundShareLookupShouldWait;
    check(!backgroundShareLookupShouldWait("smb://nas/a/1.mp3", false, 0) &&
              !backgroundShareLookupShouldWait("sftp://nas/a/1.mp3", false, 0),
          "late lookup: runs when idle with no open streams");
    check(backgroundShareLookupShouldWait("smb://nas/a/1.mp3", false, 1) &&
              backgroundShareLookupShouldWait("smb://nas/a/1.mp3", false, 2),
          "late lookup: any open stream (the track's own included) yields on smb://");
    check(!backgroundShareLookupShouldWait("sftp://nas/a/1.mp3", false, 5) &&
              !backgroundShareLookupShouldWait("dav://nas/a/1.mp3", false, 5),
          "late lookup: open streams alone never yield on sftp/dav");
    check(backgroundShareLookupShouldWait("smb://nas/a/1.mp3", true, 1) &&
              backgroundShareLookupShouldWait("sftp://nas/a/1.mp3", true, 0) &&
              backgroundShareLookupShouldWait("dav://nas/a/1.mp3", true, 0),
          "late lookup: busy yields every protocol");
    for (const char* uri : {"smb://nas/a/1.mp3", "sftp://nas/a/1.mp3", "dav://nas/a/1.mp3"}) {
        for (bool b : {false, true}) {
            for (int n : {0, 1, 3}) {
                check(backgroundShareLookupShouldWait(uri, b, n) == musicRemoteProbeShouldWait(uri, b, n),
                      "late lookup: same wait rule as the tag probe");
            }
        }
    }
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
    std::ofstream(home + "/Music/demo.pls") << "[Playlist]\nFile1=demo.mp3\n";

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
    bool sawMusic = false, sawVideos = false, sawDesktop = false, musicPreview = false;
    for (const Browser::Entry& e : b.entries()) {
        if (e.isDir && e.label == "Music/") {
            sawMusic = true;
            musicPreview = e.previewPath == home + "/Music/demo.mp3" && e.detail.rfind("1 track", 0) == 0;
        }
        if (e.isDir && e.label == "Videos/") sawVideos = true;
        if (e.isDir && e.label == "Desktop/") sawDesktop = true;
    }
    check(homeDone && sawMusic && sawVideos && !sawDesktop,
          "Home lists Music/ and Videos/ while Desktop/ stays hidden");
    check(musicPreview, "the Music folder uses the audio track as its preview when a PLS is present");

    b.openMusic();
    const bool musicDone = pumpScan();
    bool sawDemo = false, sawPlaylist = false;
    for (const Browser::Entry& e : b.entries()) {
        if (!e.isDir && e.label == "demo.mp3") sawDemo = true;
        if (e.isVideo && e.label == "demo.pls") sawPlaylist = true;
    }
    check(musicDone && b.currentLocation() == home + "/Music" && b.activeFilter() == 2 && sawDemo && sawPlaylist,
          "Browser::openMusic opens ~/Music with activeFilter == 2 and lists tracks and playlists");

    const std::string playlists = home + "/Music/Playlists";
    b.openPlaylists(playlists);
    const bool playlistsDone = pumpScan();
    check(playlistsDone && b.onPlaylists() && b.activeFilter() == 3 && fs::is_directory(playlists),
          "the Playlists quick location creates the player playlist folder on first use");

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

// ---------------------------------------------------------------------------------------------
// 7. MU1 stage 2: music dock descriptor, previous-track rule, bumper tap gate, button labels,
//    MusicView layout scaling bounds, and Shuffle/Repeat settings persistence.
// ---------------------------------------------------------------------------------------------
static void testMusicDock() {
    std::printf("== Music dock descriptor\n");
    const MusicDockInfo off = describeMusicDock(false, true, MusicQueue::Repeat::All);
    check(!off.active && !off.seekIconsAreTrackSkip && !off.repeatVisible && !off.shuffleVisible &&
              off.repeatLabel.empty() && off.shuffleLabel.empty(),
          "inactive music dock hides all music pills");

    const MusicQueue::Repeat reps[] = {MusicQueue::Repeat::Off, MusicQueue::Repeat::All, MusicQueue::Repeat::One};
    const char* repLabels[] = {"Repeat: Off", "Repeat: All", "Repeat: One"};
    for (int s = 0; s < 2; ++s) {
        const bool shuf = (s == 1);
        for (int r = 0; r < 3; ++r) {
            const MusicDockInfo d = describeMusicDock(true, shuf, reps[r]);
            check(d.active && d.seekIconsAreTrackSkip && d.seekBackTip == "Previous track" &&
                      d.seekFwdTip == "Next track" && d.repeatVisible &&
                      d.repeatLabel == repLabels[r] && d.repeatLit == (r != 0) && !d.repeatTip.empty() &&
                      d.shuffleVisible && d.shuffleLit == shuf &&
                      d.shuffleLabel == (shuf ? "Shuffle: On" : "Shuffle: Off"),
                  std::string("music dock pills match shuffle=") + (shuf ? "1 " : "0 ") + repLabels[r]);
        }
    }
}

static void testMusicStripMode() {
    std::printf("== Now Playing strip / music-only dock\n");
    const MusicStripMode none = musicStripMode(false, 0);
    check(!none.strip && !none.musicOnlyDock && !none.stripTransport, "no background music: no strip, a normal dock");
    const MusicStripMode none2 = musicStripMode(false, 2);
    check(!none2.strip && !none2.musicOnlyDock && !none2.stripTransport, "screens without background music: no strip");
    const MusicStripMode alone = musicStripMode(true, 0);
    check(alone.strip && alone.musicOnlyDock && !alone.stripTransport,
          "background music alone: the dock plays it, the strip has no |< || >| of its own");
    for (int n = 1; n <= 3; ++n) {
        const MusicStripMode withScreen = musicStripMode(true, n);
        check(withScreen.strip && !withScreen.musicOnlyDock && withScreen.stripTransport,
              "background music with " + std::to_string(n) + " screen(s): the dock is the screen's, the strip has |< || >|");
    }
}

// The music screen's "Minimize" button (back to the side panel): above the cover, on no other target.
static void testMusicMinimizeButton() {
    std::printf("== Music screen Minimize button\n");
    check(musicMinimizeButtonHit(kMusicMinimizeCx, kMusicMinimizeCy) &&
              musicMinimizeButtonHit(kMusicMinimizeCx - kMusicMinimizeHw, kMusicMinimizeCy + kMusicMinimizeHh) &&
              musicMinimizeButtonHit(kMusicMinimizeCx + kMusicMinimizeHw + 0.009f, kMusicMinimizeCy),
          "Minimize: its pill (plus 1 cm) takes the laser");
    check(!musicMinimizeButtonHit(music::kCoverCx, music::kCoverCy) &&
              !musicMinimizeButtonHit(music::kCoverCx, music::kCoverCy + music::kCoverHalf) &&
              !musicMinimizeButtonHit(kMusicMinimizeCx + kMusicMinimizeHw + 0.012f, kMusicMinimizeCy),
          "Minimize: never on the cover or beside the pill");
    bool clear = true;
    for (const float ts : {0.85f, 1.0f, 1.2f, 1.4f, 1.75f}) {
        const MusicViewLayout full = computeMusicViewLayout(ts);
        const MusicViewLayout small = computeMusicViewLayout(0.6f, 3.0f, ts);
        for (const MusicViewLayout* l : {&full, &small}) {
            // No queue row, tab or Save button under it, at any Text Size or layout.
            clear = clear && hitTestMusicView(*l, kMusicMinimizeCx, kMusicMinimizeCy, 0, 9, true) == kMusicHitNone &&
                    hitTestMusicView(*l, kMusicMinimizeCx + kMusicMinimizeHw, kMusicMinimizeCy, 0, 9, true) ==
                        kMusicHitNone;
        }
    }
    check(clear, "Minimize: no queue row, tab or Save button shares its place at any Text Size");
}

static void testBackgroundMusicPolicy() {
    std::printf("== Background music policy\n");
    check(!musicCanMinimize({}), "empty queue cannot minimize");
    check(musicCanMinimize({"/music/a.flac", "smb://nas/music/b.flac"}),
          "local and network tracks can minimize");
    check(!musicCanMinimize({"/music/a.flac", "/vault/secret.pvrv"}),
          "vault queue cannot minimize");
    // D4 (owner 2026-12-20): a video with sound no longer pauses the music; only the user does.
    BackgroundMusicPolicyState state;
    for (const auto ev : {BackgroundPlaybackEvent::Tick, BackgroundPlaybackEvent::VideoPaused,
                          BackgroundPlaybackEvent::VideoClosed}) {
        state = updateBackgroundMusicPolicy(state, ev);
        check(!state.paused && !state.pausedForVideo, "a video starting / pausing / closing leaves the music playing");
    }
    state.paused = true;  // the user pauses the music, then a video starts and stops
    state = updateBackgroundMusicPolicy(state, BackgroundPlaybackEvent::Tick);
    state = updateBackgroundMusicPolicy(state, BackgroundPlaybackEvent::VideoClosed);
    check(state.paused && !state.pausedForVideo, "a user's music pause survives a video starting and stopping");
    state = {true, true, false};  // a pause for a video left from before (a restored session)
    state = updateBackgroundMusicPolicy(state, BackgroundPlaybackEvent::Tick);
    check(!state.paused && !state.pausedForVideo, "a leftover pause for a video is resumed");
    state = {};
    state = updateBackgroundMusicPolicy(state, BackgroundPlaybackEvent::HeadsetOff);
    check(state.paused && state.pausedForHeadset, "headset off still pauses the music");
    state = updateBackgroundMusicPolicy(state, BackgroundPlaybackEvent::HeadsetOn);
    state = updateBackgroundMusicPolicy(state, BackgroundPlaybackEvent::Tick);
    check(state.paused && state.pausedForHeadset, "headset return leaves music paused");
    check(musicBackgroundQueueAccepts({"/music/a.flac", "smb://nas/music/b.flac"}) &&
              !musicBackgroundQueueAccepts({}) && !musicBackgroundQueueAccepts({"/music/a.flac", "/vault/x.pvrv"}),
          "the side panel's queue takes public tracks only (Add to Queue / Play Next)");
    check(musicRestoreSlot(1, {true, false, false}) == 1, "restore prefers the original free slot");
    check(musicRestoreSlot(1, {false, true, false}) == 0, "restore chooses another free slot when needed");
    check(musicRestoreSlot(1, {true, true, true}) == -1, "restore waits until a screen slot is free");
}

static void testMusicUiTransitions() {
    std::printf("== Music UI states and transitions (stage S3)\n");
    using S = MusicUiState;
    using E = MusicUiEvent;
    const S states[] = {S::None, S::Strip, S::Panel, S::Screen};
    const char* const names[] = {"None", "Strip", "Panel", "Screen"};
    struct Row {
        E event;
        S expect[4];  // from None, Strip, Panel, Screen
        const char* what;
    };
    const Row rows[] = {
        {E::OpenMusic, {S::Panel, S::Panel, S::Panel, S::Screen}, "OpenMusic"},
        {E::OpenVaultMusic, {S::Screen, S::Screen, S::Screen, S::Screen}, "OpenVaultMusic"},
        {E::ArrowTab, {S::None, S::Panel, S::Strip, S::Screen}, "ArrowTab"},
        {E::Maximize, {S::None, S::Screen, S::Screen, S::Screen}, "Maximize"},
        {E::Minimize, {S::None, S::Strip, S::Panel, S::Panel}, "Minimize"},
        {E::Close, {S::None, S::None, S::None, S::None}, "Close"},
        {E::HubOpened, {S::None, S::Strip, S::Panel, S::Screen}, "HubOpened"},
        {E::HubClosed, {S::None, S::Strip, S::Panel, S::Screen}, "HubClosed"},
        {E::VideoStarted, {S::None, S::Strip, S::Panel, S::Screen}, "VideoStarted"},
        {E::VideoStopped, {S::None, S::Strip, S::Panel, S::Screen}, "VideoStopped"},
        {E::DockFaded, {S::None, S::Strip, S::Panel, S::Screen}, "DockFaded"},
        {E::DockShown, {S::None, S::Strip, S::Panel, S::Screen}, "DockShown"},
    };
    for (const Row& r : rows) {
        for (int pin = 0; pin < 2; ++pin) {
            for (int i = 0; i < 4; ++i) {
                const MusicUiTransition t = planMusicUiTransition(states[i], r.event, pin != 0);
                bool visible = t.state == S::Panel;
                if (r.event == E::HubOpened) visible = false;
                if (r.event == E::DockFaded) visible = visible && pin != 0;
                const bool animate = t.state != states[i] &&
                                     ((t.state == S::Panel && states[i] != S::Screen) ||
                                      (t.state == S::Strip && states[i] == S::Panel) ||
                                      (r.event == E::Minimize && t.state == S::Panel));
                check(t.state == r.expect[i] && t.panelVisible == visible && t.animate == animate,
                      std::string(r.what) + " from " + names[i] + (pin ? " (pinned)" : "") + " -> " +
                          names[static_cast<int>(r.expect[i])]);
            }
        }
    }
    // The D4 promise in the model: a video never changes the music UI.
    for (int i = 0; i < 4; ++i) {
        check(planMusicUiTransition(states[i], E::VideoStarted, false).state == states[i] &&
                  !planMusicUiTransition(states[i], E::VideoStarted, false).animate,
              std::string("a video starting leaves ") + names[i] + " as it is");
    }
    // Where an opened file goes.
    using K = MusicOpenRoute::Kind;
    check(musicOpenRoute(true, false, false, false, -1).kind == K::Panel, "a music file opens in the side panel");
    check(musicOpenRoute(false, true, false, false, -1).kind == K::PanelPlaylist,
          "a playlist file opens in the side panel (read on a worker)");
    check(musicOpenRoute(true, false, true, false, -1).kind == K::Normal &&
              musicOpenRoute(false, true, true, false, -1).kind == K::Normal,
          "vault music / playlists open on a screen the usual way");
    check(musicOpenRoute(false, true, false, true, -1).kind == K::Normal, "a playlist URL (a stream) opens as media");
    check(musicOpenRoute(false, false, false, false, -1).kind == K::Normal, "a video is not music");
    const MusicOpenRoute onScreen = musicOpenRoute(true, false, false, false, 2);
    check(onScreen.kind == K::Screen && onScreen.slot == 2,
          "music while a music screen plays replaces that screen's queue (concept 11.2)");
    check(std::string(musicPanelTabKey(0)) == "now" && std::string(musicPanelTabKey(1)) == "queue" &&
              std::string(musicPanelTabKey(2)) == "lyrics" && musicPanelTabFromKey("lyrics") == 2 &&
              musicPanelTabFromKey("queue") == 1 && musicPanelTabFromKey("bogus") == 0,
          "panel tab keys round-trip");
}

// Background (side panel) opens: the queue plan for a file / a folder / a Play Folder list / a playlist.
static void testBackgroundOpenQueuePlans() {
    std::printf("== Side panel open queue plans (stage S3)\n");
    const std::vector<std::string> list = {"/m/01.mp3", "/m/02.mp3", "/m/03.mp3"};
    const MusicOpenQueuePlan file = planMusicOpenQueue("/m/02.mp3", false, -1, false, {});
    check(file.action == MusicOpenQueuePlan::Action::SetList && file.tracks == std::vector<std::string>{"/m/02.mp3"} &&
              file.current == 0 && musicBackgroundQueueAccepts(file.tracks),
          "a file opened for the panel queues only that file");
    const MusicOpenQueuePlan folder = planMusicOpenQueue("/m/02.mp3", false, -1, true, list);
    check(folder.action == MusicOpenQueuePlan::Action::SetList && folder.tracks == list && folder.current == 1 &&
              musicBackgroundQueueAccepts(folder.tracks),
          "Play Folder for the panel queues the folder's list from the chosen track");
    const MusicOpenQueuePlan scan = planMusicOpenQueue("/m/09.mp3", false, -1, true, list);
    check(scan.action == MusicOpenQueuePlan::Action::BuildFromFolder,
          "a Play Folder start the list lacks lists the folder itself");
    // A playlist: MusicQueue::setPlaylist with its entries; the queue's paths are what the panel accepts.
    MusicQueue q;
    std::vector<PlaylistEntry> entries(2);
    entries[0].path = "/m/01.mp3";
    entries[1].path = "smb://nas/m/02.mp3";
    q.setPlaylist(entries);
    check(q.size() == 2 && musicBackgroundQueueAccepts(q.paths()), "a playlist's public tracks fill the panel's queue");
}

static void testPreviousTrackRule() {
    std::printf("== Previous-track rule\n");
    auto p = planMusicPrevious(0.0, 2, 1);
    check(p.action == MusicPreviousPlan::Action::PlayTrack && p.trackIndex == 1,
          "at 0.0 s goes to previous track");
    p = planMusicPrevious(2.9, 2, 1);
    check(p.action == MusicPreviousPlan::Action::PlayTrack && p.trackIndex == 1,
          "at 2.9 s (< 3 s) goes to previous track");
    p = planMusicPrevious(3.0, 2, 1);
    check(p.action == MusicPreviousPlan::Action::PlayTrack && p.trackIndex == 1,
          "at 3.0 s goes to previous track");
    p = planMusicPrevious(3.01, 2, 1);
    check(p.action == MusicPreviousPlan::Action::RestartTrack && p.trackIndex == 2,
          "past 3.0 s restarts current track");
    p = planMusicPrevious(15.0, 2, 1);
    check(p.action == MusicPreviousPlan::Action::RestartTrack && p.trackIndex == 2,
          "at 15.0 s restarts current track");
    p = planMusicPrevious(0.5, 0, 0);
    check(p.action == MusicPreviousPlan::Action::RestartTrack && p.trackIndex == 0,
          "first track with Repeat Off restarts track 0");
    p = planMusicPrevious(0.5, 0, 3);
    check(p.action == MusicPreviousPlan::Action::PlayTrack && p.trackIndex == 3,
          "first track with Repeat All wraps to last track");
    p = planMusicPrevious(12.0, 2, 1, /*networkPaused=*/true);
    check(p.action == MusicPreviousPlan::Action::PlayTrack && p.trackIndex == 1,
          "network-paused screen steps to previous track regardless of position");
    p = planMusicPrevious(0.0, 2, -1, /*networkPaused=*/true);
    check(p.action == MusicPreviousPlan::Action::None,
          "network-paused screen with no previous returns None");
    p = planMusicPrevious(0.0, -1, -1);
    check(p.action == MusicPreviousPlan::Action::None,
          "empty queue returns None");
}

static void testBumperTapGate() {
    std::printf("== Bumper tap-vs-hold gate\n");
    BumperTapGate g;
    // Clean press + release fires once.
    check(!g.update(true, false, false), "clean press held does not fire early");
    check(g.update(false, true, false), "clean release tap fires");

    // Hold + stick moved during hold + stick centred on release -> suppressed.
    check(!g.update(true, false, false), "hold start");
    check(!g.update(true, false, true), "stick moved during hold marks spoiled");
    check(!g.update(true, false, false), "stick returned to centre while still held");
    check(!g.update(false, true, false), "spoiled hold suppresses tap on release");

    // Clean hold, stick off on release frame -> suppressed.
    check(!g.update(true, false, false), "clean hold");
    check(!g.update(false, true, true), "blocked at release suppresses tap");

    // Hold + other bumper / menu open -> suppressed.
    check(!g.update(true, false, true), "menu or other bumper during hold spoils tap");
    check(!g.update(false, true, false), "release after menu/other bumper does not fire");

    // Clean tap right after a spoiled hold -> resets cleanly and fires.
    check(!g.update(true, false, false) && g.update(false, true, false),
          "clean tap after spoiled hold resets and fires");

    // Instant single-frame tap edge without prior held frame.
    check(g.update(false, true, false), "single-frame tap edge fires when unblocked");
}

static void testMusicQueueScrollGate() {
    std::printf("== Music queue scroll vs bumper-resize gate\n");
    check(musicQueueScrollTakesStick(true, 0.8f, false, false, false),
          "hovering queue + stick up scrolls queue when no bumper is held");
    check(musicQueueScrollTakesStick(true, -0.8f, false, false, false),
          "hovering queue + stick down scrolls queue when no bumper is held");
    check(!musicQueueScrollTakesStick(true, 0.3f, false, false, false) &&
              !musicQueueScrollTakesStick(true, -0.29f, false, false, false) &&
              !musicQueueScrollTakesStick(true, 0.0f, false, false, false),
          "queue scroll respects 0.3 stick deadzone");
    check(!musicQueueScrollTakesStick(false, 0.9f, false, false, false),
          "stick does not scroll queue when laser is off the queue panel");
    check(!musicQueueScrollTakesStick(true, 0.8f, true, false, false),
          "previous bumper held lets stick resize instead of scrolling queue");
    check(!musicQueueScrollTakesStick(true, -0.8f, false, true, false),
          "next bumper held lets stick resize instead of scrolling queue");
    check(!musicQueueScrollTakesStick(true, 0.8f, false, false, true),
          "latched bumper shift lets stick resize even after bumper release");
}

static void testButtonLabelsMusic() {
    std::printf("== Floating button labels on music screen\n");
    ButtonLabelState s;
    s.context = ButtonLabelState::Context::Watching;
    s.mediaOpen = true;
    s.music = true;
    s.sphere = false;
    s.web = false;
    s.controlsVisible = true;

    check(buttonLabelText(InputAction::Previous, s) == "Previous Track\nHold: Size",
          "Previous bumper shows Previous Track + Hold: Size");
    check(buttonLabelText(InputAction::Next, s) == "Next Track\nHold: Size",
          "Next bumper shows Next Track + Hold: Size");
    s.nextTap = "Skip Intro";
    check(buttonLabelText(InputAction::Next, s) == "Skip Intro\nHold: Size",
          "Next bumper shows explicit tap override + Hold: Size");
    s.nextTap.clear();

    ButtonLabelState shifted = s;
    shifted.panShift = true;
    check(buttonLabelText(InputAction::Previous, shifted) == "Release: Scrub \xC2\xB7 Distance" &&
              buttonLabelText(InputAction::Next, shifted) == "Release: Scrub \xC2\xB7 Distance",
          "bumper shift changes bumper labels to Release: Scrub · Distance");
    check(buttonLabelText(InputAction::StickLeft, shifted) == "Size" &&
              buttonLabelText(InputAction::StickRight, shifted) == "Size",
          "bumper shift changes stick labels to Size on music screen");

    check(buttonLabelText(InputAction::StickRight, s) == "Scrub \xC2\xB7 Distance",
          "right stick keeps Scrub · Distance on music screen");
    check(buttonLabelText(InputAction::StickLeft, s) == "Skip 30 s \xC2\xB7 Distance",
          "left stick keeps Skip 30 s · Distance on music screen");
    check(buttonLabelText(InputAction::DpadLeft, s) == "\xE2\x80\x93" "10 s" &&
              buttonLabelText(InputAction::DpadRight, s) == "+10 s" &&
              buttonLabelText(InputAction::DpadUp, s) == "Volume +" &&
              buttonLabelText(InputAction::DpadDown, s) == "Volume \xE2\x80\x93",
          "D-pad keeps ±10 s and volume on music screen");
    check(buttonLabelText(InputAction::PlayOk, s) == "Play / Pause",
          "A button shows Play / Pause on music screen");
    check(buttonLabelText(InputAction::Select, s) == "Select",
          "Trigger shows Select (no drag) on music screen");
    check(buttonLabelText(InputAction::Format3d, s).empty() &&
              buttonLabelText(InputAction::AudioTrack, s).empty(),
          "3D Format and Audio Track labels are hidden on music screen");
}

static void testMusicViewLayout() {
    std::printf("== MusicView text scale layout bounds\n");
    const MusicViewLayout compact = computeMusicViewLayout(0.90f);
    const MusicViewLayout def = computeMusicViewLayout(1.20f);
    const MusicViewLayout big = computeMusicViewLayout(1.60f);
    check(compact.infoTitleH < def.infoTitleH && def.infoTitleH < big.infoTitleH,
          "MusicView title scales monotonically with uiTextScale");

    const float coverBottom = music::kCoverCy - music::kCoverHalf;
    const float panelLeft = MusicViewLayout::kPanelCx - MusicViewLayout::kPanelHw;
    bool allFit = true;
    for (float scale : {0.85f, 0.90f, 1.05f, 1.20f, 1.40f, 1.60f, 1.75f}) {
        const MusicViewLayout l = computeMusicViewLayout(scale);
        const float titleTop = l.infoTitleY + 0.5f * l.infoTitleH;
        const float titleBot = l.infoTitleY - 0.5f * l.infoTitleH;
        const float artistTop = l.infoArtistY + 0.5f * l.infoArtistH;
        const float artistBot = l.infoArtistY - 0.5f * l.infoArtistH;
        const float albumTop = l.infoAlbumY + 0.5f * l.infoAlbumH;
        const float albumBot = l.infoAlbumY - 0.5f * l.infoAlbumH;
        const bool leftYOk = l.mode == MusicViewMode::Full && titleTop < coverBottom - 0.01f &&
                             titleBot > artistTop && artistBot > albumTop && albumBot >= -0.85f;
        const bool leftXOk = (l.infoCx - 0.5f * l.infoMaxW) > -1.60f &&
                             (l.infoCx + 0.5f * l.infoMaxW) < panelLeft;
        const bool headerOk = (l.headerY + 0.5f * l.headerTitleH) <= (l.panelCy + l.panelHh) &&
                              (l.headerY - 0.5f * l.headerTitleH) >= l.rowsTop &&
                              (l.headerTitleMaxW + l.headerInfoMaxW) <= (2.0f * l.panelHw - 0.12f);
        const float rowTitleTop = l.rowTitleOffY + 0.5f * l.rowTitleH;
        const float rowTitleBot = l.rowTitleOffY - 0.5f * l.rowTitleH;
        const float rowArtistTop = l.rowArtistOffY + 0.5f * l.rowArtistH;
        const float rowArtistBot = l.rowArtistOffY - 0.5f * l.rowArtistH;
        const bool rowOk = l.visibleRows >= kMusicMinFullRows && rowTitleTop <= l.rowHalfH &&
                           rowArtistBot >= -l.rowHalfH && rowTitleBot > rowArtistTop &&
                           l.rowSingleTitleH <= 2.0f * l.rowHalfH &&
                           l.rowDurH <= 2.0f * l.rowHalfH && l.rowNumH <= 2.0f * l.rowHalfH;
        if (!leftYOk || !leftXOk || !headerOk || !rowOk) allFit = false;
    }
    check(allFit, "MusicView text layout fits within cover column, panel header, and adaptive row bounds at all scales");
}

static bool checkLayoutBounds(const MusicViewLayout& l) {
    const float coverBottom = music::kCoverCy - music::kCoverHalf;
    const float panelLeft = l.panelCx - l.panelHw;
    if (l.mode == MusicViewMode::CoverOnly) {
        if (l.showQueuePanel || l.visibleRows != 0 || l.showAlbum || l.showRowArtist || l.infoCentered) {
            return false;
        }
        const bool xOk = l.infoCx > (music::kCoverCx + music::kCoverHalf) && (l.infoCx + l.infoMaxW) <= 1.55f;
        const float titleTop = l.infoTitleY + 0.5f * l.infoTitleH;
        const float titleBot = l.infoTitleY - 0.5f * l.infoTitleH;
        const float artistTop = l.infoArtistY + 0.5f * l.infoArtistH;
        const float artistBot = l.infoArtistY - 0.5f * l.infoArtistH;
        const bool y1Ok = titleTop <= 0.85f && titleBot > artistTop && artistBot >= -0.85f;
        const float singleTop = l.infoSingleTitleY + 0.5f * l.infoTitleH;
        const float singleBot = l.infoSingleTitleY - 0.5f * l.infoTitleH;
        const bool singleOk = singleTop <= 0.85f && singleBot >= -0.85f;
        bool wrapOk = true;
        if (l.allowTitleWrap) {
            const float l1Top = l.infoTitleLine1Y + 0.5f * l.infoTitleH;
            const float l1Bot = l.infoTitleLine1Y - 0.5f * l.infoTitleH;
            const float l2Top = l.infoTitleLine2Y + 0.5f * l.infoTitleH;
            const float l2Bot = l.infoTitleLine2Y - 0.5f * l.infoTitleH;
            const float wArtTop = l.infoArtistWrapY + 0.5f * l.infoArtistH;
            const float wArtBot = l.infoArtistWrapY - 0.5f * l.infoArtistH;
            const float s1Top = l.infoSingleLine1Y + 0.5f * l.infoTitleH;
            const float s1Bot = l.infoSingleLine1Y - 0.5f * l.infoTitleH;
            const float s2Top = l.infoSingleLine2Y + 0.5f * l.infoTitleH;
            const float s2Bot = l.infoSingleLine2Y - 0.5f * l.infoTitleH;
            wrapOk = l1Top <= 0.85f && l1Bot > l2Top && l2Bot > wArtTop && wArtBot >= -0.85f &&
                     s1Top <= 0.85f && s1Bot > s2Top && s2Bot >= -0.85f;
        }
        return xOk && y1Ok && singleOk && wrapOk;
    }

    if (!l.showQueuePanel || l.visibleRows <= 0 || !l.infoCentered) return false;
    const float titleTop = l.infoTitleY + 0.5f * l.infoTitleH;
    const float titleBot = l.infoTitleY - 0.5f * l.infoTitleH;
    const float artistTop = l.infoArtistY + 0.5f * l.infoArtistH;
    const float artistBot = l.infoArtistY - 0.5f * l.infoArtistH;
    bool leftYOk = titleTop < coverBottom - 0.01f && titleBot > artistTop && artistBot >= -0.85f;
    if (l.showAlbum) {
        const float albumTop = l.infoAlbumY + 0.5f * l.infoAlbumH;
        const float albumBot = l.infoAlbumY - 0.5f * l.infoAlbumH;
        leftYOk = leftYOk && artistBot > albumTop && albumBot >= -0.85f;
    }
    const bool leftXOk = (l.infoCx - 0.5f * l.infoMaxW) > -1.60f &&
                         (l.infoCx + 0.5f * l.infoMaxW) < panelLeft;
    const bool headerOk = (l.headerY + 0.5f * l.headerTitleH) <= (l.panelCy + l.panelHh) &&
                          (l.headerY - 0.5f * l.headerTitleH) >= l.rowsTop &&
                          (l.headerTitleMaxW + l.headerInfoMaxW) <= (2.0f * l.panelHw - 0.12f);
    if (!leftYOk || !leftXOk || !headerOk) return false;

    for (int i = 0; i < l.visibleRows; ++i) {
        float cx = 0.0f, cy = 0.0f, hw = 0.0f, hh = 0.0f;
        if (!l.rowRect(i, cx, cy, hw, hh)) return false;
        if (cy + hh > l.rowsTop + 1e-4f || cy - hh < l.panelCy - l.panelHh - 1e-4f) return false;
        if (l.rowTextLeftOff + 0.20f + (l.showRowDuration ? l.rowMaxDurW : 0.0f) > 2.0f * hw) return false;
        if (l.showRowArtist) {
            const float rTitleTop = l.rowTitleOffY + 0.5f * l.rowTitleH;
            const float rTitleBot = l.rowTitleOffY - 0.5f * l.rowTitleH;
            const float rArtTop = l.rowArtistOffY + 0.5f * l.rowArtistH;
            const float rArtBot = l.rowArtistOffY - 0.5f * l.rowArtistH;
            if (rTitleTop > hh || rArtBot < -hh || rTitleBot <= rArtTop) return false;
        }
        if (l.rowSingleTitleH > 2.0f * hh || l.rowDurH > 2.0f * hh || l.rowNumH > 2.0f * hh) return false;
    }
    return true;
}

static void testMusicViewAdaptive() {
    std::printf("== Adaptive readable MusicView layout (angle, simplification, hysteresis, hit-test)\n");

    // 1. Visual-angle round trip and curved-screen effective distance.
    for (float h : {0.63f, 1.0f, 1.8f, 3.0f}) {
        for (float d : {1.5f, 3.0f, 6.0f}) {
            const float mh = musicAngleDegToModelHeight(1.25f, h, d);
            const float deg = musicModelHeightToAngleDeg(mh, h, d);
            if (std::fabs(deg - 1.25f) > 1e-3f) {
                check(false, "musicModelHeightToAngleDeg <-> musicAngleDegToModelHeight round-trip");
                return;
            }
        }
    }
    check(true, "musicModelHeightToAngleDeg <-> musicAngleDegToModelHeight round-trip");

    const float head[3] = {0.0f, 0.0f, 0.0f};
    const float center[3] = {0.0f, 0.0f, -3.0f};
    const float xAxis[3] = {1.0f, 0.0f, 0.0f};
    const float nAxis[3] = {0.0f, 0.0f, 1.0f};
    const float flatDist = musicScreenEffectiveDistance(head, center, xAxis, nAxis, 1.6f, 0.0f);
    const float curvedDist = musicScreenEffectiveDistance(head, center, xAxis, nAxis, 1.6f, 2.5f);
    check(std::fabs(flatDist - 3.0f) < 1e-4f && curvedDist < flatDist && curvedDist > 2.4f,
          "musicScreenEffectiveDistance accounts for screen curvature toward viewer");

    // 2. Shrinking height progression: Full (9..5 rows) -> CompactQueue (5..4 rows) -> CoverOnly (0 rows).
    bool sawFull9 = false, sawReducedFull = false, sawCompact = false, sawCoverOnly = false;
    bool monotonicRows = true;
    int prevRows = 99;
    MusicViewAdaptiveState st;
    for (int step = 0; step <= 50; ++step) {
        const float hM = 1.80f - (1.80f - 0.55f) * (static_cast<float>(step) / 50.0f);
        const MusicViewLayout l = computeMusicViewLayout(hM, 3.0f, 1.20f, &st);
        st = l.adaptiveState();
        if (l.visibleRows > prevRows) monotonicRows = false;
        prevRows = l.visibleRows;
        if (l.mode == MusicViewMode::Full && l.visibleRows == 9) sawFull9 = true;
        if (l.mode == MusicViewMode::Full && l.visibleRows < 9 && l.visibleRows >= kMusicMinFullRows) {
            sawReducedFull = true;
        }
        if (l.mode == MusicViewMode::CompactQueue) {
            sawCompact = true;
        }
        if (l.mode == MusicViewMode::CoverOnly) sawCoverOnly = true;
    }
    check(sawFull9 && sawReducedFull && sawCompact && sawCoverOnly && monotonicRows,
          "shrinking height steps Full(9) -> fewer rows -> CompactQueue -> CoverOnly monotonically");

    // 3. Distance increase progression: moving far away simplifies identically.
    bool farFull = false, farCompact = false, farCover = false;
    MusicViewAdaptiveState stFar;
    for (int step = 0; step <= 60; ++step) {
        const float dM = 2.5f + (10.0f - 2.5f) * (static_cast<float>(step) / 60.0f);
        const MusicViewLayout l = computeMusicViewLayout(1.80f, dM, 1.20f, &stFar);
        stFar = l.adaptiveState();
        if (l.mode == MusicViewMode::Full && l.visibleRows == 9) farFull = true;
        if (l.mode == MusicViewMode::CompactQueue) farCompact = true;
        if (l.mode == MusicViewMode::CoverOnly) farCover = true;
    }
    check(farFull && farCompact && farCover,
          "increasing distance steps Full(9) -> CompactQueue -> CoverOnly");

    // 4. Minimum visual angle guarantee & layout bounds across Text Size, screen heights, distances.
    bool angleOk = true;
    bool boundsOk = true;
    for (float scale : {0.90f, 1.05f, 1.20f, 1.40f, 1.60f}) {
        for (float hM : {0.63f, 0.80f, 0.95f, 1.20f, 1.80f, 2.70f, 3.60f}) {
            for (float dM : {1.5f, 2.5f, 3.0f, 4.0f, 6.0f, 8.0f}) {
                const MusicViewLayout l = computeMusicViewLayout(hM, dM, scale, nullptr);
                if (!checkLayoutBounds(l)) boundsOk = false;
                const float minBodyModel =
                    l.showQueuePanel ? (l.showRowArtist ? l.rowTitleH : l.rowSingleTitleH)
                                     : std::min(l.infoTitleH, l.infoArtistH);
                const float deg = musicModelHeightToAngleDeg(minBodyModel, hM, dM);
                if (deg + 0.01f < kMusicMinBodyAngleDeg * scale) angleOk = false;
            }
        }
    }
    check(angleOk, "smallest body text stays >= kMusicMinBodyAngleDeg * uiTextScale across sizes and distances");
    check(boundsOk, "adaptive layout stays strictly inside cover/panel bounds across all modes and scales");

    // 5. Hysteresis: jittering +-3% around every transition boundary never flips mode or row count.
    auto findBoundaryHeight = [](MusicViewMode targetMode, int targetMaxRows) {
        MusicViewAdaptiveState s;
        for (int i = 0; i <= 250; ++i) {
            const float h = 1.80f - (1.80f - 0.50f) * (static_cast<float>(i) / 250.0f);
            const MusicViewLayout l = computeMusicViewLayout(h, 3.0f, 1.20f, &s);
            s = l.adaptiveState();
            if (l.mode == targetMode && l.visibleRows <= targetMaxRows) return h;
        }
        return -1.0f;
    };
    const float bFull6 = findBoundaryHeight(MusicViewMode::Full, 6);
    const float bCompact = findBoundaryHeight(MusicViewMode::CompactQueue, kMusicMaxCompactRows);
    const float bCover = findBoundaryHeight(MusicViewMode::CoverOnly, 0);
    bool jitterStable = (bFull6 > 0.0f && bCompact > 0.0f && bCover > 0.0f);
    for (float b : {bFull6, bCompact, bCover}) {
        if (b <= 0.0f) continue;
        MusicViewAdaptiveState s;
        const MusicViewLayout initial = computeMusicViewLayout(b, 3.0f, 1.20f, nullptr);
        s = initial.adaptiveState();
        for (float factor : {1.00f, 1.03f, 0.99f, 1.03f, 1.00f, 1.02f, 0.985f, 1.03f}) {
            const MusicViewLayout cur = computeMusicViewLayout(b * factor, 3.0f, 1.20f, &s);
            if (cur.mode != initial.mode || cur.visibleRows != initial.visibleRows) jitterStable = false;
            s = cur.adaptiveState();
        }
    }
    check(jitterStable, "8% hysteresis prevents oscillation during +-3% height jitter at mode/row boundaries");

    // Restoring past the hysteresis margin recovers CompactQueue -> Full(9), and large jump restores directly.
    MusicViewAdaptiveState sRestore;
    sRestore = computeMusicViewLayout(0.55f, 3.0f, 1.20f, nullptr).adaptiveState();
    check(sRestore.mode == MusicViewMode::CoverOnly, "starts CoverOnly at tiny 0.55 m height");
    MusicViewLayout steppedUp;
    for (int i = 0; i <= 50; ++i) {
        const float h = 0.55f + (1.80f - 0.55f) * (static_cast<float>(i) / 50.0f);
        steppedUp = computeMusicViewLayout(h, 3.0f, 1.20f, &sRestore);
        sRestore = steppedUp.adaptiveState();
    }
    check(steppedUp.mode == MusicViewMode::Full && steppedUp.visibleRows == 9,
          "growing back to 1.80 m restores Full mode with 9 rows");
    const MusicViewAdaptiveState coverState = {MusicViewMode::CoverOnly, 0, true};
    const MusicViewLayout jumpUp = computeMusicViewLayout(1.80f, 3.0f, 1.20f, &coverState);
    check(jumpUp.mode == MusicViewMode::Full && jumpUp.visibleRows == 9,
          "jumping directly from CoverOnly to full size restores Full(9)");

    // 6. Hit tests follow drawn layout and never match hidden or empty rows.
    const MusicViewLayout lFull6 = computeMusicViewLayout(1.10f, 3.0f, 1.20f, nullptr);
    float r0x = 0.0f, r0y = 0.0f, r0w = 0.0f, r0h = 0.0f;
    const bool gotR0 = lFull6.rowRect(0, r0x, r0y, r0w, r0h);
    float rLastVisX = 0.0f, rLastVisY = 0.0f, rLastVisW = 0.0f, rLastVisH = 0.0f;
    const bool gotLastVis = lFull6.rowRect(lFull6.visibleRows - 1, rLastVisX, rLastVisY, rLastVisW, rLastVisH);
    const float panelBottomPadY = lFull6.panelCy - lFull6.panelHh + 0.02f;
    const float belowPanelY = lFull6.rowsTop - lFull6.rowH * (static_cast<float>(lFull6.visibleRows) + 0.5f);
    check(gotR0 && gotLastVis && lFull6.visibleRows < 9 &&
              hitTestMusicView(lFull6, r0x, r0y, 3, 9) == 3 &&
              hitTestMusicView(lFull6, rLastVisX, rLastVisY, 3, 9) == 3 + lFull6.visibleRows - 1 &&
              hitTestMusicView(lFull6, rLastVisX, rLastVisY, 3, lFull6.visibleRows - 1) == kMusicHitList &&
              hitTestMusicView(lFull6, r0x, panelBottomPadY, 3, 9) == kMusicHitList &&
              hitTestMusicView(lFull6, r0x, belowPanelY, 3, 9) == kMusicHitNone &&
              hitTestMusicView(lFull6, -0.8f, 0.0f, 3, 9) == kMusicHitNone,
          "Full reduced-row hit test hits visible rows and ignores empty/hidden rows");

    const MusicViewLayout lCompact = computeMusicViewLayout(bCompact, 3.0f, 1.20f, nullptr);
    float rLastX = 0.0f, rLastY = 0.0f, rLastW = 0.0f, rLastH = 0.0f;
    const bool gotLast = lCompact.rowRect(lCompact.visibleRows - 1, rLastX, rLastY, rLastW, rLastH);
    check(gotLast && lCompact.mode == MusicViewMode::CompactQueue &&
              hitTestMusicView(lCompact, rLastX, rLastY, 2, 9) == 2 + lCompact.visibleRows - 1 &&
              hitTestMusicView(lCompact, lCompact.panelCx, lCompact.panelCy - lCompact.panelHh + 0.01f, 2, 9) ==
                  kMusicHitList,
          "CompactQueue hit test hits visible single-line rows only");
    check(hitTestMusicView(lCompact, lCompact.saveLeft() + lCompact.saveWidth() * 0.5f,
                           lCompact.headerY, 2, 9, true) == kMusicHitSavePlaylist &&
              hitTestMusicView(lCompact, lCompact.saveRight() - 0.025f,
                               lCompact.headerY, 2, 9, true) == kMusicHitSaveNewPlaylist,
          "Compact Queue keeps both linked playlist save targets");

    const MusicViewLayout lCover = computeMusicViewLayout(0.55f, 3.0f, 1.20f, nullptr);
    check(lCover.mode == MusicViewMode::CoverOnly &&
              hitTestMusicView(lCover, 0.73f, 0.0f, 0, 9) == kMusicHitNone &&
              hitTestMusicView(lCover, r0x, r0y, 0, 9) == kMusicHitNone &&
              hitTestMusicView(lCover, -0.8f, 0.25f, 0, 9) == kMusicHitNone,
          "CoverOnly hit test returns kMusicHitNone across the entire screen");

    // 7. Queue scroll clamping & active-track reveal with adaptive visibleRows.
    check(clampMusicQueueScroll(8, 12, 5) == 7 && clampMusicQueueScroll(8, 12, 0) == 8 &&
              clampMusicQueueScroll(2, 3, 5) == 0 && clampMusicQueueScroll(5, 0, 4) == 0,
          "clampMusicQueueScroll respects adaptive visibleRows and preserves position in CoverOnly");
    check(followMusicQueueTrack(0, 5, 12, 5) == 3 && followMusicQueueTrack(2, 4, 12, 5) == 2 &&
              followMusicQueueTrack(4, 9, 12, 0) == 4,
          "followMusicQueueTrack reveals active track inside adaptive visibleRows");

    // Deferred initial layout -> reduced rows refines scroll once valid visibleRows arrives.
    MusicQueueScrollState deferred;
    deferred.revealPending = true;
    const int d0 = syncMusicQueueScroll(deferred, 7, 12, 9, false);
    check(d0 == 0 && deferred.revealPending && deferred.lastVisibleRows == -1,
          "syncMusicQueueScroll keeps revealPending until layoutValid is true");
    const int d1 = syncMusicQueueScroll(deferred, 7, 12, 5, true);
    check(d1 == 5 && !deferred.revealPending && deferred.lastVisibleRows == 5,
          "syncMusicQueueScroll refines scroll once valid reduced visibleRows arrives");

    // Track change while in CoverOnly reveals the active track on leaving CoverOnly.
    MusicQueueScrollState coverChange{0, 0, true};
    const int c0 = syncMusicQueueScroll(coverChange, 10, 12, 0, true);
    check(c0 == 0 && coverChange.revealPending,
          "CoverOnly keeps revealPending armed across track change while hidden");
    const int c1 = syncMusicQueueScroll(coverChange, 10, 12, 4, true);
    check(c1 == 8 && !coverChange.revealPending,
          "leaving CoverOnly after track change reveals active track in [first, first+4)");

    // Shrinking visibleRows during resize keeps a previously visible active track in view.
    MusicQueueScrollState shrink{0, -1, false};
    syncMusicQueueScroll(shrink, 7, 12, 9, true);
    const int s1 = syncMusicQueueScroll(shrink, 7, 12, 6, true);
    check(s1 == 5 && !shrink.revealPending,
          "shrinking visibleRows from 9 to 6 keeps visible track 7 inside [5, 11)");

    // Direct jump Full(9) -> CoverOnly(0) -> CompactQueue(5) keeps active track visible.
    MusicQueueScrollState jump{0, -1, false};
    syncMusicQueueScroll(jump, 7, 12, 9, true);
    syncMusicQueueScroll(jump, 7, 12, 0, true);
    check(jump.revealPending, "entering CoverOnly with track visible arms revealPending");
    const int j1 = syncMusicQueueScroll(jump, 7, 12, 5, true);
    check(j1 == 5 && !jump.revealPending,
          "restoring from CoverOnly to CompactQueue(5) keeps track 7 in [5, 10)");

    // Manual scroll away from active track is preserved across shrink and brief CoverOnly.
    MusicQueueScrollState manual{0, -1, false};
    syncMusicQueueScroll(manual, 0, 20, 9, true);
    manual.first = 10;
    manual.revealPending = false;
    check(syncMusicQueueScroll(manual, 0, 20, 7, true) == 10,
          "manual scroll away from active track is preserved when rows shrink 9 -> 7");
    syncMusicQueueScroll(manual, 0, 20, 0, true);
    check(!manual.revealPending && manual.first == 10,
          "manual scroll away does not arm revealPending when entering CoverOnly");
    check(syncMusicQueueScroll(manual, 0, 20, 7, true) == 10,
          "manual scroll away is preserved across brief CoverOnly without track change");
    manual.first = 15;
    check(syncMusicQueueScroll(manual, 0, 20, 5, true) == 15 &&
              syncMusicQueueScroll(manual, 0, 20, 9, true) == 11,
          "growing from bottom clamps cleanly from 15 (5 rows) to 11 (9 rows)");
}

static void testSettingsRoundTrip(const std::string& home) {
    std::printf("== Music Shuffle / Repeat settings persistence\n");
    const std::string conf = home + "/.config/pixelvr/settings.conf";
    std::error_code ec;
    fs::remove(conf, ec);

    {
        SettingsMenu s;
        check(!s.musicShuffle() && s.musicRepeat() == 0,
              "default music settings are shuffle=false, repeat=0 (Off)");
        s.setMusicShuffle(true);
        s.setMusicRepeat(2);
    }
    {
        std::ifstream f(conf);
        std::string contents((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        check(contents.find("music_shuffle=1") != std::string::npos &&
                  contents.find("music_repeat=2") != std::string::npos,
              "settings.conf writes music_shuffle=1 and music_repeat=2");
    }
    {
        SettingsMenu s;
        check(s.musicShuffle() && s.musicRepeat() == 2,
              "reloading SettingsMenu restores shuffle=true and repeat=2 (One)");
        s.setMusicShuffle(false);
        s.setMusicRepeat(1);
    }
    {
        SettingsMenu s;
        check(!s.musicShuffle() && s.musicRepeat() == 1,
              "reloading SettingsMenu restores shuffle=false and repeat=1 (All)");
    }
    {
        std::ofstream f(conf);
        f << "music_shuffle=true\nmusic_repeat=99\n";
    }
    {
        SettingsMenu s;
        check(s.musicShuffle() && s.musicRepeat() == 2,
              "out-of-range music_repeat clamps cleanly on load");
    }
    {
        std::ofstream f(conf);
        f << "music_shuffle=0\nmusic_repeat=not_a_number\n";
    }
    {
        SettingsMenu s;
        check(!s.musicShuffle() && s.musicRepeat() == 0,
              "malformed music_repeat is ignored safely");
    }

    // The music side panel's tab and pin (stage S3).
    {
        SettingsMenu s;
        check(s.musicPanelTab() == 0 && !s.musicPanelPin(), "the side panel defaults to Now Playing, not pinned");
        s.setMusicPanelTab(2);
        s.setMusicPanelPin(true);
    }
    {
        std::ifstream f(conf);
        std::string contents((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        check(contents.find("music_panel_tab=lyrics") != std::string::npos &&
                  contents.find("music_panel_pin=1") != std::string::npos,
              "settings.conf writes music_panel_tab=lyrics and music_panel_pin=1");
    }
    {
        SettingsMenu s;
        check(s.musicPanelTab() == 2 && s.musicPanelPin(), "reloading restores the panel's Lyrics tab and pin");
        s.setMusicPanelTab(1);
        s.setMusicPanelPin(false);
    }
    {
        SettingsMenu s;
        check(s.musicPanelTab() == 1 && !s.musicPanelPin(), "reloading restores the Queue tab, unpinned");
    }
    {
        std::ofstream f(conf);
        f << "music_panel_tab=whatever\nmusic_panel_pin=true\n";
    }
    {
        SettingsMenu s;
        check(s.musicPanelTab() == 0 && s.musicPanelPin(), "an unknown music_panel_tab falls back to Now Playing");
        s.setMusicPanelTab(0);
        s.setMusicPanelPin(false);
    }

    MusicQueue q;
    q.setRepeat(musicRepeatFromInt(1));
    check(q.repeat() == MusicQueue::Repeat::All, "musicRepeatFromInt(1) + setRepeat sets Repeat::All");
    q.setRepeat(musicRepeatFromInt(2));
    check(q.repeat() == MusicQueue::Repeat::One, "musicRepeatFromInt(2) + setRepeat sets Repeat::One");
    q.setRepeat(musicRepeatFromInt(0));
    check(q.repeat() == MusicQueue::Repeat::Off, "musicRepeatFromInt(0) + setRepeat sets Repeat::Off");
}

static void testPlaylistStage3(const std::string& home) {
    std::printf("== Playlist parsing, storage, and queue edits\n");
    check(isPlaylistFile("mix.m3u") && isPlaylistFile("mix.m3u8") && isPlaylistFile("mix.pls") &&
              isPlayableFile("mix.m3u") && isVideoFile("hls.m3u8"),
          "M3U and PLS are browser-playable playlists while M3U8 remains video-capable for HLS");
    const auto m3u = parsePlaylist("#EXTM3U\r\n#EXTINF:42,Artist – Tïtle\r\n01.mp3\r\nhttps://host/share/a.flac\r\n", "/music/album");
    check(m3u.ok && m3u.entries.size() == 2 &&
              m3u.entries[0] == PlaylistEntry{"/music/album/01.mp3", "Artist – Tïtle", "42"} &&
              m3u.entries[1].path == "https://host/share/a.flac",
          "M3U parses EXTINF titles and lengths along with CRLF, UTF-8, and relative paths");
    const std::string bom="\xef\xbb\xbf#EXTM3U\nsub/song.mp3\n";
    check(parsePlaylist(bom,"smb://nas/share/list/").entries[0].path=="smb://nas/share/list/sub/song.mp3", "BOM and share-relative M3U entries resolve against playlist directory URI");
    check(parsePlaylist("../song.mp3\n", "smb://nas/share/album").entries[0].path=="smb://nas/share/song.mp3" &&
              parsePlaylist("song.mp3\n", "sftp://nas/share/album/").entries[0].path=="sftp://nas/share/album/song.mp3" &&
              parsePlaylist("/music/song.mp3\n", "dav://nas/share/album/").entries[0].path=="dav://nas/music/song.mp3",
          "directory URI bases resolve SMB, SFTP, and WebDAV references with parent segments normalized");
    check(parsePlaylist("#EXTM3U\n#EXT-X-TARGETDURATION:10\n", "/tmp").hls, "HLS EXT-X manifest detected");
    const auto pls = parsePlaylist(
        "[playlist]\r\nFile2=two.mp3\r\nTitle2=Second\r\nLength2=18\r\nFile1=one.mp3\r\n", "/music");
    check(pls.ok && pls.entries == std::vector<PlaylistEntry>{
              {"/music/one.mp3", {}, {}}, {"/music/two.mp3", "Second", "18"}},
          "PLS resolves paths and attaches titles and lengths by numeric entry index");
    const auto mixedPls = parsePlaylist(
        "\xef\xbb\xbf[Playlist]\r\nfile10 = Ten.MP3\r\ntItLe10=Über den Wolken\r\n"
        "FILE2=Two.mp3\r\nfile2extra=ignored.mp3\r\nfile3=  \r\n[Other]\r\nFile1=ignored.mp3\r\n",
        "/music");
    check(mixedPls.ok && mixedPls.entries.size() == 2 && mixedPls.entries[0].path == "/music/Two.mp3" &&
              mixedPls.entries[1].path == "/music/Ten.MP3" && mixedPls.entries[1].title == "Über den Wolken",
          "mixed-case PLS section and keys are recognized without changing paths or titles");
    const auto emptyPls = parsePlaylist("[PLAYLIST]\nNumberOfEntries=0\n", "/music");
    check(emptyPls.ok && emptyPls.entries.empty(), "empty uppercase PLS does not become an M3U path list");
    check(safePlaylistName("../Jazz / Live.m3u8")=="Jazz  Live" && safePlaylistName("..").empty(), "playlist names cannot escape the store directory");
    check(playlistContainsVaultPath({"/private/.pvrv/abc"}), "vault paths rejected from public playlists");
    check(playlistContainsVaultPath({"smb://user:secret@nas/share/song.mp3"}) &&
              playlistContainsVaultPath({"https://nas/song.mp3?access_token=secret"}),
          "credential-bearing playlist URIs are rejected");
    const std::string vault = home + "/.pixelvr_vault";
    fs::create_directories(vault + "/nested");
    check(playlistContainsVaultPath({vault + "/nested/../song.mp3"}), "normalized vault paths are rejected");
    std::error_code symlinkEc;
    fs::create_directory_symlink(vault, home + "/vault-link", symlinkEc);
    if (!symlinkEc) check(playlistContainsVaultPath({home + "/vault-link/song.mp3"}), "symlink paths into vault are rejected");
    PlaylistStore store(home+"/.config/pixelvr/playlists");
    using SaveResult = PlaylistStore::SaveResult;
    const std::vector<std::string> duplicateTracks = {"/music/a.mp3", "smb://nas/share/b.flac", "/music/a.mp3"};
    check(store.save("Test Mix", duplicateTracks) == SaveResult::Saved, "playlist writer saves UTF-8 M3U8");
    const auto round=store.load("Test Mix");
    const auto paths = [](const ParsedPlaylist& parsed) {
        std::vector<std::string> out;
        for (const auto& entry : parsed.entries) out.push_back(entry.path);
        return out;
    };
    check(round.ok && paths(round) == duplicateTracks, "saving a new playlist preserves repeated rows in order");
    const std::string newTrack = "/music/c.mp3";
    check(store.save("Test Mix", {duplicateTracks[0], newTrack, newTrack}, true) == SaveResult::Appended &&
              paths(store.load("Test Mix")) ==
                  std::vector<std::string>{duplicateTracks[0], duplicateTracks[1], duplicateTracks[2], newTrack},
          "appending keeps existing duplicates and adds each new path once");
    check(store.save("Test Mix", {"/other.mp3"}) == SaveResult::AlreadyExists &&
              store.load("Test Mix").entries.size() == 4,
          "saving under an existing name leaves that playlist intact");
    check(store.save("Test Mix", {"smb://user:secret@nas/share/song.mp3"}, true) == SaveResult::InvalidTracks &&
              store.load("Test Mix").entries.size() == 4,
          "an invalid append leaves the old playlist readable");
    check(store.save("Vault", {"/private/.pvrv/abc"}) == SaveResult::InvalidTracks, "vault path save refused");
    check(store.save("Existing", {"/music/existing.mp3"}) == SaveResult::Saved &&
              !store.rename("Test Mix", "Existing") && store.load("Test Mix").ok,
          "playlist rename refuses to replace an existing playlist");
    check(store.rename("Test Mix","Renamed") && store.names().size()==2 && store.remove("Renamed"), "playlist rename, list, delete");
    const std::string exactStem = "Existing.m3u8";
    const std::string exactPath = store.root() + "/" + exactStem + ".m3u8";
    {
        std::ofstream out(exactPath);
        out << "#EXTM3U\n#EXTINF:42,Original title\n/music/a.mp3\n";
    }
    const auto privateMode = fs::perms::owner_read | fs::perms::owner_write;
    fs::permissions(exactPath, privateMode);
    check(store.save(exactStem, {"relative.mp3"}, true) == SaveResult::Appended,
          "append uses the exact picker stem even when it ends in a playlist extension");
    const auto appended = readPlaylistFile(exactPath);
    check(appended.entries.size() == 2 &&
              appended.entries[0] == PlaylistEntry{"/music/a.mp3", "Original title", "42"} &&
              appended.entries[1].path == fs::absolute("relative.mp3").string() &&
              fs::status(exactPath).permissions() == privateMode && store.load("Existing").entries.size() == 1,
          "append preserves titles and permissions and resolves incoming relative playback paths");
    const std::string inputPlaylist = home + "/remote-like.m3u";
    { std::ofstream out(inputPlaylist); out << "#EXTM3U\n01.mp3\n02.flac\n"; }
    const ParsedPlaylist readBack = readPlaylistFile(inputPlaylist);
    check(readBack.ok && readBack.entries.size() == 2, "playlist file reader parses local playlist contents");
    for (const std::string ext : {"m3u", "m3u8", "pls"}) {
        const std::string file = home + "/writeback." + ext;
        const bool isPls = ext == "pls";
        const std::string header = isPls ? "[playlist]" : "#EXTM3U name=\"Mix\"";
        std::ofstream(file) << header << (isPls
            ? "\r\nX-Playlist=Mix\r\nx-Tag2Mode8= extra=value \r\nEmpty8=\r\n"
              "File3=a.mp3\r\nTitle3=Same\r\nLength3=41\r\nx-Tag2Mode3=First\r\n"
              "File8=a.mp3\r\nTitle8=Same\r\nLength8=41\r\nFile11=drop.mp3\r\nTag11=Removed\r\n"
            : "\r\n#EXTENC:UTF-8\r\n#EXTGRP:First\r\n#EXTINF:41,Same\r\na.mp3\r\n"
              "#EXTINF:41,Same\r\n#EXTVLCOPT:http-user-agent=Second Agent \r\n#EXTVLCOPT:network-caching=500\r\na.mp3\r\n"
              "#EXTGRP:Removed\r\ndrop.mp3\r\n#End of Mix\r\n");
        const auto initial = readPlaylistFile(file);
        if (initial.entries.size() != 3) {
            check(false, ext + " reads all three rows with their extra fields");
            continue;
        }
        MusicQueue linked;
        linked.setPlaylist(initial.entries);
        linked.setShuffle(true);
        AudioTags tags;
        tags.title = "Tag title";
        tags.duration = 100.0;
        linked.updateTrackTags(0, home + "/a.mp3", tags);
        check(linked.matchesPlaylist(initial.entries) && linked.moveTrack(0, 1) &&
                  !linked.matchesPlaylist(initial.entries) && linked.current() == 1 && linked.removeTrack(2),
              ext + " queue detects reordering duplicates whose only difference is their extra fields");
        std::vector<PlaylistEntry> expected = {initial.entries[1], initial.entries[0]};
        const auto saved = store.saveFile(file, linked.playlistEntries(), initial.metadata);
        const auto readText = [&file] {
            std::ifstream in(file, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        };
        const std::string a = home + "/a.mp3";
        const std::string firstTwoRows = isPls
            ? "File1=" + a + "\nTitle1=Same\nLength1=41\nx-Tag2Mode1= extra=value \nEmpty1=\n"
              "File2=" + a + "\nTitle2=Same\nLength2=41\nx-Tag2Mode2=First\n"
            : "#EXTINF:41,Same\n#EXTVLCOPT:http-user-agent=Second Agent \n#EXTVLCOPT:network-caching=500\n" + a + "\n"
              "#EXTGRP:First\n#EXTINF:41,Same\n" + a + "\n";
        const std::string preamble = header + (isPls ? "\n" : "\n#EXTENC:UTF-8\n");
        const std::string trailer = isPls ? "X-Playlist=Mix\nNumberOfEntries=2\nVersion=2\n" : "#End of Mix\n";
        check(saved == SaveResult::Saved && readPlaylistFile(file).entries == expected &&
                  readText() == preamble + firstTwoRows + trailer,
              ext + " write-back moves opaque metadata with rows and preserves the native format");

        const std::string added = home + "/add.mp3";
        const auto didAppend = store.appendFile(file, {a, added, added});
        expected.push_back({added, {}});
        const std::string appendedRow = isPls ? "File3=" + added + "\n" : added + "\n";
        const std::string appendedTrailer = isPls ? "X-Playlist=Mix\nNumberOfEntries=3\nVersion=2\n" : trailer;
        check(didAppend == SaveResult::Appended && readPlaylistFile(file).entries == expected &&
                  readText() == preamble + firstTwoRows + appendedRow + appendedTrailer,
              ext + " library append preserves extra fields on the original rows");
        fs::permissions(file, fs::perms::owner_read);
        check(store.saveFile(file, initial.entries) == SaveResult::ReadOnly &&
                  readPlaylistFile(file).entries == expected,
              ext + " linked save leaves a read-only file intact");
    }
    const std::string defaultRoot = home + "/Music/Playlists";
    const std::string legacyRoot = home + "/.config/pixelvr/playlists";
    fs::create_directories(legacyRoot);
    const std::string legacyFile = legacyRoot + "/legacy.m3u8";
    const std::string existingFile = defaultRoot + "/legacy.m3u8";
    const std::string importedFile = defaultRoot + "/legacy (imported 1).m3u8";
    std::ofstream(legacyFile) << "#EXTM3U\n#EXTINF:42,Legacy title\n../album/song.mp3\n../../../Music/sub/song.mp3\n";
    std::ofstream(existingFile) << "#EXTM3U\n/new/song.mp3\n";
    const auto legacyEntries = readPlaylistFile(legacyFile).entries;
    PlaylistStore defaultStore;
    const auto migratedNames = defaultStore.names();
    check(paths(readPlaylistFile(existingFile)) == std::vector<std::string>{"/new/song.mp3"} &&
              readPlaylistFile(importedFile).entries == legacyEntries && !fs::exists(legacyFile) &&
              std::find(migratedNames.begin(), migratedNames.end(), "legacy (imported 1)") != migratedNames.end(),
          "playlist migration keeps the existing file and resolves imported relative entries against the old directory");
    check(defaultStore.names() == migratedNames, "repeated scans do not import the moved playlist again");

    MusicQueue q; q.set({"a.mp3","b.mp3","c.mp3","d.mp3"},1); q.setShuffle(false);
    check(q.moveTrack(2,-1) && q.track(1).path=="c.mp3" && q.current()==2, "move up preserves current track identity with shuffle off");
    check(q.removeTrack(0) && q.track(q.current()).path=="b.mp3", "remove adjusts current index");
    q.setShuffle(true); const int cur=q.current(); const int next=q.next(false);
    q.addTracks({"next.mp3"},true);
    check(q.track(q.next(false)).path=="next.mp3" && q.track(q.current()).path=="b.mp3" && q.size()==4,
          "Play Next inserts after current in shuffled order");
    q.addTracks({"queued.mp3"},false);
    check(q.size()==5 && q.track(cur).path=="b.mp3", "Add to Queue appends without changing current track");
    q.setShuffle(false);
    check(q.paths()[2] == "next.mp3" && q.track(q.next(false)).path == "next.mp3",
          "Play Next remains next after shuffle is disabled and is present in saved queue order");
    MusicQueue moved; moved.set({"a", "b", "c"}, 0); moved.setShuffle(false);
    check(moved.moveTrack(2, -1) && moved.track(moved.next(false)).path == "c",
          "moving a row changes unshuffled next-track order");
    MusicQueue duplicates; duplicates.set({"same.mp3", "same.mp3", "other.mp3"}, 0);
    AudioTags dupTags; dupTags.title = "Shared tag"; dupTags.artist = "Artist"; dupTags.duration = 17.0;
    duplicates.updateTrackTags(0, "same.mp3", dupTags);
    check(duplicates.track(0).probed && duplicates.track(1).probed && duplicates.track(1).title == "Shared tag",
          "tag updates reach every matching duplicate queue row");
    MusicQueue removePlaying; removePlaying.set({"a", "b", "c"}, 1); removePlaying.setShuffle(false);
    check(removePlaying.removeTrack(1) && removePlaying.track(removePlaying.current()).path == "c",
          "removing the current queue row selects the next row");
    const MusicViewLayout editLayout = computeMusicViewLayout(1.0f);
    float rowCx = 0.0f, rowCy = 0.0f, rowHw = 0.0f, rowHh = 0.0f;
    editLayout.rowRect(0, rowCx, rowCy, rowHw, rowHh);
    int decodedRow = -1, decodedAction = -1;
    check(hitTestMusicView(editLayout, musicRowEditButtonX(rowCx, rowHw, 0), rowCy, 0, 3) == musicQueueEditHit(0, 0) &&
              decodeMusicQueueEditHit(musicQueueEditHit(4, 2), decodedRow, decodedAction) && decodedRow == 4 && decodedAction == 2,
          "music queue row edit controls hit-test and decode to stable row/action ids");
    const float saveX = editLayout.saveLeft() + 0.5f * editLayout.saveWidth();
    const float newX = editLayout.saveNewLeft() + 0.5f * editLayout.saveNewWidth();
    check(hitTestMusicView(editLayout, saveX, editLayout.headerY, 0, 3, true) == kMusicHitSavePlaylist &&
              hitTestMusicView(editLayout, newX, editLayout.headerY, 0, 3, true) == kMusicHitSaveNewPlaylist,
          "linked queues show separate Save and Save as new targets");
    check(hitTestMusicView(editLayout, saveX, editLayout.headerY, 0, 3) == kMusicHitList &&
              hitTestMusicView(editLayout, newX, editLayout.headerY, 0, 3) == kMusicHitSaveNewPlaylist,
          "unlinked queues show only the Save as new target");
    MusicViewAdaptiveState compactPrev; compactPrev.valid = true; compactPrev.mode = MusicViewMode::CoverOnly;
    const MusicViewLayout coverOnly = computeMusicViewLayout(0.55f, 4.0f, 1.0f, &compactPrev);
    check(hitTestMusicView(coverOnly, musicRowEditButtonX(rowCx, rowHw, 0), rowCy, 0, 3) == kMusicHitNone,
          "music row controls stay hidden when the adaptive layout hides the queue");
    (void)next;
}

static void testPlaylistLinks(const std::string& home) {
    std::printf("== Persistent playlist library links\n");
    using LinkResult = PlaylistStore::LinkResult;
    const std::string original = home + "/External Mix.pls";
    const std::string missing = home + "/Offline Mix.m3u8";
    std::ofstream(original) << "[playlist]\nFile1=track.mp3\nTitle1=Keep this title\nLength1=22\n";
    const auto source = readPlaylistFile(original).entries;
    PlaylistStore store;
    check(store.editLink(original, false) == LinkResult::Updated &&
              store.editLink(original, false) == LinkResult::AlreadyAdded &&
              store.editLink(missing, false) == LinkResult::Updated,
          "external links are saved once, including a reference that is temporarily unavailable");
    check(store.editLink("smb://user:password@nas/share/plain.m3u8", false) == LinkResult::InvalidPath &&
              store.editLink("dav://nas/secret.pls?token=hidden.pls", false) == LinkResult::InvalidPath &&
              store.editLink(home + "/.pixelvr_vault/private.m3u8", false) == LinkResult::InvalidPath,
          "playlist link persistence rejects credentials and private paths");
    const std::string remote = "sftp://nas/example/Remote.m3u8";
    const bool remoteAdded = store.editLink(remote, false) == LinkResult::Updated;
    const auto stored = PlaylistStore{}.library(false);
    check(remoteAdded && std::any_of(stored.begin(), stored.end(), [&](const auto& entry) {
        return entry.path == remote && entry.linked;
    }), "a new store sees the persisted share URI");
    check(store.editLink(remote, true) == LinkResult::Updated, "a share link can be removed without connecting");

    Browser browser;
    browser.openPlaylists(store.root());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    std::string play;
    while (browser.scanSerial() == 0 && std::chrono::steady_clock::now() < deadline) {
        browser.poll(play);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto& rows = browser.entries();
    const auto live = std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.path == original; });
    const auto offline = std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.path == missing; });
    check(live != rows.end() && live->playlistLink && live->isVideo && !browser.isFileActionTarget(*live),
          "Playlists lists the playable external reference without file delete or rename actions");
    if (offline != rows.end()) browser.setSelected(static_cast<int>(offline - rows.begin()));
    check(offline != rows.end() && offline->playlistUnavailable &&
              offline->label.find("unavailable") != std::string::npos && browser.activate(play) == Browser::Result::None,
          "an unavailable link is listed and cannot be played");
    check(store.editLink(original, true) == LinkResult::Updated && readPlaylistFile(original).entries == source,
          "removing a playlist link leaves the original file and metadata intact");

    const auto real = home + "/Real.m3u8";
    const auto alias = store.root() + "/Alias.m3u8";
    std::ofstream(real) << "#EXTM3U\nfirst.mp3\n";
    std::error_code symlinkError;
    fs::create_symlink(real, alias, symlinkError);
    if (!symlinkError) {
        const std::vector<PlaylistEntry> mixed = {{home + "/Music/next.mp3", "Next song", "10"}};
        check(store.saveFile(alias, mixed) == PlaylistStore::SaveResult::Saved && fs::is_symlink(alias) &&
                  readPlaylistFile(alias).entries == mixed && readPlaylistFile(real).entries == mixed &&
                  playlistSourceKey(alias) == playlistSourceKey(real),
              "saving via a local alias updates the original and keeps paths usable through both names");
        fs::remove(alias);
    }

    check(store.saveNew("Library file", source) == PlaylistStore::SaveResult::Saved, "create a player playlist for library actions");
    const auto oldName = store.pathFor("Library file");
    const auto newName = store.renamePlayerFile(oldName, "Renamed player list");
    check(!newName.empty() && !fs::exists(oldName) && readPlaylistFile(newName).entries == source &&
              !store.deletePlayerFile(original) && store.deletePlayerFile(newName) && !fs::exists(newName),
          "library rename and delete work only on player-owned files");
    check(store.pruneLinks({missing}) == LinkResult::Updated, "a reference is removed when its source moves to the vault");
}

namespace pixelvr {
struct MusicAppTest {
    static void background(const std::string& home) {
#ifdef PIXELVR_HAVE_PULSE
        std::printf("== Background music dock, headset pause and queue opens in App\n");
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        if (!haveTool("ffmpeg")) {
            skip("ffmpeg unavailable for the background music checks");
            return;
        }
        const std::string first = home + "/background-first.wav";
        const std::string last = home + "/background-last.wav";
        const std::string corrupt = home + "/background-corrupt.mp3";
        const std::string missing = home + "/background-missing.mp3";
        const std::string tone = "ffmpeg -v error -y -f lavfi -i sine=frequency=440:duration=5 ";
        if (!runCmd(tone + "-metadata title='First song' '" + first + "'") ||
            !runCmd(tone + "-metadata title='Last song' '" + last + "'")) {
            check(false, "create tagged WAV fixtures for the background music checks");
            return;
        }
        std::ofstream(corrupt) << "damaged audio";
        App app;
        auto* const music = &app.screens_[0];
        music->engine.setAudioSinkForTest([](const int16_t*, size_t) {});
        app.settings_.setMusicShuffle(false);
        app.settings_.setMusicRepeat(0);
        const auto pump = [](const auto& tick, const auto& done) {
            const auto deadline = Clock::now() + 5s;
            do {
                tick();
                if (done()) return true;
                std::this_thread::sleep_for(5ms);
            } while (Clock::now() < deadline);
            return false;
        };
        const auto update = [&] { app.updateBackgroundMusicPolicy(); };
        app.loadMedia(first, 0);
        if (!pump([&] { app.pollMediaOpens(Clock::now()); }, [&] { return music->open; })) {
            check(false, "open a tagged audio track through App using the capture sink");
            return;
        }
        app.renderer_.setHudLabels("2D Flat", "Audio", "Curved", true, false);
        music->queue.set({first, home + "/private.pvrv"}, 0);
        app.updateMusicDock();
        check(!app.renderer_.audioPillEnabled() && !app.minimizeMusic(), "vault queue hides the Minimize pill");

        music->queue.set({first, missing, corrupt, last}, 0, &music->musicTags);
        app.updateMusicDock();
        check(app.renderer_.musicDock_.middleRightVisible && app.renderer_.audioPillEnabled(),
              "public queue shows and enables Minimize even if video Audio is disabled");
        VideoFrame cover;
        check(music->engine.latestFrame(cover), "the music screen consumes its initial cover frame");
        if (!app.minimizeMusic()) {
            check(false, "activate Minimize through App");
            return;
        }
        check(!app.slotActive(0) && &app.screens_[App::kBackgroundMusicSlot] == music &&
                  app.renderer_.miniPlayer_.title == "First song",
              "Minimize frees the screen and publishes the same session in the mini-player");
        app.updateMusicDock();
        // (Music panel stage S1: with no screen left the whole dock plays the background music, the hub stays
        // closed; stage S2: the side panel pops out.)
        check(app.renderer_.musicDock_.active && app.renderer_.musicDock_.background && app.selectedScreen_ == 0,
              "Minimize with no other screen: the dock plays the background music (music-only dock)");
#ifdef PIXELVR_HAVE_FREETYPE
        check(!app.browser_.isOpen(), "Minimize with no other screen keeps the hub closed");
#endif
        check(app.musicPanelOpen_ && app.renderer_.miniPlayer_.panelOpen,
              "Minimize pops the music side panel out (the strip's chevron follows)");
        app.updateMusicPanel();
        check(app.renderer_.musicPanel_.open && app.renderer_.musicPanel_.tab == 0 &&
                  app.renderer_.musicViews_[VulkanRenderer::kMusicPanelViewSlot].active,
              "the side panel gets the background music's view (Now Playing tab)");
        app.pauseOnRemoval_.store(false);
        app.pauseMediaForAbsence();
        update();
        check(!music->engine.paused() && !music->musicPausedForHeadset,
              "the watchdog leaves background playback running with Pause on Removal off");
        app.pauseOnRemoval_.store(true);
        app.pauseMediaForAbsence();
        update();
        check(music->engine.paused() && music->musicPausedForHeadset,
              "the watchdog pauses background playback with Pause on Removal on");
        check(app.restoreBackgroundMusic() && &app.screens_[0] == music &&
                  music->engine.paused() && music->engine.latestFrame(cover),
              "restore preserves the paused session and republishes its cover");
        std::atomic<bool> stopPausing{false};
        std::thread watchdog([&] {
            while (!stopPausing.load(std::memory_order_relaxed)) {
                app.pauseMediaForAbsence();
                std::this_thread::yield();
            }
        });
        bool moved = true;
        for (int i = 0; i < 32; ++i) {
            if (!app.minimizeMusic() || !app.restoreBackgroundMusic()) {
                moved = false;
                break;
            }
        }
        stopPausing.store(true, std::memory_order_relaxed);
        watchdog.join();
        check(moved && &app.screens_[0] == music && music->engine.paused(),
              "the watchdog can pause while the frame thread repeatedly moves the music session");
        if (!app.minimizeMusic()) {
            check(false, "minimize the restored music again");
            return;
        }
        app.musicNext(App::kBackgroundMusicSlot);
        check(music->opening && music->queue.current() == 1, "an asynchronous open selects the attempted row");
        const auto settled = [&] { return app.backgroundRestoreSlot_ < 0 || !music->opening; };
        if (!pump(update, settled) || app.backgroundRestoreSlot_ < 0 || !music->open) {
            check(false, "background Next skips missing and corrupt local tracks and opens the playable row");
            return;
        }
        check(music->queue.current() == 3 && app.renderer_.miniPlayer_.title == "Last song" &&
                  app.hubNotice_.find("Skipped 2 tracks") != std::string::npos,
              "background Next publishes the playable row's tags and the skipped-track notice");
        check(music->engine.paused(), "headset pause survives worker opens and automatic skips");
        app.toggleBackgroundMusicPause();
        check(!music->engine.paused(), "mini-player Play clears the headset pause");

#ifdef PIXELVR_HAVE_CURL
        SmbShare share;
        share.protocol = "dav";
        share.host = "127.0.0.1";
        share.port = 9933;
        share.username = "listener";
        share.savePassword = false;
        const std::string shareTrack = "dav://127.0.0.1:9933/locked.mp3";
        const bool savedShare = SmbCredentialsManager::instance().addOrUpdateShare(share);
        music->queue.set({last, shareTrack}, 0, &music->musicTags);
        app.musicNext(App::kBackgroundMusicSlot);
        if (!savedShare || !pump(update, settled) || app.backgroundRestoreSlot_ < 0) {
            check(false, "background share open completes while retaining the queue");
            return;
        }
        check(music->musicNetworkPaused && music->queue.current() == 1 && app.renderer_.miniPlayer_.paused &&
                  app.renderer_.miniPlayer_.artist == "Share login required (queue paused)",
              "a login-required track remains selected with its error in the mini-player");
        app.toggleBackgroundMusicPause();
        check(music->opening && music->path == shareTrack && music->queue.current() == 1,
              "retry opens the same share row");
        if (!pump(update, settled) || app.backgroundRestoreSlot_ < 0) {
            check(false, "the failed share retry settles");
            return;
        }
#endif
        music->queue.set({missing, corrupt}, 0);
        music->queue.setRepeat(MusicQueue::Repeat::All);
        app.playBackgroundTrack(0);
        check(pump(update, [&] { return app.backgroundRestoreSlot_ < 0; }) &&
                  !app.renderer_.miniPlayer_.active &&
                  app.hubNotice_.find("None of the remaining tracks can be played") != std::string::npos,
              "an all-broken background queue stops after one pass even with Repeat All");
        panelOpens(app, home, first, last, pump);
#else
        (void)home;
        skip("capture sink unavailable for the background music checks");
#endif
    }

#ifdef PIXELVR_HAVE_PULSE
    // Stage S3: music the user opens plays in the side panel (B), a video with sound leaves it playing
    // (D4), and the arrow / Maximize / Minimize / Close move between the states.
    template <typename Pump>
    static void panelOpens(App& app, const std::string& home, const std::string& first, const std::string& last,
                           const Pump& pump) {
        std::printf("== Music opens in the side panel, videos leave it playing (stage S3)\n");
        using Clock = std::chrono::steady_clock;
        const auto update = [&] { app.updateBackgroundMusicPolicy(); };
        const auto silent = [](const int16_t*, size_t) {};
        // (Stop and Maximize leave a fresh, unused state in the background slot: it is the one used.)
        App::ScreenState* panel = &app.screens_[App::kBackgroundMusicSlot];
        panel->engine.setAudioSinkForTest(silent);
        app.screens_[0].engine.setAudioSinkForTest(silent);
        // A video with sound plays on the main screen first.
        const std::string video = home + "/panel-video.mkv";
        if (!runCmd("ffmpeg -v error -y -f lavfi -i testsrc=size=160x120:rate=25:duration=6 -f lavfi "
                    "-i sine=frequency=330:duration=6 -c:v mpeg4 -c:a pcm_s16le '" + video + "'")) {
            check(false, "create a small video with sound for the side panel checks");
            return;
        }
        app.loadMedia(video, 0);
        const bool videoOpen = pump([&] { app.pollMediaOpens(Clock::now()); }, [&] { return app.screens_[0].open; });
        check(videoOpen && !app.isMusicScreen(0) && !app.screens_[0].engine.audioStreams().empty(),
              "a video with sound opens on the main screen");
        app.settings_.setMusicPanelTab(1);
        app.settings_.setMusicPanelPin(true);
        app.musicPanelOpen_ = false;
        check(app.musicUiState() == MusicUiState::None, "no music: the music UI state is None");
        App::ScreenState* const videoState = &app.screens_[0];
        if (!app.openMusicRouted(first)) {
            check(false, "a music file the user opens is taken by the side panel route");
            return;
        }
        check(app.backgroundRestoreSlot_ >= 0 && &app.screens_[App::kBackgroundMusicSlot] == panel &&
                  &app.screens_[0] == videoState && videoState->open && app.musicPanelOpen_ &&
                  app.musicPanelTab_ == 1 && app.musicPanelPinned_ && app.musicUiState() == MusicUiState::Panel,
              "opening music plays it in the side panel, popped out with the saved tab and pin; the video stays");
        const auto opened = [&] { return app.backgroundRestoreSlot_ < 0 || !panel->opening; };
        if (!pump(update, opened) || app.backgroundRestoreSlot_ < 0 || !panel->open) {
            check(false, "the side panel's track opens");
            return;
        }
        if (videoState->engine.paused()) videoState->engine.setPaused(false);  // (the video plays on)
        update();
        check(!panel->engine.paused() && !panel->musicPausedForVideo && !videoState->engine.paused() &&
                  app.renderer_.miniPlayer_.active && app.renderer_.miniPlayer_.title == "First song" &&
                  app.renderer_.miniPlayer_.panelOpen && app.renderer_.miniPlayer_.showTransport,
              "D4: the music and the video with sound both play (strip with |< || >|, panel out)");
        check(panel->queue.size() == 1 && musicCanMinimize(panel->queue.paths()),
              "a single file opened for the panel queues just that file");
        // The user pauses; the video stopping does not resume it.
        app.toggleBackgroundMusicPause();
        app.closeMedia(0);
        update();
        check(panel->engine.paused() && app.backgroundRestoreSlot_ >= 0,
              "a user's pause survives the video closing; the music stays in the panel");
        app.toggleBackgroundMusicPause();
        update();
        check(!panel->engine.paused(), "Play resumes the side panel's music");
        // The arrow: Panel <-> Strip.
        app.applyMusicUiEvent(MusicUiEvent::ArrowTab);
        check(!app.musicPanelOpen_ && app.musicUiState() == MusicUiState::Strip, "the arrow pushes the panel back (A)");
        app.applyMusicUiEvent(MusicUiEvent::ArrowTab);
        check(app.musicPanelOpen_ && app.musicUiState() == MusicUiState::Panel, "the arrow pops it out again (B)");
        // Add to Queue / Play Next go to the panel's queue; the vault is refused.
        check(app.musicQueueTargetSlot() == App::kBackgroundMusicSlot,
              "with no music screen, Add to Queue targets the side panel's queue");
        check(app.addTracksToMusicQueue(App::kBackgroundMusicSlot, {last}, false, false) && panel->queue.size() == 2,
              "Add to Queue appends to the side panel's queue");
        check(!app.addTracksToMusicQueue(App::kBackgroundMusicSlot, {home + "/secret.pvrv"}, true, false) &&
                  panel->queue.size() == 2 && musicCanMinimize(panel->queue.paths()),
              "the side panel's queue refuses a vault track");
        // Maximize with every screen in use (3 screens open): it is refused with a clear notice; the music
        // keeps playing in the panel and no screen changes.
        {
            const bool wasMulti = app.settings_.multiScreen();
            app.settings_.benchSetMultiScreen(true);
            bool wasOpen[VulkanRenderer::kMaxVideoSlots];
            App::ScreenState* states[VulkanRenderer::kMaxVideoSlots];
            for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                wasOpen[i] = app.screens_[i].open;
                states[i] = &app.screens_[i];
                app.screens_[i].open = true;  // (occupied: restoreBackgroundMusic refuses before touching them)
            }
            const bool refused = !app.restoreBackgroundMusic();
            bool screensKept = true;
            for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                screensKept = screensKept && &app.screens_[i] == states[i] && app.screens_[i].open;
            }
            check(refused && screensKept && app.backgroundRestoreSlot_ >= 0 &&
                      &app.screens_[App::kBackgroundMusicSlot] == panel && app.musicPanelOpen_ &&
                      app.musicUiState() == MusicUiState::Panel && !panel->engine.paused(),
                  "3 screens open: Maximize is refused, the music plays on in the panel, every screen stays");
            check(musicMaximizeRefusedText(false, true, 3) ==
                          "All 3 screens are in use: close one to show the music on a screen" &&
                      musicMaximizeRefusedText(true, true, 3) == "The track is still opening" &&
                      musicMaximizeRefusedText(false, false, 3).find("Close the video") == 0,
                  "the refused Maximize says why (all screens in use / still opening / one screen mode)");
            // One free screen (screen 2): Maximize uses it.
            app.screens_[2].open = false;
            std::vector<bool> occ = {true, true, false};
            check(musicRestoreSlot(app.backgroundRestoreSlot_, occ) == 2, "with screen 3 free the music would go there");
            for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) app.screens_[i].open = wasOpen[i];
            app.settings_.benchSetMultiScreen(wasMulti);
        }
        // Maximize (C) and Minimize (B again).
        if (!app.restoreBackgroundMusic()) {
            check(false, "Maximize puts the side panel's music on a screen");
            return;
        }
        check(app.musicUiState() == MusicUiState::Screen && app.backgroundRestoreSlot_ < 0, "Maximize: on a screen (C)");
        {
            // C offers its way back to the panel: the screen's own "Minimize" button and the dock's pill.
            int cSlot = -1;
            for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                if (app.isMusicScreen(i)) cSlot = i;
            }
            if (cSlot >= 0) {
                app.selectedScreen_ = cSlot;
                app.updateMusicView(cSlot);
                app.updateMusicDock();
            }
            check(cSlot >= 0 && app.renderer_.musicViews_[cSlot].canMinimize && app.renderer_.audioPillEnabled() &&
                      app.renderer_.musicDock_.active && !app.renderer_.musicDock_.background,
                  "Maximize (C): the music screen shows its Minimize button and the dock its Minimize pill");
        }
        app.musicPanelOpen_ = false;
        check(app.minimizeMusic() && app.musicPanelOpen_ && app.musicUiState() == MusicUiState::Panel,
              "Minimize from the screen pops the panel out again (B)");
        // Opening another file replaces the panel's queue (one music at a time).
        app.stopBackgroundMusic();
        check(app.musicUiState() == MusicUiState::None && !app.renderer_.miniPlayer_.active, "Close: no music UI");
        panel = &app.screens_[App::kBackgroundMusicSlot];
        panel->engine.setAudioSinkForTest(silent);
        check(app.openMusicInPanel(last, {first, last}, true) && panel->queue.size() == 2 &&
                  panel->queue.current() == 1,
              "Play Folder music opens in the panel with the folder's list from the chosen track");
        pump(update, opened);
        app.stopBackgroundMusic();
        // A playlist file: read on a worker, then the panel plays it.
        panel = &app.screens_[App::kBackgroundMusicSlot];
        panel->engine.setAudioSinkForTest(silent);
        const std::string m3u = home + "/panel-list.m3u";
        std::ofstream(m3u) << "#EXTM3U\n" << first << "\n" << last << "\n";
        if (!app.openMusicRouted(m3u)) {
            check(false, "a playlist file the user opens is taken by the side panel route");
            return;
        }
        const bool listed = pump([&] { app.pollPanelPlaylistOpen(); },
                                 [&] { return !app.panelPlaylistOpen_ && app.backgroundRestoreSlot_ >= 0; });
        check(listed && panel->queue.size() == 2 && panel->linkedPlaylist != nullptr && app.musicPanelOpen_ &&
                  !app.slotActive(0),
              "a playlist file opens in the side panel (its queue, linked for saving), no screen");
        pump(update, opened);
        app.stopBackgroundMusic();
        app.settings_.setMusicPanelTab(0);
        app.settings_.setMusicPanelPin(false);
    }
#endif

    static void run(const std::string& home) {
        std::printf("== Playlist open and library actions in App\n");
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        App app;
        auto& screen = app.screens_[0];
        app.settings_.setMusicShuffle(false);
        app.settings_.setMusicRepeat(0);
        const auto pump = [](const auto& tick, const auto& done) {
            const auto deadline = Clock::now() + 5s;
            do {
                tick();
                if (done()) return true;
                std::this_thread::sleep_for(5ms);
            } while (Clock::now() < deadline);
            return false;
        };
        const auto finishOpens = [&] {
            return pump([&] { app.pollMediaOpens(Clock::now()); }, [&] { return !screen.opening; });
        };
        const auto libraryTick = [&] { app.pollPlaylistOperations(); };

        const std::string list = home + "/playback.m3u";
        {
            std::ofstream out(list);
            out << "#EXTM3U\nmissing.mp3\nmissing-too.mp3\n";
        }
        app.loadMedia(list, 0);
        check(finishOpens() && !screen.open && screen.queue.empty() &&
                  app.hubNotice_.find("None of the tracks here can be played") != std::string::npos,
              "opening a playlist with all tracks missing exhausts the queue and reports the failure");

#ifdef PIXELVR_HAVE_CURL
        SmbShare share;
        share.protocol = "dav";
        share.host = "127.0.0.1";
        share.port = 9932;
        share.username = "listener";
        share.savePassword = false;
        const std::string shareTrack = "dav://127.0.0.1:9932/locked.mp3";
        const bool savedShare = SmbCredentialsManager::instance().addOrUpdateShare(share);
        {
            std::ofstream out(list);
            out << "#EXTM3U\n" << shareTrack << "\nlocal.mp3\n";
        }
        app.loadMedia(list, 0);
        check(savedShare && finishOpens() && screen.musicNetworkPaused && screen.queue.size() == 2 &&
                  screen.queue.current() == 0 && screen.path == shareTrack,
              "a login-required first playlist track pauses on that row and retains the queue");
        app.closeMedia(0);
#endif

        const std::vector<std::string> paths = {home + "/a.wav", home + "/b.wav", home + "/a.wav"};
        app.savePlaylistAsNew("App Mix", {{paths[0], {}}, {paths[1], {}}, {paths[2], {}}}, {});
        check(app.playlistSave_.valid() && app.hubNotice_ == "Saving playlist..." &&
                  pump(libraryTick, [&] { return !app.playlistSave_.valid(); }) && app.hubNotice_ == "Playlist saved" &&
                  app.playlistStore_.load("App Mix").entries.size() == paths.size(),
              "App polls the worker save and records repeated queue rows");
        app.openPlaylistPicker(paths);
        check(app.playlistNames_.valid() && app.actionMenu_.options == std::vector<std::string>{"Cancel"} &&
                  pump(libraryTick, [&] { return !app.playlistNames_.valid(); }) &&
                  std::find(app.actionMenu_.options.begin(), app.actionMenu_.options.end(), "App Mix.m3u8") !=
                      app.actionMenu_.options.end(),
              "App picker publishes the worker listing");
        app.menuBack();
        app.openPlaylistPicker(paths);
        app.menuBack();
        check(pump(libraryTick, [&] { return !app.playlistNames_.valid(); }) &&
                  !app.actionMenu_.visible && app.pendingPlaylistTracks_.empty(),
              "closing the picker while loading discards its result");

        if (!haveTool("ffmpeg")) {
            skip("ffmpeg unavailable for playback completion regression");
            return;
        }
        const auto a = fs::path(paths.front());
        const auto b = a.parent_path() / "b.wav";
        const auto c = a.parent_path() / "c.wav";
        if (!runCmd("ffmpeg -y -f lavfi -i sine=frequency=440:duration=1 '" + a.string() + "'")) {
            check(false, "create a WAV fixture for playback completion");
            return;
        }
        {
            MediaEngine audio;
            if (!audio.open(a.string())) {
                if (audio.lastError() == "no audio output available")
                    skip("audio output unavailable for playback completion regression");
                else
                    check(false, "open a WAV fixture for playback completion");
                return;
            }
        }
        fs::copy_file(a, b, fs::copy_options::overwrite_existing);
        fs::copy_file(a, c, fs::copy_options::overwrite_existing);
        const std::string header = "#EXTM3U name=\"Playback\"";
        {
            std::ofstream out(list);
            out << header << "\nmissing.mp3\n#EXTINF:41,First A\n#EXTVLCOPT:http-user-agent=Test Agent\n"
                             "a.wav\nb.wav\n#EXTGRP:Second\n#EXTINF:42,Second A\na.wav\nc.wav\n";
        }
        app.loadMedia(list, 0);
        if (!finishOpens() || !screen.open) {
            check(false, "skip a missing first track and open the next song");
            return;
        }
        check(screen.queue.size() == 5 && screen.queue.current() == 1 && screen.path == a.string() &&
                  screen.queue.track(0).path == home + "/missing.mp3",
              "skip a missing first track while keeping all playlist rows");
        const auto& view = app.renderer_.musicViews_[0];
        screen.queue.setShuffle(true);
        app.updateMusicView(0);
        check(view.playlistName == "playback" && !view.playlistEdited,
              "the linked queue displays its playlist name and stays clean when Shuffle changes");
        screen.queue.setShuffle(false);
        app.playQueueTrack(0, 3);
        check(finishOpens() && screen.open && screen.queue.current() == 3 &&
                  screen.queue.track(screen.queue.next(true)).path == c.string(),
              "completing an open of the second A lets automatic playback reach C");
        app.playQueueTrack(0, 3);
        const bool moved = screen.queue.moveTrack(3, -1);
        check(moved && finishOpens() && screen.open && screen.queue.current() == 2 && screen.path == a.string(),
              "moving the selected duplicate while it opens keeps its row current");

        app.updateMusicView(0);
        check(view.playlistEdited, "moving a playlist row marks the queue Edited");
        const auto reordered = screen.queue.playlistEntries();
        const std::vector<std::string> add = {home + "/new.wav"};
        app.openPlaylistPicker(add);
        check(pump(libraryTick, [&] { return !app.playlistNames_.valid(); }) &&
                  app.actionMenu_.options.front() == "This playlist: playback",
              "Add to Playlist shows the linked playlist first");
        app.menuBack();

        std::promise<App::PlaylistSave> pendingSave;
        app.playlistSave_ = pendingSave.get_future();
        app.saveLinkedPlaylist(0, screen.linkedPlaylist, add);
        check(screen.queue.matchesPlaylist(reordered) && app.hubNotice_ == "A playlist save is still in progress",
              "a second linked save leaves both the pending save and queue intact");
        pendingSave.set_value({PlaylistStore::SaveResult::Appended, {}, {}});
        check(pump(libraryTick, [&] { return !app.playlistSave_.valid(); }) && app.hubNotice_ == "Added tracks to playlist",
              "the original pending save result is processed");

        screen.queue.setShuffle(true);
        app.saveLinkedPlaylist(0, screen.linkedPlaylist);
        screen.queue.moveTrack(1, 1);
        const bool saved = pump(libraryTick, [&] { return !app.playlistSave_.valid(); });
        app.updateMusicView(0);
        const auto written = readPlaylistFile(list);
        check(saved && written.entries == reordered && written.metadata.m3uHeader == header &&
                  written.entries[1].metadata.m3uDirectives ==
                      std::vector<std::string>{"#EXTVLCOPT:http-user-agent=Test Agent"} &&
                  written.entries[2].metadata.m3uDirectives == std::vector<std::string>{"#EXTGRP:Second"} &&
                  view.playlistEdited,
              "linked Save preserves the M3U header and row directives, and a later edit stays marked");
        screen.queue.moveTrack(2, -1);
        app.updateMusicView(0);
        check(!view.playlistEdited, "undoing an edit restores the latest saved queue state");

        app.openPlaylistPicker({a.string(), add.front(), add.front()});
        check(pump(libraryTick, [&] { return !app.playlistNames_.valid(); }) &&
                  app.actionMenu_.options.front() == "This playlist: playback",
              "the picker offers This playlist for a selection with repeated paths");
        app.choosePlaylistPicker(0, {});
        const bool appended = pump(libraryTick, [&] { return !app.playlistSave_.valid(); });
        app.updateMusicView(0);
        auto expectedAppend = reordered;
        expectedAppend.push_back({add.front(), {}});
        const auto withAppend = readPlaylistFile(list).entries;
        check(appended && withAppend == expectedAppend &&
                  screen.queue.matchesPlaylist(withAppend) && !view.playlistEdited,
              "This playlist adds each new path once and preserves existing duplicate rows and metadata");

        app.openPlaylistPicker({a.string()});
        check(pump(libraryTick, [&] { return !app.playlistNames_.valid(); }), "open the picker for an existing track");
        app.choosePlaylistPicker(0, {});
        check(!app.playlistSave_.valid() && screen.queue.matchesPlaylist(withAppend) &&
                  app.hubNotice_ == "Those tracks are already in the playlist",
              "This playlist skips a save when all selected paths already exist");
        pump(libraryTick, [&] { return !app.playlistSave_.valid(); });

        std::error_code symlinkError;
        const std::string alias = home + "/Playlist Alias.m3u";
        fs::create_symlink(list, alias, symlinkError);
        const std::string linkSource = symlinkError ? list : alias;
        app.changePlaylistLibrary(App::PlaylistLibraryAction::AddLink, linkSource);
        check(pump(libraryTick, [&] { return !app.playlistLibraryChange_.valid(); }) && app.hubNotice_ == "Added to Playlists",
              "Files adds a persistent external playlist via the playlist library worker");
        const std::string addedViaLibrary = home + "/from-library.wav";
        app.openPlaylistPicker({a.string(), addedViaLibrary, addedViaLibrary});
        check(pump(libraryTick, [&] { return !app.playlistNames_.valid(); }), "the picker reads the updated library");
        const std::string linkLabel = fs::path(linkSource).filename().string() + " (linked)";
        const auto libraryEntry = std::find(app.actionMenu_.options.begin(), app.actionMenu_.options.end(), linkLabel);
        const bool foundLink = libraryEntry != app.actionMenu_.options.end();
        if (foundLink)
            app.choosePlaylistPicker(static_cast<int>(libraryEntry - app.actionMenu_.options.begin()), {});
        expectedAppend.push_back({addedViaLibrary, {}});
        check(foundLink &&
                  pump(libraryTick, [&] { return !app.playlistSave_.valid(); }) &&
                  screen.queue.matchesPlaylist(expectedAppend) && readPlaylistFile(list).entries == expectedAppend,
              "the open playlist's external library row uses the same duplicate handling as This playlist");
        app.saveLinkedPlaylist(0, screen.linkedPlaylist);
        const bool savedAgain = pump(libraryTick, [&] { return !app.playlistSave_.valid(); });
        const auto beforeCopy = readPlaylistFile(list).entries;
        check(savedAgain && !beforeCopy.empty() && beforeCopy.back().path == addedViaLibrary,
              "a later linked Save keeps the track appended through the library row");

        fs::permissions(list, fs::perms::owner_read);
        screen.queue.moveTrack(0, 1);
        app.saveLinkedPlaylist(0, screen.linkedPlaylist);
        check(pump(libraryTick, [&] { return !app.playlistSave_.valid(); }) &&
                  app.actionMenu_.page == menupage::PlaylistSaveFailed && app.actionMenu_.visible &&
                  app.actionMenu_.subtitle.find("read-only") != std::string::npos &&
                  app.actionMenu_.options.front() == "Save as new...",
              "a read-only linked save offers Save as new and explains the failure");
        app.choosePlaylistSaveFallback(true, {});
        check(app.textEntry_.active, "the failed save opens the playlist name keyboard");
        app.textEntry_.text = "Recovered Mix";
        app.commitKeyboard();
        const bool copySaved = pump(libraryTick, [&] { return !app.playlistSave_.valid(); });
        app.updateMusicView(0);
        const std::string copiedPath = app.playlistStore_.pathFor("Recovered Mix");
        check(copySaved && screen.linkedPlaylist && screen.linkedPlaylist->path == copiedPath &&
                  view.playlistName == "Recovered Mix" && !view.playlistEdited &&
                  readPlaylistFile(copiedPath).entries == screen.queue.playlistEntries() &&
                  readPlaylistFile(list).entries == beforeCopy,
              "Save as new preserves entries and relinks the queue while leaving the source untouched");

        const std::string addedViaPlayerFile = home + "/from-player-file.wav";
        app.openPlaylistPicker({addedViaPlayerFile});
        check(pump(libraryTick, [&] { return !app.playlistNames_.valid(); }), "refresh the picker after creating a player playlist");
        const auto playerEntry = std::find(app.actionMenu_.options.begin(), app.actionMenu_.options.end(), "Recovered Mix.m3u8");
        const bool foundPlayer = playerEntry != app.actionMenu_.options.end();
        if (foundPlayer) app.choosePlaylistPicker(static_cast<int>(playerEntry - app.actionMenu_.options.begin()), {});
        check(foundPlayer && pump(libraryTick, [&] { return !app.playlistSave_.valid(); }) &&
                  screen.queue.playlistEntries().back().path == addedViaPlayerFile &&
                  readPlaylistFile(copiedPath).entries == screen.queue.playlistEntries(),
              "appending through the player playlist library row updates the open queue and saved snapshot");

        app.openSavePlaylistAsNew({0, screen.queue.generation()}, {});
        app.textEntry_.text = "Second Copy";
        app.commitKeyboard();
        check(pump(libraryTick, [&] { return !app.playlistSave_.valid(); }) &&
                  screen.linkedPlaylist && screen.linkedPlaylist->path == app.playlistStore_.pathFor("Second Copy"),
              "Save as new is available directly on a linked queue");

        const std::string mixed = home + "/Mixed.m3u";
        std::ofstream(mixed) << "#EXTM3U\na.wav\n#EXTINF:12,Video\nclip.mp4\nb.wav\n"
                                "#EXTINF:-1,Radio\nhttps://example.test/live\n";
        auto expectedMixed = readPlaylistFile(mixed).entries;
        const std::vector<PlaylistEntry> audioRows = {{a.string(), {}}, {b.string(), {}}};
        app.loadMedia(mixed, 0);
        check(finishOpens() && screen.open && screen.queue.matchesPlaylist(audioRows) &&
                  !screen.linkedPlaylist && view.playlistName.empty(),
              "a mixed playlist plays its audio rows without exposing Save on the filtered queue");
        app.changePlaylistLibrary(App::PlaylistLibraryAction::AddLink, mixed);
        check(pump(libraryTick, [&] { return !app.playlistLibraryChange_.valid(); }) && app.hubNotice_ == "Added to Playlists",
              "a mixed playlist can still be linked in the library");
        app.openPlaylistPicker({a.string(), c.string(), c.string()});
        check(pump(libraryTick, [&] { return !app.playlistNames_.valid(); }) &&
                  std::none_of(app.actionMenu_.options.begin(), app.actionMenu_.options.end(),
                      [](const auto& option) { return option.starts_with("This playlist: "); }),
              "a filtered queue does not offer This playlist");
        const auto mixedEntry = std::find(app.actionMenu_.options.begin(), app.actionMenu_.options.end(), "Mixed.m3u (linked)");
        const bool foundMixed = mixedEntry != app.actionMenu_.options.end();
        if (foundMixed) app.choosePlaylistPicker(static_cast<int>(mixedEntry - app.actionMenu_.options.begin()), {});
        expectedMixed.push_back({c.string(), {}});
        check(foundMixed && pump(libraryTick, [&] { return !app.playlistSave_.valid(); }) &&
                  readPlaylistFile(mixed).entries == expectedMixed && screen.queue.matchesPlaylist(audioRows),
              "the mixed playlist's library row appends once while keeping every original entry and its metadata");

        screen.queue.moveTrack(0, 1);
        const auto editedAudio = screen.queue.playlistEntries();
        app.openSavePlaylistAsNew({0, screen.queue.generation()}, {});
        app.textEntry_.text = "Audio from Mixed";
        app.commitKeyboard();
        check(pump(libraryTick, [&] { return !app.playlistSave_.valid(); }) &&
                  app.playlistStore_.load("Audio from Mixed").entries == editedAudio &&
                  readPlaylistFile(mixed).entries == expectedMixed,
              "Save as new writes the edited audio rows to a separate file and leaves the mixed source intact");

        const std::string pls = home + "/Options.pls";
        std::ofstream(pls) << "[playlist]\nFile1=a.wav\nTitle1=Song\nLength1=1\nCustom1=Player option\n";
        const auto plsRows = readPlaylistFile(pls).entries;
        app.loadMedia(pls, 0);
        check(finishOpens() && screen.open && screen.linkedPlaylist && screen.queue.matchesPlaylist(plsRows),
              "a PLS with an extra key opens as a linked queue");
        app.openSavePlaylistAsNew({0, screen.queue.generation()}, {});
        app.textEntry_.text = "PLS Copy";
        app.commitKeyboard();
        const bool plsCopy = pump(libraryTick, [&] { return !app.playlistSave_.valid(); });
        app.updateMusicView(0);
        const auto exported = app.playlistStore_.load("PLS Copy");
        check(plsCopy && exported.entries == std::vector<PlaylistEntry>{{a.string(), "Song", "1"}} &&
                  screen.queue.matchesPlaylist(exported.entries) && !view.playlistEdited &&
                  readPlaylistFile(pls).entries == plsRows,
              "Save as new relinks a PLS queue to its M3U8 copy with matching metadata");
        app.closeMedia(0);
    }
};
} // namespace pixelvr

// ---- Stage 4: gapless playback -------------------------------------------------------------------

static void testGaplessPlan() {
    std::printf("== Gapless: when the next track is armed (planGaplessArm, gaplessEligible)\n");
    using A = GaplessArmPlan::Action;
    GaplessArmInput b;
    b.eligible = true;
    b.duration = 200.0;
    b.position = 100.0;
    b.nextIndex = 1;
    b.nextPath = "/m/b.flac";
    check(planGaplessArm(b).action == A::None, "gapless: nothing armed 100 s before the end");
    GaplessArmInput in = b;
    in.position = 186.0;
    GaplessArmPlan pl = planGaplessArm(in);
    check(pl.action == A::Prepare && pl.index == 1, "gapless: armed inside the last 15 s");
    in.armedIndex = 1;
    in.armedPath = "/m/b.flac";
    in.engineHasArmed = true;
    in.sinceLastPrepareSec = 0.02;
    check(planGaplessArm(in).action == A::Keep, "gapless: the next tick keeps the arm");
    in.nextIndex = 3;
    pl = planGaplessArm(in);
    check(pl.action == A::Keep && pl.index == 3, "gapless: the same track on a renumbered row is kept, new index");
    in.engineHasArmed = false;
    in.sinceLastPrepareSec = 0.1;
    check(planGaplessArm(in).action == A::None, "gapless: 250 ms between two prepares");
    in.sinceLastPrepareSec = 0.3;
    check(planGaplessArm(in).action == A::Prepare, "gapless: engine dropped it (seek swap-back): prepared again");
    in.engineHasArmed = true;
    in.nextPath = "/m/c.flac";
    in.nextIndex = 2;
    pl = planGaplessArm(in);
    check(pl.action == A::Prepare && pl.index == 2, "gapless: another next track in the window replaces the arm");
    in.position = 50.0;
    check(planGaplessArm(in).action == A::Cancel, "gapless: another next track outside the window cancels");
    in.nextPath = "/m/b.flac";
    in.position = 200.0 - kGaplessKeepOutsideSec + 5.0;
    check(planGaplessArm(in).action == A::None, "gapless: a small seek back out of the window keeps the arm");
    in.position = 50.0;
    check(planGaplessArm(in).action == A::Cancel,
          "gapless: a seek back far out of the window drops the arm (no share read-ahead for the rest of the track)");
    in.position = 199.0;
    in.committed = true;
    pl = planGaplessArm(in);
    check(pl.action == A::Keep && pl.index == 2, "gapless: committed and still next: kept");
    in.nextPath = "/m/c.flac";
    check(planGaplessArm(in).action == A::Cancel, "gapless: committed but the queue changed: cancel (un-commit)");
    in.nextPath = "/m/b.flac";
    in.eligible = false;
    check(planGaplessArm(in).action == A::Cancel, "gapless: committed, no longer eligible: cancel (un-commit)");
    in.eligible = true;
    in.position = 190.0;
    in.committed = false;
    in.eligible = false;
    check(planGaplessArm(in).action == A::Cancel, "gapless: no longer eligible while armed: cancel");
    GaplessArmInput off = b;
    off.position = 190.0;
    off.eligible = false;
    check(planGaplessArm(off).action == A::None, "gapless: not eligible, nothing armed: nothing");
    off.eligible = true;
    off.nextIndex = -1;
    off.nextPath.clear();
    check(planGaplessArm(off).action == A::None, "gapless: end of the queue (Repeat Off): nothing");
    off.armedPath = "/m/b.flac";
    off.armedIndex = 1;
    check(planGaplessArm(off).action == A::Cancel, "gapless: the next track went away while armed: cancel");
    GaplessArmInput shortTrack = b;
    shortTrack.duration = 9.0;
    shortTrack.position = 0.0;
    check(planGaplessArm(shortTrack).action == A::Prepare, "gapless: a track shorter than the lead arms at once");
    GaplessArmInput unknown = b;
    unknown.duration = 0.0;
    unknown.position = 0.0;
    check(planGaplessArm(unknown).action == A::None, "gapless: unknown length: never armed");

    GaplessConditions c;
    c.screenReady = true;
    c.duration = 200.0;
    check(gaplessEligible(c, "/m/b.flac"), "gapless eligible: local audio file");
    check(gaplessEligible(c, "smb://nas/music/b.mp3") && gaplessEligible(c, "sftp://h/b.ogg") &&
              gaplessEligible(c, "dav://h/b.m4a") && gaplessEligible(c, "davs://h/b.opus"),
          "gapless eligible: SMB, SFTP, WebDAV shares");
    check(!gaplessEligible(c, "http://h/b.mp3") && !gaplessEligible(c, "https://h/b.mp3"), "gapless: http(s) never");
    check(!gaplessEligible(c, "/m/clip.mkv") && !gaplessEligible(c, "/m/list.m3u") && !gaplessEligible(c, "b.mp3"),
          "gapless: video, playlist and relative paths never");
    auto with = [&](auto set) {
        GaplessConditions x = c;
        set(x);
        return gaplessEligible(x, "/m/b.flac");
    };
    check(!with([](GaplessConditions& x) { x.screenReady = false; }), "gapless: screen not ready (opening, web, ...)");
    check(!with([](GaplessConditions& x) { x.networkPaused = true; }), "gapless: queue paused on a share error");
    check(!with([](GaplessConditions& x) { x.deferredLoad = true; }), "gapless: a deferred load");
    check(!with([](GaplessConditions& x) { x.bench = true; }), "gapless: bench run");
    check(!with([](GaplessConditions& x) { x.duration = 0.0; }), "gapless: unknown length");
    check(!with([](GaplessConditions& x) { x.duration = kGaplessMaxTrackSec; }) &&
              with([](GaplessConditions& x) { x.duration = kGaplessMaxTrackSec - 1.0; }),
          "gapless: 20 min and longer keep the resume path");
    check(!with([](GaplessConditions& x) { x.currentPrivate = true; }) &&
              !with([](GaplessConditions& x) { x.nextPrivate = true; }),
          "gapless: private / vault paths never");
    check(!with([](GaplessConditions& x) { x.nextLoginBlocked = true; }), "gapless: signed-out share");
    check(!with([](GaplessConditions& x) { x.nextUnfinished = true; }), "gapless: unfinished download");

    // The next track as the queue gives it (Repeat, Shuffle, edits).
    MusicQueue q;
    q.set({"/m/1.flac", "/m/2.flac", "/m/3.flac", "/m/4.flac"}, 3, nullptr, MusicQueue::Probe::Defer);
    q.setRepeat(MusicQueue::Repeat::Off);
    check(q.next(true) == -1, "gapless queue: Repeat Off on the last track: no next");
    q.setRepeat(MusicQueue::Repeat::All);
    check(q.next(true) == 0, "gapless queue: Repeat All wraps to the first track");
    q.setRepeat(MusicQueue::Repeat::One);
    check(q.next(true) == 3 && q.track(q.next(true)).path == "/m/4.flac", "gapless queue: Repeat One: the same file");
    q.setRepeat(MusicQueue::Repeat::Off);
    q.setCurrent(0);
    GaplessArmInput qi;
    qi.eligible = true;
    qi.duration = 100.0;
    qi.position = 95.0;
    qi.nextIndex = q.next(true);
    qi.nextPath = q.track(qi.nextIndex).path;
    pl = planGaplessArm(qi);
    check(pl.action == A::Prepare && pl.index == 1, "gapless queue: arms row 2");
    qi.armedIndex = pl.index;
    qi.armedPath = qi.nextPath;
    qi.engineHasArmed = true;
    q.addTracks({"/m/new.flac"}, true);  // Play Next
    qi.nextIndex = q.next(true);
    qi.nextPath = q.track(qi.nextIndex).path;
    check(qi.nextPath == "/m/new.flac" && planGaplessArm(qi).action == A::Prepare,
          "gapless queue: Play Next in the window re-arms the new next track");
    qi.armedIndex = qi.nextIndex;
    qi.armedPath = qi.nextPath;
    q.moveTrack(qi.armedIndex, 1);  // the armed row moves one down: no longer next
    qi.nextIndex = q.next(true);
    qi.nextPath = q.track(qi.nextIndex).path;
    check(qi.nextPath == "/m/2.flac" && planGaplessArm(qi).action == A::Prepare, "gapless queue: moving the armed row re-arms");
    qi.armedIndex = qi.nextIndex;
    qi.armedPath = qi.nextPath;
    q.removeTrack(q.next(true) + 1);  // a row after the next one: nothing changes
    qi.nextIndex = q.next(true);
    qi.nextPath = q.track(qi.nextIndex).path;
    check(planGaplessArm(qi).action == A::Keep, "gapless queue: removing another row keeps the arm");
    q.setShuffle(true);
    const int sn = q.next(true);
    qi.nextIndex = sn;
    qi.nextPath = sn >= 0 ? q.track(sn).path : std::string();
    const GaplessArmPlan sp = planGaplessArm(qi);
    check(sn >= 0 && ((qi.nextPath == qi.armedPath && sp.action == A::Keep && sp.index == sn) ||
                      (qi.nextPath != qi.armedPath && sp.action == A::Prepare && sp.index == sn)),
          "gapless queue: Shuffle on: the shuffled successor is what is armed");
    q.clear();

    // onGaplessAdvance after an edit made once the change was committed: the heard track's row.
    MusicQueue fq;
    fq.set({"/m/1.flac", "/m/2.flac", "/m/3.flac", "/m/2.flac"}, 2, nullptr, MusicQueue::Probe::Defer);
    fq.setRepeat(MusicQueue::Repeat::All);
    check(fq.findAfterCurrent("/m/2.flac") == 3, "gapless follow: the first row with the path after the current one");
    check(fq.findAfterCurrent("/m/1.flac") == 0, "gapless follow: wraps in play order");
    check(fq.findAfterCurrent("/m/3.flac") == 2, "gapless follow: the current row comes last");
    check(fq.findAfterCurrent("/m/gone.flac") == -1 && fq.findAfterCurrent("") == -1, "gapless follow: no such row: -1");
    fq.setCurrent(0);
    fq.addTracks({"/m/new.flac"}, true);  // Play Next after the change to row 2 was made
    const int armedRow = fq.findAfterCurrent("/m/2.flac");
    check(fq.next(true) >= 0 && fq.track(fq.next(true)).path == "/m/new.flac" && armedRow >= 0 &&
              fq.track(armedRow).path == "/m/2.flac",
          "gapless follow: Play Next in the last second: the heard track is still found (not cut off)");
    fq.clear();
}

#ifdef PIXELVR_HAVE_PULSE
namespace {
struct GaplessRun {
    bool opened = false;
    bool prepared = false;
    int changes = 0;
    std::string path, fingerprint;
    double durBefore = 0.0, durAfter = 0.0, posAfter = -1.0;
    bool durationHeld = true;  // duration() unchanged until the change
    double prepareMs = 0.0, cancelMs = 0.0, maxTakeMs = 0.0;
    double commitToTakeSec = -1.0;  // from Committed (first seen) to the change taken
    int commits = 0;
    int uncommitted = 0;  // 1 = cancelNext sent while committed, 2 = undone (state None)
    bool reprepared = false;
    bool ended = false;
    std::vector<int16_t> pcm;  // interleaved stereo
};

// Plays `a` into a capture sink with `b` prepared as the next track, until the end (real time).
struct GaplessOpts {
    double seekAfterCommit = -1.0;  // seek (in A's time) as soon as the change is committed
    double holdTakeSec = -1.0;      // >= 0: no takeTrackChange until this long after the commit, then seek(1.0)
    bool uncommit = false;          // cancelNext once committed; when undone, prepare B again
};
GaplessRun runGapless(const std::string& a, const std::string& b, const GaplessOpts& go = {},
                      std::vector<double>* posTrace = nullptr) {
    GaplessRun r;
    std::mutex m;
    std::vector<int16_t> cap;
    MediaEngine e;
    e.setAudioSinkForTest([&](const int16_t* p, size_t frames) {
        std::lock_guard<std::mutex> lk(m);
        cap.insert(cap.end(), p, p + frames * 2);
    });
    if (!e.open(a)) return r;
    r.opened = true;
    r.durBefore = e.duration();
    NextTrackOptions o;
    o.fingerprint = [](const std::string&) { return std::string("fp-test"); };
    auto t0 = std::chrono::steady_clock::now();
    r.prepared = e.prepareNext(b, o);
    r.prepareMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    bool seeked = false;
    std::chrono::steady_clock::time_point committedAt{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const MediaEngine::NextState ns = e.nextState();
        if (ns == MediaEngine::NextState::Committed && committedAt == std::chrono::steady_clock::time_point{}) {
            committedAt = std::chrono::steady_clock::now();
            ++r.commits;
        }
        if (go.seekAfterCommit >= 0.0 && !seeked && ns == MediaEngine::NextState::Committed) {
            e.seek(go.seekAfterCommit);
            seeked = true;
        }
        if (go.uncommit && r.uncommitted == 0 && ns == MediaEngine::NextState::Committed) {
            e.cancelNext();
            r.uncommitted = 1;
        } else if (go.uncommit && r.uncommitted == 1 && ns == MediaEngine::NextState::None) {
            r.uncommitted = 2;  // undone: the app prepares the (right) next track again
            r.reprepared = e.prepareNext(b, o);
            committedAt = {};
        }
        if (go.holdTakeSec >= 0.0) {
            if (committedAt == std::chrono::steady_clock::time_point{} ||
                std::chrono::duration<double>(std::chrono::steady_clock::now() - committedAt).count() < go.holdTakeSec) {
                if (posTrace) posTrace->push_back(e.position());
                continue;
            }
            if (!seeked) {
                e.seek(1.0);  // in A's time: the app has not taken the change
                seeked = true;
            }
        }
        MediaEngine::TrackChange tc;
        t0 = std::chrono::steady_clock::now();
        const bool got = e.takeTrackChange(tc);
        r.maxTakeMs = std::max(r.maxTakeMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        if (got) {
            ++r.changes;
            if (committedAt != std::chrono::steady_clock::time_point{}) {
                r.commitToTakeSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - committedAt).count();
            }
            r.path = tc.path;
            r.fingerprint = tc.fingerprint;
            r.posAfter = e.position();
            r.durAfter = e.duration();
        } else if (r.changes == 0 && e.duration() != r.durBefore) {
            r.durationHeld = false;
        }
        if (posTrace) posTrace->push_back(e.position());
        if (e.eof()) {
            r.ended = true;
            break;
        }
    }
    e.close();
    r.pcm = std::move(cap);
    return r;
}

// Longest run of near-silent samples (left channel) and largest step between neighbours, between
// `from` and `to` frames.
void gapStats(const std::vector<int16_t>& pcm, size_t from, size_t to, int& longestQuiet, int& maxStep) {
    longestQuiet = 0;
    maxStep = 0;
    int run = 0;
    const size_t frames = pcm.size() / 2;
    to = std::min(to, frames);
    for (size_t i = from; i < to; ++i) {
        const int v = pcm[i * 2];
        run = std::abs(v) < 50 ? run + 1 : 0;
        longestQuiet = std::max(longestQuiet, run);
        if (i > from) maxStep = std::max(maxStep, std::abs(v - pcm[(i - 1) * 2]));
    }
}
}  // namespace

static void testGaplessSplice() {
    std::printf("== Gapless: one tone cut in two, played as two tracks (MediaEngine, capture sink)\n");
    if (!haveTool("ffmpeg")) {
        skip("ffmpeg CLI not available: skipping the gapless splice checks");
        return;
    }
    const std::string dir = g_dir + "/gapless";
    fs::create_directories(dir);
    // Log lines of the whole group go to a file: no fixture name may appear in them.
    const std::string logPath = dir + "/log.txt";
    std::fflush(stderr);
    const int savedErr = dup(2);
    const int logFd = ::open(logPath.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (logFd >= 0) dup2(logFd, 2);
    log::set_detailed(false);

    constexpr double kAmp = 0.5 * 32767.0;  // -6 dB
    struct Src {
        int rate;
        int cut;
    };
    auto makeSource = [&](int rate) {
        const std::string out = dir + "/gapfix_src" + std::to_string(rate) + ".wav";
        const std::string tone = "0.5*sin(2*PI*997*t)";
        if (!runCmd("ffmpeg -v error -y -f lavfi -i \"aevalsrc=" + tone + "|" + tone + ":s=" + std::to_string(rate) +
                    ":d=4\" -c:a pcm_s16le \"" + out + "\"")) {
            return std::string();
        }
        return out;
    };
    const std::string src48 = makeSource(48000), src44 = makeSource(44100);
    const std::string ref48 = dir + "/gapfix_ref48.raw";
    const bool haveRef = !src48.empty() && runCmd("ffmpeg -v error -y -i \"" + src48 + "\" -f s16le \"" + ref48 + "\"");
    std::vector<int16_t> ref;
    if (haveRef) {
        std::ifstream in(ref48, std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        ref.resize(bytes.size() / 2);
        std::memcpy(ref.data(), bytes.data(), ref.size() * 2);
    }
    struct Case {
        const char* name;
        const char* ext;
        const char* codec;
        int rate;
        bool lossless;
    };
    const Case cases[] = {
        {"flac", "flac", "-c:a flac", 48000, true},
        {"wav", "wav", "-c:a pcm_s16le", 48000, true},
        {"mp3", "mp3", "-c:a libmp3lame -b:a 192k", 48000, false},
        {"m4a/aac", "m4a", "-c:a aac -b:a 192k", 48000, false},
        {"opus", "opus", "-c:a libopus -b:a 160k", 48000, false},
        {"vorbis", "ogg", "-c:a libvorbis -q:a 6", 48000, false},
        {"flac 44.1 kHz", "flac", "-c:a flac", 44100, true},
    };
    std::vector<std::string> summary;
    std::string firstA, firstB;
    int firstCut = 0;
    for (const Case& cs : cases) {
        const std::string& src = cs.rate == 48000 ? src48 : src44;
        if (src.empty()) {
            skip(std::string("gapless ") + cs.name + ": no source tone");
            continue;
        }
        const int cut = cs.rate == 48000 ? 120017 : 110261;  // (2.5 s + a bit: A and B differ in length)
        const std::string tag = std::string(cs.ext) + std::to_string(cs.rate);
        const std::string a = dir + "/gapfix_A_" + tag + "." + cs.ext, b = dir + "/gapfix_B_" + tag + "." + cs.ext;
        const bool made =
            runCmd("ffmpeg -v error -y -i \"" + src + "\" -af \"atrim=end_sample=" + std::to_string(cut) +
                   ",asetpts=PTS-STARTPTS\" " + cs.codec + " \"" + a + "\"") &&
            runCmd("ffmpeg -v error -y -i \"" + src + "\" -af \"atrim=start_sample=" + std::to_string(cut) +
                   ",asetpts=PTS-STARTPTS\" " + cs.codec + " \"" + b + "\"");
        if (!made) {
            skip(std::string("gapless ") + cs.name + ": encoder missing");
            continue;
        }
        if (firstA.empty()) {
            firstA = a;
            firstB = b;
            firstCut = cut;
        }
        const GaplessRun r = runGapless(a, b);
        const std::string n = std::string("gapless ") + cs.name + ": ";
        check(r.opened && r.prepared, n + "opened, next track prepared");
        check(r.changes == 1 && r.path == b && r.fingerprint == "fp-test", n + "one track change, to B, fingerprint from the worker");
        check(r.posAfter >= 0.0 && r.posAfter < 0.5, n + "position restarts near 0 at the change (" + std::to_string(r.posAfter) + ")");
        const double durA = static_cast<double>(cut) / cs.rate, durB = 4.0 - durA;
        check(std::fabs(r.durBefore - durA) < 0.1 && std::fabs(r.durAfter - durB) < 0.1 && r.durationHeld,
              n + "duration is A's until the change, then B's");
        check(r.commitToTakeSec > 0.0 && r.commitToTakeSec < 2.0,
              n + "committed at most ~1.5 s before it is heard (" + std::to_string(r.commitToTakeSec) + " s)");
        check(r.prepareMs < 1.0 && r.maxTakeMs < 1.0,
              n + "prepareNext / takeTrackChange are cheap (" + std::to_string(r.prepareMs) + " / " +
                  std::to_string(r.maxTakeMs) + " ms)");
        check(r.ended, n + "eof after B");
        const long long frames = static_cast<long long>(r.pcm.size() / 2);
        const long long delta = frames - 4LL * 48000;
        int quiet = 0, step = 0;
        const size_t margin = 960;  // 20 ms
        gapStats(r.pcm, margin, r.pcm.size() / 2 > margin ? r.pcm.size() / 2 - margin : 0, quiet, step);
        const double maxSlope = kAmp * 2.0 * M_PI * 997.0 / 48000.0;
        if (cs.lossless) {
            const bool resampled = cs.rate != 48000;  // (one resampler across the joint: continuous)
            check(quiet <= 2, n + "no silence anywhere between the tracks (longest quiet run " + std::to_string(quiet) + ")");
            check(step <= 1.5 * maxSlope, n + "no click at the joint (largest step " + std::to_string(step) + ", tone " +
                                              std::to_string(static_cast<int>(maxSlope)) + ")");
            if (resampled) {
                check(std::llabs(delta) <= 2, n + "as long as the source at 48 kHz (" + std::to_string(delta) + " frames)");
            } else {
                check(delta == 0, n + "exactly as long as the source (" + std::to_string(delta) + " frames)");
                check(haveRef && r.pcm.size() == ref.size() && std::equal(r.pcm.begin(), r.pcm.end(), ref.begin()),
                      n + "sample-exact against the uncut source");
            }
        } else {
            // A lossy encoder rings at a hard cut in any player: compared with FFmpeg's own decode of A
            // and B one after the other, nothing may be added (silence) or lost at the joint.
            const std::string ra = dir + "/gapfix_ra.raw", rb = dir + "/gapfix_rb.raw";
            std::vector<int16_t> refAB;
            if (runCmd("ffmpeg -v error -y -i \"" + a + "\" -f s16le -ar 48000 -ac 2 \"" + ra + "\"") &&
                runCmd("ffmpeg -v error -y -i \"" + b + "\" -f s16le -ar 48000 -ac 2 \"" + rb + "\"")) {
                for (const std::string& f : {ra, rb}) {
                    std::ifstream in(f, std::ios::binary);
                    std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    const size_t at = refAB.size();
                    refAB.resize(at + bytes.size() / 2);
                    std::memcpy(refAB.data() + at, bytes.data(), (bytes.size() / 2) * 2);
                }
            }
            int refQuiet = 0, refStep = 0;
            gapStats(refAB, margin, refAB.size() / 2 > margin ? refAB.size() / 2 - margin : 0, refQuiet, refStep);
            const long long refDelta = static_cast<long long>(refAB.size() / 2) - 4LL * 48000;
            const bool aacPadding = std::string(cs.ext) == "m4a";
            check(!refAB.empty() && quiet <= std::max(2, aacPadding ? 2 : refQuiet),
                  n + "no silence between the tracks (longest quiet run " + std::to_string(quiet) + ", FFmpeg alone " +
                      std::to_string(refQuiet) + ")");
            if (aacPadding) {
                // (The edit list's length cuts the padding; FFmpeg's muxer writes it a few samples short.)
                check(std::llabs(delta) <= 96, n + "encoder padding cut (" + std::to_string(delta) +
                                                   " frames vs source; FFmpeg alone " + std::to_string(refDelta) + ")");
            } else {
                check(step <= std::max(1.5 * maxSlope, 1.1 * refStep + 50.0),
                      n + "the joint is as FFmpeg decodes the two files (largest step " + std::to_string(step) +
                          ", FFmpeg alone " + std::to_string(refStep) + ")");
                check(delta == refDelta, n + "as long as FFmpeg's decode (" + std::to_string(delta) + " frames vs source)");
            }
        }
        summary.push_back(std::string(cs.name) + ": " + std::to_string(delta) + " frames vs source, quiet " +
                          std::to_string(quiet) + ", step " + std::to_string(step));
    }

    if (!firstA.empty()) {
        // A seek while the change is on its way (swapped, not heard yet): back to A, nothing changes.
        std::vector<double> trace;
        GaplessOpts seekGo;
        seekGo.seekAfterCommit = 1.0;
        const GaplessRun r = runGapless(firstA, firstB, seekGo, &trace);
        double maxPos = 0.0;
        for (double p : trace) maxPos = std::max(maxPos, p);
        check(r.changes == 0 && r.ended, "gapless seek in flight: back to A, no change, A ends normally");
        check(maxPos < r.durBefore + 0.2, "gapless seek in flight: position stays in A");
        const long long frames = static_cast<long long>(r.pcm.size() / 2);
        check(frames > 48000 && frames < 3 * 48000, "gapless seek in flight: only A's sound after the seek (" +
                                                        std::to_string(frames) + " frames)");

        // The change was heard but the app had not taken it yet when it seeked (in A's time): back to A.
        GaplessOpts heldGo;
        heldGo.holdTakeSec = 2.0;
        std::vector<double> heldTrace;
        const GaplessRun h = runGapless(firstA, firstB, heldGo, &heldTrace);
        check(h.changes == 0 && h.ended, "gapless seek after the change was heard, not taken: back to A, no change");
        const long long hFrames = static_cast<long long>(h.pcm.size() / 2);
        // A to its end (~2.5 s) + what of B was heard + A again from 1.0 s (~1.5 s); B's rest is not played.
        check(hFrames > static_cast<long long>(firstCut) + 48000 && hFrames < static_cast<long long>(firstCut) + 2 * 48000 + 24000,
              "gapless seek after the change was heard: A's rest plays after it, not B's (" + std::to_string(hFrames) + " frames)");

        // B still being read after the app took the change (B longer than the decode-ahead): the file's
        // own I/O keeps calling the interrupt callback it was opened with, which must outlive the
        // source takeTrackChange lets go of. (A freed one is only reliably caught by an ASan build of
        // music_test; here the track must play to its end with no read errors.)
        const std::string la = dir + "/gapfix_LA.wav", lb = dir + "/gapfix_LB.wav";
        if (!src48.empty() &&
            runCmd("ffmpeg -v error -y -i \"" + src48 + "\" -af \"atrim=end_sample=48000,asetpts=PTS-STARTPTS\" -c:a pcm_s16le \"" + la + "\"") &&
            runCmd("ffmpeg -v error -y -i \"" + src48 + "\" -af \"atrim=start_sample=48000,asetpts=PTS-STARTPTS\" -c:a pcm_s16le \"" + lb + "\"")) {
            std::fflush(stderr);
            const auto logBefore = fs::file_size(logPath);
            const GaplessRun l = runGapless(la, lb);
            std::fflush(stderr);
            std::string tail;
            {
                std::ifstream lin(logPath);
                lin.seekg(static_cast<std::streamoff>(logBefore));
                tail.assign((std::istreambuf_iterator<char>(lin)), std::istreambuf_iterator<char>());
            }
            const long long lDelta = static_cast<long long>(l.pcm.size() / 2) - 4LL * 48000;
            check(l.changes == 1 && l.ended && lDelta == 0 && tail.find("ends early") == std::string::npos &&
                      tail.find("read error") == std::string::npos,
                  "gapless: a next track still read after the change plays to its end (" + std::to_string(lDelta) +
                      " frames vs source)");
        } else {
            skip("gapless: no long next-track fixture");
        }

        // A queue edit right after the commit: the change is undone, and B prepared again changes gaplessly.
        GaplessOpts unGo;
        unGo.uncommit = true;
        const GaplessRun u = runGapless(firstA, firstB, unGo);
        check(u.uncommitted == 2 && u.reprepared, "gapless un-commit: cancelNext after the commit undoes the change");
        check(u.commits == 2 && u.changes == 1 && u.path == firstB && u.ended,
              "gapless un-commit: the next track prepared again is changed to once");
        const long long uDelta = static_cast<long long>(u.pcm.size() / 2) - 4LL * 48000;
        int uQuiet = 0, uStep = 0;
        gapStats(u.pcm, 960, u.pcm.size() / 2 > 960 ? u.pcm.size() / 2 - 960 : 0, uQuiet, uStep);
        check(uDelta == 0 && uQuiet <= 2,
              "gapless un-commit: none of B's dropped sound is heard, the joint stays gapless (" + std::to_string(uDelta) +
                  " frames vs source, quiet " + std::to_string(uQuiet) + ")");

        MediaEngine e;
        e.setAudioSinkForTest([](const int16_t*, size_t) {});
        if (e.open(firstA)) {
            NextTrackOptions o;
            auto t0 = std::chrono::steady_clock::now();
            e.prepareNext(firstB, o);
            e.cancelNext();
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            check(ms < 2.0 && e.nextState() == MediaEngine::NextState::None, "gapless: cancelNext while preparing is instant (" +
                                                                                  std::to_string(ms) + " ms)");
            check(!e.prepareNext("http://127.0.0.1:9/x.mp3", o) && !e.prepareNext("https://h/x.flac", o),
                  "gapless: http(s) next tracks are refused");
            check(!e.prepareNext(dir + "/x.pvrv", o), "gapless: vault files are refused");
            auto waitState = [&] {
                for (int i = 0; i < 400 && e.nextState() == MediaEngine::NextState::Preparing; ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                return e.nextState();
            };
            const std::string video = dir + "/gapfix_video.mkv";
            if (runCmd("ffmpeg -v error -y -f lavfi -i testsrc=d=1:s=64x48 -f lavfi -i \"sine=d=1\" -c:v mpeg4 -c:a pcm_s16le \"" +
                       video + "\"")) {
                check(e.prepareNext(video, o) && waitState() == MediaEngine::NextState::Declined,
                      "gapless: a video as the next track is declined (normal open)");
            } else {
                skip("gapless: no video fixture");
            }
            NextTrackOptions shortCap;
            shortCap.maxDurationSec = 1.0;
            check(e.prepareNext(firstB, shortCap) && waitState() == MediaEngine::NextState::Declined,
                  "gapless: a track over the length cap is declined (resume positions keep the normal open)");
            e.cancelNext();
            check(e.prepareNext(firstB, o) && waitState() == MediaEngine::NextState::Ready, "gapless: prepared again: ready");
            e.close();
            check(e.nextState() == MediaEngine::NextState::None, "gapless: close() drops the prepared track");
        } else {
            check(false, "gapless: open A again");
        }
    }

    std::fflush(stderr);
    if (logFd >= 0) {
        dup2(savedErr, 2);
        ::close(logFd);
    }
    ::close(savedErr);
    std::ifstream lin(logPath);
    const std::string logText((std::istreambuf_iterator<char>(lin)), std::istreambuf_iterator<char>());
    check(!logText.empty() && logText.find("gapfix") == std::string::npos,
          "gapless: no fixture name in the log without Detailed Logs");
    check(logText.find("gapless change to the next track") != std::string::npos, "gapless: the change is logged (no names)");
    for (const std::string& line : summary) std::printf("      %s\n", line.c_str());
}
#endif

// ---------------------------------------------------------------------------------------------
// Stage 6: now playing — format line, folder cover fallback, lyrics
// ---------------------------------------------------------------------------------------------

static void testFormatLine() {
    std::printf("== Stage 6: the now-playing format line\n");
    const std::string dot = " \xB7 ";
    AudioStreamFormat f;
    f.codec = "FLAC";
    f.lossless = true;
    f.sampleRate = 96000;
    f.channels = 2;
    f.bitsPerSample = 24;
    check(formatAudioStreamLine(f) == "FLAC" + dot + "24-bit / 96 kHz" + dot + "Stereo",
          "format line: FLAC · 24-bit / 96 kHz · Stereo");
    f = AudioStreamFormat{};
    f.codec = "MP3";
    f.bitRate = 320000;
    f.channels = 2;
    check(formatAudioStreamLine(f) == "MP3" + dot + "320 kbps" + dot + "Stereo",
          "format line: MP3 · 320 kbps · Stereo");
    f = AudioStreamFormat{};
    f.codec = "AAC";
    f.sampleRate = 44100;
    f.channels = 2;
    check(formatAudioStreamLine(f) == "AAC" + dot + "44.1 kHz" + dot + "Stereo",
          "format line: lossy without a bitrate falls back to the sample rate");
    f = AudioStreamFormat{};
    f.codec = "FLAC";
    f.lossless = true;
    f.sampleRate = 44100;
    f.channels = 1;
    check(formatAudioStreamLine(f) == "FLAC" + dot + "44.1 kHz" + dot + "Mono",
          "format line: lossless without a bit depth, mono");
    f = AudioStreamFormat{};
    f.codec = "Opus";
    f.channels = 6;
    check(formatAudioStreamLine(f) == "Opus" + dot + "5.1", "format line: 5.1 channels, codec only otherwise");
    f = AudioStreamFormat{};
    f.codec = "X";
    f.sampleRate = 22050;
    check(formatAudioStreamLine(f) == "X" + dot + "22.05 kHz", "format line: 22.05 kHz keeps two decimals");
    f = AudioStreamFormat{};
    f.sampleRate = 48000;
    check(formatAudioStreamLine(f) == "48 kHz", "format line: 48 kHz without decimals");
    check(formatAudioStreamLine(AudioStreamFormat{}).empty(), "format line: empty when nothing is known");

#ifdef PIXELVR_HAVE_MEDIA
    // From real codec parameters.
    AVCodecParameters* par = avcodec_parameters_alloc();
    par->codec_type = AVMEDIA_TYPE_AUDIO;
    par->codec_id = AV_CODEC_ID_FLAC;
    par->sample_rate = 96000;
    av_channel_layout_default(&par->ch_layout, 2);
    par->bits_per_raw_sample = 24;
    const AudioStreamFormat fromPar = audioStreamFormatFromCodecpar(par);
    check(fromPar.codec == "FLAC" && fromPar.lossless && fromPar.sampleRate == 96000 && fromPar.channels == 2 &&
              fromPar.bitsPerSample == 24,
          "audioStreamFormatFromCodecpar reads a FLAC stream");
    check(formatAudioStreamLine(fromPar) == "FLAC" + dot + "24-bit / 96 kHz" + dot + "Stereo",
          "format line from codecpar: FLAC · 24-bit / 96 kHz · Stereo");
    par->codec_id = AV_CODEC_ID_MP3;
    par->bits_per_raw_sample = 0;
    par->bit_rate = 320000;
    par->sample_rate = 44100;
    const std::string mp3Line = formatAudioStreamLine(audioStreamFormatFromCodecpar(par));
    check(mp3Line == "MP3" + dot + "320 kbps" + dot + "Stereo",
          "format line from codecpar: MP3 · 320 kbps · Stereo (no sample rate for lossy)");
    // DTS carries both the LOSSY and the LOSSLESS codec flags: a DTS core shows its bitrate.
    par->codec_id = AV_CODEC_ID_DTS;
    par->bits_per_raw_sample = 24;
    par->bit_rate = 1536000;
    par->sample_rate = 48000;
    av_channel_layout_uninit(&par->ch_layout);
    av_channel_layout_default(&par->ch_layout, 6);
    const AudioStreamFormat dts = audioStreamFormatFromCodecpar(par);
    check(!dts.lossless, "audioStreamFormatFromCodecpar: DTS (lossy and lossless flags) is not lossless");
    check(formatAudioStreamLine(dts).find("1536 kbps") != std::string::npos &&
              formatAudioStreamLine(dts).find("24-bit") == std::string::npos,
          "format line from codecpar: DTS shows its bitrate, not a bit depth");
    avcodec_parameters_free(&par);
#endif
}

static void testFolderCover() {
    std::printf("== Stage 6: folder cover fallback\n");
    const std::string dir = g_dir + "/cover";
    fs::create_directories(dir);
    // Private / vault / http paths are refused outright.
    check(mediaPathPrivate(g_dir + "/cover/track.pvrv"), "mediaPathPrivate refuses .pvrv paths");
    check(mediaPathPrivate("https://example.com/t.mp3"), "mediaPathPrivate refuses http(s)");
    check(!mediaPathPrivate(dir + "/track.flac"), "mediaPathPrivate accepts a local track");
    check(folderCoverPath(g_dir + "/cover/track.pvrv").empty(), "folder cover: vault path refused");
    check(folderOfPath("/a/b/t.mp3") == "/a/b" && folderOfPath("/t.mp3") == "/" &&
              folderOfPath("smb://host/share/a/t.mp3") == "smb://host/share/a" &&
              folderOfPath("smb://host/t.mp3") == "smb://host",
          "folderOfPath: local, root and share URIs");

    if (!haveTool("ffmpeg")) {
        skip("ffmpeg CLI not available: skipping generated cover image checks");
        return;
    }
    // A track and a cover image (uppercase name: matched case-insensitively).
    const std::string track = dir + "/track.flac";
    if (!runCmd("ffmpeg -v error -y -f lavfi -i \"sine=frequency=440:duration=2\" -c:a flac \"" + track + "\"")) {
        skip("ffmpeg failed to encode the cover test track");
        return;
    }
    const std::string cover = dir + "/Cover.JPG";
    runCmd("ffmpeg -v error -y -f lavfi -i \"color=c=red:s=64x64\" -frames:v 1 \"" + cover + "\"");
    check(fs::exists(cover), "cover fixture image written");
    check(folderCoverPath(track) == cover, "folder cover found case-insensitively (Cover.JPG)");

    // Candidate priority: folder.jpg wins over album.jpg.
    const std::string dir2 = g_dir + "/cover2";
    fs::create_directories(dir2);
    fs::copy_file(track, dir2 + "/track.flac");
    runCmd("ffmpeg -v error -y -f lavfi -i \"color=c=blue:s=64x64\" -frames:v 1 \"" + dir2 + "/album.jpg\"");
    runCmd("ffmpeg -v error -y -f lavfi -i \"color=c=green:s=64x64\" -frames:v 1 \"" + dir2 + "/folder.jpg\"");
    check(folderCoverPath(dir2 + "/track.flac") == dir2 + "/folder.jpg",
          "folder cover: candidate priority (folder.jpg before album.jpg)");

    // A missing cover is looked up once per folder per session (negative cache).
    const std::string dir3 = g_dir + "/cover3";
    fs::create_directories(dir3);
    fs::copy_file(track, dir3 + "/track.flac");
    clearFolderCoverCache();
    check(folderCoverPath(dir3 + "/track.flac").empty(), "folder cover: none in an empty folder");
    runCmd("ffmpeg -v error -y -f lavfi -i \"color=c=red:s=64x64\" -frames:v 1 \"" + dir3 + "/cover.jpg\"");
    check(folderCoverPath(dir3 + "/track.flac").empty(),
          "folder cover: a missing file is not re-looked-up every track (session cache)");
    clearFolderCoverCache();
    check(folderCoverPath(dir3 + "/track.flac") == dir3 + "/cover.jpg",
          "folder cover: found again after the cache is cleared");

    // The image decodes off the frame thread.
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    check(decodeImageFile(cover, rgba, w, h) && !rgba.empty() && w > 0 && h > 0 &&
              rgba.size() == static_cast<size_t>(w) * h * 4,
          "decodeImageFile decodes a folder cover to RGBA");
    // A FIFO named like a cover is refused, not opened (open(2) would block the worker).
    {
        const std::string fifo = g_dir + "/cover/fifo-cover.jpg";
        mkfifo(fifo.c_str(), 0600);
        check(!decodeImageFile(fifo, rgba, w, h), "decodeImageFile refuses a FIFO");
        fs::remove(fifo);
    }

#ifdef PIXELVR_HAVE_PULSE
    // The opened track's card uses the folder cover (and differs from the placeholder).
    auto cardOf = [&](const std::string& path) {
        MediaEngine e;
        e.setAudioSinkForTest([](const int16_t*, size_t) {});
        if (!e.open(path)) return std::vector<uint8_t>();
        VideoFrame frame;
        std::vector<uint8_t> bytes;
        if (e.latestFrame(frame)) {
            bytes = frame.y;
            bytes.insert(bytes.end(), frame.uv.begin(), frame.uv.end());
        }
        e.close();
        return bytes;
    };
    const std::string dir4 = g_dir + "/cover4";
    fs::create_directories(dir4);
    fs::copy_file(track, dir4 + "/track.flac");  // no cover in this folder
    const std::vector<uint8_t> withCover = cardOf(track);
    const std::vector<uint8_t> withoutCover = cardOf(dir4 + "/track.flac");
    check(!withCover.empty() && !withoutCover.empty(), "stage 6: audio cards open headless");
    check(withCover != withoutCover, "stage 6: the folder cover changes the now-playing card");
#endif
}

static void testLrcParser() {
    std::printf("== Stage 6: LRC parser and lyric following\n");
    LyricsData d = parseLrc("[00:01.00]First line\n[00:02.50]Second line\n");
    check(d.available && d.synced && d.lines.size() == 2 && d.lines[0].time == 1.0 &&
              d.lines[0].text == "First line" && d.lines[1].time == 2.5,
          "LRC: basic stamped lines");
    d = parseLrc("[00:01.00][00:05.00]Repeated\n");
    check(d.synced && d.lines.size() == 2 && d.lines[0].text == "Repeated" && d.lines[1].time == 5.0,
          "LRC: several stamps on one line");
    d = parseLrc("[offset:+500]\n[00:01.00]A\n");
    check(d.synced && d.lines.size() == 1 && std::fabs(d.lines[0].time - 0.5) < 1e-9,
          "LRC: positive [offset:] shows the lines earlier (display = stamp - offset)");
    d = parseLrc("[offset:-1000]\n[00:01.00]A\n");
    check(d.synced && std::fabs(d.lines[0].time - 2.0) < 1e-9, "LRC: negative [offset:] shows them later");
    d = parseLrc("[ti:Title]\n[ar:Artist]\n[al:Album]\n[00:01.00]A\n");
    check(d.synced && d.lines.size() == 1, "LRC: metadata tags are ignored");
    d = parseLrc("[01:02]No fraction\n");
    check(d.synced && d.lines.size() == 1 && d.lines[0].time == 62.0, "LRC: [mm:ss] without a fraction");
    d = parseLrc("[00:01.5]Tenth\n[00:02.500]Millis\n");
    check(d.synced && d.lines.size() == 2 && std::fabs(d.lines[0].time - 1.5) < 1e-9 &&
              std::fabs(d.lines[1].time - 2.5) < 1e-9,
          "LRC: one digit is deciseconds, three are milliseconds");
    d = parseLrc("line one\nline two\n");
    check(d.available && !d.synced && d.plain.find("line one") != std::string::npos &&
              d.plain.find("line two") != std::string::npos,
          "LRC: no stamps at all is an unsynced block");
    d = parseLrc("[00:01.00]Synced\nunstamped tail\n");
    check(d.synced && d.lines.size() == 1, "LRC: unstamped lines are dropped when stamps exist");
    d = parseLrc("[aa:bb]not a stamp\n");
    check(d.available && !d.synced && d.plain.find("not a stamp") != std::string::npos,
          "LRC: a malformed bracket stays plain text");
    d = parseLrc("[00:01.00]Utf-8: \xC3\xA9\xC3\xA8\n");
    check(d.synced && d.lines[0].text.find("\xC3\xA9") != std::string::npos, "LRC: UTF-8 text survives");
    check(!parseLrc("").available && !parseLrc("[ti:Only metadata]\n").available,
          "LRC: empty input is not available");
    d = parseLrc("[00:05.00]Late\n[00:01.00]Early\n");
    check(d.synced && d.lines.size() == 2 && d.lines[0].time == 1.0, "LRC: lines are sorted by time");
    // Indented stamped lines (hand-edited files) keep their stamps.
    d = lyricsFromText("  [00:01.00]One\n\t[00:02.00]Two\n    [00:03.00]Three\n");
    check(d.synced && d.lines.size() == 3 && d.lines[0].text == "One" && d.lines[1].text == "Two" &&
              d.lines[2].time == 3.0,
          "LRC: indented stamped lines are all kept");
    d = parseLrc("[00:01.00]One\n  [00:02.00]Two\n");
    check(d.synced && d.lines.size() == 2 && d.lines[1].text == "Two",
          "LRC: an indented line among others is kept");
    d = lyricsFromText("plain\n  [00:02.00]Stamped later\n");
    check(d.synced && d.lines.size() == 1, "lyricsFromText: an indented stamp marks the text as LRC");

    // BOM and line endings (sidecar files come from many editors).
    d = parseLrc("\xEF\xBB\xBF" "[00:01.00]BOM line\n[00:02.00]Next\n");
    check(d.synced && d.lines.size() == 2 && d.lines[0].text == "BOM line" && d.lines[0].time == 1.0,
          "LRC: a UTF-8 BOM before the first stamp is stripped");
    d = parseLrc("[00:01.00]One\r[00:02.00]Two\r");
    check(d.synced && d.lines.size() == 2 && d.lines[0].text == "One" && d.lines[1].text == "Two",
          "LRC: CR-only line endings are normalised");
    d = parseLrc("[00:01.00]One\r\n[00:02.00]Two\r\n");
    check(d.synced && d.lines.size() == 2 && d.lines[0].text == "One" && d.lines[1].text == "Two",
          "LRC: CRLF line endings are normalised");
    check(lyricsFromText("\xEF\xBB\xBF" "[00:01.00]hi").synced,
          "lyricsFromText: a BOM does not hide the first stamp");
    {
        const LyricsData pb = lyricsFromText("\xEF\xBB\xBF" "hello\rworld\r\n");
        check(pb.available && !pb.synced && pb.plain == "hello\nworld",
              "lyricsFromText: a BOM is stripped and CR endings normalised in plain text");
    }

    // lyricsFromText: embedded tag text with or without stamps.
    check(lyricsFromText("plain text\nmore").available && !lyricsFromText("plain text").synced,
          "lyricsFromText: plain embedded text is unsynced");
    check(lyricsFromText("[00:01.00]hi").synced, "lyricsFromText: stamped embedded text is synced");
    check(!lyricsFromText("  ").available, "lyricsFromText: blank text is not available");

    // Following the audio clock.
    d = parseLrc("[00:01.00]A\n[00:02.50]B\n[00:04.00]C\n");
    check(activeLyricLine(d, 0.5) == -1 && activeLyricLine(d, 1.0) == 0 && activeLyricLine(d, 2.0) == 0 &&
              activeLyricLine(d, 2.5) == 1 && activeLyricLine(d, 99.0) == 2,
          "activeLyricLine follows the position across the stamps");
    LyricsData plain;
    plain.available = true;
    plain.plain = "x";
    check(activeLyricLine(plain, 1.0) == -1, "activeLyricLine: unsynced lyrics have no active line");

    // The synced-lyrics window sent to the renderer (built around the focused line, so a
    // manual scroll can never push the sent rows out of the panel).
    {
        int first = 0, last = 0, focus = 0;
        syncedLyricWindow(100, 50, 0, first, last, focus);
        check(focus == 50 && first == 38 && last == 78, "syncedLyricWindow centres the sounding line");
        syncedLyricWindow(100, 50, -20, first, last, focus);
        check(focus == 30 && first == 18 && last == 58, "syncedLyricWindow: stick up = earlier lines");
        // The scroll offset stops where the focus stops (no dead zone on the stick).
        int sc = 0;
        for (int i = 0; i < 80; ++i) sc = syncedLyricScrollAfter(60, 50, sc, 1);  // stick up
        check(sc == -50, "syncedLyricScrollAfter: stick up stops at the first line");
        check(syncedLyricScrollAfter(60, 50, sc, -1) == -49,
              "syncedLyricScrollAfter: the first step back down moves the focus at once");
        sc = 0;
        for (int i = 0; i < 80; ++i) sc = syncedLyricScrollAfter(60, 5, sc, -1);  // stick down
        check(sc == 54, "syncedLyricScrollAfter: stick down stops at the last line");
        check(syncedLyricScrollAfter(60, -1, 0, 3) == 0 && syncedLyricScrollAfter(0, 3, 7, 1) == 0,
              "syncedLyricScrollAfter: before the first stamp / no lines");
        syncedLyricWindow(100, 50, 20, first, last, focus);
        check(focus == 70 && first == 58 && last == 98, "syncedLyricWindow: stick down = later lines");
        syncedLyricWindow(100, 50, -1000, first, last, focus);
        check(focus == 0 && first == 0 && last == 40, "syncedLyricWindow reaches the first line");
        syncedLyricWindow(100, 50, 1000, first, last, focus);
        check(focus == 99 && first == 87 && last == 100, "syncedLyricWindow reaches the last line");
        syncedLyricWindow(100, -1, 0, first, last, focus);
        check(focus == 0 && first == 0, "syncedLyricWindow before the first stamp starts at the top");
        syncedLyricWindow(5, 2, 0, first, last, focus);
        check(focus == 2 && first == 0 && last == 5, "syncedLyricWindow on a short song");
        syncedLyricWindow(0, -1, 0, first, last, focus);
        check(first == 0 && last == 0 && focus == 0, "syncedLyricWindow with no lines");
        bool ok = true;
        for (int total : {1, 7, 40, 41, 100, 500}) {
            for (int active = -1; active < total; ++active) {
                for (int scroll = -600; scroll <= 600; scroll += 7) {
                    syncedLyricWindow(total, active, scroll, first, last, focus);
                    if (focus < first || focus >= last || first < 0 || last > total || last - first > 40) ok = false;
                }
            }
        }
        check(ok, "syncedLyricWindow keeps the focus inside the sent window at every scroll");
    }
}

static void testSidecarLyrics() {
    std::printf("== Stage 6: sidecar .lrc and embedded lyrics\n");
    const std::string dir = g_dir + "/lrc";
    fs::create_directories(dir);
    const std::string track = dir + "/song.flac";
    {
        std::ofstream f(track);
        f << "not really audio";
    }
    check(sidecarLrcPath(track).empty(), "sidecar .lrc: none next to the track");
    {
        std::ofstream f(dir + "/song.lrc");
        f << "[00:01.00]First\n[00:02.00]Second\n";
    }
    check(sidecarLrcPath(track).empty(),
          "sidecar .lrc: a missing file is not re-looked-up (folder listing cache)");
    clearLyricsCaches();
    check(sidecarLrcPath(track) == dir + "/song.lrc", "sidecar .lrc found after the cache is cleared");
    // Case-insensitive base name match.
    const std::string track2 = dir + "/Song2.flac";
    {
        std::ofstream f(track2);
        f << "x";
    }
    {
        std::ofstream f(dir + "/SONG2.LRC");
        f << "[00:01.00]Hi\n";
    }
    clearLyricsCaches();
    check(sidecarLrcPath(track2) == dir + "/SONG2.LRC", "sidecar .lrc: case-insensitive match");
    check(sidecarLrcPath(g_dir + "/lrc/song.pvrv").empty(), "sidecar .lrc: vault path refused");
    check(sidecarLrcPath("https://example.com/s.mp3").empty(), "sidecar .lrc: http(s) refused");

    std::string text;
    check(readSmallTextFile(dir + "/song.lrc", text) && text.find("First") != std::string::npos,
          "readSmallTextFile reads a local .lrc");
    check(!readSmallTextFile(dir + "/missing.lrc", text), "readSmallTextFile fails on a missing file");
    check(!readSmallTextFile(g_dir + "/lrc/song.pvrv", text), "readSmallTextFile refuses vault paths");
    // Capped at maxBytes (a huge file must not be slurped whole on the worker).
    {
        std::ofstream f(dir + "/big.lrc", std::ios::binary);
        for (int i = 0; i < 300; ++i) f << "[00:01.00]line number " << i << " with some padding text\n";
    }
    check(readSmallTextFile(dir + "/big.lrc", text, 1000) && text.size() == 1000,
          "readSmallTextFile caps the read at maxBytes");
    check(readSmallTextFile(dir + "/big.lrc", text) && text.find("line number 299") != std::string::npos,
          "readSmallTextFile reads a whole file that fits the cap");
    // A FIFO must be refused, not opened (it would block the worker until a writer appears).
    {
        const std::string fifo = dir + "/pipe.lrc";
        mkfifo(fifo.c_str(), 0600);
        check(!readSmallTextFile(fifo, text), "readSmallTextFile refuses a FIFO");
        fs::remove(fifo);
    }

#ifdef PIXELVR_HAVE_MEDIA
    if (!haveTool("ffmpeg")) {
        skip("ffmpeg CLI not available: skipping embedded-lyrics and engine checks");
        return;
    }
    // Embedded lyrics: a Vorbis comment (FLAC) and an ID3 USLT frame (MP3).
    const std::string flac = dir + "/embedded.flac";
    if (!runCmd("ffmpeg -v error -y -f lavfi -i \"sine=frequency=440:duration=2\" -c:a flac "
                "-metadata lyrics=\"[00:01.00]Embedded line\" \"" +
                flac + "\"")) {
        skip("ffmpeg failed to encode the embedded-lyrics fixture");
        return;
    }
    {
        AVFormatContext* fmt = nullptr;
        check(avformat_open_input(&fmt, flac.c_str(), nullptr, nullptr) >= 0 && fmt,
              "embedded lyrics: fixture opens");
        std::string embedded;
        if (fmt) {
            check(readEmbeddedLyrics(fmt, embedded) && embedded.find("Embedded line") != std::string::npos,
                  "embedded lyrics: Vorbis LYRICS read through FFmpeg metadata");
            avformat_close_input(&fmt);
        }
    }
    // ID3 USLT: craft the tag in front of a generated MP3 (FFmpeg exposes it as lyrics-<lang>).
    const std::string mp3 = dir + "/uslt.mp3";
    runCmd("ffmpeg -v error -y -f lavfi -i \"sine=frequency=440:duration=2\" -c:a libmp3lame \"" + mp3 + "\"");
    {
        std::ifstream in(mp3, std::ios::binary);
        std::vector<char> body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::size_t at = 0;
        if (body.size() > 10 && std::memcmp(body.data(), "ID3", 3) == 0) {
            const std::size_t size = ((body[6] & 0x7f) << 21) | ((body[7] & 0x7f) << 14) |
                                     ((body[8] & 0x7f) << 7) | (body[9] & 0x7f);
            at = 10 + size;
        }
        const std::string usltText = "USLT line one\nUSLT line two";
        std::string payload;
        payload.push_back('\0');  // encoding: ISO-8859-1
        payload += "eng";
        payload.push_back('\0');  // empty descriptor
        payload += usltText;
        std::string frame = "USLT";
        const uint32_t sz = static_cast<uint32_t>(payload.size());
        frame.push_back(static_cast<char>((sz >> 24) & 0xff));
        frame.push_back(static_cast<char>((sz >> 16) & 0xff));
        frame.push_back(static_cast<char>((sz >> 8) & 0xff));
        frame.push_back(static_cast<char>(sz & 0xff));
        frame.push_back('\0');
        frame.push_back('\0');
        frame += payload;
        const uint32_t tagSize = static_cast<uint32_t>(frame.size());
        std::string tag = "ID3";
        tag.push_back('\x03');
        tag.push_back('\0');
        tag.push_back('\0');
        tag.push_back(static_cast<char>((tagSize >> 21) & 0x7f));
        tag.push_back(static_cast<char>((tagSize >> 14) & 0x7f));
        tag.push_back(static_cast<char>((tagSize >> 7) & 0x7f));
        tag.push_back(static_cast<char>(tagSize & 0x7f));
        tag += frame;
        const std::string usltFile = dir + "/uslt_tagged.mp3";
        std::ofstream out(usltFile, std::ios::binary);
        out.write(tag.data(), static_cast<std::streamsize>(tag.size()));
        out.write(body.data() + at, static_cast<std::streamsize>(body.size() - at));
        out.close();
        AVFormatContext* fmt = nullptr;
        if (avformat_open_input(&fmt, usltFile.c_str(), nullptr, nullptr) >= 0 && fmt) {
            std::string embedded;
            check(readEmbeddedLyrics(fmt, embedded) && embedded.find("USLT line one") != std::string::npos &&
                      embedded.find("USLT line two") != std::string::npos,
                  "embedded lyrics: ID3 USLT read as lyrics-<lang>");
            avformat_close_input(&fmt);
        } else {
            check(false, "embedded lyrics: USLT fixture opens");
        }
    }

#ifdef PIXELVR_HAVE_PULSE
    // The engine surfaces sidecar lyrics and carries them to the app (takeLyrics).
    {
        MediaEngine e;
        e.setAudioSinkForTest([](const int16_t*, size_t) {});
        check(e.open(flac), "stage 6: engine opens the embedded-lyrics track");
        uint64_t seen = 0;
        LyricsData out;
        check(e.takeLyrics(seen, out) && out.available && out.synced && out.lines.size() == 1 &&
                  out.lines[0].text.find("Embedded line") != std::string::npos,
              "stage 6: takeLyrics returns the embedded synced lyrics");
        check(!e.takeLyrics(seen, out), "stage 6: takeLyrics is quiet when nothing changed");
        e.close();
    }
    {
        // A local sidecar .lrc next to a track without embedded lyrics.
        const std::string plain = dir + "/sidecar.flac";
        runCmd("ffmpeg -v error -y -f lavfi -i \"sine=frequency=440:duration=2\" -c:a flac \"" + plain + "\"");
        {
            std::ofstream f(dir + "/sidecar.lrc");
            f << "[00:01.00]Side line\n";
        }
        clearLyricsCaches();
        MediaEngine e;
        e.setAudioSinkForTest([](const int16_t*, size_t) {});
        check(e.open(plain), "stage 6: engine opens the sidecar track");
        uint64_t seen = 0;
        LyricsData out;
        check(e.takeLyrics(seen, out) && out.available && out.synced && !out.lines.empty() &&
                  out.lines[0].text == "Side line",
              "stage 6: takeLyrics returns the sidecar .lrc lyrics");
        e.close();
    }
    {
        // No lyrics anywhere: one empty update, then quiet.
        const std::string bare = dir + "/bare.flac";
        runCmd("ffmpeg -v error -y -f lavfi -i \"sine=frequency=440:duration=2\" -c:a flac \"" + bare + "\"");
        clearLyricsCaches();
        MediaEngine e;
        e.setAudioSinkForTest([](const int16_t*, size_t) {});
        check(e.open(bare), "stage 6: engine opens the bare track");
        uint64_t seen = 0;
        LyricsData out;
        check(e.takeLyrics(seen, out) && !out.available, "stage 6: a track without lyrics reports none once");
        check(!e.takeLyrics(seen, out), "stage 6: no repeated empty lyric updates");
        e.close();
    }
#endif
#endif
}

static void testLyricsTabLayout() {
    std::printf("== Stage 6: Queue / Lyrics tabs and format line layout\n");
    for (float scale : {0.85f, 0.90f, 1.05f, 1.20f, 1.40f, 1.60f, 1.75f}) {
        const MusicViewLayout l = computeMusicViewLayout(scale);
        if (l.mode == MusicViewMode::CoverOnly) continue;
        const float panelLeft = l.panelCx - l.panelHw;
        const float panelRight = l.panelCx + l.panelHw;
        const bool tabsOk = l.tabW > 0.0f && l.tabQueueCx - 0.5f * l.tabW >= panelLeft &&
                            l.tabLyricsCx + 0.5f * l.tabW <= panelRight &&
                            l.tabQueueCx < l.tabLyricsCx &&
                            std::fabs(l.tabY - l.headerY) < 1e-4f;
        // The tabs never overlap the save buttons on the right.
        const bool noOverlap = l.tabLyricsCx + 0.5f * l.tabW < l.saveLeft() - 0.01f;
        // The header text (playlist title, queue info, lyrics status) keeps its room between the
        // tabs and both Save buttons (renderer: tab right + 0.03 .. saveLeft - 0.035).
        const float headerSpan = (l.saveLeft() - 0.035f) - (l.tabLyricsCx + 0.5f * l.tabW + 0.03f);
        const bool headerRoom = headerSpan >= MusicViewLayout::kHeaderTextMinW - 1e-4f;
        if (!tabsOk || !noOverlap || !headerRoom) {
            check(false, "stage 6: tab geometry at Text Size " + std::to_string(scale));
            return;
        }
        // The format line, when shown, sits inside the left column under the album / artist.
        if (l.showFormat) {
            const float top = l.infoFormatY + 0.5f * l.infoFormatH;
            const float bot = l.infoFormatY - 0.5f * l.infoFormatH;
            const float coverBottom = music::kCoverCy - music::kCoverHalf;
            const bool fits = l.infoFormatH > 0.0f && bot >= -0.85f && top <= coverBottom - 0.01f;
            const bool below = l.mode != MusicViewMode::Full ||
                               top < l.infoAlbumY - 0.5f * l.infoAlbumH + 1e-4f;
            if (!fits || !below) {
                check(false, "stage 6: format line bounds at Text Size " + std::to_string(scale));
                return;
            }
        }
    }
    check(true, "stage 6: tabs and format line fit at every Text Size");
    // The same on a small, far screen (the angular floor makes the text large).
    for (float scale : {0.85f, 1.20f, 1.75f}) {
        for (float dist : {3.0f, 6.0f, 12.0f}) {
            const MusicViewLayout l = computeMusicViewLayout(1.0f, dist, scale, nullptr);
            if (l.mode == MusicViewMode::CoverOnly) continue;
            const float headerSpan = (l.saveLeft() - 0.035f) - (l.tabLyricsCx + 0.5f * l.tabW + 0.03f);
            if (headerSpan < MusicViewLayout::kHeaderTextMinW - 1e-4f || l.tabW < MusicViewLayout::kTabMinW - 1e-4f) {
                check(false, "stage 6: header text room on a far screen at Text Size " + std::to_string(scale));
                return;
            }
        }
    }
    check(true, "stage 6: the header text keeps its room next to the tabs at large text");

    // Hit tests: the tabs, and the lyricsTab mode disabling queue rows and save buttons.
    const MusicViewLayout l = computeMusicViewLayout(1.20f);
    if (l.mode == MusicViewMode::CoverOnly) {
        skip("stage 6: default layout is CoverOnly here, tab hit test skipped");
        return;
    }
    check(hitTestMusicView(l, l.tabQueueCx, l.tabY, 0, 5, false, false) == kMusicHitTabQueue,
          "stage 6: the Queue tab is hit");
    check(hitTestMusicView(l, l.tabLyricsCx, l.tabY, 0, 5, false, false) == kMusicHitTabLyrics,
          "stage 6: the Lyrics tab is hit");
    float rcx = 0.0f, rcy = 0.0f, rhw = 0.0f, rhh = 0.0f;
    l.rowRect(0, rcx, rcy, rhw, rhh);
    check(hitTestMusicView(l, rcx, rcy, 0, 5, false, false) == 0, "stage 6: a queue row is hit on the Queue tab");
    check(hitTestMusicView(l, rcx, rcy, 0, 5, false, true) == kMusicHitList,
          "stage 6: rows are not hit on the Lyrics tab");
    check(hitTestMusicView(l, l.saveNewLeft() + 0.5f * l.saveNewWidth(), l.headerY, 0, 5, false, false) ==
              kMusicHitSaveNewPlaylist,
          "stage 6: the save button is hit on the Queue tab");
    check(hitTestMusicView(l, l.saveNewLeft() + 0.5f * l.saveNewWidth(), l.headerY, 0, 5, false, true) ==
              kMusicHitList,
          "stage 6: the save button is not hit on the Lyrics tab");
    check(hitTestMusicView(l, l.tabLyricsCx, l.tabY, 0, 5, false, true) == kMusicHitTabLyrics,
          "stage 6: the tabs stay active on the Lyrics tab");
}

// Stage S2: the music side panel's layout (panel-local metres) and its hit test.
static void testMusicPanelLayout() {
    std::printf("== Music side panel layout / hit test\n");
    namespace dl = pixelvr::dock;
    const float tsList[] = {0.85f, 1.0f, 1.2f, 1.5f, 1.75f};
    const float distList[] = {1.2f, 1.9f, 3.5f};
    for (float ts : tsList) {
        for (float dist : distList) {
            char tag[64];
            std::snprintf(tag, sizeof(tag), " (ts %.2f, %.1f m)", ts, dist);
            const MusicPanelLayout p = computeMusicPanelLayout(dist, ts);
            const float eps = 1e-4f;
            // Header: tabs and buttons inside the panel, side by side, no overlaps.
            bool headerOk = p.headerY + p.tabHh <= p.hh + eps && p.headerY - p.tabHh > 0.0f;
            for (int i = 0; i < 3; ++i) {
                headerOk = headerOk && p.tabL[i] >= -p.hw && p.tabR[i] <= p.headerBtnX[0] - p.headerBtnR;
                if (i > 0) headerOk = headerOk && p.tabL[i] >= p.tabR[i - 1] - eps;
            }
            for (int i = 0; i < 3; ++i) {
                headerOk = headerOk && p.headerBtnX[i] + p.headerBtnR <= p.hw + eps;
                if (i > 0) headerOk = headerOk && p.headerBtnX[i] - p.headerBtnR >= p.headerBtnX[i - 1] + p.headerBtnR;
            }
            check(headerOk, std::string("panel header: tabs and Pin / Maximize / Close fit without overlaps") + tag);
            // Now Playing: cover, text lines, progress, times, transport, volume stacked top to bottom.
            const float headerBottom = p.headerY - p.tabHh;
            float y = p.coverCy + p.coverHalf;
            bool stackOk = y <= headerBottom - 0.010f && p.coverHalf >= 0.090f - eps && p.coverHalf <= p.hw;
            y = p.coverBottom();
            auto line = [&](float cy, float h) {
                if (h <= 0.0f) return;
                stackOk = stackOk && cy + 0.5f * h <= y + eps;
                y = cy - 0.5f * h;
            };
            line(p.titleY, p.titleH);
            line(p.artistY, p.artistH);
            line(p.albumY, p.albumH);
            line(p.formatY, p.formatH);
            stackOk = stackOk && p.progressY + p.progressHitHh <= y + eps;
            stackOk = stackOk && p.timesY + 0.5f * p.timesH <= p.progressY - p.progressHh + eps;
            stackOk = stackOk && p.transportY + p.playR <= p.timesY - 0.5f * p.timesH + 0.012f;
            stackOk = stackOk && p.volumeY + p.volumeHh <= p.transportY - p.playR + 0.012f;
            stackOk = stackOk && p.volumeY - p.volumeHh >= -p.hh;
            check(stackOk, std::string("Now Playing: cover, title, artist, progress, times, transport, volume stacked inside") + tag);
            check(p.titleH > 0.0f && p.artistH > 0.0f, std::string("Now Playing: title and artist always shown") + tag);
            // Targets: at least the dock's minimum (3.6 cm buttons, 5 mm bars with a wide hit band).
            check(p.transportHitR >= 0.036f && p.playHitR >= p.transportHitR && p.headerBtnHitR >= 0.030f &&
                      p.progressHitHh >= 0.020f && p.volumeHh >= 0.020f && p.tabHh + p.tabHitPad >= 0.030f,
                  std::string("panel targets keep their minimum size") + tag);
            // Queue / Lyrics: the music view's queue body at half scale, inside the panel, under the header.
            const MusicViewLayout& l = p.list;
            const float u = kMusicPanelUnit;
            const bool listInside = l.showQueuePanel && l.tabW <= 0.0f &&
                                    (l.panelCy + l.panelHh) * u <= headerBottom + eps &&
                                    (l.panelCy - l.panelHh) * u >= -p.hh - eps && (l.panelCx + l.panelHw) * u <= p.hw + eps &&
                                    (l.panelCx - l.panelHw) * u >= -p.hw - eps;
            check(listInside, std::string("Queue / Lyrics body inside the panel, below its header (no tabs of its own)") + tag);
            check(l.visibleRows >= 4, std::string("Queue tab shows at least 4 rows") + tag);
            // Hit ids at the centres of every control, per tab.
            bool hitsOk = true;
            const int tabIds[3] = {kMusicHitPanelTabNow, kMusicHitPanelTabQueue, kMusicHitPanelTabLyrics};
            const int headIds[3] = {kMusicHitPanelPin, kMusicHitPanelMaximize, kMusicHitPanelClose};
            for (int t = 0; t < 3; ++t) {
                const MusicPanelTab tab = static_cast<MusicPanelTab>(t);
                for (int i = 0; i < 3; ++i) {
                    hitsOk = hitsOk && hitTestMusicPanel(p, tab, p.tabCx(i), p.headerY, 0, 10, false) == tabIds[i];
                    hitsOk = hitsOk && hitTestMusicPanel(p, tab, p.headerBtnX[i], p.headerY, 0, 10, false) == headIds[i];
                    // (the tab edges touch: either neighbour, never the bare panel)
                    hitsOk = hitsOk && hitTestMusicPanel(p, tab, p.tabL[i] + 0.001f, p.headerY + p.tabHh, 0, 10, false) == tabIds[i];
                }
                hitsOk = hitsOk && hitTestMusicPanel(p, tab, p.hw + 0.01f, 0.0f, 0, 10, false) == kMusicHitNone;
                hitsOk = hitsOk && hitTestMusicPanel(p, tab, 0.0f, p.hh + 0.01f, 0, 10, false) == kMusicHitNone;
                hitsOk = hitsOk && hitTestMusicPanel(p, tab, p.hw - 0.002f, -p.hh + 0.002f, 0, 10, false) == kMusicHitPanelBody;
            }
            const MusicPanelTab now = MusicPanelTab::Now;
            const int trIds[5] = {kMusicHitPanelRepeat, kMusicHitPanelPrevious, kMusicHitPanelPlay, kMusicHitPanelNext,
                                  kMusicHitPanelShuffle};
            for (int i = 0; i < 5; ++i) {
                hitsOk = hitsOk && hitTestMusicPanel(p, now, p.transportX[i], p.transportY, 0, 10, false) == trIds[i];
            }
            hitsOk = hitsOk && hitTestMusicPanel(p, now, 0.0f, p.progressY, 0, 10, false) == kMusicHitPanelProgress;
            hitsOk = hitsOk && hitTestMusicPanel(p, now, -p.progressHw, p.progressY + 0.015f, 0, 10, false) == kMusicHitPanelProgress;
            hitsOk = hitsOk && hitTestMusicPanel(p, now, 0.5f * (p.volumeBarL() + p.volumeBarR()), p.volumeY, 0, 10, false) ==
                                   kMusicHitPanelVolume;
            hitsOk = hitsOk && hitTestMusicPanel(p, now, -p.volumeHw + 0.5f * p.muteW, p.volumeY, 0, 10, false) ==
                                   kMusicHitPanelMute;
            hitsOk = hitsOk && hitTestMusicPanel(p, now, 0.0f, p.coverCy, 0, 10, false) == kMusicHitPanelBody;
            // Queue: the first row's centre is that row (in panel metres); Lyrics: the body is the list.
            float rcx = 0, rcy = 0, rhw = 0, rhh = 0;
            if (l.rowRect(0, rcx, rcy, rhw, rhh)) {
                hitsOk = hitsOk && hitTestMusicPanel(p, MusicPanelTab::Queue, (rcx - 0.5f * rhw) * u, rcy * u, 5, 10, false) == 5;
                hitsOk = hitsOk && hitTestMusicPanel(p, MusicPanelTab::Lyrics, rcx * u, rcy * u, 5, 10, false) == kMusicHitList;
            } else {
                hitsOk = false;
            }
            check(hitsOk, std::string("panel hit ids: header per tab, transport / bars on Now Playing, rows on Queue") + tag);
            check(std::fabs(musicPanelProgressAt(p, -p.progressHw)) < 1e-4f &&
                      std::fabs(musicPanelProgressAt(p, p.progressHw) - 1.0f) < 1e-4f &&
                      std::fabs(musicPanelVolumeAt(p, p.volumeBarR()) - 1.0f) < 1e-4f &&
                      musicPanelVolumeAt(p, p.volumeBarL() - 0.05f) == 0.0f,
                  std::string("progress / volume bars map their ends to 0 and 1") + tag);
        }
    }
    // The panel's size is the layout's, its bottom the dock outline's (with and without the screen row).
    for (int row = 0; row < 2; ++row) {
        const dl::Rect r = dl::musicPanelRect(row != 0);
        check(std::fabs(r.bottom() - dl::dockOutlineBottom(row != 0, true)) < 1e-5f &&
                  std::fabs(r.hw - kMusicPanelHalfW) < 1e-5f && std::fabs(r.hh - kMusicPanelHalfH) < 1e-5f &&
                  r.left() >= dl::kDockHalfW + dl::kMusicPanelGap - 1e-5f,
              std::string("panel rect: right of the dock, its bottom on the dock outline's") +
                  (row ? " (screen row on)" : " (no screen row)"));
    }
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
    testMusicDock();
    testMusicStripMode();
    testMusicMinimizeButton();
    testBackgroundMusicPolicy();
    testMusicUiTransitions();
    testBackgroundOpenQueuePlans();
    testPreviousTrackRule();
    testBumperTapGate();
    testMusicQueueScrollGate();
    testButtonLabelsMusic();
    testMusicViewLayout();
    testMusicViewAdaptive();
    testSettingsRoundTrip(home);
    testPlaylistStage3(home);
    testPlaylistLinks(home);
    MusicAppTest::run(home);
    MusicAppTest::background(home);
    testGaplessPlan();
#ifdef PIXELVR_HAVE_PULSE
    testGaplessSplice();
#endif
    testFormatLine();
    testFolderCover();
    testLrcParser();
    testSidecarLyrics();
    testLyricsTabLayout();
    testMusicPanelLayout();

    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return failures == 0 ? 0 : 1;
}
