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
#include "app/music_row_covers.hpp"
#include "gfx/dock_layout.hpp"
#include "gfx/hub_strip.hpp"
#include "app/playlist_store.hpp"
#include "app/vault_manager.hpp"
#include "media/cover_art.hpp"
#include "media/folder_cover.hpp"
#include "media/folder_scan.hpp"
#include "media/lyrics.hpp"
#include "media/lyrics_online.hpp"
#include "media/media_engine.hpp"
#include "media/stereo_detect.hpp"
#include "util/logging.hpp"
#include "net/remote_fs.hpp"
#include "ui/browser.hpp"
#include "ui/button_labels.hpp"
#include "ui/laser_focus.hpp"
#include "ui/settings_menu.hpp"
#include "util/media_files.hpp"
#include "util/vr_names.hpp"

#ifdef PIXELVR_HAVE_MEDIA
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/spherical.h>
#include <libavutil/stereo3d.h>
}
#endif

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <functional>
#include <memory>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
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
#include <tuple>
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

    // The rule the player asks: a stream that has its cushion does not hold a lookup up, one without does.
    {
        const std::string uri = "smb://nas/a/1.mp3";
        const bool idle = !netplay::backgroundShareLookupShouldWait(uri) && !musicRemoteProbeShouldWait(uri);
        netplay::streamOpened();
        const bool opening = netplay::backgroundShareLookupShouldWait(uri) && musicRemoteProbeShouldWait(uri);
        netplay::cushionOn();
        const bool cushioned = !netplay::backgroundShareLookupShouldWait(uri) && !musicRemoteProbeShouldWait(uri) && netplay::busy();
        netplay::streamOpened();  // (a second one opens)
        const bool second = netplay::backgroundShareLookupShouldWait(uri);
        netplay::streamClosed();
        netplay::cushionOff();
        const bool low = netplay::backgroundShareLookupShouldWait(uri);
        netplay::streamClosed();
        check(idle && opening && cushioned && second && low && !netplay::backgroundShareLookupShouldWait(uri),
              "share lookups wait while any stream lacks its cushion, not while all have one");
        // A server that did not answer is left alone beside a playing stream, and only then.
        netplay::smbServerSilent("smb://user@NAS:445/a/1.mp3");
        const bool alone = !netplay::backgroundShareLookupShouldWait("smb://nas:445/b/2.mp3");
        netplay::streamOpened();
        netplay::cushionOn();
        const bool quiet = netplay::backgroundShareLookupShouldWait("smb://nas:445/b/2.mp3") && musicRemoteProbeShouldWait("smb://nas:445/b/2.mp3");
        const bool others = !netplay::backgroundShareLookupShouldWait("smb://other/b/2.mp3") && !netplay::backgroundShareLookupShouldWait("sftp://nas:445/b/2.mp3");
        netplay::smbServerAnswered("smb://nas:445/c");
        const bool back = !netplay::backgroundShareLookupShouldWait("smb://nas:445/b/2.mp3");
        netplay::cushionOff();
        netplay::streamClosed();
        check(alone && quiet && others && back, "a silent SMB server is left alone beside a playing stream, others are not");
    }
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

// The music screen's "Minimize" pill (back to the side panel): the top bar's right end, labelled; its place
// is the pill's alone (no tab, transport, card or cover), and only when the screen can minimize (vault music on a
// screen has none).
static void testMusicMinimizeButton() {
    std::printf("== Music screen Minimize pill\n");
    bool ok = true, clear = true, gone = true;
    for (const float ts : {0.85f, 1.0f, 1.2f, 1.4f, 1.75f}) {
        const MusicViewLayout full = computeMusicViewLayout(ts);
        const MusicViewLayout small = computeMusicViewLayout(0.6f, 3.0f, ts);
        for (const MusicViewLayout* l : {&full, &small}) {
            const MusicScreenLayout& S = l->scr;
            const MusicQueueState qs{9, 0, true, 0};
            for (int t = 0; t < 3; ++t) {
                const MusicPanelTab tab = static_cast<MusicPanelTab>(t);
                ok = ok && hitTestMusicScreen(*l, S.minCx, S.barY, qs, true, tab, true, false) == kMusicHitMinimize;
                ok = ok && hitTestMusicScreen(*l, S.minL() + 0.005f, S.barY + 0.8f * S.barHh, qs, true, tab, true,
                                              false) == kMusicHitMinimize;
                clear = clear && hitTestMusicScreen(*l, S.minL() - 0.01f, S.barY, qs, true, tab, true, false) !=
                                     kMusicHitMinimize;
                clear = clear && hitTestMusicScreen(*l, S.minCx, S.barY - S.barHh - 0.01f, qs, true, tab, true,
                                                    false) != kMusicHitMinimize;
                gone = gone && hitTestMusicScreen(*l, S.minCx, S.barY, qs, true, tab, false, false) == kMusicHitNone;
            }
            ok = ok && S.minCx + S.minHw <= 1.5f + 1e-4f && S.barY + S.barHh <= 0.9f && S.minL() > S.tabR[2];
        }
    }
    check(ok, "Minimize: the labelled pill at the top bar's right end takes the laser, on every tab and Text Size");
    check(clear, "Minimize: nothing beside or under the pill is Minimize");
    check(gone, "Minimize: a screen that cannot minimize (vault music) has no Minimize target");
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
                if (r.event == E::DockFaded) visible = visible && pin != 0;
                // (After the hub a panel that is out slides out again.)
                const bool animate = (r.event == E::HubClosed && t.state == S::Panel) ||
                                     (t.state != states[i] &&
                                     ((t.state == S::Panel && states[i] != S::Screen) ||
                                      (t.state == S::Strip && states[i] == S::Panel) ||
                                      (r.event == E::Minimize && t.state == S::Panel)));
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
    check(planMusicUiTransition(MusicUiState::Panel, MusicUiEvent::HubClosed, false).animate &&
              !planMusicUiTransition(MusicUiState::Strip, MusicUiEvent::HubClosed, false).animate,
          "after the hub a popped-out panel slides out again (a pushed-in one stays in)");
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

// The music-only dock (background music, no screen): the same controls, without the screen's size and distance.
static void testButtonLabelsMusicOnly() {
    std::printf("== Floating button labels in the music-only dock\n");
    ButtonLabelState s;
    s.context = ButtonLabelState::Context::Watching;
    s.mediaOpen = s.music = s.musicOnly = true;
    check(buttonLabelText(InputAction::Previous, s) == "Previous Track" && buttonLabelText(InputAction::Next, s) == "Next Track" &&
              buttonLabelText(InputAction::StickLeft, s) == "Skip 30 s" && buttonLabelText(InputAction::StickRight, s).empty() &&
              buttonLabelText(InputAction::DpadLeft, s) == "\xE2\x80\x93" "10 s" && buttonLabelText(InputAction::DpadUp, s) == "Volume +" &&
              buttonLabelText(InputAction::PlayOk, s) == "Play / Pause",
          "bumpers: tracks, left stick: 30 s, D-pad: 10 s / volume, A: play / pause; no size or distance");
    const bool none = buttonLabelText(InputAction::Options, s).empty();
    s.lookAround = true;
    ButtonLabelState menus = s;
    menus.context = ButtonLabelState::Context::Menus;
    check(none && buttonLabelText(InputAction::Options, s) == "Passthrough" && buttonLabelText(InputAction::Options, menus).empty(),
          "Options: Passthrough while something plays and the button is on; in the menus its own meaning");
    s.nextHeld = s.panShift = true;
    check(buttonLabelText(InputAction::Next, s) == "Shift" && buttonLabelText(InputAction::StickLeft, s).empty(),
          "a held bumper is only the one-hand shift there");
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

    // 2. The class from N = 1.8 / ell: shrinking the screen (or moving away) steps Wide -> Medium -> Small ->
    // Tiny, never back; growing it again restores Wide; the angle floor holds everywhere.
    {
        bool seen[4] = {false, false, false, false};
        bool monotonic = true;
        int prev = 0;
        MusicViewAdaptiveState st;
        for (int step = 0; step <= 80; ++step) {
            const float hM = 1.80f - (1.80f - 0.40f) * (static_cast<float>(step) / 80.0f);
            const MusicViewLayout l = computeMusicViewLayout(hM, 3.0f, 1.20f, &st);
            st = l.adaptiveState();
            const int c = static_cast<int>(l.cls);
            if (c < prev) monotonic = false;
            prev = c;
            seen[c] = true;
        }
        check(seen[0] && seen[1] && seen[2] && seen[3] && monotonic,
              "shrinking height steps Wide -> Medium -> Small -> Tiny monotonically");
        bool farSeen[4] = {false, false, false, false};
        MusicViewAdaptiveState stFar;
        for (int step = 0; step <= 80; ++step) {
            const float dM = 1.5f + (14.0f - 1.5f) * (static_cast<float>(step) / 80.0f);
            const MusicViewLayout l = computeMusicViewLayout(1.80f, dM, 1.20f, &stFar);
            stFar = l.adaptiveState();
            farSeen[static_cast<int>(l.cls)] = true;
        }
        check(farSeen[0] && farSeen[1] && farSeen[2] && farSeen[3], "increasing distance steps through all four classes");
        MusicViewLayout up;
        for (int step = 0; step <= 80; ++step) {
            const float hM = 0.40f + (1.80f - 0.40f) * (static_cast<float>(step) / 80.0f);
            up = computeMusicViewLayout(hM, 3.0f, 1.20f, &st);
            st = up.adaptiveState();
        }
        check(up.cls == MusicScreenClass::Wide, "growing back to 1.80 m restores Wide");
        const MusicViewAdaptiveState tinyState{MusicScreenClass::Tiny, true};
        check(computeMusicViewLayout(1.80f, 3.0f, 1.20f, &tinyState).cls == MusicScreenClass::Wide,
              "jumping from Tiny straight to full size restores Wide");
        bool angleOk = true;
        for (float ts : {0.85f, 1.0f, 1.2f, 1.4f, 1.6f, 1.75f}) {
            for (float hM : {0.5f, 0.63f, 0.8f, 1.0f, 1.3f, 1.8f, 2.7f}) {
                for (float dM : {1.5f, 2.5f, 3.0f, 4.0f, 6.0f, 8.0f}) {
                    const MusicViewLayout l = computeMusicViewLayout(hM, dM, ts, nullptr);
                    const float deg = musicModelHeightToAngleDeg(l.effectiveBodyH, hM, dM);
                    const float tdeg = musicModelHeightToAngleDeg(l.minTarget, hM, dM);
                    if (deg + 0.01f < kMusicMinBodyAngleDeg * ts || std::fabs(tdeg - 1.6f) > 0.01f) angleOk = false;
                }
            }
        }
        check(angleOk, "the body line stays >= kMusicMinBodyAngleDeg * Text Size; the minimum target is 1.6 degrees");
    }
    // 3. Hysteresis: +-3 % jitter around every class boundary never flips the class; a smaller class is taken at
    // once, a roomier one needs N 8 % past its threshold.
    {
        bool stable = true;
        for (float n : {kMusicClassWideN, kMusicClassMediumN, kMusicClassSmallN}) {
            const float ell = kMusicScreenModelH / (n * 0.995f);
            MusicScreenClass c = musicScreenClassFor(ell, nullptr);
            for (float f : {1.00f, 0.97f, 1.03f, 0.98f, 1.02f, 0.97f, 1.0f}) {
                const MusicScreenClass next = musicScreenClassFor(ell * f, &c);
                if (next != c) stable = false;
                c = next;
            }
        }
        check(stable, "8 % hysteresis: +-3 % jitter at each class boundary keeps the class");
        const MusicScreenClass medium = MusicScreenClass::Medium;
        check(musicScreenClassFor(kMusicScreenModelH / 25.0f, &medium) == MusicScreenClass::Medium &&
                  musicScreenClassFor(kMusicScreenModelH / 26.5f, &medium) == MusicScreenClass::Wide &&
                  musicScreenClassFor(kMusicScreenModelH / 14.9f, &medium) == MusicScreenClass::Small,
              "hysteresis: Medium -> Wide only past N 25.9; Medium -> Small at once below 15");
    }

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

    // The music side panel's pin (stage S3). Its tab is no longer saved (2026-12-22: new music starts on the
    // Queue); a file that still has it loads as any other.
    {
        SettingsMenu s;
        check(!s.musicPanelPin(), "the side panel defaults to not pinned");
        s.setMusicPanelPin(true);
    }
    {
        std::ifstream f(conf);
        std::string contents((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        check(contents.find("music_panel_tab") == std::string::npos && contents.find("music_panel_pin=1") != std::string::npos,
              "settings.conf writes music_panel_pin=1 and no music_panel_tab");
    }
    {
        SettingsMenu s;
        check(s.musicPanelPin(), "reloading restores the pin");
        s.setMusicPanelPin(false);
    }
    {
        std::ofstream f(conf);
        f << "music_shuffle=1\nmusic_panel_tab=lyrics\nmusic_panel_pin=true\nmusic_repeat=2\n";
    }
    {
        SettingsMenu s;
        check(s.musicShuffle() && s.musicPanelPin() && s.musicRepeat() == 2,
              "an old settings file with music_panel_tab loads: the settings around it are taken");
        s.setMusicShuffle(false);
        s.setMusicRepeat(0);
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
    {
        // The row edit buttons and Save / Save as new... on a maximized screen's queue (hitTestMusicQueue).
        const MusicViewLayout ml = computeMusicViewLayout(1.0f);
        const MusicQueueLayout& L = ml.scr.queue;
        const MusicQueueState qs{3, 0, false, 0};
        float rowCy = 0.0f;
        int rowIdx = -1;
        for (const MusicQueuePlaced& pl : placeMusicQueue(L, qs)) {
            if (musicQueueItemIsRow(pl.kind) && rowIdx < 0) {
                rowCy = pl.cy;
                rowIdx = pl.index;
            }
        }
        int decodedRow = -1, decodedAction = -1;
        check(rowIdx >= 0 && hitTestMusicQueue(L, qs, L.editX[0], rowCy, false) == musicQueueEditHit(rowIdx, 0) &&
                  decodeMusicQueueEditHit(musicQueueEditHit(4, 2), decodedRow, decodedAction) && decodedRow == 4 &&
                  decodedAction == 2,
              "music queue row edit controls hit-test and decode to stable row/action ids");
        const float saveX = 0.5f * (L.saveL + L.saveR), newX = 0.5f * (L.saveNewL + L.saveNewR);
        check(hitTestMusicQueue(L, qs, saveX, L.footerY, true) == kMusicHitSavePlaylist &&
                  hitTestMusicQueue(L, qs, newX, L.footerY, true) == kMusicHitSaveNewPlaylist,
              "linked queues show separate Save and Save as new targets");
        check(hitTestMusicQueue(L, qs, saveX, L.footerY, false) == kMusicHitList &&
                  hitTestMusicQueue(L, qs, newX, L.footerY, false) == kMusicHitSaveNewPlaylist,
              "unlinked queues show only the Save as new target");
        const MusicViewLayout tiny = computeMusicViewLayout(0.5f, 4.0f, 1.0f, nullptr);
        check(tiny.cls == MusicScreenClass::Tiny &&
                  hitTestMusicScreen(tiny, L.editX[0], rowCy, qs, false, MusicPanelTab::Queue, true, false) !=
                      musicQueueEditHit(rowIdx, 0),
              "music row controls stay hidden when the screen is too small for the queue");
    }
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
    // A layout with a slideshow above other screens: its progress bar has room of its own.
    static void progressBarRoom() {
        std::printf("== Room for the slideshow's progress bar in a layout\n");
        App app;
        using Preset = App::ArrangePreset;
        App::Arrangement a;
        a.order = {0, 1, 2};
        a.dist = 3.0f;
        for (int s = 0; s < 3; ++s) app.screens_[s].open = true;
        app.screens_[0].picture = true;
        for (const bool flat : {false, true}) {
            for (const float curve : {0.0f, 0.5f}) {
                for (const Preset p : {Preset::TwoBelowOneAbove, Preset::Stacked, Preset::SideBySide}) {
                    a.preset = p, a.flat = flat, a.curvature = curve;
                    VulkanRenderer::ScreenPlacement was[VulkanRenderer::kMaxVideoSlots], now[VulkanRenderer::kMaxVideoSlots];
                    app.screens_[0].show.setFolder({"/a.png"}, 0);  // one picture: no bar
                    app.computeArrangement(a, was);
                    app.screens_[0].show.setFolder({"/a.png", "/b.png"}, 0);
                    app.computeArrangement(a, now);
                    const auto space = [](const VulkanRenderer::ScreenPlacement* pl) {
                        return (pl[0].center[1] - 0.9f * pl[0].scale) - (pl[1].center[1] + 0.9f * pl[1].scale);
                    };
                    const float room = p == Preset::SideBySide ? 0.0f : VulkanRenderer::kProgressBarRoom * now[0].scale;
                    const std::string what = std::string(flat ? "flat" : "round") + (curve > 0.0f ? ", curved screens" : "") +
                                             ", layout " + std::to_string(static_cast<int>(p));
                    check(std::fabs(space(now) - space(was) - room) < 1e-4f && (p == Preset::SideBySide || std::fabs(space(was)) < 1e-4f),
                          "bar room: " + what + ": the next row starts right under the bar");
                    check(std::fabs(now[1].center[1] - now[2].center[1] - (was[1].center[1] - was[2].center[1])) < 1e-4f,
                          "bar room: " + what + ": the other screens stay together");
                }
            }
        }
    }

    // A slideshow beside, above or below other screens: its pictures have all shapes, and the others stay put.
    static void steadyLayout() {
        std::printf("== A screen that changes its shape does not move the others\n");
        App app;
        using Preset = App::ArrangePreset;
        const auto shape = [&](int s, float aspect) {
            app.screens_[s].open = app.screens_[s].picture = true;
            app.renderer_.setPictureSlot(s, true);
            app.renderer_.videoSlots_[s].hasVideo = true;
            app.renderer_.videoSlots_[s].videoAspect = aspect;
        };
        struct Case { Preset preset; std::vector<int> order; std::vector<int> changing; const char* name; };
        const Case cases[] = {
            {Preset::SideBySide, {0, 1}, {0, 1}, "side by side"},
            {Preset::SideBySide, {0, 1, 2}, {0, 2}, "three in a row, an outer one"},
            {Preset::Stacked, {0, 1}, {0, 1}, "stacked"},
            {Preset::Stacked, {0, 1, 2}, {0, 2}, "three stacked, an outer one"},
            {Preset::TwoBelowOneAbove, {0, 1, 2}, {0, 1, 2}, "two below, one above"},
            {Preset::Cinema, {0, 1, 2}, {1, 2}, "main + sides, a side"},
        };
        for (const Case& c : cases) {
            bool still = true, centred = true;
            for (const bool flat : {false, true}) for (const float curve : {0.0f, 0.5f}) for (const bool snap : {true, false})
            for (const int slot : c.changing) {
                App::Arrangement a;
                a.preset = c.preset, a.order = c.order, a.flat = flat, a.curvature = curve, a.snap = snap;
                a.dist = 3.0f, a.yaw = 0.4f, a.pitch = 0.1f, a.scale = 1.2f;
                for (int s = 0; s < 3; ++s) shape(s, 16.0f / 9.0f);
                VulkanRenderer::ScreenPlacement was[VulkanRenderer::kMaxVideoSlots], now[VulkanRenderer::kMaxVideoSlots];
                app.computeArrangement(a, was);
                if (c.order.size() == 2) {  // two alike: the middle between them is where the view is
                    const float* pv = app.renderer_.screenPivot();
                    const float x = 0.5f * (was[0].center[0] + was[1].center[0]) - pv[0], z = 0.5f * (was[0].center[2] + was[1].center[2]) - pv[2];
                    if (std::fabs(std::atan2(-x, -z) - a.yaw) > 1e-3f) centred = false;
                }
                for (const float aspect : {0.5f, 0.75f, 1.0f, 1.5f, 2.39f, 4.0f}) {
                    shape(slot, aspect);
                    app.computeArrangement(a, now);
                    for (int o : c.order) {
                        if (o == slot) continue;
                        // (A lower one beside it in a second row still hangs from the same top edge.)
                        for (int k = 0; k < 3; ++k) still = still && std::fabs(now[o].center[k] - was[o].center[k]) < 1e-4f;
                        still = still && std::fabs(now[o].yaw - was[o].yaw) < 1e-4f && std::fabs(now[o].scale - was[o].scale) < 1e-5f &&
                                std::fabs(now[o].pitch - was[o].pitch) < 1e-4f && std::fabs(now[o].roll - was[o].roll) < 1e-4f;
                    }
                    if (c.preset == Preset::SideBySide && c.order.size() == 2 && snap && curve == 0.0f) {
                        // The two side edges still meet: the changing screen's inner edge is where the other one's is.
                        const auto edge = [&](int s, float side) {
                            const float hx = 0.9f * (s == slot ? aspect : 16.0f / 9.0f) * now[s].scale;
                            return std::array<float, 2>{now[s].center[0] + side * hx * std::cos(now[s].yaw), now[s].center[2] - side * hx * std::sin(now[s].yaw)};
                        };
                        const auto l = edge(0, 1.0f), r = edge(1, -1.0f);
                        if (std::hypot(l[0] - r[0], l[1] - r[1]) > 0.02f) centred = false;
                    }
                }
            }
            check(still, std::string("steady: ") + c.name + ": the other screens stay where they are");
            if (c.order.size() == 2) check(centred, std::string("steady: ") + c.name + ": they meet in the middle of the view");
        }
    }

    // Left and right eye swapped: a row of the 3D / VR Format menu, kept per file and per screen.
    static void swapEyes(const std::string& home) {
        std::printf("== Swap Left and Right Eye in the 3D / VR Format menu\n");
        const std::string state = home + "/.config/pixelvr/playback_state.tsv";
        fs::create_directories(home + "/.config/pixelvr");
        const auto text = [&] {
            std::ifstream in(state);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const auto has = [&](const std::string& part) { return text().find(part) != std::string::npos; };
        {  // The file: 5 to 8 fields; only a line with a swap gets the 8th.
            const std::string old = "/v/four.mkv\t40\t0\t1\t400\tf4\n/v/three.mkv\t30\t-1\t-1\t300\tf3\t2\n/v/two.mkv\t20\t2\t1\t200\t\n";
            { std::ofstream f(state); f << old << "/v/one.mkv\t10\t0\t2\t100\n/v/nine.mkv\t1\t0\t1\t50\tf\t2\t1\t9\n"; }
            PlaybackMemory m;
            m.load();
            const auto* one = m.find("/v/one.mkv");
            check(one && one->position == 10.0 && one->stereo == 2 && !one->swapEyes && !m.find("/v/nine.mkv"), "swap: a line with 5 fields reads as before, 9 fields do not");
            m.setSwapEyes("/v/one.mkv", true);
            m.setSwapEyes("/v/three.mkv", true);
            m.save();
            check(has("\t-1\t-1\t") && has("f3\t2\t1\n") && has("/v/one.mkv\t10\t0\t2\t") && has("\t\t-2\t1\n") &&
                      has("/v/four.mkv\t40\t0\t1\t400\tf4\n") && has("/v/two.mkv\t20\t2\t1\t200\t\n"),
                  "swap: the 8th field (and then the 7th) only where it is on, the other lines unchanged");
            PlaybackMemory again;
            again.load();
            const auto *a = again.find("/v/one.mkv"), *b = again.find("/v/three.mkv"), *c = again.find("/v/four.mkv");
            check(a && a->swapEyes && a->subtitle == PlaybackMemory::kNoSubtitleChoice && a->stereo == 2 && b && b->swapEyes && b->subtitle == 2 &&
                      b->projection == -1 && b->stereo == -1 && c && !c->swapEyes,
                  "swap: read back, without making a found format a chosen one");
            again.setSwapEyes("/v/three.mkv", false);
            again.setSwapEyes("/v/one.mkv", false);
            again.save();
            check(!has("\t2\t1\n") && !has("\t-2") && has("f3\t2\n"), "swap: off again: the lines are as they were");
            // A file that says itself that its eyes are swapped: off is a choice, and kept.
            again.setSwapEyes("/v/one.mkv", false, {}, true);
            again.save();
            PlaybackMemory third;
            third.load();
            const auto* k = third.find("/v/one.mkv");
            check(k && k->keepEyes && !k->swapEyes && has("\t-2\t0\n") && !third.find("/v/three.mkv")->keepEyes, "swap: switched off against the file: kept");
            third.setSwapEyes("/v/one.mkv", true, {}, true);
            check(third.find("/v/one.mkv")->swapEyes && !third.find("/v/one.mkv")->keepEyes, "swap: and on again");
            fs::remove(state);
        }
        {  // Positions saved before 1.31 are on the file's own clock; since then they count from the first picture.
            { std::ofstream f(state); f << "/v/tv.m2ts\t2400\t-1\t-1\t100\n/v/film.mkv\t300\t-1\t-1\t90\n/v/new.mkv\t0\t0\t1\t80\n"; }
            PlaybackMemory m;
            m.load();
            const auto at = [](PlaybackMemory& pm, const char* file, double start) { return pm.find(file)->resumeAt(start); };
            check(at(m, "/v/tv.m2ts", 600.0) == 1800.0 && at(m, "/v/tv.m2ts", 3000.0) == 0.0 && at(m, "/v/film.mkv", 0.0) == 300.0,
                  "resume: an old position in a TV recording is taken off the file's clock");
            m.setPosition("/v/tv.m2ts", 2400.3, 7200.0);  // (the same number, now from the first picture)
            m.setPosition("/v/new.mkv", 5.0, 7200.0);
            m.save();
            check(has("/v/tv.m2ts\t2400.3p\t-1\t-1\t") && has("/v/film.mkv\t300\t-1\t-1\t90\t\n") && has("/v/new.mkv\t0\t0\t1\t80\t\n"),
                  "resume: a new position is marked, the other lines are unchanged");
            PlaybackMemory again;
            again.load();
            check(at(again, "/v/tv.m2ts", 600.0) == 2400.3 && at(again, "/v/film.mkv", 0.0) == 300.0, "resume: read back as it was saved");
            fs::remove(state);
        }
        App app;
        app.playbackMemory_.load();
        const std::string row = "Swap Left and Right Eye: ";
        const auto shows = [&](const std::string& want) {  // the row's state, "" = no such row; always right above Close
            const auto& o = app.actionMenu_.options;
            std::string got;
            for (std::size_t i = 0; i < o.size(); ++i) {
                if (o[i].rfind(row, 0) == 0) got = i + 2 == o.size() ? o[i].substr(row.size()) : "(wrong place)";
            }
            return got == want && !o.empty() && o.back() == "Close";
        };
        const auto playing = [&](int slot, const std::string& path, int stereo) {
            auto& sc = app.screens_[slot];
            sc.open = true;
            sc.path = path;
            sc.stereo = stereo;
        };
        const std::string f1 = home + "/swap_one.mkv", f2 = home + "/swap_two.mkv";
        playing(0, f1, 0);
        playing(1, f2, 1);
        // The Fisheye row sits between the VR rows and Swap, so every count is one more than before
        // it existed; the Swap row is found by name, not by number.
        const auto rowIndex = [&](const std::string& prefix) {
            const auto& o = app.actionMenu_.options;
            for (std::size_t i = 0; i < o.size(); ++i) {
                if (o[i].rfind(prefix, 0) == 0) return static_cast<int>(i);
            }
            return -1;
        };
        app.selectScreen(0);
        app.openFormatMenu();
        check(shows("") && app.actionMenu_.options.size() == 11, "swap: no row for a 2D video");
        for (int stereo = 1; stereo <= 3; ++stereo) {
            app.screens_[0].stereo = stereo;
            app.openFormatMenu();
            check(shows("Off") && app.actionMenu_.options.size() == 12, "swap: a row for 3D format " + std::to_string(stereo));
        }
        const int swapRow = rowIndex(row);
        app.actionMenu_.selectedOption = swapRow;
        app.chooseFormatRow(app.actionMenu_.options[swapRow]);
        check(app.actionMenu_.visible && app.actionMenu_.page == menupage::Format && app.actionMenu_.selectedOption == swapRow && shows("On") &&
                  app.screens_[0].swapEyes && !app.screens_[1].swapEyes,
              "swap: on at once for this screen only, the menu stays with the row selected");
        check(has(f1 + "\t0\t-1\t-1\t") && has("\t-2\t1\n") && !app.screens_[0].formatByHand, "swap: kept for the file; its format stays a found one");
        app.actionMenu_.selectedOption = static_cast<int>(app.actionMenu_.options.size()) - 1;  // Close
        app.screens_[0].stereo = 0;  // (the next video of a playlist, say)
        app.refreshFormatMenu();
        check(shows("") && app.actionMenu_.selectedOption == static_cast<int>(app.actionMenu_.options.size()) - 1,
              "swap: the row goes when the format turns 2D, Close stays selected");
        app.screens_[0].stereo = 2;
        app.refreshFormatMenu();
        check(shows("On") && app.actionMenu_.selectedOption == static_cast<int>(app.actionMenu_.options.size()) - 1, "swap: and comes back");
        app.chooseFormatRow("3D SBS|Side-by-side 3D");
        check(!app.actionMenu_.visible && app.screens_[0].stereo == 1 && app.screens_[0].swapEyes && has("\t0\t1\t"), "swap: another format closes the menu as before and leaves the swap");
        app.openFormatMenu();
        app.chooseFormatRow("Close");
        check(!app.actionMenu_.visible && app.screens_[0].swapEyes, "swap: Close closes");
        app.selectScreen(1);
        app.openFormatMenu();
        check(shows("Off") && app.actionMenu_.options.size() == 6, "swap: the other screen has its own");

        // From the file browser: a file that is not on the selected screen.
        app.formatMenuPath_ = f1;
        app.refreshFormatMenu();
        check(shows("On"), "swap: from Files: the remembered state");
        app.chooseFormatRow(row + "On");
        check(app.actionMenu_.visible && shows("Off") && !has("\t-2\t1\n") && !app.screens_[1].swapEyes, "swap: from Files: stored, nothing playing changes");
        app.formatMenuPath_ = home + "/never_seen.mkv";
        app.refreshFormatMenu();
        check(shows("") && app.actionMenu_.options.size() == 11, "swap: from Files: no row without a remembered 3D format");
        app.formatMenuPath_ = f2;  // (the one on this screen)
        app.refreshFormatMenu();
        app.chooseFormatRow(row + "Off");
        check(shows("On") && app.screens_[1].swapEyes, "swap: from Files: the playing file changes at once");

        // Vault files: while they play, never on disk.
        const std::string secret = home + "/secret.pvrv";
        check(VaultManager::isPrivatePath(secret), "swap: (a vault file)");
        app.formatMenuPath_ = secret;
        app.refreshFormatMenu();
        check(shows(""), "swap: from Files: no row for a vault file");
        app.formatMenuPath_.clear();
        playing(1, secret, 1);
        app.screens_[1].swapEyes = false;
        const std::string before = text();
        app.openFormatMenu();
        app.chooseFormatRow(row + "Off");
        check(shows("On") && app.screens_[1].swapEyes && text() == before && !app.playbackMemory_.find(secret), "swap: a vault file: works, nothing is stored");
        for (int s = 0; s < 2; ++s) app.screens_[s].open = false;

        // Really opened: each file starts from its own value, a reload of the same one keeps it.
        if (std::system("command -v ffmpeg >/dev/null 2>&1") != 0) {
            check(false, "swap: ffmpeg is needed for the open checks");
            return;
        }
        const std::string a = home + "/clip_a.mp4", b = home + "/clip_b.mp4";
        for (const std::string& p : {a, b}) {
            check(std::system(("ffmpeg -v error -y -f lavfi -i testsrc=s=640x160:r=25:d=" + std::string(p == a ? "2" : "3") + " -pix_fmt yuv420p '" + p + "'").c_str()) == 0, "swap: a test clip");
        }
        const auto open = [&](const std::string& p, int slot, bool reload = false) {
            app.loadMedia(p, slot, false, false, reload);
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (app.screens_[slot].opening && std::chrono::steady_clock::now() < until) {
                app.pollMediaOpens(std::chrono::steady_clock::now());
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return app.screens_[slot].open;
        };
        check(open(a, 0) && app.screens_[0].stereo == 1 && !app.screens_[0].swapEyes, "swap: a new 3D file starts as it is");
        app.selectScreen(0);
        app.openFormatMenu();
        app.chooseFormatRow(row + "Off");
        check(app.screens_[0].swapEyes && open(a, 0, true) && app.screens_[0].swapEyes, "swap: a reload of the same file (a track change) keeps it");
        check(open(b, 0) && app.screens_[0].stereo == 1 && !app.screens_[0].swapEyes, "swap: the next file starts from its own: off");
        check(open(a, 1) && app.screens_[1].swapEyes && app.screens_[1].stereo == 1 && !app.screens_[1].formatByHand && !app.screens_[0].swapEyes,
              "swap: the first file again, on another screen: still swapped");
        app.closeMedia(1);
        app.closeMedia(0);
        check(!app.screens_[1].swapEyes, "swap: gone with the closed screen");

        // Renamed since its last play, then the menu from Files: found again by its content, and a format chosen there
        // does not lose the rest.
        app.playbackMemory_.setFormat(a, 0, 1, LensShape{}, PlaybackMemory::fingerprintOf(a));
        app.playbackMemory_.setPosition(a, 90.0, 1000.0);
        const std::string renamed = home + "/clip_renamed.mp4";
        fs::rename(a, renamed);
        app.actionMenu_.visible = true;
        app.openFormatMenuFor(renamed, "clip_renamed.mp4");
        check(shows("On") && !app.playbackMemory_.find(a), "swap: from Files: a renamed file still has its row and state");
        app.chooseFormatRow("3D TB|Top-bottom 3D (over-under)");
        const auto* kept = app.playbackMemory_.find(renamed);
        check(kept && kept->swapEyes && kept->stereo == 2 && kept->position == 90.0 && has(renamed + "\t90p\t0\t2\t"),
              "swap: from Files: a format chosen for it keeps the swap and the position");
        check(open(renamed, 0) && app.screens_[0].stereo == 2 && app.screens_[0].swapEyes, "swap: and it plays that way");
        app.closeMedia(0);
        fs::remove(state);
    }

    // Real opens of files whose container carries equirect bounds (defined with the metadata tests
    // below: it needs FFmpeg's muxer to make the clips).
    static void fisheyeBoundsOpens(const std::string& home);

    // The Fisheye row of the 3D / VR Format menu (docs/VR_FISHEYE.md section 12): Off, then the
    // angles, cycling back to Off; at once, the menu stays, kept per file, never for vault files.
    static void fisheyeRow(const std::string& home) {
        std::printf("== The Fisheye row in the 3D / VR Format menu\n");
        const std::string state = home + "/.config/pixelvr/playback_state.tsv";
        fs::create_directories(home + "/.config/pixelvr");
        const auto text = [&] {
            std::ifstream in(state);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const auto has = [&](const std::string& part) { return text().find(part) != std::string::npos; };
        App app;
        app.playbackMemory_.load();
        const std::string row = "Fisheye: ";
        const std::string deg = "\xC2\xB0";
        const auto shows = [&](const std::string& want) {  // the row's state, "" = no such row
            const auto& o = app.actionMenu_.options;
            std::string got;
            for (std::size_t i = 0; i < o.size(); ++i) {
                if (o[i].rfind(row, 0) == 0) got = o[i].substr(row.size());
            }
            return got == want;
        };
        const auto rowIndex = [&]() {
            const auto& o = app.actionMenu_.options;
            for (std::size_t i = 0; i < o.size(); ++i) {
                if (o[i].rfind(row, 0) == 0) return static_cast<int>(i);
            }
            return -1;
        };
        const auto pressRow = [&]() {  // press the Fisheye row where it stands
            const int idx = rowIndex();
            app.actionMenu_.selectedOption = idx;
            app.chooseFormatRow(app.actionMenu_.options[idx]);
        };
        const auto playing = [&](int slot, const std::string& path, int projection, int stereo) {
            auto& sc = app.screens_[slot];
            sc.open = true;
            sc.path = path;
            sc.projection = projection;
            sc.stereo = stereo;
        };
        const std::string f1 = home + "/fish_one.mkv", f2 = home + "/fish_two.mkv";
        app.selectScreen(0);
        playing(0, f1, 2, 1);  // a VR180 side-by-side file
        app.openFormatMenu();
        check(shows("Off") && app.actionMenu_.options.size() == 12, "fisheye: a VR file offers the row, Off");
        // Off -> 180 -> 190 -> 200 -> 220 -> Off, at once, the menu stays on the row.
        const int angles[] = {180, 190, 200, 220};
        for (int i = 0; i < 4; ++i) {
            const int idx = rowIndex();
            app.actionMenu_.selectedOption = idx;
            app.chooseFormatRow(app.actionMenu_.options[idx]);
            check(app.screens_[0].lens.fisheye && app.screens_[0].lens.hAngleOr180() == angles[i] &&
                      app.screens_[0].projection == 2 && app.screens_[0].stereo == 1 &&
                      app.renderer_.lensShape() == app.screens_[0].lens &&  // handed to the renderer
                      app.actionMenu_.visible &&
                      app.actionMenu_.page == menupage::Format && app.actionMenu_.selectedOption == idx &&
                      shows(std::to_string(angles[i]) + deg),
                  "fisheye: steps to " + std::to_string(angles[i]) + " at once, the menu stays");
            check(has(f1 + "\t0\t2f" + std::to_string(angles[i]) + "\t1\t"),
                  "fisheye: " + std::to_string(angles[i]) + " kept for the file in the projection field");
        }
        {
            const int idx = rowIndex();
            app.actionMenu_.selectedOption = idx;
            app.chooseFormatRow(app.actionMenu_.options[idx]);
            check(!app.screens_[0].lens.fisheye && app.screens_[0].projection == 2 && shows("Off") &&
                      app.renderer_.lensShape() == app.screens_[0].lens && has(f1 + "\t0\t2\t1\t"),
                  "fisheye: past 220 back to Off, a plain VR180 again");
        }
        // A 2D video offers the row too (Off); a picture does not.
        playing(0, f2, 0, 0);
        app.openFormatMenu();
        check(shows("Off") && app.actionMenu_.options.size() == 11, "fisheye: a 2D video offers the row, Off");
        app.screens_[0].picture = true;
        app.openFormatMenu();
        check(shows("") && app.actionMenu_.options.size() == 10, "fisheye: no row for a picture");
        app.screens_[0].picture = false;
        // From Files: a file that is not playing shows what is remembered, else what its name says.
        for (int s = 0; s < 2; ++s) app.screens_[s].open = false;
        app.playbackMemory_.setFormat(f2, 2, 1, LensShape{true, 190, 0});
        app.playbackMemory_.save();
        app.formatMenuPath_ = f2;
        app.refreshFormatMenu();
        check(shows("190" + deg), "fisheye: from Files: the remembered angle");
        {
            const int idx = rowIndex();
            app.actionMenu_.selectedOption = idx;
            app.chooseFormatRow(app.actionMenu_.options[idx]);
            check(shows("200" + deg) && has(f2 + "\t0\t2f200\t1\t") && !app.screens_[0].open,
                  "fisheye: from Files: the next angle is stored for the next play, nothing playing changes");
        }
        const std::string named = home + "/mkx220_clip.mkv";
        app.formatMenuPath_ = named;
        app.refreshFormatMenu();
        check(shows("220" + deg), "fisheye: from Files: a lens word in the name shows its angle");
        app.formatMenuPath_ = home + "/never_seen.mkv";
        app.refreshFormatMenu();
        check(shows("Off"), "fisheye: from Files: a name without a lens word shows Off");
        // A remembered layout survives the row (the plan's route "3D TB, then Fisheye", section 12):
        // the stereo comes from the remembered entry, ahead of the name and of a side-by-side default.
        const std::string f3 = home + "/remembered_one.mkv", f4 = home + "/remembered_two.mkv",
                          f6 = home + "/remembered_three.mkv";
        app.playbackMemory_.setFormat(f3, 0, 2, LensShape{});              // 3D TB picked earlier
        app.playbackMemory_.setFormat(f4, 2, 0, LensShape{});              // VR180 mono picked earlier
        app.playbackMemory_.setFormat(f6, 2, 0, LensShape{true, 200, 0});  // fisheye 200 mono
        app.playbackMemory_.save();
        app.formatMenuPath_ = f3;
        app.refreshFormatMenu();
        check(shows("Off"), "fisheye: from Files: a remembered 3D TB shows Off");
        pressRow();
        check(shows("180" + deg) && has(f3 + "\t0\t2f180\t2\t"),
              "fisheye: from Files: a remembered 3D TB keeps top-bottom");
        app.formatMenuPath_ = f4;
        app.refreshFormatMenu();
        pressRow();
        check(shows("180" + deg) && has(f4 + "\t0\t2f180\t0\t"),
              "fisheye: from Files: a remembered VR180 mono keeps mono");
        app.formatMenuPath_ = f6;
        app.refreshFormatMenu();
        check(shows("200" + deg), "fisheye: from Files: a remembered fisheye shows its angle");
        pressRow();
        check(shows("220" + deg) && has(f6 + "\t0\t2f220\t0\t"),
              "fisheye: from Files: a remembered fisheye mono keeps mono at the next angle");
        // A file playing on an extra screen: extra screens stay flat (applyFormat refuses them), so
        // the row reads and stores the remembered entry there instead of sticking at the screen.
        const std::string f5 = home + "/fish_extra.mkv";
        playing(1, f5, 0, 1);
        app.selectScreen(1);
        app.formatMenuPath_ = f5;
        app.refreshFormatMenu();
        check(shows("Off"), "fisheye: on an extra screen: the row starts at Off");
        const int extraSteps[] = {180, 190, 200, 220, 0};
        for (int i = 0; i < 5; ++i) {
            pressRow();
            const std::string want = extraSteps[i] > 0 ? std::to_string(extraSteps[i]) + deg : "Off";
            const std::string stored = extraSteps[i] > 0 ? "2f" + std::to_string(extraSteps[i]) : "2";
            check(shows(want) && has(f5 + "\t0\t" + stored + "\t1\t") && app.screens_[1].projection == 0 &&
                      !app.screens_[1].lens.fisheye,
                  "fisheye: on an extra screen: step " + std::to_string(i + 1) + " shows " + want +
                      ", stores " + stored + ", the flat screen untouched");
        }
        // Nothing remembered yet: the layout it plays in on that screen is kept.
        const std::string f7 = home + "/fish_extra_two.mkv";
        playing(1, f7, 0, 2);
        app.formatMenuPath_ = f7;
        app.refreshFormatMenu();
        pressRow();
        check(shows("180" + deg) && has(f7 + "\t0\t2f180\t2\t"),
              "fisheye: on an extra screen: a file playing top-bottom keeps that layout");
        app.screens_[1].open = false;
        app.selectScreen(0);
        app.formatMenuPath_.clear();
        // Vault files: no row from Files, and while they play nothing is stored.
        const std::string secret = home + "/secret.pvrv";
        check(VaultManager::isPrivatePath(secret), "fisheye: (a vault file)");
        app.formatMenuPath_ = secret;
        app.refreshFormatMenu();
        check(shows(""), "fisheye: from Files: no row for a vault file");
        app.formatMenuPath_.clear();
        playing(0, secret, 2, 1);
        app.screens_[0].lens = LensShape{};
        const std::string before = text();
        app.openFormatMenu();
        {
            const int idx = rowIndex();
            app.actionMenu_.selectedOption = idx;
            app.chooseFormatRow(app.actionMenu_.options[idx]);
            check(app.screens_[0].lens.fisheye && app.screens_[0].lens.hAngleOr180() == 180 && text() == before &&
                      !app.playbackMemory_.find(secret),
                  "fisheye: a vault file: works at once, nothing is stored");
        }
        for (int s = 0; s < 2; ++s) app.screens_[s].open = false;
        app.formatMenuPath_.clear();
        fs::remove(state);

        // The order of trust on a real open (docs/VR_FISHEYE.md section 8): a lens word in the name
        // wins over the size guess, and a format picked by hand wins over the name.
        if (std::system("command -v ffmpeg >/dev/null 2>&1") != 0) {
            check(false, "fisheye: ffmpeg is needed for the open checks");
            return;
        }
        const std::string lensClip = home + "/mkx200_vr.mp4", plainClip = home + "/myvr_clip.mp4";
        for (const std::string& p : {lensClip, plainClip}) {
            check(std::system(("ffmpeg -v error -y -f lavfi -i testsrc=s=640x320:r=25:d=2 -pix_fmt yuv420p '" + p + "'").c_str()) == 0,
                  "fisheye: a test clip");
        }
        const auto open = [&](const std::string& p, int slot, bool reload = false) {
            app.loadMedia(p, slot, false, false, reload);
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (app.screens_[slot].opening && std::chrono::steady_clock::now() < until) {
                app.pollMediaOpens(std::chrono::steady_clock::now());
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return app.screens_[slot].open;
        };
        // The same 2:1 size guesses VR180 for a plain name; the lens word makes it a fisheye of 200.
        check(open(plainClip, 0) && app.screens_[0].projection == 2 && !app.screens_[0].lens.fisheye &&
                  app.screens_[0].stereo == 1 && app.renderer_.lensShape() == app.screens_[0].lens,
              "fisheye: a 2:1 clip with a vr name plays VR180 equirect side by side");
        app.closeMedia(0);
        check(open(lensClip, 0) && app.screens_[0].projection == 2 && app.screens_[0].lens.fisheye &&
                  app.screens_[0].lens.hAngleOr180() == 200 && app.screens_[0].stereo == 1 &&
                  app.renderer_.lensShape() == app.screens_[0].lens,
              "fisheye: the lens word in the name wins over the same size guess: fisheye 200");
        app.closeMedia(0);
        // A hand-picked format, remembered, wins over the name.
        app.playbackMemory_.setFormat(lensClip, 2, 1, LensShape{true, 190, 0}, PlaybackMemory::fingerprintOf(lensClip));
        app.playbackMemory_.save();
        check(open(lensClip, 0) && app.screens_[0].lens.fisheye && app.screens_[0].lens.hAngleOr180() == 190 &&
                  app.screens_[0].formatByHand && app.renderer_.lensShape() == app.screens_[0].lens,
              "fisheye: a remembered hand choice wins over the name");
        app.closeMedia(0);
        fs::remove(state);
    }

    // One screen is big, two or three have the sizes of their layout: by the shape of what they show, never by its
    // resolution, and a screen moved or resized by hand does not carry that over to the others.
    static void screenSize(const std::string& home) {
        std::printf("== Screen sizes: alone and in the layouts\n");
        const std::string conf = home + "/.config/pixelvr/settings.conf";
        fs::create_directories(home + "/.config/pixelvr");
        { std::ofstream f(conf); f << "distance=3\nscreen_size=3\n"; }  // (the size setting of earlier versions: ignored)
        const auto near = [](float a, float b) { return std::fabs(a - b) < 2e-3f; };
        {
            App app;
            const auto scale = [&](int s) { return app.renderer_.screenPlacement(s).scale; };
            const auto dist = [&] { return app.arrangement_.dist; };
            const auto open = [&](int s) { app.screens_[s].open = true; app.joinArrangement(s); };
            const auto close = [&](int s) { app.screens_[s].open = false; app.leaveArrangement(s); };
            app.applyScreenSize(true);
            open(0);
            check(near(scale(0), 1.375f) && near(dist(), 3.0f), "size: one 16:9 screen is 4.4 m wide at 3 m");
            app.arrangement_.dist = 9.0f;  // pushed away with the stick
            app.scaleLayout(0.5f, 3.0f);
            app.applyArrangement(app.arrangement_);
            check(near(scale(0), 0.6875f), "size: made smaller by hand");
            open(1);
            check(near(scale(0), 0.9f) && near(scale(1), 0.9f) && near(dist(), 3.0f),
                  "size: a second screen: both at the usual size and distance, not where the first was pushed to");
            app.arrangement_.dist = 5.0f;
            app.applyArrangement(app.arrangement_);
            const auto order = app.arrangement_.order;
            app.clearSlotKeepLayout(1);
            check(app.arrangement_.order == order && near(dist(), 5.0f) && near(scale(0), 0.9f), "size: replacing one of two moves nothing");
            app.screens_[1].open = true;
            open(2);
            check(near(scale(0), 1.25f / 1.8f) && scale(0) == scale(1) && scale(1) == scale(2) && near(dist(), 5.0f),
                  "size: a third one: two below, one above, where the two were");
            close(2);
            check(near(scale(0), 0.9f), "size: two again");
            close(0);
            check(near(scale(1), 1.375f) && near(dist(), 3.0f), "size: the one left is big again, also as screen 2");
            app.screens_[1].open = false;
            app.arrangement_.aloneScale = 1.0f;  // (as after a wide film)
            app.joinArrangement(1);
            check(near(scale(1), 1.0f), "size: it stays while the next video opens");
            app.screens_[1].open = true;
            app.applyArrangement(app.arrangement_);
            check(near(scale(1), 1.0f), "size: ... and while the screen is only moved");
            app.joinArrangement(1);
            check(near(scale(1), 1.375f), "size: then it takes the new video's");
            for (int i = 0; i < 50; ++i) app.scaleLayout(1.1f, 3.0f);
            app.applyArrangement(app.arrangement_);
            const float big = scale(1);
            app.scaleLayout(0.9f, 3.0f);
            app.applyArrangement(app.arrangement_);
            check(big > 3.9f && big <= 4.0001f && near(scale(1), 0.9f * big), "size: by hand up to the limit, and back at once");
            app.screens_[1].web = true;
            app.arrangement_.scale = 1.0f;
            app.refitLoneScreen();
            check(near(scale(1), 1.0f), "size: a web page keeps the size it was made for");
        }
        {  // Multiple Screens off: the same size, and what was changed by hand stays for the next video.
            App app;
            app.screens_[0].open = true;
            app.applyScreenSize(true);
            check(near(app.renderer_.mainScreenScale(), 1.375f) && near(app.renderer_.screenDistance(), 3.0f), "size: single-screen mode: the same");
            app.renderer_.setMainScreenScale(1.375f * 1.2f);
            app.applyScreenSize(false);
            check(near(app.renderer_.mainScreenScale(), 1.375f * 1.2f), "size: single-screen mode: by hand stays");
            app.screens_[0].web = true;
            app.applyScreenSize(false);
            check(near(app.renderer_.mainScreenScale(), 1.2f), "size: single-screen mode: ... on top of the page's size");
            app.applyScreenSize(true);
            check(near(app.renderer_.mainScreenScale(), 1.0f), "size: single-screen mode: reset");
            app.screens_[0].web = false;
            app.screens_[0].picture = true;
            app.renderer_.setPictureSlot(0, true);
            app.renderer_.videoSlots_[0].hasVideo = true;
            app.renderer_.videoSlots_[0].videoAspect = 10.0f;  // a long panorama: the smallest size there is
            app.applyScreenSize(false);
            app.renderer_.videoSlots_[0].videoAspect = 16.0f / 9.0f;
            app.applyScreenSize(false);
            check(near(app.renderer_.mainScreenScale(), 1.375f), "size: single-screen mode: a panorama leaves nothing behind for the next picture");
            app.renderer_.setScreenDistance(9.0f);  // pushed away, then Multiple Screens and a second one
            app.screens_[1].open = true;
            app.joinArrangement(1);
            check(app.arrangement_.order.size() == 2 && near(app.arrangement_.dist, 3.0f), "size: two screens start at the usual distance");
        }
        fs::remove(conf);
    }

    // The thumbnail slots shared by the filmstrip and the queue rows' covers: only covers on view hold theirs.
    static void rowCoverSlots() {
        std::printf("== Row cover slots in the renderer\n");
        using Clock = std::chrono::steady_clock;
        constexpr int kSlots = VulkanRenderer::kStripThumbSlots;
        const auto renderer = std::make_unique<VulkanRenderer>();
        VulkanRenderer& r = *renderer;
        constexpr int kRows = 24;
        const auto fill = [&] {  // every slot holds the cover of one track, none of them wanted
            for (int i = 0; i < kSlots; ++i) {
                auto& t = r.stripThumbs_[i];
                t.ready = true;
                t.path = VulkanRenderer::musicRowCoverThumbKey(std::to_string(i));
                t.lastUse = static_cast<uint64_t>(i + 1);
                t.drawnAt = {};
                t.wantedAt = {};
            }
        };
        const auto view = [&](int slot, MusicPanelTab tab) {
            auto& mv = r.musicViews_[slot];
            mv = {};
            mv.active = true;
            mv.tab = static_cast<int>(tab);
            mv.count = 40;
            mv.current = 0;
            mv.rows.resize(kRows);
            for (int i = 0; i < kRows; ++i) mv.rows[static_cast<std::size_t>(i)].coverKey = std::to_string(slot * kRows + i);
            mv.hasUpNext = true;
            mv.upNext.coverKey = std::to_string(slot * kRows + 1);
            r.musicLayouts_[slot] = computeMusicViewLayout(1.0f);
        };
        const auto held = [&] {
            int n = 0;
            for (const auto& t : r.stripThumbs_) n += t.drawnAt != Clock::time_point{} ? 1 : 0;
            return n;
        };
        int counts[3] = {};
        for (int tab = 0; tab < 3; ++tab) {
            fill();
            view(0, static_cast<MusicPanelTab>(tab));
            r.touchMusicRowCovers(0);
            counts[tab] = held();
        }
        const int now = static_cast<int>(MusicPanelTab::Now), queue = static_cast<int>(MusicPanelTab::Queue),
                  lyrics = static_cast<int>(MusicPanelTab::Lyrics);
        int placed = 0;
        for (const MusicQueuePlaced& p : placeMusicQueue(r.musicLayouts_[0].scr.queue, MusicQueueState{40, 0, true, 0})) {
            placed += musicQueueItemIsRow(p.kind) ? 1 : 0;
        }
        check(counts[now] == 1 && counts[lyrics] == 0 && counts[queue] == placed && placed >= 4 && placed < kRows,
              "a maximized player holds only the covers its tab draws (Now " + std::to_string(counts[now]) + ", Queue " +
                  std::to_string(counts[queue]) + ", Lyrics " + std::to_string(counts[lyrics]) + ")");
        // Two maximized players with long queues, both windows wanted, and a filmstrip of 19 cells.
        fill();
        for (int s = 0; s < 2; ++s) {
            view(s, MusicPanelTab::Queue);
            for (const auto& row : r.musicViews_[s].rows) r.keepMusicRowCover(row.coverKey);
            r.touchMusicRowCovers(s);
        }
        const auto place = [&](const std::string& path, bool ahead) {
            const int s = r.pickStripThumbSlot(ahead);
            if (s < 0) return false;
            auto& t = r.stripThumbs_[s];
            const bool onView = t.drawnAt != Clock::time_point{};
            t.path = path;
            t.lastUse = 1000;
            t.drawnAt = t.wantedAt = {};
            return !onView;
        };
        bool all = true;
        for (int i = 0; i < 19; ++i) {
            VulkanRenderer::FilmstripItem it;
            it.key = "cell" + std::to_string(i);
            r.filmstrip_.items.push_back(it);
            all = place(it.key, false) && all;
        }
        check(all, "... so a filmstrip next to two of them gets a slot for every cell, and no cover on view goes");
        // Covers made ready ahead stop at the slots nothing wants (they never push each other out in turns).
        int ahead = 0;
        while (ahead < kSlots && place(VulkanRenderer::musicRowCoverThumbKey("ahead" + std::to_string(ahead)), true)) {
            r.keepMusicRowCover("ahead" + std::to_string(ahead));
            ++ahead;
        }
        check(ahead < kSlots && r.pickStripThumbSlot(true) == -1 && r.pickStripThumbSlot(false) >= 0,
              "covers fetched ahead take unwanted slots only; one on view still finds a slot");
        for (auto& t : r.stripThumbs_) t.ready = false;
    }

    // Online lyrics in App (privacy gating; never the network: the setting stays off, private tracks).
    static void onlineLyrics(const std::string& home, const std::string& local) {
        // In App: with the setting off nothing goes to the network, even long after the track started; a
        // private track gets no lookup at all (not even the cache check) and no Search online button.
        App app;
        auto& sc = app.screens_[0];
        const int before = app.onlineLyrics_.fetchCountForTest();
        app.updateOnlineLyrics(0, local, "Artist", "Title", "Album", 200.0, true);
        check(sc.musicOnlineState == 7 || sc.musicOnlineState == 1, "app: an allowed track starts with a cache check");
        sc.musicOnlineSince -= std::chrono::seconds(60);
        for (int i = 0; i < 50; ++i) {
            app.updateOnlineLyrics(0, local, "Artist", "Title", "Album", 200.0, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(sc.musicOnlineState == 1 && !sc.musicOnlineAutoTried && app.onlineLyrics_.fetchCountForTest() == before,
              "app: setting off -> the Search online button, nothing sent");
        app.updateOnlineLyrics(0, home + "/v/track.pvrv", "Artist", "Title", "Album", 200.0, true);
        check(sc.musicOnlineState == 0, "app: a private track gets no online lyrics state (no button)");
        app.searchLyricsOnline(0);
        check(sc.musicOnlineState == 0 && app.onlineLyrics_.fetchCountForTest() == before,
              "app: Search online does nothing for a private track");
        app.updateOnlineLyrics(0, local, "Artist", "", "Album", 200.0, true);
        check(sc.musicOnlineState == 0, "app: a track without a title gets no lookup");
        // With the setting on: still never for a private track.
        app.settings_.setLyricsOnline(true);
        for (int i = 0; i < 20; ++i) {
            app.updateOnlineLyrics(0, home + "/v/track.pvrv", "Artist", "Title", "Album", 200.0, true);
            sc.musicOnlineSince -= std::chrono::seconds(60);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(sc.musicOnlineState == 0 && app.onlineLyrics_.fetchCountForTest() == before,
              "app: setting on -> a private track is still never looked up");
        app.settings_.setLyricsOnline(false);
        check(!app.settings_.lyricsOnline(), "app: the setting goes back off");
        // Minimize / Maximize move the state to another slot: a lookup that ran on the old channel is asked
        // again (never stuck on "Searching online...").
        {
            App::ScreenState& m = app.screens_[0];
            m.musicOnlineState = 2;
            m.musicOnlineManual = false;
            m.musicOnlineAutoTried = true;
            app.screens_.swap(0, App::kBackgroundMusicSlot);
            app.onlineLyricsSlotsSwapped(0, App::kBackgroundMusicSlot);
            check(m.musicOnlineState == 1 && !m.musicOnlineAutoTried,
                  "app: a running automatic lookup is asked again after the state moved slots");
            m.musicOnlineState = 7;
            m.musicOnlineCacheChecked = true;
            app.screens_.swap(0, App::kBackgroundMusicSlot);
            app.onlineLyricsSlotsSwapped(0, App::kBackgroundMusicSlot);
            check(m.musicOnlineState == 1 && !m.musicOnlineCacheChecked && &app.screens_[0] == &m,
                  "app: a pending cache check is asked again after the state moved back");
            m.musicOnlineState = 0;
        }
        app.onlineLyrics_.waitIdleForTest(3000);
        // Lyrics plan 2.3 in App: the timing nudge (kept in the online lyrics' cache entry; for the track's own
        // lyrics in a nudge file, never for a private track) and Wrong lyrics > Remove. Nothing is sent.
        {
            App::ScreenState& m = app.screens_[0];
            const std::string cacheDir = defaultOnlineLyricsCacheDir();
            std::error_code ec;
            fs::create_directories(cacheDir, ec);
            OnlineLyricsQuery q;
            q.artist = "Queen";
            q.title = "Bohemian Rhapsody";
            q.duration = 354.0;
            OnlineLyricsResult found = parseLrclibRecord(
                R"({"id":104,"trackName":"Bohemian Rhapsody","artistName":"Queen","duration":354.3,"instrumental":false,)"
                R"("plainLyrics":"x","syncedLyrics":"[00:01.00]Is this the real life\n[00:05.00]Is this just fantasy"})");
            const std::string entry = cacheDir + "/" + onlineLyricsCacheKey(q) + ".lrcache";
            {
                std::ofstream f(entry, std::ios::binary);
                f << serializeOnlineLyricsCache(found, static_cast<int64_t>(std::time(nullptr)));
            }
            auto readEntry = [&](OnlineLyricsResult& out) {
                std::ifstream f(entry, std::ios::binary);
                const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                return parseOnlineLyricsCache(text, static_cast<int64_t>(std::time(nullptr)), out);
            };
            const int fetchesBefore = app.onlineLyrics_.fetchCountForTest();
            m.musicLyrics = found.lyrics;
            m.musicLyricsFromOnline = true;
            m.musicOnlineQuery = q;
            m.musicOnlineState = 6;
            m.musicOnlinePath = local;
            app.lyricsToolAction(0, kMusicHitLyricsTools);
            check(m.musicLyricsToolsOpen, "app: the tools button opens the row");
            app.lyricsToolAction(0, kMusicHitLyricsNudgePlus);
            app.lyricsToolAction(0, kMusicHitLyricsNudgePlus);
            app.onlineLyrics_.waitIdleForTest(3000);
            OnlineLyricsResult e;
            check(m.musicLyricsNudgeMs == 1000 && readEntry(e) && e.nudgeMs == 1000,
                  "app: the nudge (+0.5 s a press) is kept in the online lyrics' cache entry");
            app.lyricsToolAction(0, kMusicHitLyricsNudgeReset);
            app.onlineLyrics_.waitIdleForTest(3000);
            check(m.musicLyricsNudgeMs == 0 && readEntry(e) && e.nudgeMs == 0, "app: the value sets it back to 0");
            app.lyricsToolAction(0, kMusicHitLyricsRemove);
            app.onlineLyrics_.waitIdleForTest(3000);
            check(!m.musicLyrics.available && m.musicOnlineState == 1 && readEntry(e) &&
                      e.status == OnlineLyricsStatus::NotFound && e.rejected.size() == 1 && e.rejected[0] == 104 &&
                      app.onlineLyrics_.fetchCountForTest() == fetchesBefore,
                  "app: Wrong lyrics > Remove forgets them (the record rejected, nothing sent)");
            // The track's own lyrics: a nudge file only when the track may keep one (musicOwnNudgePath).
            auto nudgeFiles = [&] {
                int n = 0;
                for (const auto& f : fs::directory_iterator(cacheDir, ec)) {
                    n += f.path().filename().string().rfind("nudge-", 0) == 0 ? 1 : 0;
                }
                return n;
            };
            const int filesBefore = nudgeFiles();
            m.musicLyrics = found.lyrics;
            m.musicLyricsFromOnline = false;
            m.musicOwnNudgePath.clear();  // (a private / vault track)
            app.lyricsToolAction(0, kMusicHitLyricsNudgeMinus);
            app.onlineLyrics_.waitIdleForTest(3000);
            check(m.musicLyricsNudgeMs == -500 && nudgeFiles() == filesBefore,
                  "app: a private track's nudge lives for the session only (no file)");
            m.musicOwnNudgePath = local;
            app.lyricsToolAction(0, kMusicHitLyricsNudgeMinus);
            app.onlineLyrics_.waitIdleForTest(3000);
            check(m.musicLyricsNudgeMs == -1000 && nudgeFiles() == filesBefore + 1 &&
                      fs::exists(cacheDir + "/" + ownLyricsNudgeFileName(local)),
                  "app: an own-lyrics nudge is kept in its hashed nudge file");
            app.lyricsToolAction(0, kMusicHitLyricsAnother);
            check(app.onlineLyrics_.fetchCountForTest() == fetchesBefore && m.musicLyrics.available,
                  "app: Try another match is only for lyrics from LRCLIB");
            m.musicLyrics = {};
            m.musicOwnNudgePath.clear();
            m.musicLyricsNudgeMs = 0;
            m.musicOnlineState = 0;
            m.musicOnlinePath.clear();
        }
    }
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
        music->musicTab = 2;  // (the lyrics were open for the last music on this screen)
        app.loadMedia(first, 0);
        if (!pump([&] { app.pollMediaOpens(Clock::now()); }, [&] { return music->open; })) {
            check(false, "open a tagged audio track through App using the capture sink");
            return;
        }
        check(music->musicTab == kMusicOpenTab, "music opened on a screen starts on the Queue (Lyrics was open before)");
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
        check(app.renderer_.musicPanel_.open && app.renderer_.musicPanel_.tab == kMusicOpenTab &&
                  app.renderer_.musicViews_[VulkanRenderer::kMusicPanelViewSlot].active,
              "the side panel gets the background music's view (the Queue: the tab its screen opened on)");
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
        screenYields(app, home, first, last, pump);
        lookAround(app, home, last, pump);
#else
        (void)home;
        skip("capture sink unavailable for the background music checks");
#endif
    }

#ifdef PIXELVR_HAVE_PULSE
    // Stage S3: music the user opens plays in the side panel (B), a video with sound leaves it playing
    // (D4), and the arrow / Maximize / Minimize / Close move between the states.
    // Something else opens on the screen where the music plays: the music moves to the side panel and plays on.
    template <typename Pump>
    static void screenYields(App& app, const std::string& home, const std::string& first, const std::string& last,
                             const Pump& pump) {
        std::printf("== A video, picture or web page on the music's screen: the music moves to the side panel\n");
        using Clock = std::chrono::steady_clock;
        constexpr int kBg = App::kBackgroundMusicSlot;
        const std::string video = home + "/panel-video.mkv", vrVideo = home + "/panel-video_180_sbs.mkv";
        const std::string picture = home + "/yield-picture.png";
        std::error_code ec;
        std::filesystem::copy_file(video, vrVideo, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec || !runCmd("ffmpeg -v error -y -f lavfi -i testsrc=size=64x36:rate=1 -frames:v 1 '" + picture + "'")) {
            check(false, "create a picture and a VR video for the music's screen checks");
            return;
        }
        const auto silent = [](const int16_t*, size_t) {};
        const bool wasMulti = app.settings_.multiScreen(), wasFollow = app.settings_.audioFollow();
        const auto settle = [&](int slot) {
            return pump([&] { app.pollMediaOpens(Clock::now()); }, [&] { return !app.screens_[slot].opening; }) &&
                   app.screens_[slot].open;
        };
        const auto closeAll = [&] {
            for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                if (app.slotActive(i)) app.closeMedia(i);
            }
            app.stopBackgroundMusic();
            app.selectScreen(0);
            app.actionMenu_ = {};
        };
        // The two songs on a screen, the second one playing, a little way in.
        const auto musicOn = [&](int slot) -> App::ScreenState* {
            for (App::ScreenState& s : app.screens_) s.engine.setAudioSinkForTest(silent);
            App::ScreenState* m = &app.screens_[slot];
            app.loadMedia(last, slot);
            if (!settle(slot)) return nullptr;
            m->queue.set({first, last}, 1, &m->musicTags);
            m->engine.seek(2.0);
            pump([] {}, [&] { return m->engine.position() > 1.5; });
            app.renderer_.setDockHint(std::string(), 0.0f);
            app.musicPanelOpen_ = false;
            return app.isMusicScreen(slot) ? m : nullptr;
        };
        const auto movedOn = [&](App::ScreenState* m) {
            return m != nullptr && &app.screens_[kBg] == m && app.backgroundRestoreSlot_ >= 0 && m->open && !m->opening &&
                   m->path == last && m->queue.size() == 2 && m->queue.current() == 1 && !m->engine.paused() && !m->muted &&
                   m->engine.position() > 1.5 && app.musicPanelOpen_ &&
                   app.renderer_.dockHintText_ == "Music moved to the side panel";
        };
        for (const bool multi : {false, true}) {
            app.settings_.benchSetMultiScreen(multi);
            const std::string tag = multi ? " (multi-screen)" : " (one screen)";
            App::ScreenState* m = musicOn(0);
            check(m != nullptr, "music plays on screen 1" + tag);
            app.loadMedia(video, 0);
            check(movedOn(m) && settle(0) && !app.isMusicScreen(0) && app.screens_[0].path == video && app.selectedScreen_ == 0 &&
                      !app.renderer_.musicViews_[0].active && movedOn(m),
                  "a video takes the music's screen: the same session plays on in the side panel, at its place" + tag);
            closeAll();
            m = musicOn(0);
            app.openPicture(picture, 0);
            check(movedOn(m) && app.screens_[0].picture && app.screens_[0].path == picture, "a picture does the same" + tag);
            closeAll();
            m = musicOn(0);
            app.loadMedia(picture, 0);
            check(movedOn(m) && app.screens_[0].picture, "a picture opened like a file does the same" + tag);
            closeAll();
            m = musicOn(0);
            app.loadWeb(0, "about:blank", false, true);
            check(movedOn(m) && !app.isMusicScreen(0), "a web page does the same" + tag);
            closeAll();
            // Other music replaces it; closing the screen stops it.
            m = musicOn(0);
            app.loadMedia(first, 0);
            check(settle(0) && app.backgroundRestoreSlot_ < 0 && app.isMusicScreen(0) && app.screens_[0].path == first,
                  "another song on the music's screen replaces the music" + tag);
            app.closeMedia(0);
            check(app.backgroundRestoreSlot_ < 0 && !app.slotActive(0), "closing the music's screen stops the music" + tag);
            closeAll();
        }
        const auto caption = [&](int slot) { return app.actionMenu_.pickerReplace[static_cast<std::size_t>(slot)]; };
        // The picker says what happens; a free screen stays the choice it starts on.
        {
            App::ScreenState* m = musicOn(0);
            app.openPlayTargetMenu(video);
            check(app.actionMenu_.selectedOption == 1 && app.actionMenu_.options[0] == "Replace" &&
                      caption(0) == "Play on screen 1 (the music moves to the side panel)" && caption(1).empty(),
                  "picker: the music's screen says that the music moves to the side panel");
            app.openPlayTargetMenu(first);
            check(caption(0) == "Replace the music on screen 1", "picker: other music replaces the music");
            app.openPlayTargetMenu(App::kWebPath);
            check(caption(0).find("moves to the side panel") != std::string::npos, "picker: a web page moves the music too");
            app.actionMenu_ = {};
            // Another screen: the music stays where it is.
            app.loadMedia(video, 1);
            check(settle(1) && app.isMusicScreen(0) && &app.screens_[0] == m && app.backgroundRestoreSlot_ < 0 && !m->engine.paused(),
                  "a video on another screen leaves the music on its screen");
            // Not the selected screen, and heard only when selected: in the panel it is heard again.
            app.settings_.setAudioFollow(true);
            app.selectScreen(1);
            check(m->muted, "Audio Follows Selection mutes the music's screen");
            app.loadMedia(video, 0);
            check(movedOn(m) && settle(0) && app.selectedScreen_ == 0 && app.screens_[1].open,
                  "a video on the music's screen while another one is selected: the music moves and is heard");
            app.settings_.setAudioFollow(wasFollow);
            closeAll();
            // On the second screen: the video gets the music's place in the layout and that screen's volume.
            m = musicOn(1);
            app.screens_[1].volume = 0.4f;
            const VulkanRenderer::ScreenPlacement before = app.renderer_.screenPlacement(1);
            app.loadMedia(video, 1);
            const VulkanRenderer::ScreenPlacement after = app.renderer_.screenPlacement(1);
            check(movedOn(m) && settle(1) && app.screens_[1].path == video && app.selectedScreen_ == 1 && before.active && after.active &&
                      after.scale == before.scale && after.center[0] == before.center[0] && after.center[1] == before.center[1] &&
                      after.center[2] == before.center[2],
                  "a video on screen 2, where the music plays: it takes the music's place in the layout");
            check(app.screens_[1].volume == 0.4f && m != nullptr && m->volume == 0.4f, "the screen and the music both keep the volume");
            closeAll();
            app.screens_[1].volume = 1.0f;
        }
        // A 180 video in a Play Folder playlist, stepped to beside the music: the same words as from Files.
        {
            App::ScreenState* m = musicOn(1);
            app.loadMedia(video, 0);
            const bool both = settle(0) && m != nullptr && app.isMusicScreen(1);
            app.screens_[0].folderVideos = {video, vrVideo};
            app.screens_[0].videoPlaylist = true;
            app.screens_[0].openedAt = Clock::now() - std::chrono::seconds(10);
            app.playPlaylistItem(0, vrVideo);
            check(both && app.actionMenu_.page == menupage::VrQuestion &&
                      app.actionMenu_.subtitle == "180° and 360° videos play on their own, so the music moves to the side panel.",
                  "a Play Folder video that asks for the VR question says that the music moves");
            app.clearPendingPlayFolder();
            closeAll();
        }
        // An .m3u8 that is a video after all (HLS) makes the music move; one with songs replaces the queue on its screen.
        app.settings_.benchSetMultiScreen(false);
        {
            const std::string hls = home + "/stream.m3u8", songs = home + "/songs.m3u8";
            std::ofstream(songs) << "#EXTM3U\n" << first << "\n";
            const bool made = runCmd("ffmpeg -v error -y -f lavfi -i testsrc=size=64x36:rate=10:duration=6 -f lavfi -i sine=duration=6 "
                                     "-c:v mpeg4 -c:a mp2 -f hls -hls_time 2 -hls_list_size 0 '" + hls + "'");
            const auto read = [&] { return pump([&] { app.pollPanelPlaylistOpen(); }, [&] { return !app.panelPlaylistOpen_; }); };
            App::ScreenState* m = musicOn(0);
            const bool taken = app.openMusicRouted(songs) && read() && settle(0);
            check(taken && app.isMusicScreen(0) && app.backgroundRestoreSlot_ < 0 && app.screens_[0].path == first,
                  "a .m3u8 with songs replaces the queue of the music's screen");
            closeAll();
            m = musicOn(0);
            const bool streams = made && app.openMusicRouted(hls) && read();
            check(streams && movedOn(m) && settle(0) && !app.isMusicScreen(0) && app.screens_[0].path == hls && movedOn(m),
                  "an HLS .m3u8 takes the music's screen like any video: the music plays on in the side panel");
            // The hub strip's panel button, on the Settings page: one state for both places, the hub stays.
            app.musicPanelOpen_ = false;
            app.settings_.open();
            app.applyMusicUiEvent(MusicUiEvent::ArrowTab);
            app.updateMusicPanel();
            check(app.settings_.isOpen() && app.hubIsOpen() && app.musicPanelOpen_ && app.renderer_.musicPanel_.open,
                  "the hub's panel button slides the side panel out and the hub stays");
            XrInputState in;
            app.handleMusicPanelClick(kMusicHitPanelTabQueue, in);
            check(app.hubIsOpen() && app.musicPanelTab_ == static_cast<int>(MusicPanelTab::Queue),
                  "the panel's tabs work beside the hub");
            // Maximize from beside the hub: onto a screen, the hub closes.
            app.closeMedia(0);
            app.handleMusicPanelClick(kMusicHitPanelMaximize, in);
            check(!app.hubIsOpen() && app.backgroundRestoreSlot_ < 0 && !app.musicPanelOpen_ && !app.hudDismissed_ &&
                      app.isMusicScreen(app.selectedScreen_),
                  "Maximize beside the hub puts the music on a screen and closes the hub");
            closeAll();
            musicOn(0);
            app.minimizeMusic();
            app.settings_.open();
            const bool beside = app.backgroundRestoreSlot_ >= 0 && app.hubIsOpen();
            app.handleMusicPanelClick(kMusicHitPanelClose, in);
            check(beside && app.backgroundRestoreSlot_ < 0 && app.settings_.isOpen() && !app.browser_.isOpen(),
                  "the panel's Close beside the hub ends the music and leaves the hub's page");
            app.closeHub();
            closeAll();
        }
        app.settings_.benchSetMultiScreen(true);
        // A 180 / 360 video plays alone: the music moves from any screen, the question says so.
        for (int slot = 0; slot < 2; ++slot) {
            const std::string tag = " (music on screen " + std::to_string(slot + 1) + ")";
            App::ScreenState* m = musicOn(slot);
            app.playOnScreenFromBrowser(vrVideo);
            check(app.actionMenu_.page == menupage::VrQuestion &&
                      app.actionMenu_.subtitle.find("the music moves to the side panel") != std::string::npos,
                  "the VR question says that the music moves" + tag);
            app.actionMenu_ = {};
            app.loadMedia(vrVideo, 0);
            check(movedOn(m) && settle(0) && app.screens_[0].projection != 0 && !app.slotActive(1) && movedOn(m),
                  "a VR video leaves the music playing in the side panel" + tag);
            closeAll();
        }
        // Where the music cannot go to the panel it is replaced, as before, and the picker says so.
        {
            App::ScreenState* m = musicOn(0);
            if (m != nullptr) m->queue.set({last, home + "/private.pvrv"}, 0);
            app.openPlayTargetMenu(video);
            check(caption(0) == "Replace screen 1 (the music stops)" && !app.yieldMusicScreen(0),
                  "picker: a queue with vault music never goes to the side panel");
            app.actionMenu_ = {};
            app.loadMedia(video, 0);
            check(settle(0) && app.backgroundRestoreSlot_ < 0 && !app.musicPanelOpen_ && app.screens_[0].path == video &&
                      app.renderer_.dockHintText_.empty(),
                  "a video on a screen with vault music replaces it: nothing in the side panel, no notice");
            closeAll();
            m = musicOn(0);
            app.backgroundRestoreSlot_ = 1;  // (other music is in the panel)
            app.openPlayTargetMenu(video);
            check(caption(0) == "Replace screen 1 (the music stops)" && !app.yieldMusicScreen(0),
                  "picker: with other music in the side panel this one stops");
            app.backgroundRestoreSlot_ = -1;
            closeAll();
        }
        app.settings_.benchSetMultiScreen(wasMulti);
    }

    // The real room on a button (Options) with real playback: who pauses and who goes on, also when the music
    // moves to the side panel meanwhile. (Uses the video and the picture of screenYields.)
    template <typename Pump>
    static void lookAround(App& app, const std::string& home, const std::string& song, const Pump& pump) {
        std::printf("== The real room on a button: screens, side panel music and slideshows wait and go on\n");
        using Clock = std::chrono::steady_clock;
        const std::string video = home + "/panel-video.mkv", picture = home + "/yield-picture.png";
        const auto silent = [&] {  // (Stop leaves an engine without it)
            for (App::ScreenState& s : app.screens_) s.engine.setAudioSinkForTest([](const int16_t*, size_t) {});
        };
        silent();
        app.xr_.alphaBlendOffered_ = app.xr_.sessionRunning_ = true;
        const auto state = app.xr_.sessionState_;
        app.xr_.sessionState_ = XR_SESSION_STATE_FOCUSED;
        app.playbackPausedForAbsence_.store(false);  // (left by the headset checks; the watchdog clears it)
        app.closeHub();
        const auto frame = [&](bool options, bool play = false) {
            XrInputState raw;
            raw.options = options;
            raw.togglePlay = play;
            XrInputState in = raw;
            if (app.look_.active()) App::quietForLook(in);
            app.updateLookAround(raw, false, Clock::now(), in);
            return in;
        };
        const auto settle = [&](int slot) {  // (the frames go on while it opens)
            return pump([&] { app.pollMediaOpens(Clock::now()); frame(false); }, [&] { return !app.screens_[slot].opening; }) &&
                   app.screens_[slot].open;
        };
        const auto plays = [&](int slot) { return app.screens_[slot].open && !app.screens_[slot].engine.paused(); };
        constexpr int kBg = App::kBackgroundMusicSlot;

        app.loadMedia(song, 0);
        bool ok = settle(0) && plays(0);
        app.loadMedia(video, 0);  // (the music goes to the side panel)
        ok = ok && settle(0) && plays(0) && plays(kBg) && app.backgroundRestoreSlot_ >= 0;
        check(ok, "a video on the screen, its music in the side panel, both play");
        const bool ate = !frame(true).options;
        check(ate && app.look_.active() && !plays(0) && !plays(kBg) && app.renderer_.lookHint_.find("Back to the video") != std::string::npos,
              "the button: the video and the side panel's music pause");
        app.updateMusicPanel();
        check(!app.renderer_.musicPanel_.visible, "... and the side panel goes away");
        frame(true);
        app.updateMusicPanel();
        check(!app.look_.active() && plays(0) && plays(kBg) && app.renderer_.musicPanel_.visible, "again: both go on, the panel is back");
        frame(true);
        app.pauseMediaForAbsence();
        frame(false);
        app.playbackPausedForAbsence_.store(false);
        frame(false);
        const bool waits = app.look_.active() && !plays(0) && !plays(kBg);
        frame(true);
        check(waits && plays(0) && plays(kBg) && !app.screens_[kBg].musicPausedForHeadset,
              "the headset off and on meanwhile: nothing starts by itself, the button brings both back");
        app.screens_[kBg].engine.setPaused(true);
        frame(true);
        const bool still = !plays(0) && !plays(kBg);
        const bool toggles = frame(false, true).togglePlay;  // (Play: back, and the video simply goes on)
        check(still && !toggles && plays(0) && !plays(kBg), "music the user had paused stays paused");

        // Only the music, in the side panel.
        app.closeMedia(0);
        app.closeHub();  // (without a screen it may have opened)
        app.screens_[kBg].engine.setPaused(false);
        frame(true);
        check(app.look_.active() && !plays(kBg) && app.renderer_.lookHint_.find("Back to the music") != std::string::npos,
              "with only the side panel's music the button works too");
        frame(true);
        check(plays(kBg), "... and the music goes on");

        // A slideshow stands still, the music with it.
        app.openPicture(picture, 0);
        frame(true);
        const bool held = app.picturesHeld() && !plays(kBg);
        frame(true);
        check(held && !app.picturesHeld() && plays(kBg), "a slideshow and the music beside it stand still, and go on");
        app.closeMedia(0);
        app.stopBackgroundMusic();

        // The music makes room for a file only while the room shows.
        for (const bool playing : {true, false}) {
            app.closeHub();
            silent();
            app.loadMedia(song, 0);
            ok = settle(0);
            app.screens_[0].engine.setPaused(!playing);
            frame(true);
            app.loadMedia(video, 0);
            ok = ok && settle(0) && app.backgroundRestoreSlot_ >= 0;
            for (int i = 0; i < 3; ++i) frame(false);
            const bool wait = app.look_.active() && !plays(0) && !plays(kBg);
            frame(true);
            if (!ok || !wait || !plays(0)) std::printf("      opened and moved %d, waits %d, the video plays %d\n", ok, wait, plays(0));
            check(ok && wait && plays(0) && plays(kBg) == playing,
                  playing ? "music that moves to the side panel meanwhile waits too, and goes on"
                          : "... and stays paused there if the user had paused it");
            app.closeMedia(0);
            app.stopBackgroundMusic();
        }
        // The vault locks over the only video: nothing to go back to, and no word that there was something.
        app.closeHub();
        silent();
        app.loadMedia(video, 0);
        ok = settle(0);
        frame(true);
        ok = ok && app.look_.active() && !app.renderer_.lookHint_.empty();
        app.closeMedia(0);
        app.performVaultLock();
        const bool quiet = app.renderer_.lookHint_.empty();
        frame(false);
        XrInputState any;
        any.select = true;
        XrInputState rest = any;
        app.updateLookAround(any, false, Clock::now(), rest);
        check(ok && quiet && !app.look_.active() && app.renderer_.lookHint_.empty(),
              "the last screen closes with the vault: the room ends, no button says \"Back to the video\"");
        // Over a frame step (a paused video): the taps that still wait are dropped, the one step that runs ends behind
        // the room, and the video stands there, still paused, ready for the next step or Play.
        for (const bool leaveWithPlay : {false, true}) {
            app.closeHub();
            silent();
            app.selectScreen(0);
            app.loadMedia(video, 0);
            ok = settle(0);
            MediaEngine& engine = app.screens_[0].engine;
            VideoFrame picture0;
            double at = -1.0;
            const auto look = [&] {
                while (engine.latestFrame(picture0)) at = picture0.pts;
            };
            const auto shown = [&] {  // the seek or the step is over and its picture taken
                using Status = MediaEngine::FrameStepStatus;
                return pump(look, [&] { return !engine.seekPending() && engine.frameStepState().status != Status::Busy && at >= 0.0; });
            };
            const auto step = [&](int dir, int taps) {
                for (int i = 0; i < taps; ++i) app.frameStepRepeat_.press(dir, 0, Clock::now());
                app.updateFrameStepHold(XrInputState{}, Clock::now(), true);
                return engine.frameStepState().status == MediaEngine::FrameStepStatus::Busy;
            };
            engine.setPaused(true);
            engine.seek(0.5);
            ok = ok && shown() && app.frameStepDockActive();
            const double from = at, tick = 1.0 / std::max(1.0, engine.frameRate());
            const bool ran = step(-1, 3);
            frame(true);
            const bool dropped = app.look_.active() && app.frameStepRepeat_.dir() == 0;
            ok = ok && shown();
            for (int i = 0; i < 3; ++i) {
                frame(false);
                app.updateFrameStepHold(XrInputState{}, Clock::now(), false);
                look();
            }
            const bool one = std::fabs(from - at - tick) < 0.5 * tick;
            const bool play = leaveWithPlay ? frame(false, true).togglePlay : frame(true).togglePlay;
            if (!ok || !ran || !dropped || !one) std::printf("      ready %d, ran %d, dropped %d, from %.3f to %.3f\n", ok, ran, dropped, from, at);
            check(ok && ran && dropped && one && !app.look_.active() && !plays(0) && play == leaveWithPlay,
                  leaveWithPlay ? "... and Play brings it back and is a real Play" : "over a running frame step: that one ends, the waiting ones do not come, the video stays paused");
            if (leaveWithPlay) {
                const double before = at;
                app.curTogglePause();
                check(plays(0) && pump(look, [&] { return at > before + 2.0 * tick; }), "... which goes on from the stepped picture");
            } else {
                const double before = at;
                check(step(1, 1) && shown() && std::fabs(at - before - tick) < 0.5 * tick, "... and the next step goes on from there");
            }
            app.frameStepRepeat_.cancel();
            app.closeMedia(0);
        }
        app.selectScreen(0);
        app.renderer_.showLookHint({});
        app.renderer_.setDockHint(std::string(), 0.0f);
        app.xr_.alphaBlendOffered_ = app.xr_.sessionRunning_ = false;
        app.xr_.sessionState_ = state;
    }

    // The music-only dock's sticks and buttons act on the music, not on the empty selected screen.
    template <typename Pump>
    static void musicOnlyControls(App& app, App::ScreenState& panel, const Pump& pump) {
        const auto pos = [&] { return panel.engine.position(); };
        const auto settle = [&](double want) {
            return pump([] {}, [&] { return std::fabs(pos() - want) < 1.0; });
        };
        check(app.musicOnlyDock() && !app.cur().open, "no screen open: the music-only dock");
        const bool wasPaused = panel.engine.paused();
        if (!wasPaused) panel.engine.setPaused(true);
        const double dur = panel.engine.duration();
        panel.engine.seek(0.0);
        settle(0.0);
        const float screenVol = app.cur().volume;
        panel.volume = 0.5f;
        panel.muted = true;
        check(app.musicOnlyDockPad(1) && std::fabs(panel.volume - 0.55f) < 1e-4f && !panel.muted && app.musicOnlyDockPad(2) &&
                  std::fabs(panel.volume - 0.50f) < 1e-4f && app.cur().volume == screenVol,
              "D-pad up / down: the music's volume (5 %, unmutes), not the empty screen's");
        panel.volume = 1.0f;
        // (The test tracks are short: a step past the end lands at the end, one back at the start.)
        const bool fwd = app.musicOnlyDockPad(4) && settle(std::min(10.0, dur));
        const bool back = app.musicOnlyDockPad(3) && settle(0.0);
        check(fwd && back, "D-pad right / left: the music 10 s on and back");
        app.seekStepArmed_ = true;
        check(!app.musicOnlyDockStep(0.5f, 0.0f, false) && !app.musicOnlyDockStep(0.8f, 0.9f, false) &&
                  !app.musicOnlyDockStep(0.9f, 0.0f, true),
              "left stick: half a push, a mostly vertical one or one with a bumper held does nothing");
        const bool step = app.musicOnlyDockStep(0.9f, 0.1f, false) && !app.musicOnlyDockStep(0.9f, 0.1f, false) &&
                          settle(std::min(30.0, dur));
        app.musicOnlyDockStep(0.0f, 0.0f, false);
        const bool stepBack = app.musicOnlyDockStep(-0.9f, 0.1f, false) && settle(0.0);
        app.musicOnlyDockStep(0.0f, 0.0f, false);
        check(step && stepBack, "left stick right / left: 30 s on and back, one step a push");
        if (!wasPaused) panel.engine.setPaused(false);
        // With a screen open the dock is that screen's: nothing is taken.
        app.screens_[1].open = true;
        const bool none = !app.musicOnlyDockPad(1) && !app.musicOnlyDockPad(4) && !app.musicOnlyDockStep(0.9f, 0.0f, false) &&
                          !app.musicOnlyDockTrack(1);
        app.screens_[1].open = false;
        app.seekStepArmed_ = true;
        check(none && panel.volume == 1.0f, "with a screen open they leave the music alone");
        // A bumper tap: the previous-track rule (a single track: back to its start within the dock's rules).
        const int at = panel.queue.current();
        check(app.musicOnlyDockTrack(-1) && panel.queue.current() == at, "a bumper tap is the music's (Previous on a single track)");
    }

    // The drawer beside the hub (there at once) and after it closes: it slides out at full strength, as for its button; a faded dock brings it
    // back by fading.
    static void drawerAfterHub(App& app) {
        VulkanRenderer& r = app.renderer_;
        using Clock = std::chrono::steady_clock;
        const auto step = [&] {
            r.musicPanelAnimT_ = Clock::now() - std::chrono::milliseconds(20);
            r.updateMusicPanelState();
        };
        app.updateMusicPanel();
        r.musicPanel_.visible = r.musicPanel_.open = true;
        r.musicPanel_.pinned = false;
        r.controlBarVisible_ = true;
        const bool browser = r.browserVisible_;
        r.browserVisible_ = false;
        step();  // (the music plays before the hub opens)
        r.browserVisible_ = true;
        step();
        const bool beside = r.musicPanelAlpha_ == 1.0f && r.musicPanelEase_ == 1.0f && r.musicPanelAtHub_;
        r.browserVisible_ = false;
        step();
        const bool starts = r.musicPanelAlpha_ == 1.0f && r.musicPanelEase_ > 0.0f && r.musicPanelEase_ < 0.1f;
        bool rises = true;
        float last = r.musicPanelEase_;
        for (int i = 0; i < 12; ++i) {
            step();
            rises = rises && r.musicPanelEase_ >= last && r.musicPanelAlpha_ == 1.0f;
            last = r.musicPanelEase_;
        }
        check(beside && starts && !r.musicPanelAtHub_ && rises && last == 1.0f,
              "beside the hub at once; after it the panel slides out of the dock (no fade)");
        r.controlBarVisible_ = false;
        for (int i = 0; i < 12; ++i) step();
        const bool faded = r.musicPanelAlpha_ == 0.0f && r.musicPanelEase_ == 1.0f;
        r.controlBarVisible_ = true;
        step();
        check(faded && r.musicPanelAlpha_ > 0.0f && r.musicPanelAlpha_ < 0.5f && r.musicPanelEase_ == 1.0f,
              "a dock that faded brings the panel back in place, fading with it");
        // Pushed in before the hub: nothing slides after it.
        r.musicPanel_.open = false;
        r.browserVisible_ = true;
        step();
        r.browserVisible_ = false;
        for (int i = 0; i < 3; ++i) step();
        check(r.musicPanelEase_ == 0.0f && !r.musicPanelDrawn_, "a pushed-in panel stays in after the hub");
        r.browserVisible_ = browser;
        app.updateMusicPanel();
    }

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
        app.musicPanelTab_ = 2;  // (the lyrics were open for the last music)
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
                  app.musicPanelTab_ == kMusicOpenTab && app.musicPanelPinned_ && app.musicUiState() == MusicUiState::Panel,
              "opening music plays it in the side panel, popped out on the Queue with the saved pin; the video stays");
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
        musicOnlyControls(app, *panel, pump);
        drawerAfterHub(app);
        // The tab stays for this music: pushed in and out, a track change (and Maximize / Minimize below).
        XrInputState tabIn{};
        app.handleMusicPanelClick(kMusicHitPanelTabLyrics, tabIn);
        check(app.musicPanelTab_ == 2, "a click on Lyrics shows the Lyrics tab");
        // The arrow: Panel <-> Strip.
        app.applyMusicUiEvent(MusicUiEvent::ArrowTab);
        check(!app.musicPanelOpen_ && app.musicUiState() == MusicUiState::Strip, "the arrow pushes the panel back (A)");
        app.applyMusicUiEvent(MusicUiEvent::ArrowTab);
        check(app.musicPanelOpen_ && app.musicUiState() == MusicUiState::Panel, "the arrow pops it out again (B)");
        check(app.musicPanelTab_ == 2, "pushing the panel in and out keeps its tab");
        app.playBackgroundTrack(panel->queue.current());
        pump(update, opened);
        check(app.musicPanelTab_ == 2 && panel->open, "a track change keeps the panel's tab");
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
            // Owner 2026-12-21: the panel's Maximize click with 3 screens showed nothing (the hub's toast is not
            // drawn while the hub is closed). The refusal now lands on the panel itself.
            {
                XrInputState clickIn{};
                app.musicPanelNotice_.clear();
                app.handleMusicPanelClick(kMusicHitPanelMaximize, clickIn);
                app.updateMusicPanel();
                const std::string want = musicMaximizeRefusedText(false, true, 3);
                check(app.backgroundRestoreSlot_ >= 0 && &app.screens_[App::kBackgroundMusicSlot] == panel &&
                          app.musicPanelOpen_ && app.musicMaximizeRefusal() == want &&
                          app.renderer_.musicPanel_.notice == want && app.renderer_.musicPanel_.noticeWarn,
                      "3 screens open: the panel's Maximize click shows the refusal on the panel itself");
                const std::vector<std::string> nl = musicPanelNoticeLines(want);
                check(nl.size() == 2 && nl[0] == "All 3 screens are in use" &&
                          nl[1] == "Close one to show the music on a screen" &&
                          musicPanelNoticeLines("The track is still opening").size() == 1,
                      "the panel's notice splits into the reason and the advice");
                app.musicPanelNoticeUntil_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
                app.updateMusicPanel();
                check(app.renderer_.musicPanel_.notice.empty(), "the panel's notice goes after its time");
            }
            // One free screen (screen 2): Maximize uses it.
            app.screens_[2].open = false;
            std::vector<bool> occ = {true, true, false};
            check(musicRestoreSlot(app.backgroundRestoreSlot_, occ) == 2, "with screen 3 free the music would go there");
            check(app.musicMaximizeRefusal().empty(), "with screen 3 free Maximize has no refusal");
            for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) app.screens_[i].open = wasOpen[i];
            app.settings_.benchSetMultiScreen(wasMulti);
        }
        // Maximize (C) and Minimize (B again).
        if (!app.restoreBackgroundMusic()) {
            check(false, "Maximize puts the side panel's music on a screen");
            return;
        }
        check(app.musicUiState() == MusicUiState::Screen && app.backgroundRestoreSlot_ < 0, "Maximize: on a screen (C)");
        for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
            if (app.isMusicScreen(i)) check(app.screens_[i].musicTab == 2, "Maximize keeps the tab (Lyrics)");
        }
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
        check(app.musicPanelTab_ == 2, "Minimize keeps the tab (Lyrics)");
        // Opening another file replaces the panel's queue (one music at a time).
        app.stopBackgroundMusic();
        check(app.musicUiState() == MusicUiState::None && !app.renderer_.miniPlayer_.active, "Close: no music UI");
        panel = &app.screens_[App::kBackgroundMusicSlot];
        panel->engine.setAudioSinkForTest(silent);
        check(app.openMusicInPanel(last, {first, last}, true) && panel->queue.size() == 2 &&
                  panel->queue.current() == 1,
              "Play Folder music opens in the panel with the folder's list from the chosen track");
        check(app.musicPanelTab_ == kMusicOpenTab, "Play Folder music starts on the Queue (Lyrics was open before)");
        app.musicPanelTab_ = 2;
        pump(update, opened);
        app.stopBackgroundMusic();
        // From the main menu: it stays open with the panel beside it; a menu over it goes (2026-12-25).
        for (const bool folder : {false, true}) {
            const std::string how = folder ? " (Play Folder)" : " (one song)";
            panel = &app.screens_[App::kBackgroundMusicSlot];
            panel->engine.setAudioSinkForTest(silent);
            app.browser_.setOpen(true);
            app.actionMenu_.visible = true;
            if (folder) app.startFolderMusic({first, last}, first);
            else app.playFromBrowser(first);
            check(app.backgroundRestoreSlot_ >= 0 && app.browser_.isOpen() && app.hubIsOpen() && app.musicPanelOpen_ &&
                      !app.actionMenu_.visible && panel->queue.size() == (folder ? 2 : 1),
                  "music started from the main menu leaves it open, the side panel comes out beside it" + how);
            pump(update, opened);
            app.stopBackgroundMusic();
            check(app.browser_.isOpen(), "and it is still open when that music ends" + how);
            app.browser_.setOpen(false);
        }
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
        check(app.musicPanelTab_ == kMusicOpenTab, "a playlist starts on the Queue (Lyrics was open before)");
        pump(update, opened);
        app.stopBackgroundMusic();
        panel = &app.screens_[App::kBackgroundMusicSlot];
        panel->engine.setAudioSinkForTest(silent);
        app.browser_.setOpen(true);
        app.playFromBrowser(m3u);
        const bool fromMenu = pump([&] { app.pollPanelPlaylistOpen(); },
                                   [&] { return !app.panelPlaylistOpen_ && app.backgroundRestoreSlot_ >= 0; });
        check(fromMenu && app.browser_.isOpen() && app.musicPanelOpen_, "a playlist from the main menu leaves it open too");
        app.browser_.setOpen(false);
        pump(update, opened);
        app.stopBackgroundMusic();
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
        // (Slow on its own is slow every time; a busy PC is not.)
        double prepareMs = r.prepareMs, takeMs = r.maxTakeMs;
        for (int again = 0; again < 3 && r.opened && (prepareMs >= 1.0 || takeMs >= 1.0); ++again) {
            const GaplessRun t = runGapless(a, b);
            prepareMs = std::min(prepareMs, t.prepareMs);
            takeMs = std::min(takeMs, t.maxTakeMs);
        }
        const std::string n = std::string("gapless ") + cs.name + ": ";
        check(r.opened && r.prepared, n + "opened, next track prepared");
        check(r.changes == 1 && r.path == b && r.fingerprint == "fp-test", n + "one track change, to B, fingerprint from the worker");
        check(r.posAfter >= 0.0 && r.posAfter < 0.5, n + "position restarts near 0 at the change (" + std::to_string(r.posAfter) + ")");
        const double durA = static_cast<double>(cut) / cs.rate, durB = 4.0 - durA;
        check(std::fabs(r.durBefore - durA) < 0.1 && std::fabs(r.durAfter - durB) < 0.1 && r.durationHeld,
              n + "duration is A's until the change, then B's");
        check(r.commitToTakeSec > 0.0 && r.commitToTakeSec < 2.0,
              n + "committed at most ~1.5 s before it is heard (" + std::to_string(r.commitToTakeSec) + " s)");
        check(prepareMs < 1.0 && takeMs < 1.0,
              n + "prepareNext / takeTrackChange are cheap (" + std::to_string(prepareMs) + " / " +
                  std::to_string(takeMs) + " ms)");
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
            double ms = 1e9;
            bool none = true;
            for (int i = 0; i < 4 && ms >= 2.0; ++i) {  // (the best of a few: a busy PC)
                const auto t0 = std::chrono::steady_clock::now();
                e.prepareNext(firstB, o);
                e.cancelNext();
                ms = std::min(ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                none = none && e.nextState() == MediaEngine::NextState::None;
            }
            check(ms < 2.0 && none, "gapless: cancelNext while preparing is instant (" +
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

// The wide-angle metadata rules (docs/VR_FISHEYE.md section 8): the container's spherical bounds
// give the real span of a centred crop, and everything else reads exactly as before.
#ifdef PIXELVR_HAVE_MEDIA
static void testFisheyeMetadata() {
    std::printf("== Fisheye / wide-angle metadata\n");
    // A stream as the demuxer leaves it: codec parameters with side data.
    struct FakeStream {
        AVStream stream{};
        AVCodecParameters par{};
        FakeStream() { stream.codecpar = &par; }
        ~FakeStream() { av_packet_side_data_free(&par.coded_side_data, &par.nb_coded_side_data); }
        void spherical(AVSphericalProjection projection, double l, double t, double r, double b) {
            AVPacketSideData* sd = av_packet_side_data_new(&par.coded_side_data, &par.nb_coded_side_data,
                                                           AV_PKT_DATA_SPHERICAL, sizeof(AVSphericalMapping), 0);
            auto* m = reinterpret_cast<AVSphericalMapping*>(sd->data);
            m->projection = projection;
            m->bound_left = static_cast<uint32_t>(l * 4294967296.0);  // 0.32 fixed point
            m->bound_top = static_cast<uint32_t>(t * 4294967296.0);
            m->bound_right = static_cast<uint32_t>(r * 4294967296.0);
            m->bound_bottom = static_cast<uint32_t>(b * 4294967296.0);
        }
        void stereo3d(AVStereo3DType type, int flags = 0) {
            AVPacketSideData* sd = av_packet_side_data_new(&par.coded_side_data, &par.nb_coded_side_data,
                                                           AV_PKT_DATA_STEREO3D, sizeof(AVStereo3D), 0);
            reinterpret_cast<AVStereo3D*>(sd->data)->type = type;
            reinterpret_cast<AVStereo3D*>(sd->data)->flags = flags;
        }
    };
    {
        FakeStream s;
        const FormatHint h = formatFromMetadata(&s.stream);
        check(h.projection == -1 && h.stereo == -1 && h.hAngle == 0 && h.vAngle == 0,
              "metadata: no side data says nothing");
        check(formatFromMetadata(nullptr).projection == -1, "metadata: a null stream says nothing");
    }
    for (const auto& [type, flags, stereo, right] : {std::tuple{AV_STEREO3D_SIDEBYSIDE, AV_STEREO3D_FLAG_INVERT, 1, true},
                                                     std::tuple{AV_STEREO3D_TOPBOTTOM, AV_STEREO3D_FLAG_INVERT, 2, true},
                                                     std::tuple{AV_STEREO3D_TOPBOTTOM, 0, 2, false},
                                                     std::tuple{AV_STEREO3D_2D, AV_STEREO3D_FLAG_INVERT, 0, false}}) {
        FakeStream s;
        s.stereo3d(type, flags);
        const FormatHint h = formatFromMetadata(&s.stream);
        check(h.stereo == stereo && h.rightFirst == right, "metadata: right eye first, type " + std::to_string(type) + " flags " + std::to_string(flags));
    }
    check(stereoFromName("film_3dv.mp4") == 2 && stereoFromName("film 3dv 180.mkv") == 2 && stereoFromName("film_3dh.mp4") == 1 &&
              stereoFromName("my_3dvideo.mp4") == 1 && stereoFromName("x3dv.mp4") == 1 && stereoFromName("film_3d.mkv") == 1,
          "names: _3dv is one above the other, _3dh and plain 3d side by side");
    {
        FakeStream s;
        s.spherical(AV_SPHERICAL_EQUIRECTANGULAR, 0.0, 0.0, 0.0, 0.0);
        s.stereo3d(AV_STEREO3D_SIDEBYSIDE);
        const FormatHint h = formatFromMetadata(&s.stream);
        check(h.projection == 1 && h.stereo == 1 && h.hAngle == 0,
              "metadata: an uncropped sphere is a 360 as before, with its stereo layout");
    }
    {
        // Centred bounds: half the width cropped on each side = 180 across.
        FakeStream s;
        s.spherical(AV_SPHERICAL_EQUIRECTANGULAR, 0.25, 0.0, 0.25, 0.0);
        const FormatHint h = formatFromMetadata(&s.stream);
        check(h.projection == 2 && h.hAngle == 180 && h.vAngle == 180,
              "metadata: centred bounds for 180 keep the span");
    }
    {
        FakeStream s;
        const double side = (1.0 - 144.0 / 360.0) / 2.0;
        s.spherical(AV_SPHERICAL_EQUIRECTANGULAR, side, 0.0, side, 0.0);
        const FormatHint h = formatFromMetadata(&s.stream);
        check(h.projection == 2 && h.hAngle == 144 && h.vAngle == 180,
              "metadata: centred bounds for 144 give 144 across");
    }
    {
        // 220 across: the old rule (cropped over 0.4 = 180, else 360) saw 360 here.
        FakeStream s;
        const double side = (1.0 - 220.0 / 360.0) / 2.0;
        s.spherical(AV_SPHERICAL_EQUIRECTANGULAR, side, 0.0, side, 0.0);
        const FormatHint h = formatFromMetadata(&s.stream);
        check(h.projection == 2 && h.hAngle == 220,
              "metadata: centred bounds for 220 give 220, not a 360");
    }
    {
        // 320 across is over the 300 limit: the old rule decides (barely cropped = 360).
        FakeStream s;
        const double side = (1.0 - 320.0 / 360.0) / 2.0;
        s.spherical(AV_SPHERICAL_EQUIRECTANGULAR, side, 0.0, side, 0.0);
        const FormatHint h = formatFromMetadata(&s.stream);
        check(h.projection == 1 && h.hAngle == 0, "metadata: a span over 300 falls back to the old rule");
    }
    {
        // Off-centre bounds are not a span: the old cropped-over-0.4 rule decides.
        FakeStream s;
        s.spherical(AV_SPHERICAL_EQUIRECTANGULAR, 0.5, 0.0, 0.0, 0.0);
        const FormatHint h = formatFromMetadata(&s.stream);
        check(h.projection == 2 && h.hAngle == 0 && h.vAngle == 0,
              "metadata: off-centre bounds keep the old 180 reading, no span");
        FakeStream s2;
        s2.spherical(AV_SPHERICAL_EQUIRECTANGULAR, 0.3, 0.0, 0.05, 0.0);
        check(formatFromMetadata(&s2.stream).projection == 1,
              "metadata: off-centre and barely cropped stays a 360");
    }
    {
        // A centred vertical crop gives the vertical span next to the horizontal one.
        FakeStream s;
        s.spherical(AV_SPHERICAL_EQUIRECTANGULAR, 0.25, 0.1, 0.25, 0.1);
        const FormatHint h = formatFromMetadata(&s.stream);
        check(h.projection == 2 && h.hAngle == 180 && h.vAngle == 144,
              "metadata: a centred vertical crop gives the vertical span");
        FakeStream s2;
        s2.spherical(AV_SPHERICAL_EQUIRECTANGULAR, 0.25, 0.2, 0.25, 0.0);
        const FormatHint h2 = formatFromMetadata(&s2.stream);
        check(h2.projection == 2 && h2.hAngle == 0 && h2.vAngle == 0,
              "metadata: an off-centre vertical crop keeps the old reading");
    }
    {
        FakeStream s;
        s.spherical(AV_SPHERICAL_EQUIRECTANGULAR_TILE, 0.25, 0.0, 0.25, 0.0);
        s.stereo3d(AV_STEREO3D_TOPBOTTOM);
        const FormatHint h = formatFromMetadata(&s.stream);
        check(h.projection == 2 && h.hAngle == 180 && h.stereo == 2,
              "metadata: the tiled equirect projection reads the same, with top-bottom");
        FakeStream s2;
        s2.spherical(AV_SPHERICAL_CUBEMAP, 0.25, 0.0, 0.25, 0.0);
        s2.stereo3d(AV_STEREO3D_2D);
        const FormatHint h2 = formatFromMetadata(&s2.stream);
        check(h2.projection == -1 && h2.stereo == 0,
              "metadata: a non-equirect projection is ignored, 2D reads mono");
    }
}

namespace pixelvr {
// A remux that leaves the video untouched but adds the container's spherical bounds (and optionally
// a stereo layout) to the stream's codec parameters, the way a camera's file carries them. The MP4
// muxer writes the sv3d box with the bounds only in its unofficial mode, and the vexu box it writes
// next to it drops the bounds again on the way back in (its projection parse starts a fresh spherical
// mapping), so the side data says EQUIRECTANGULAR_TILE: the sv3d writer still writes the equi bounds
// box, the vexu writer declines that projection, and sv3d alone survives the round trip. The stereo
// tag rides in the st3d box; its view stays UNSPEC so no vexu eyes box is written over it. The result
// is read back and checked here, so a muxer that stops carrying the bounds fails this helper's check
// rather than the open checks below.
static bool remuxWithBounds(const std::string& src, const std::string& dst, double hSpan, double vSpan,
                            int stereoType = -1) {
    const int logLevel = av_log_get_level();
    av_log_set_level(AV_LOG_ERROR);  // (the muxer warns about the projection it declines)
    const auto fail = [&]() {
        av_log_set_level(logLevel);
        return false;
    };
    AVFormatContext* in = nullptr;
    if (avformat_open_input(&in, src.c_str(), nullptr, nullptr) < 0) return fail();
    if (avformat_find_stream_info(in, nullptr) < 0) { avformat_close_input(&in); return fail(); }
    const int vIdx = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    AVFormatContext* out = nullptr;
    if (vIdx < 0 || avformat_alloc_output_context2(&out, nullptr, "mp4", dst.c_str()) < 0 || !out) {
        avformat_close_input(&in);
        return fail();
    }
    out->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
    AVStream* ost = avformat_new_stream(out, nullptr);
    AVStream* ist = in->streams[vIdx];
    if (!ost) { avformat_free_context(out); avformat_close_input(&in); return fail(); }
    avcodec_parameters_copy(ost->codecpar, ist->codecpar);
    ost->codecpar->codec_tag = 0;
    ost->time_base = ist->time_base;
    {
        AVPacketSideData* sd = av_packet_side_data_new(&ost->codecpar->coded_side_data,
                                                       &ost->codecpar->nb_coded_side_data, AV_PKT_DATA_SPHERICAL,
                                                       sizeof(AVSphericalMapping), 0);
        if (!sd) { avformat_free_context(out); avformat_close_input(&in); return fail(); }
        auto* m = reinterpret_cast<AVSphericalMapping*>(sd->data);
        std::memset(m, 0, sizeof(*m));
        m->projection = AV_SPHERICAL_EQUIRECTANGULAR_TILE;
        const double side = (1.0 - hSpan / 360.0) / 2.0, top = (1.0 - vSpan / 180.0) / 2.0;
        m->bound_left = m->bound_right = static_cast<uint32_t>(side * 4294967296.0);
        m->bound_top = m->bound_bottom = static_cast<uint32_t>(top * 4294967296.0);
    }
    if (stereoType >= 0) {
        AVPacketSideData* sd = av_packet_side_data_new(&ost->codecpar->coded_side_data,
                                                       &ost->codecpar->nb_coded_side_data, AV_PKT_DATA_STEREO3D,
                                                       sizeof(AVStereo3D), 0);
        if (!sd) { avformat_free_context(out); avformat_close_input(&in); return fail(); }
        auto* s3d = reinterpret_cast<AVStereo3D*>(sd->data);
        std::memset(s3d, 0, sizeof(*s3d));
        s3d->type = static_cast<AVStereo3DType>(stereoType);
        s3d->view = AV_STEREO3D_VIEW_UNSPEC;
        s3d->primary_eye = AV_PRIMARY_EYE_NONE;
    }
    bool ok = avio_open(&out->pb, dst.c_str(), AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, nullptr) >= 0;
    AVPacket* pkt = av_packet_alloc();
    while (ok && av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == vIdx) {
            av_packet_rescale_ts(pkt, ist->time_base, ost->time_base);
            pkt->stream_index = ost->index;
            pkt->pos = -1;
            ok = av_interleaved_write_frame(out, pkt) >= 0;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    if (ok) ok = av_write_trailer(out) >= 0;
    if (out->pb) avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    if (!ok) return fail();
    // Read it back as the player's demuxer will: the bounds and the tag must have survived.
    AVFormatContext* back = nullptr;
    if (avformat_open_input(&back, dst.c_str(), nullptr, nullptr) < 0) return fail();
    avformat_find_stream_info(back, nullptr);
    const int bIdx = av_find_best_stream(back, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    bool survived = false;
    if (bIdx >= 0) {
        const AVCodecParameters* cp = back->streams[bIdx]->codecpar;
        if (const AVPacketSideData* sd = av_packet_side_data_get(cp->coded_side_data, cp->nb_coded_side_data,
                                                                 AV_PKT_DATA_SPHERICAL)) {
            const auto* m = reinterpret_cast<const AVSphericalMapping*>(sd->data);
            const double l = m->bound_left / 4294967296.0, r = m->bound_right / 4294967296.0;
            const double t = m->bound_top / 4294967296.0, b = m->bound_bottom / 4294967296.0;
            survived = (m->projection == AV_SPHERICAL_EQUIRECTANGULAR_TILE ||
                        m->projection == AV_SPHERICAL_EQUIRECTANGULAR) &&
                       std::fabs((1.0 - l - r) - hSpan / 360.0) < 0.01 &&
                       std::fabs((1.0 - t - b) - vSpan / 180.0) < 0.01;
        }
        if (survived && stereoType >= 0) {
            survived = false;
            if (const AVPacketSideData* sd = av_packet_side_data_get(cp->coded_side_data, cp->nb_coded_side_data,
                                                                     AV_PKT_DATA_STEREO3D)) {
                survived = reinterpret_cast<const AVStereo3D*>(sd->data)->type == stereoType;
            }
        } else if (survived) {
            survived = !av_packet_side_data_get(cp->coded_side_data, cp->nb_coded_side_data, AV_PKT_DATA_STEREO3D);
        }
    }
    avformat_close_input(&back);
    av_log_set_level(logLevel);
    return survived;
}

// Real opens of files whose container carries equirect bounds (docs/VR_FISHEYE.md section 8): the
// span the bounds give reaches the playback whatever layout word the name carries (step 5), a name
// that says VR180 keeps its own angle, and a wide span with no layout in the file or the name goes by
// the frame's shape instead of a side-by-side default. Each open also checks the renderer was given
// the lens the screen ended up with.
void MusicAppTest::fisheyeBoundsOpens(const std::string& home) {
    std::printf("== Fisheye / wide-angle bounds on a real open\n");
    if (!haveTool("ffmpeg")) {
        skip("bounds opens: ffmpeg is needed for the test clips");
        return;
    }
    const std::string state = home + "/.config/pixelvr/playback_state.tsv";
    fs::create_directories(home + "/.config/pixelvr");
    fs::remove(state);
    App app;
    app.playbackMemory_.load();
    const auto open = [&](const std::string& p, int slot) {
        app.loadMedia(p, slot, false, false, false);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (app.screens_[slot].opening && std::chrono::steady_clock::now() < until) {
            app.pollMediaOpens(std::chrono::steady_clock::now());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return app.screens_[slot].open;
    };
    // name, frame size, bounds span, stereo tag in the file (-1 = none), then the expected open:
    // projection, lens angle across, stereo layout (0 mono, 1 side by side, 2 top-bottom).
    struct Case {
        const char* name;
        int w, h;
        double hSpan, vSpan;
        int tag;
        int proj, lensH, stereo;
    };
    const Case cases[] = {
        // The size guess (a vr word and a 2:1 frame) makes it immersive; the bounds give the span.
        {"sizeguess_vr.mp4", 640, 320, 220, 180, -1, 2, 220, 1},
        // With a layout word in the name the bounds still give the span (they did not before).
        {"sizeguess_vr_lr.mp4", 640, 320, 220, 180, -1, 2, 220, 1},
        {"sizeguess_3d.mp4", 640, 320, 220, 180, -1, 2, 220, 1},
        // A name that says VR180 keeps its own angle; the bounds do not widen it.
        {"trip_vr180.mp4", 640, 320, 220, 180, -1, 2, 180, 1},
        // The metadata makes it immersive: a wide span with no layout anywhere goes by the frame's
        // shape (a mono picture must not be split between the eyes), not by a side-by-side default.
        {"wide_a.mp4", 440, 360, 220, 180, -1, 2, 220, 0},  // 1.22:1 -> mono
        {"wide_b.mp4", 880, 360, 220, 180, -1, 2, 220, 1},  // 2.44:1 -> side by side
        {"wide_c.mp4", 440, 720, 220, 180, -1, 2, 220, 2},  // 0.61:1 -> top-bottom
        // A plain 180 keeps the old rule (VR180 is usually side by side).
        {"wide_d.mp4", 360, 360, 180, 180, -1, 2, 180, 1},
        // A layout tag in the file wins over the shape.
        {"wide_e.mp4", 440, 360, 220, 180, AV_STEREO3D_TOPBOTTOM, 2, 220, 2},
    };
    for (const Case& c : cases) {
        const std::string src = home + "/src_" + c.name, dst = home + "/" + c.name;
        check(runCmd("ffmpeg -v error -y -f lavfi -i testsrc=s=" + std::to_string(c.w) + "x" +
                     std::to_string(c.h) + ":r=25:d=1 -bf 0 -pix_fmt yuv420p '" + src + "'") &&
                  remuxWithBounds(src, dst, c.hSpan, c.vSpan, c.tag),
              std::string("bounds: made ") + c.name + " with its container bounds");
        fs::remove(src);
        const bool opened = open(dst, 0);
        const auto& sc = app.screens_[0];
        check(opened && sc.projection == c.proj && !sc.lens.fisheye && sc.lens.hAngleOr180() == c.lensH &&
                  sc.stereo == c.stereo && app.renderer_.lensShape() == sc.lens,
              std::string("bounds: ") + c.name + " opens as projection " + std::to_string(c.proj) + ", span " +
                  std::to_string(c.lensH) + ", stereo " + std::to_string(c.stereo) + " (the renderer agrees)");
        if (std::string(c.name) == "wide_b.mp4") {
            // A VR180 row and Fisheye back to Off keep the file's own span, at once and at the next play.
            app.openFormatMenu();
            app.chooseFormatRow("VR180|180\u00B0 2D (mono)");
            check(sc.projection == 2 && sc.stereo == 0 && sc.lens.hAngleOr180() == 220 &&
                      app.renderer_.lensShape() == sc.lens,
                  "bounds: a VR180 row keeps the file's own span");
            app.openFormatMenu();
            app.chooseFormatRow("Fisheye: Off");
            const bool fish = sc.lens.fisheye;
            for (int i = 0; i < 4; ++i) app.chooseFormatRow("Fisheye: ");
            check(fish && !sc.lens.fisheye && sc.lens.hAngleOr180() == 220 && app.renderer_.lensShape() == sc.lens,
                  "bounds: Fisheye back to Off returns to the file's own span");
            app.closeMedia(0);
            check(open(dst, 0) && sc.formatByHand && sc.stereo == 0 && !sc.lens.fisheye && sc.lens.hAngleOr180() == 220,
                  "bounds: the next play has the chosen layout and the file's own span");
        }
        app.closeMedia(0);
        fs::remove(dst);
    }
    {  // "Right eye first" in a Matroska file: shown swapped, until the viewer switches it off for this file.
        const std::string p = home + "/right_first.mkv", q = home + "/left_first.mkv";
        for (const auto& [file, mode] : {std::pair{p, "right_left"}, std::pair{q, "left_right"}}) {
            check(runCmd("ffmpeg -v error -y -f lavfi -i testsrc=s=640x360:r=25:d=1 -pix_fmt yuv420p -metadata:s:v:0 stereo_mode=" +
                         std::string(mode) + " '" + file + "'"),
                  std::string("right eye first: a test clip, ") + mode);
        }
        const auto& sc = app.screens_[0];
        check(open(q, 0) && sc.stereo == 1 && !sc.swapEyes && !sc.fileSwapped, "right eye first: a left-first file is not swapped");
        app.closeMedia(0);
        check(open(p, 0) && sc.stereo == 1 && sc.swapEyes && sc.fileSwapped, "right eye first: the file says so: swapped");
        const auto swapRow = [&] {
            app.openFormatMenu();
            for (const std::string& o : app.actionMenu_.options) {
                if (o.rfind("Swap Left and Right Eye: ", 0) == 0) return o;
            }
            return std::string();
        };
        const std::string on = swapRow();
        if (!on.empty()) app.chooseFormatRow(on);
        check(on.find("On") != std::string::npos && !sc.swapEyes, "right eye first: the menu shows it, and switches it off");
        app.closeMedia(0);
        check(open(p, 0) && !sc.swapEyes, "right eye first: off stays off at the next play");
        const std::string off = swapRow();
        if (!off.empty()) app.chooseFormatRow(off);
        app.closeMedia(0);
        check(open(p, 0) && sc.swapEyes, "right eye first: and on again");
        app.closeMedia(0);
        fs::remove(p);
        fs::remove(q);
    }
    // A cinema film (1.85:1) is not VR180 because a folder on the way has "vr" or "3d" inside a word. The word alone counts.
    {
        const struct { const char* path; int proj; } places[] = {{"MyPixelVRStuff/film.mp4", 0}, {"mp3dump/film.mp4", 0}, {"VR Clips/film.mp4", 2},
                                                                 {"vr/film.mp4", 2}, {"plain/film_vr.mp4", 2}, {"plain/film.mp4", 0}};
        for (const auto& s : places) {
            const fs::path p = fs::path(home) / "shape" / s.path;
            fs::create_directories(p.parent_path());
            const bool made = runCmd("ffmpeg -v error -y -f lavfi -i testsrc2=s=1184x640:r=5:d=1 -c:v libx264 -preset ultrafast -pix_fmt yuv420p '" + p.string() + "'");
            // (The scratch folder's own path must not matter either: nothing in it stands alone.)
            check(made && open(p.string(), 0) && app.screens_[0].projection == s.proj, std::string("vr in the path: ") + s.path + (s.proj ? " is VR180" : " is flat"));
            app.closeMedia(0);
        }
        fs::remove_all(fs::path(home) / "shape");
    }
    // VR180 with nothing in its name or its data: two nearly square views side by side in a very high frame. A
    // 16:9 frame of that kind is a flat 3D film. The white middle of each eye fills the card of a VR180 video.
    const struct { const char* name; int w, h; int proj; } pairs[] = {
        {"clip_pair_a.mp4", 6016, 3200, 2}, {"clip_pair_b.mp4", 5120, 2880, 0}, {"clip_pair_c.mp4", 6144, 3344, 2}};
    for (const auto& s : pairs) {
        const std::string p = home + "/" + s.name, half = std::to_string(s.w / 2), hh = std::to_string(s.h);
        bool made = runCmd("ffmpeg -v error -y -f lavfi -i color=black:s=" + half + "x" + hh +
                           ":r=1:d=1 -vf 'drawbox=x=iw/6:y=ih/4:w=iw*2/3:h=ih/2:color=white:t=fill,split[a][b];[a][b]hstack' "
                           "-c:v libx264 -preset ultrafast -pix_fmt yuv420p '" + p + "'");
        // Opened before the picture check has an answer: then the answer corrects it.
        const bool early = made && open(p, 0);
        const int before = app.screens_[0].projection;
        ThumbnailCache::MediaMeta tm;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        app.thumbnailCache_.request(p, true);
        while (made && !app.thumbnailCache_.getMeta(p, tm) && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        app.applyPictureLayout(0, tm.stereoHint);
        check(early && before == (s.w == 6144 ? 2 : 0) && tm.stereoHint == 1 && app.screens_[0].projection == s.proj &&
                  app.screens_[0].stereo == 1,
              std::string("pair: ") + s.name + " gets its format when the picture check answers");
        app.closeMedia(0);
        check(open(p, 0) && app.screens_[0].projection == s.proj && app.screens_[0].stereo == 1 &&
                  app.looksImmersive(p) == (s.proj == 2),
              std::string("pair: ") + s.name + " opens as projection " + std::to_string(s.proj) + ", side by side");
        std::vector<uint8_t> card;
        const bool have = app.thumbnailCache_.get(p, card) && !card.empty();
        check(have && (card[(5 * ThumbnailCache::kWidth + 5) * 4] > 200) == (s.proj == 2),
              std::string("pair: ") + s.name + (s.proj == 2 ? ": the card is the view straight ahead" : ": the card is one whole eye"));
        app.closeMedia(0);
        fs::remove(p);
    }
    // Never played: the Fisheye row in Files takes the layout from what the thumbnail knows of the frame.
    const struct { const char* name; const char* size; int stereo; } shapes[] = {
        {"clip_one.mp4", "360x360", 0}, {"clip_two.mp4", "360x720", 2}, {"clip_three.mp4", "720x360", 1}};
    for (const auto& s : shapes) {
        const std::string p = home + "/" + s.name;
        bool known = runCmd("ffmpeg -v error -y -f lavfi -i testsrc=s=" + std::string(s.size) +
                            ":r=25:d=1 -pix_fmt yuv420p '" + p + "'");
        ThumbnailCache::MediaMeta tm;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        if (known) app.thumbnailCache_.request(p, true);
        while (known && !app.thumbnailCache_.getMeta(p, tm) && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        known = known && app.thumbnailCache_.getMeta(p, tm);
        app.formatMenuPath_ = p;
        app.chooseFormatRow("Fisheye: Off");
        const PlaybackMemory::Entry* e = app.playbackMemory_.find(p);
        check(known && e != nullptr && e->projection == 2 && e->lens.fisheye && e->stereo == s.stereo,
              std::string("bounds: from Files: ") + s.size + " never played gets layout " + std::to_string(s.stereo));
        app.formatMenuPath_.clear();
        fs::remove(p);
    }
    fs::remove(state);
}
}  // namespace pixelvr
#endif

// The fisheye of a hand-picked format in the playback memory (docs/VR_FISHEYE.md section 9): it
// rides in the projection field ("2f190"), so old files load unchanged and old readers see a 2.
static void testFisheyeMemory(const std::string& home) {
    std::printf("== Fisheye in the playback memory\n");
    const std::string state = home + "/.config/pixelvr/playback_state.tsv";
    fs::create_directories(home + "/.config/pixelvr");
    const auto text = [&] {
        std::ifstream in(state);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const auto has = [&](const std::string& part) { return text().find(part) != std::string::npos; };
    {
        const std::string old = "/v/a.mkv\t40\t2\t1\t400\tfa\n/v/b.mkv\t30\t2f190\t1\t300\tfb\n/v/c.mkv\t20\t2f\t2\t200\tfc\n"
                                "/v/d.mkv\t10\t2f500\t0\t100\tfd\n/v/e.mkv\t5\t2f45\t0\t50\tfe\n"
                                "/v/f.mkv\t1\t0\t1\t9\tf\t2\t1\t9\n";
        { std::ofstream f(state); f << old; }
        PlaybackMemory m;
        m.load();
        const auto* a = m.find("/v/a.mkv");
        const auto* b = m.find("/v/b.mkv");
        const auto* c = m.find("/v/c.mkv");
        const auto* d = m.find("/v/d.mkv");
        const auto* e = m.find("/v/e.mkv");
        check(a && a->projection == 2 && !a->lens.fisheye && a->lens.hAngleOr180() == 180,
              "memory: a plain 2 keeps the default equirect lens");
        check(b && b->projection == 2 && b->lens.fisheye && b->lens.hAngle == 190 && b->stereo == 1 && b->position == 30.0,
              "memory: 2f190 reads as a fisheye of 190 with its layout and position");
        check(c && c->lens.fisheye && c->lens.hAngle == 180, "memory: 2f with no number is the default 180");
        check(d && d->lens.hAngle == 360 && e && e->lens.hAngle == 90, "memory: the stored angle is clamped to 90..360");
        check(!m.find("/v/f.mkv"), "memory: a line with 9 fields is dropped as before");
        // An older reader reads the projection field with stoi: "2f190" -> 2, the rest of the line intact.
        check(std::stoi("2f190") == 2 && std::stoi("2f") == 2, "memory: an old reader sees 2f190 as a plain 2");
        m.setFormat("/v/a.mkv", 2, 1, LensShape{true, 200, 0});
        m.setFormat("/v/g.mkv", 2, 1, LensShape{});
        m.setFormat("/v/h.mkv", 1, 0, LensShape{true, 220, 0});
        m.save();
        check(has("/v/a.mkv\t40\t2f200\t1\t") && has("/v/b.mkv\t30\t2f190\t1\t300\tfb\n") &&
                  has("/v/g.mkv\t0\t2\t1\t") && has("/v/h.mkv\t0\t1\t0\t"),
              "memory: the lens rides in the projection field, the other lines unchanged");
        PlaybackMemory again;
        again.load();
        const auto* ra = again.find("/v/a.mkv");
        const auto* rg = again.find("/v/g.mkv");
        const auto* rh = again.find("/v/h.mkv");
        check(ra && ra->projection == 2 && ra->lens.fisheye && ra->lens.hAngle == 200 && ra->stereo == 1 &&
                  ra->position == 40.0,
              "memory: a fisheye choice reads back with its angle, layout and position");
        check(rg && rg->projection == 2 && !rg->lens.fisheye, "memory: an equirect choice reads back without a lens");
        check(rh && rh->projection == 1 && !rh->lens.fisheye, "memory: a non-180 choice drops the lens");
        // A wide equirect span is not stored (it comes from the file's metadata on every open).
        again.setFormat("/v/i.mkv", 2, 1, LensShape{false, 220, 144});
        again.save();
        check(has("/v/i.mkv\t0\t2\t1\t") && !has("2f220"), "memory: a wide equirect span is not stored");
        fs::remove(state);
    }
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

    {
        // R5: the cover picture is scaled down (never up), its own shape kept.
        std::vector<uint8_t> big(1000u * 500u * 4u, 200), small(100u * 50u * 4u, 90), out;
        int w = 0, h = 0;
        const bool a = scaleCoverPicture(big, 1000, 500, 640, out, w, h) && w == 640 && h == 320 &&
                       out.size() == 640u * 320u * 4u;
        const bool b = scaleCoverPicture(small, 100, 50, 640, out, w, h) && w == 100 && h == 50 && out == small;
        const bool c = !scaleCoverPicture({}, 0, 0, 640, out, w, h) && out.empty() && w == 0 && h == 0;
        check(a && b && c, "R5: scaleCoverPicture fits the longer side to 640 px, keeps small pictures, refuses none");
    }
#ifdef PIXELVR_HAVE_PULSE
    // The opened track's card uses the folder cover (and differs from the placeholder).
    // R5: and the engine hands the cover picture itself to the music views (takeCoverPicture).
    struct CoverPicSeen {
        bool taken = false;
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        bool clearedOnClose = false;
    };
    CoverPicSeen picWith, picWithout;
    auto cardOf = [&](const std::string& path, CoverPicSeen* pic = nullptr) {
        MediaEngine e;
        e.setAudioSinkForTest([](const int16_t*, size_t) {});
        if (!e.open(path)) return std::vector<uint8_t>();
        VideoFrame frame;
        std::vector<uint8_t> bytes;
        if (e.latestFrame(frame)) {
            bytes = frame.y;
            bytes.insert(bytes.end(), frame.uv.begin(), frame.uv.end());
        }
        uint64_t seen = 0;
        if (pic) pic->taken = e.takeCoverPicture(seen, pic->rgba, pic->w, pic->h);
        e.close();
        if (pic) {
            std::vector<uint8_t> after;
            int aw = -1, ah = -1;
            pic->clearedOnClose = e.takeCoverPicture(seen, after, aw, ah) && after.empty() && aw == 0 && ah == 0;
        }
        return bytes;
    };
    const std::string dir4 = g_dir + "/cover4";
    fs::create_directories(dir4);
    fs::copy_file(track, dir4 + "/track.flac");  // no cover in this folder
    const std::vector<uint8_t> withCover = cardOf(track, &picWith);
    const std::vector<uint8_t> withoutCover = cardOf(dir4 + "/track.flac", &picWithout);
    check(!withCover.empty() && !withoutCover.empty(), "stage 6: audio cards open headless");
    check(withCover != withoutCover, "stage 6: the folder cover changes the now-playing card");
    check(picWith.taken && !picWith.rgba.empty() && picWith.w > 0 && picWith.h > 0 &&
              std::max(picWith.w, picWith.h) <= MediaEngine::kCoverPictureMax &&
              picWith.rgba.size() == static_cast<size_t>(picWith.w) * picWith.h * 4,
          "R5: takeCoverPicture hands the folder cover (at most 640 px, RGBA)");
    check(picWithout.taken && picWithout.rgba.empty() && picWithout.w == 0,
          "R5: a track without a cover has no cover picture");
    check(picWith.clearedOnClose, "R5: close clears the cover picture");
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

// Stage S2: the music side panel's layout (panel-local metres) and its hit test.
static void testMusicPanelLayout(bool library) {
    std::printf("== Music side panel layout / hit test%s\n", library ? ", with the music library" : "");
    musicLibrarySwitchForTest = library;
    struct Back {
        ~Back() { musicLibrarySwitchForTest = kMusicLibraryBuiltIn; }
    } back;
    namespace dl = pixelvr::dock;
    const float tsList[] = {0.85f, 1.0f, 1.2f, 1.5f, 1.75f};
    const float distList[] = {1.2f, 1.9f, 3.5f};
    for (float ts : tsList) {
        for (float dist : distList) {
            char tag[64];
            std::snprintf(tag, sizeof(tag), " (ts %.2f, %.1f m)", ts, dist);
            const MusicPanelLayout p = computeMusicPanelLayout(dist, ts);
            const float eps = 1e-4f;
            // Header: tabs and buttons inside the panel, side by side, no overlaps; the divider under them.
            // With and without Library: the tabs fill the well, each at least a full target; icon and word inside.
            bool headerOk = p.headerY + p.tabHh <= p.hh + eps && p.headerY - p.tabHh > p.dividerY &&
                            p.headerY - p.headerBtnR > p.dividerY;
            for (int tabs = kMusicPanelTabs - 1; tabs <= kMusicPanelTabs; ++tabs) {
                const MusicPanelLayout q = computeMusicPanelLayout(dist, ts, tabs);
                headerOk = headerOk && q.tabs == tabs && std::fabs(q.tabL[0] - q.tabWellL) < eps && std::fabs(q.tabR[tabs - 1] - q.tabWellR) < eps;
                headerOk = headerOk && q.tabIconY + q.tabIconHs <= q.headerY + q.tabHh - q.tabGap && q.tabLabelY + 0.4f * q.tabLabelH < q.tabIconY - q.tabIconHs &&
                           q.tabLabelY - 0.5f * q.tabLabelH >= q.headerY - q.tabHh + q.tabGap;
                for (int i = 0; i < tabs; ++i) {
                    headerOk = headerOk && q.tabR[i] <= q.headerBtnX[0] - q.headerBtnR && q.tabR[i] - q.tabL[i] >= 0.080f;
                    if (i > 0) headerOk = headerOk && std::fabs(q.tabL[i] - q.tabR[i - 1]) < eps;
                    const MusicQueueState st{10, 0, true, 0};
                    for (int open = 0; open < tabs; ++open) {
                        headerOk = headerOk && hitTestMusicPanel(q, static_cast<MusicPanelTab>(open), q.tabCx(i), q.headerY, st, false) == kMusicPanelTabIds[i];
                    }
                }
            }
            for (int i = 0; i < 3; ++i) {
                headerOk = headerOk && p.headerBtnX[i] + p.headerBtnR <= p.hw + eps;
                if (i > 0) headerOk = headerOk && p.headerBtnX[i] - p.headerBtnR >= p.headerBtnX[i - 1] + p.headerBtnR;
            }
            check(headerOk, std::string("panel header: tabs and Pin / Maximize / Close fit without overlaps") + tag);
            // Now Playing: cover, text lines, progress, times, transport, volume stacked top to bottom.
            const float headerBottom = p.dividerY;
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
            if (p.formatH > 0.0f) line(p.formatY, 2.0f * p.formatChipHh);
            stackOk = stackOk && p.progressY + p.progressHitHh <= y + eps;
            stackOk = stackOk && p.progressY + p.knobR <= y + eps;
            stackOk = stackOk && p.timesY + 0.5f * p.timesH <= p.progressY - p.knobR + eps;
            stackOk = stackOk && p.transportY + p.playR <= p.timesY - 0.5f * p.timesH + 0.012f;
            stackOk = stackOk && p.litDotY < p.transportY - p.transportR && p.litDotY > p.transportY - p.playR - 0.010f;
            stackOk = stackOk && p.volumeY + p.volumeHh <= p.transportY - p.playR + 0.012f;
            stackOk = stackOk && p.volumeY - p.volumeHh >= -p.hh;
            // The volume bar between the speaker and the "72 %" label (room for "100 %").
            stackOk = stackOk && p.volumeBarL() >= -p.volumeHw + p.muteW - eps && p.volumeBarR() > p.volumeBarL() + 0.20f &&
                      p.volumeBarR() + 0.010f + 3.2f * p.volPctH <= p.volumeHw + eps;
            check(stackOk, std::string("Now Playing: cover, title, artist, progress, times, transport, volume stacked inside") + tag);
            check(p.titleH > 0.0f && p.artistH > 0.0f, std::string("Now Playing: title and artist always shown") + tag);
            // Targets: at least the dock's minimum (3.6 cm buttons, 5 mm bars with a wide hit band).
            // (the side panel's 1.6 deg minimum at its 1.9 m: 5.3 cm targets)
            check(p.transportHitR >= 0.0265f && p.skipHitR >= p.transportHitR && p.playHitR >= p.skipHitR &&
                      p.headerBtnHitR >= 0.0265f && p.progressHitHh >= 0.0265f && p.volumeHh >= 0.0265f &&
                      p.tabHh + p.tabHitPad >= 0.0265f && p.knobR >= 0.010f,
                  std::string("panel targets keep the 1.6 degree minimum") + tag);
            // Transport: neighbours never overlap (hit circles touch at most).
            {
                bool sep = true;
                for (int i = 1; i < 5; ++i) {
                    sep = sep && p.transportX[i] - p.btnHitR(i) >= p.transportX[i - 1] + p.btnHitR(i - 1) - 0.004f;
                }
                check(sep && p.transportX[0] - p.btnHitR(0) >= -p.hw && p.transportX[4] + p.btnHitR(4) <= p.hw,
                      std::string("transport buttons side by side inside the panel") + tag);
            }
            // R4: the Lyrics tab inside the panel under the divider: track line, lines area, pill, footer.
            {
                const MusicLyricsLayout& L = p.lyrics;
                bool lyr = L.valid && L.footer && L.left >= -p.hw && L.right <= p.hw &&
                           L.titleY + 0.5f * L.titleH <= p.dividerY + eps && L.chipY + L.chipHh <= p.dividerY &&
                           L.chipCx + L.chipHw <= p.hw && L.areaTop <= L.artistY - 0.5f * L.artistH + eps &&
                           L.areaTop > L.focusY && L.focusY > L.areaBottom && L.areaBottom >= L.footDivY - eps &&
                           L.pillY - L.pillHh >= L.footDivY - eps && L.pillY + L.pillHh < L.focusY &&
                           L.footY - L.playHitR >= -p.hh - eps && L.barL > L.playX + L.playHitR &&
                           L.barR > L.barL + 0.12f && L.timesR <= p.hw && L.lineH >= uitok::kTextCaption &&
                           L.curH > L.lineH && L.pitch >= L.lineH && L.pillHh * 2.0f >= 0.053f - eps &&
                           L.playHitR * 2.0f >= 0.053f - eps && L.barHitHh * 2.0f >= 0.053f - eps;
                check(lyr, std::string("Lyrics tab: track line, centred lines, Current line pill, footer inside") + tag);
                // Hits: footer play / bar, the pill only while scrolled away, the lines area is the list.
                const MusicQueueState qs{10, 0, true, 0};
                bool lh = hitTestMusicPanel(p, MusicPanelTab::Lyrics, L.playX, L.footY, qs, false) == kMusicHitPanelPlay &&
                          hitTestMusicPanel(p, MusicPanelTab::Lyrics, 0.5f * (L.barL + L.barR), L.footY, qs, false) ==
                              kMusicHitLyricsSeek &&
                          hitTestMusicPanel(p, MusicPanelTab::Lyrics, L.pillCx, L.pillY, qs, false, true) ==
                              kMusicHitLyricsFollow &&
                          hitTestMusicPanel(p, MusicPanelTab::Lyrics, L.pillCx, L.pillY, qs, false, false) ==
                              kMusicHitList &&
                          hitTestMusicPanel(p, MusicPanelTab::Lyrics, 0.0f, L.focusY, qs, false, true) == kMusicHitList;
                check(lh, std::string("Lyrics tab hits: footer play / seek bar, Current line pill, the lines") + tag);
                check(std::fabs(musicPanelProgressAt(p, L.barL, true)) < 1e-4f &&
                          std::fabs(musicPanelProgressAt(p, L.barR, true) - 1.0f) < 1e-4f,
                      std::string("Lyrics footer bar maps its ends to 0 and 1") + tag);
            }
            // Hit ids at the centres of every control, per tab.
            const MusicQueueState kQs10{10, 0, true, 0};
            bool hitsOk = true;
            const int* const tabIds = kMusicPanelTabIds;
            if (musicLibraryAvailable()) {
                // The Library's body is the page's own (musiclib::Frame::hitAt), the header stays the panel's.
                const MusicPanelLayout lib = computeMusicPanelLayout(dist, ts, kMusicPanelTabs);
                hitsOk = hitsOk && hitTestMusicPanel(lib, MusicPanelTab::Library, 0.0f, 0.0f, kQs10, false) == kMusicHitPanelBody &&
                         hitTestMusicPanel(lib, MusicPanelTab::Library, lib.transportX[2], lib.transportY, kQs10, false) == kMusicHitPanelBody &&
                         hitTestMusicPanel(lib, MusicPanelTab::Library, lib.headerBtnX[2], lib.headerY, kQs10, false) == kMusicHitPanelClose;
                int hit = 0, row = 0, action = 0;
                hitsOk = hitsOk && decodeMusicLibraryHit(kMusicHitLibraryBase + 4000007, hit) && hit == 4000007 && !decodeMusicLibraryHit(kMusicHitPanelTabLibrary, hit) &&
                         !decodeMusicQueueGripHit(kMusicHitLibraryBase + 5, row) && !decodeMusicQueueEditHit(kMusicHitLibraryBase + 5, row, action) &&
                         musicScreenTabFor(3) == static_cast<int>(MusicPanelTab::Queue) && musicScreenTabFor(2) == 2 && musicScreenTabFor(99) <= 2;
            }
            const int headIds[3] = {kMusicHitPanelPin, kMusicHitPanelMaximize, kMusicHitPanelClose};
            for (int t = 0; t < 3; ++t) {
                const MusicPanelTab tab = static_cast<MusicPanelTab>(t);
                for (int i = 0; i < std::max(3, p.tabs); ++i) {
                    if (i < 3) hitsOk = hitsOk && hitTestMusicPanel(p, tab, p.headerBtnX[i], p.headerY, kQs10, false) == headIds[i];
                    hitsOk = hitsOk && hitTestMusicPanel(p, tab, p.tabCx(i), p.headerY, kQs10, false) == tabIds[i];
                    // (the tab edges touch: either neighbour, never the bare panel)
                    hitsOk = hitsOk && hitTestMusicPanel(p, tab, p.tabL[i] + 0.001f, p.headerY + p.tabHh, kQs10, false) == tabIds[i];
                }
                hitsOk = hitsOk && hitTestMusicPanel(p, tab, p.hw + 0.01f, 0.0f, kQs10, false) == kMusicHitNone;
                hitsOk = hitsOk && hitTestMusicPanel(p, tab, 0.0f, p.hh + 0.01f, kQs10, false) == kMusicHitNone;
                hitsOk = hitsOk && hitTestMusicPanel(p, tab, p.hw - 0.002f, -p.hh + 0.002f, kQs10, false) == kMusicHitPanelBody;
            }
            const MusicPanelTab now = MusicPanelTab::Now;
            const int trIds[5] = {kMusicHitPanelRepeat, kMusicHitPanelPrevious, kMusicHitPanelPlay, kMusicHitPanelNext,
                                  kMusicHitPanelShuffle};
            for (int i = 0; i < 5; ++i) {
                hitsOk = hitsOk && hitTestMusicPanel(p, now, p.transportX[i], p.transportY, kQs10, false) == trIds[i];
            }
            hitsOk = hitsOk && hitTestMusicPanel(p, now, 0.0f, p.progressY, kQs10, false) == kMusicHitPanelProgress;
            hitsOk = hitsOk && hitTestMusicPanel(p, now, -p.progressHw, p.progressY + 0.015f, kQs10, false) == kMusicHitPanelProgress;
            hitsOk = hitsOk && hitTestMusicPanel(p, now, 0.5f * (p.volumeBarL() + p.volumeBarR()), p.volumeY, kQs10, false) ==
                                   kMusicHitPanelVolume;
            hitsOk = hitsOk && hitTestMusicPanel(p, now, -p.volumeHw + 0.5f * p.muteW, p.volumeY, kQs10, false) ==
                                   kMusicHitPanelMute;
            hitsOk = hitsOk && hitTestMusicPanel(p, now, 0.0f, p.coverCy, kQs10, false) == kMusicHitPanelBody;
            // Queue: the first row's centre is that row (in panel metres); Lyrics: the body is the list.
            {
                const MusicQueueState qs{10, 5, true, 0};
                int rowItems = 0;
                for (const MusicQueuePlaced& pl : placeMusicQueue(p.queue, qs)) {
                    if (pl.kind != MusicQueueItemKind::Row) continue;
                    ++rowItems;
                    const float x = 0.5f * (p.queue.textL + p.queue.timeR);
                    hitsOk = hitsOk && hitTestMusicPanel(p, MusicPanelTab::Queue, x, pl.cy, qs, false) == pl.index;
                }
                hitsOk = hitsOk && rowItems >= 1;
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
    // Beside the hub: the same size and gap, clear of the hub, its bottom on the strip's.
    {
        namespace hs = hub_strip;
        const dl::Rect r = hs::panelRect(), hub = hs::hubOutline(true);
        check(r.left() > hub.right() && std::fabs(r.left() - hub.right() - (dl::musicPanelRect(false).left() - dl::kDockHalfW)) < 1e-5f &&
                  std::fabs(r.bottom() - hub.bottom()) < 1e-5f && std::fabs(r.hw - kMusicPanelHalfW) < 1e-5f &&
                  std::fabs(r.hh - kMusicPanelHalfH) < 1e-5f && r.top() <= hub.top(),
              "panel rect: right of the hub, the dock's gap, its bottom on the strip's, no taller than the hub");
    }
}

// The hub's Now Playing strip: [cover, title] [seek bar] time [Stop]   [Previous] [Play] [Next] [panel button], hit
// where they are drawn.
static void testHubStrip() {
    std::printf("== The hub's Now Playing strip\n");
    namespace hs = hub_strip;
    namespace dl = dock;
    struct Span {
        int id;
        float l = 9.0f, r = -9.0f, b = 9.0f, t = -9.0f;
    };
    std::vector<Span> spans;
    bool onStrip = true;
    for (float x = -hs::kHubHalfW + 0.0005f; x < hs::kHubHalfW; x += 0.0005f) {
        for (float y = hs::kBottom + 0.0005f; y < -hs::kHubHalfH; y += 0.0005f) {
            const dl::StripHit h = hs::hitTest(x, y);
            onStrip = onStrip && h.onStrip;
            if (h.id < 0) continue;
            // (The panel button's action has two targets: the cover / title and the button itself.)
            auto it = std::find_if(spans.begin(), spans.end(), [&](const Span& s) { return s.id == h.id && x - s.r < 0.002f; });
            if (it == spans.end()) it = spans.insert(spans.end(), Span{h.id});
            it->l = std::min(it->l, x), it->r = std::max(it->r, x), it->b = std::min(it->b, y), it->t = std::max(it->t, y);
        }
    }
    const int order[] = {dl::kStripArrow, dl::kStripSeek, hs::kStop, dl::kStripPrevious, dl::kStripPlayPause, dl::kStripNext, dl::kStripArrow};
    bool same = spans.size() == 7, apart = true, big = true;
    for (std::size_t i = 0; same && i < 7; ++i) {
        same = spans[i].id == order[i];
        apart = apart && (i == 0 || spans[i].l > spans[i - 1].r);
        big = big && spans[i].r - spans[i].l >= dl::kVrMinTargetH - 0.002f && spans[i].t - spans[i].b >= dl::kVrMinTargetH - 0.002f;
    }
    check(same && apart, "from the left: the cover and title, the seek bar, Stop, Previous, Play, Next, the panel button; none over another");
    check(big && onStrip, "each at least the smallest VR target; the bare strip catches the laser");
    check(same && spans[3].l - spans[2].r >= hs::kStopGap - 0.002f && spans[3].l - spans[2].r > 3.0f * (spans[4].l - spans[3].r),
          "Stop stands apart from Previous");
    check(same && spans[6].r > hs::kHubHalfW - 0.002f, "the panel button's target reaches the hub's right edge");
    {
        const float mid = 0.5f * (hs::kTrackL + hs::kTrackR);
        const dl::StripHit h = hs::hitTest(mid, hs::kCy);
        check(h.id == dl::kStripSeek && std::fabs(h.seekFrac - 0.5f) < 1e-4f && hs::seekFrac(hs::kTrackL) == 0.0f &&
                  std::fabs(hs::seekFrac(hs::kTrackR) - 1.0f) < 1e-5f && hs::seekFrac(-5.0f) == 0.0f && hs::seekFrac(5.0f) == 1.0f,
              "the seek bar says where on it the laser is, a drag past an end holds the end");
        const dl::StripHit none = hs::hitTest(mid, hs::kCy, false);
        check(none.onStrip && none.id == -1, "without a known length there is no seek bar to hit");
        // The dock's strip with a screen open, shifted to the hub's edges: the same places.
        check(std::fabs((hs::kHubHalfW - hs::kPanelBtnX) - (dl::kDockHalfW - dl::kMusicStripPanelBtnX)) < 1e-5f &&
                  std::fabs((hs::kHubHalfW + hs::kCoverX) - (dl::kDockHalfW + dl::kMusicStripCoverX)) < 1e-5f &&
                  std::fabs((hs::kBtnX[3] - hs::kBtnX[1]) - (dl::kMusicStripBtnX[2] - dl::kMusicStripBtnX[0])) < 1e-5f &&
                  hs::kH == dl::kMusicStripH,
              "cover, buttons and height are the dock strip's");
    }
    check(!hs::hitTest(0.0f, -hs::kHubHalfH + 0.002f).onStrip && !hs::hitTest(0.0f, hs::kBottom - 0.002f).onStrip &&
              !hs::hitTest(hs::kHubHalfW + 0.002f, hs::kCy).onStrip,
          "nothing outside it");
    bool fits = true;
    for (float ts : {0.85f, 1.05f, 1.2f, 1.5f, 1.75f}) {
        const float t = hs::titleSize(ts), a = hs::artistSize(ts);
        fits = fits && hs::kTitleDy + 0.5f * t <= 0.5f * hs::kH && hs::kArtistDy - 0.5f * a >= -0.5f * hs::kH &&
               hs::kTitleDy - 0.35f * t >= hs::kArtistDy + 0.35f * a;
    }
    check(fits, "title and artist stay inside the strip at every Text Size, one under the other");
    check(hs::tipX(hs::kPanelBtnX, 0.2f) + 0.2f <= hs::kHubHalfW && hs::tipX(hs::kBtnX[0], 0.15f) == hs::kBtnX[0],
          "a tooltip is over its button, kept inside the hub");
}

// Whose stick it is beside the hub.
static void testStickOwner() {
    std::printf("== The stick between the hub and the music panel\n");
    StickOwner s;
    check(!s.update(0.0f, 0.0f, true, false) && s.update(0.0f, 0.9f, true, false) && s.update(0.0f, 0.9f, false, false),
          "pushed with the laser on the panel: the panel's until let go");
    check(!s.update(0.0f, 0.05f, false, false) && !s.update(0.0f, -0.9f, false, false) && !s.update(0.0f, -0.9f, true, false),
          "pushed with the laser on the hub: the hub's, also when the laser moves over");
    s.update(0.0f, 0.0f, true, false);
    check(!s.update(0.0f, 1.0f, true, true) && !s.update(1.0f, 0.0f, true, true), "the D-pad is always the hub's");
    s.update(0.0f, 0.0f, true, false);
    check(s.update(0.9f, 0.0f, true, false), "a push to the side on the panel is the panel's too (no page change in the hub)");
    LaserFocus f;
    f.hold();
    f.take();
    check(f.laserOwns(), "a click on the panel gives the laser the focus");
}


// R5 (docs/concepts/MUSIC_PLAYER_REDESIGN.md section 4): the maximized music screen at every Text Size and at a
// few screen sizes / distances: the top bar (segmented tabs, the Minimize pill), the Now Playing focus view (cover,
// text, timeline, its own transport row, Up next), Queue / Lyrics (the cover column, the glass card), the targets'
// minimum size, and the hit ids where each control is drawn.
static void testMusicScreenLayout() {
    std::printf("== Maximized music screen layout (MAXIMIZED_PLAYER_REWORK)\n");
    const float eps = 1e-4f;
    // The class and every tab across the spec's ell values (1.8 m at 3 m and 120 % .. a three-screen row from far
    // away), each with a small and a large minimum target (Text Size 175 % .. 85 % against the angle floor).
    struct Case {
        float ell, minT;
    };
    std::vector<Case> cases;
    for (float ell : {0.0425f, 0.050f, 0.060f, 0.075f, 0.087f, 0.100f, 0.116f, 0.130f, 0.150f, 0.169f, 0.200f, 0.240f}) {
        for (float k : {0.95f, 1.74f, 2.05f}) cases.push_back({ell, std::max(0.0425f * 1.7f, k * ell)});
    }
    // (Text Size 175 % on a 0.6 m screen at 4 m: about five body lines on the whole screen.)
    cases.push_back({0.30f, 0.29f});
    cases.push_back({0.337f, 0.32f});
    int classes[4] = {0, 0, 0, 0};
    bool hdrAll = true, nowAll = true, colAll = true, barAll = true, queueAll = true, lyrAll = true, hitAll = true;
    bool itemsAll = true, tinyAll = true;
    std::string firstFail;
    auto fail = [&](bool& flag, const char* what, const char* tag) {
        if (flag) firstFail += std::string("\n        ") + what + tag;
        flag = false;
    };
    for (const Case& c : cases) {
        const MusicScreenClass cls = musicScreenClassFitted(c.ell, c.minT, nullptr);
        ++classes[static_cast<int>(cls)];
        const MusicScreenLayout S = computeMusicScreenLayout(c.ell, c.minT, cls);
        MusicViewLayout ml;
        ml.cls = cls;
        ml.effectiveBodyH = c.ell;
        ml.minTarget = c.minT;
        ml.scr = S;
        ml.queue = S.queue;
        char tag[96];
        std::snprintf(tag, sizeof(tag), " (ell %.4f, minT %.3f, class %d)", c.ell, c.minT, static_cast<int>(cls));
        const float sheetT = kMusicSheetHh, sheetB = -kMusicSheetHh, sheetL = -kMusicSheetHw, sheetR = kMusicSheetHw;
        auto inSheet = [&](float l, float r, float t, float b) {
            return l >= sheetL - eps && r <= sheetR + eps && t <= sheetT + eps && b >= sheetB - eps;
        };
        // ---- Header: tabs left to right, Minimize at the right end, a target tall; the body under the divider.
        {
            bool ok = S.valid && S.barY + S.barHh <= sheetT && 2.0f * S.barHh >= c.minT - eps &&
                      S.tabL[0] >= kMusicBodyL - eps && S.minCx + S.minHw <= 1.50f + eps && S.tabR[2] < S.minL() &&
                      2.0f * S.minHw >= c.minT - eps && S.divY < S.barY - S.barHh && S.bodyTop < S.divY &&
                      S.bodyBottom >= sheetB;
            for (int i = 0; i < 3; ++i) {
                ok = ok && S.tabR[i] - S.tabL[i] >= c.minT - eps;
                if (i > 0) ok = ok && S.tabL[i] >= S.tabR[i - 1] - eps;
            }
            if (S.fromShown) ok = ok && S.fromL > S.tabR[2] && S.fromR < S.minL() && S.fromR > S.fromL;
            if (!ok) fail(hdrAll, "header", tag);
        }
        auto trOk = [&](const MusicTransportLayout& T, float l, float r, float top, float bottom) {
            bool ok = T.valid;
            int last = -1;
            for (int i = 0; i < 5; ++i) {
                if (!T.shown(i)) continue;
                ok = ok && 2.0f * T.r[i] >= c.minT - eps && T.hitR[i] >= T.r[i] && T.x[i] - T.hitR[i] >= l - eps &&
                     T.x[i] + T.hitR[i] <= r + eps && T.y + T.hitR[i] <= top + eps && T.y - T.hitR[i] >= bottom - eps;
                if (last >= 0) ok = ok && T.x[i] - T.hitR[i] >= T.x[last] + T.hitR[last] - eps;
                last = i;
            }
            return ok && T.r[2] >= T.r[1];
        };
        auto tlOk = [&](const MusicTimelineLayout& T, float l, float r) {
            return T.valid && T.l >= l - eps && T.r <= r + eps && T.r > T.l + 0.2f &&
                   T.hitTop() - T.hitBottom() >= c.minT - eps && T.knobR > T.hh;
        };
        // ---- Now Playing: cover left; the text, timeline, transport, volume, Up next stacked in the column.
        {
            const float bT = S.bodyTop, bB = S.bodyBottom;
            bool ok = S.npCoverCx - S.npCoverHalf >= kMusicBodyL - eps && S.npCoverCy + S.npCoverHalf <= bT + eps &&
                      S.npCoverCy - S.npCoverHalf >= bB - eps &&
                      (S.npCramped ? S.npCoverHalf == 0.0f && cls == MusicScreenClass::Tiny : S.npCoverHalf >= 0.10f);
            const MusicNowTextLayout& T = S.npText;
            const float cl = S.npCtlL, cr = S.npCtlR;  // the controls' column
            ok = ok && T.top <= bT + eps && cr <= kMusicBodyR + eps && cr - cl > 0.5f &&
                 (S.npCramped ? T.l >= kMusicBodyL - eps && T.r < cl
                              : T.l > S.npCoverCx + S.npCoverHalf && T.l >= cl - eps && T.r <= cr + eps);
            for (int lines = 1; lines <= 2; ++lines) {
                const MusicNowTextPlaced P = placeMusicNowText(T, lines, true, true, true);
                ok = ok && P.bottom >= T.limit - eps && P.titleH >= c.ell - eps;
            }
            const MusicTimelineLayout& tl = S.npTl;
            const MusicTransportLayout& tr = S.npTr;
            // (the timeline's knob under the text; its hit band too unless the screen is cramped)
            if (S.npCramped) {
                ok = ok && tlOk(tl, cl, cr) && tl.timesMode == 3 && tl.timesR <= T.r + eps && tl.timesL >= T.l - eps &&
                     tl.timesY - 0.5f * tl.timesH >= bB - eps && tl.timesY + 0.5f * tl.timesH <= T.limit + eps &&
                     tl.hitTop() <= bT + eps;
            } else {
                ok = ok && tlOk(tl, cl, cr) && tl.y + tl.knobR <= T.limit + eps &&
                     (tl.hitTop() <= T.limit + eps || cls == MusicScreenClass::Small || cls == MusicScreenClass::Tiny);
                if (tl.timesMode == 1) {
                    // (and a status message above the track stays under the title / artist)
                    ok = ok && tl.l - tl.timesL >= 2.0f * c.ell && tl.timesR - tl.r >= 2.0f * c.ell &&
                         musicTimelineStatusTop(tl) <= T.limit + eps;
                }
            }
            ok = ok && trOk(tr, cl, cr, tl.hitBottom(), bB);
            float low = tr.y - tr.hitR[2];
            if (S.npVolume) {
                ok = ok && S.volY + S.volHitHh <= low + eps && 2.0f * S.volHitHh >= c.minT - eps &&
                      S.muteR - S.muteL >= c.minT - eps && S.volBarL >= S.muteR - eps && S.volBarR > S.volBarL + 0.2f &&
                      S.volPctR <= cr + eps && S.muteL >= cl - eps;
                low = S.volY - S.volHitHh;
            }
            if (S.npUpNext) {
                ok = ok && S.upTop <= low + eps && S.upBottom >= bB - eps && S.upTop - S.upBottom >= c.minT - eps &&
                      S.upL >= cl - eps && S.upR <= cr + eps && S.upTextL < S.upChevX - 1.0f * c.ell;
                low = S.upBottom;
            }
            ok = ok && low >= bB - eps && inSheet(kMusicBodyL, kMusicBodyR, bT, bB);
            if (cls == MusicScreenClass::Wide) ok = ok && S.npVolume && S.npUpNext;
            if (!ok) fail(nowAll, "now playing", tag);
        }
        // ---- Queue / Lyrics: the Now column beside the content (Wide / Medium) or the player bar (Small / Tiny).
        const MusicBox& cb = S.content;
        if (cls == MusicScreenClass::Tiny) {
            // (Too small / far for the lists: only Now Playing is drawn; the header's segments say why.)
        } else if (S.column) {
            const MusicNowColumnLayout& C = S.col;
            bool ok = C.l >= kMusicBodyL - eps && C.r < S.colDivX && S.colDivX < cb.l && cb.r <= kMusicBodyR + eps &&
                      cb.top <= S.bodyTop + eps && cb.bottom >= S.bodyBottom - eps;
            ok = ok && trOk(S.colTr, C.l, C.r, S.colTl.hitBottom(), S.bodyBottom) && tlOk(S.colTl, C.l, C.r) &&
                 C.base >= S.colTl.hitTop() - eps && C.top <= S.bodyTop + eps;
            for (int lines = 1; lines <= 2; ++lines) {
                for (bool chip : {false, true}) {
                    const MusicNowColumnPlaced P = placeMusicNowColumn(C, lines, true, chip);
                    ok = ok && P.coverCy + P.coverHalf <= C.top + eps && P.coverCx - P.coverHalf >= C.l - eps &&
                         P.coverCx + P.coverHalf <= C.r + eps && P.textL >= C.l - eps && P.textR <= C.r + eps;
                    if (!C.compactHead) {
                        ok = ok && P.coverHalf >= 0.20f - eps &&
                             P.coverCy - P.coverHalf >= P.titleY[0] + 0.5f * C.titleH - eps &&
                             P.artistY - 0.5f * C.artistH >= C.base - eps &&
                             (!P.chip || P.chipY - C.chipHh >= C.base - eps);
                    } else {
                        ok = ok && P.artistY - 0.5f * C.artistH >= C.base - eps;
                    }
                }
            }
            if (!ok) fail(colAll, "now column", tag);
        } else {
            bool ok = S.playerBar && S.pbBottom >= S.bodyBottom - eps && S.pbTop > S.pbBottom &&
                      trOk(S.pbTr, S.pbTextR, kMusicBodyR - 3.0f * c.ell, S.pbTl.hitBottom() + eps, S.pbBottom) &&
                      tlOk(S.pbTl, kMusicBodyL, kMusicBodyR) && S.pbTl.hitBottom() >= S.pbTop - eps &&
                      cb.bottom >= S.pbTl.hitTop() - eps && cb.top <= S.bodyTop + eps &&
                      S.pbCoverCx - S.pbCoverHalf >= kMusicBodyL - eps && S.pbTextR > S.pbTextL + 0.15f &&
                      S.pbTitleY + 0.5f * S.pbTitleH <= S.pbTop + eps && S.pbArtistY - 0.5f * S.pbArtistH >= S.pbBottom - eps &&
                      S.pbTl.timesMode == 2 && S.pbTl.timesL >= S.pbTr.right() - eps &&
                      S.pbTl.timesR - S.pbTl.timesL >= 0.7f * 3.68f * c.ell - eps;  // (the times fit, at 70 % at least)
            for (int i = 0; i < 5; ++i) ok = ok && (S.pbTr.shown(i) == (i >= 1 && i <= 3));
            if (!ok) fail(barAll, "player bar", tag);
        }
        // The queue inside the content box (with its scrollbar just right of it), every target >= minT.
        if (cls != MusicScreenClass::Tiny) {
            const MusicQueueLayout& Q = S.queue;
            bool ok = Q.valid && Q.left >= cb.l - eps && Q.right <= cb.r + eps && Q.scrollX + Q.scrollHw <= sheetR &&
                      Q.viewTop <= cb.top + eps && Q.viewBottom >= cb.bottom - eps && Q.viewTop > Q.viewBottom &&
                      Q.footerY + Q.footerHh <= cb.top + eps && Q.footerY - Q.footerHh >= cb.bottom - eps &&
                      2.0f * Q.footerHh >= c.minT - eps && Q.saveR > Q.saveL && Q.saveNewR > Q.saveNewL &&
                      Q.saveR <= Q.saveNewL + eps && Q.rowH >= c.minT + Q.itemGap - eps && Q.playedH >= c.minT - eps &&
                      2.0f * Q.editHalf >= c.minT - eps && Q.gripR - Q.gripL >= c.minT - eps &&
                      Q.editLeft() > Q.textL;  // (the edit buttons show on the row under the laser only)
            if (Q.iconSave) {
                ok = ok && Q.saveNewR - Q.saveNewL >= c.minT - eps && Q.footerY - Q.footerHh >= Q.viewTop &&
                     !Q.shuffleChip && Q.chipCx > Q.sourceTextL + 3.0f * c.ell;
            } else {
                ok = ok && Q.footerY + Q.footerHh <= Q.footerDivY && Q.footerDivY <= Q.viewBottom + eps &&
                     Q.chipCx + Q.chipHw <= Q.right + eps && Q.chipCx - Q.chipHw > Q.sourceTextL + 3.0f * c.ell;
            }
            if (!ok) fail(queueAll, "queue", tag);
            // Enough of the list shows (from the scroll that shows the Now row): Wide / Medium at least 4 items,
            // Small 2; Wide at least 4 tracks.
            MusicQueueState qs{20, 3, true, 0};
            qs.firstItem = followMusicQueueNow(Q, qs);
            int items = 0, rows = 0;
            for (const MusicQueuePlaced& pl : placeMusicQueue(Q, qs)) {
                ++items;
                if (musicQueueItemIsRow(pl.kind)) ++rows;
            }
            const int need = cls == MusicScreenClass::Wide || cls == MusicScreenClass::Medium ? 4 : 2;
            if (cls != MusicScreenClass::Tiny &&
                (items < need || (cls == MusicScreenClass::Wide && rows < 4) || !musicScreenListsFit(S))) {
                fail(itemsAll, "queue items", tag);
            }
        }
        // The lyrics inside the content box: the status line at the top, the line held 40 % down, the pill.
        if (cls != MusicScreenClass::Tiny) {
            const MusicLyricsLayout& L = S.lyrics;
            bool ok = L.valid && !L.trackLine && !L.footer && L.left >= cb.l - eps && L.right <= cb.r + eps &&
                      L.chipY + L.chipHh <= cb.top + eps && L.chipCx + L.chipHw <= L.right + eps &&
                      L.toolCx - L.toolHitR >= L.left && 2.0f * L.toolHitR >= c.minT - eps &&
                      L.areaTop <= L.chipY - L.chipHh && L.areaBottom >= cb.bottom - eps && L.focusY < L.areaTop &&
                      L.focusY > 0.5f * (L.areaTop + L.areaBottom) && L.curH > L.lineH &&
                      2.0f * L.pillHh >= c.minT - eps && L.pillY - L.pillHh >= L.areaBottom - eps &&
                      2.0f * L.pillHw <= L.right - L.left + eps && L.rowY - L.rowHh <= L.areaTop;
            if (!ok) fail(lyrAll, "lyrics", tag);
        }
        // ---- Hit tests match the drawing.
        {
            const MusicQueueState qs{20, 3, true, 0};
            const int tabIds[3] = {kMusicHitPanelTabNow, kMusicHitTabQueue, kMusicHitTabLyrics};
            const int trIds[5] = {kMusicHitPanelRepeat, kMusicHitPanelPrevious, kMusicHitPanelPlay, kMusicHitPanelNext,
                                  kMusicHitPanelShuffle};
            const bool tiny = cls == MusicScreenClass::Tiny;
            bool ok = true;
            for (int t = 0; t < 3; ++t) {
                const MusicPanelTab tab = static_cast<MusicPanelTab>(t);
                const bool nowTab = musicScreenShownTab(ml, tab) == MusicPanelTab::Now;
                for (int i = 0; i < 3; ++i) {
                    const int want = (tiny && i > 0) ? kMusicHitTabUnavailable : tabIds[i];
                    ok = ok && hitTestMusicScreen(ml, S.tabCx(i), S.barY, qs, true, tab, true, false) == want;
                }
                ok = ok && hitTestMusicScreen(ml, S.minCx, S.barY, qs, true, tab, true, false) == kMusicHitMinimize &&
                     hitTestMusicScreen(ml, S.minCx, S.barY, qs, true, tab, false, false) == kMusicHitNone &&
                     hitTestMusicScreen(ml, 1.58f, 0.0f, qs, true, tab, true, false) == kMusicHitNone;
                const MusicTransportLayout& T = S.transport(nowTab);
                for (int i = 0; i < 5; ++i) {
                    if (!T.shown(i)) continue;
                    ok = ok && hitTestMusicScreen(ml, T.x[i], T.y, qs, true, tab, true, false) == trIds[i] &&
                         hitTestMusicScreen(ml, T.x[i], T.y + T.hitR[i] - 0.002f, qs, true, tab, true, false) == trIds[i];
                }
                const MusicTimelineLayout& tl = S.timeline(nowTab);
                ok = ok && hitTestMusicScreen(ml, 0.5f * (tl.l + tl.r), tl.y, qs, true, tab, true, false) ==
                               kMusicHitPanelProgress &&
                     std::fabs(musicScreenProgressAt(ml, tab, tl.l)) < eps &&
                     std::fabs(musicScreenProgressAt(ml, tab, tl.r) - 1.0f) < eps &&
                     std::fabs(musicScreenProgressAt(ml, tab, 0.5f * (tl.l + tl.r)) - 0.5f) < 1e-3f;
                if (nowTab) {
                    ok = ok && hitTestMusicScreen(ml, S.npCoverCx, S.npCoverCy, qs, true, tab, true, false) == kMusicHitNone;
                    if (S.npVolume) {
                        ok = ok && hitTestMusicScreen(ml, 0.5f * (S.muteL + S.muteR), S.volY, qs, true, tab, true, false) ==
                                       kMusicHitPanelMute &&
                             hitTestMusicScreen(ml, 0.5f * (S.volBarL + S.volBarR), S.volY, qs, true, tab, true, false) ==
                                 kMusicHitPanelVolume &&
                             std::fabs(musicScreenVolumeAt(ml, S.volBarL)) < eps &&
                             std::fabs(musicScreenVolumeAt(ml, S.volBarR) - 1.0f) < eps;
                    }
                    if (S.npUpNext) {
                        const float ux = 0.5f * (S.upL + S.upR), uy = 0.5f * (S.upTop + S.upBottom);
                        ok = ok && hitTestMusicScreen(ml, ux, uy, qs, true, tab, true, false) == kMusicHitUpNext &&
                             hitTestMusicScreen(ml, ux, uy, qs, true, tab, true, false, false, false) == kMusicHitNone;
                    }
                } else if (tab == MusicPanelTab::Queue) {
                    for (const MusicQueuePlaced& pl : placeMusicQueue(S.queue, qs)) {
                        if (!musicQueueItemIsRow(pl.kind)) continue;
                        ok = ok && hitTestMusicScreen(ml, S.queue.textL + 0.02f, pl.cy, qs, true, tab, true, false) ==
                                       pl.index &&
                             hitTestMusicScreen(ml, S.queue.editX[2], pl.cy, qs, true, tab, true, false) ==
                                 musicQueueEditHit(pl.index, 2);
                    }
                    ok = ok && hitTestMusicScreen(ml, 0.5f * (S.queue.saveNewL + S.queue.saveNewR), S.queue.footerY, qs,
                                                  true, tab, true, false) == kMusicHitSaveNewPlaylist &&
                         hitTestMusicScreen(ml, 0.5f * (S.queue.saveL + S.queue.saveR), S.queue.footerY, qs, true, tab,
                                            true, false) == kMusicHitSavePlaylist;
                } else {
                    const MusicLyricsLayout& L = S.lyrics;
                    ok = ok && hitTestMusicScreen(ml, L.pillCx, L.pillY, qs, true, tab, true, true) == kMusicHitLyricsFollow &&
                         hitTestMusicScreen(ml, L.pillCx, L.pillY, qs, true, tab, true, false) == kMusicHitList &&
                         hitTestMusicScreen(ml, L.cx, L.focusY, qs, true, tab, true, true) == kMusicHitList &&
                         hitTestMusicScreen(ml, L.toolCx, L.toolY, qs, true, tab, true, false, false, true,
                                            kLyricsToolsButton) == kMusicHitLyricsTools;
                }
            }
            if (!ok) fail(hitAll, "hit tests", tag);
        }
        if (cls == MusicScreenClass::Tiny) {
            if (musicScreenShownTab(ml, MusicPanelTab::Lyrics) != MusicPanelTab::Now ||
                musicScreenShownTab(ml, MusicPanelTab::Queue) != MusicPanelTab::Now) {
                fail(tinyAll, "tiny", tag);
            }
        }
    }
    check(hdrAll, "header: tabs, then Minimize at the right end, targets >= 1.6 degrees, inside the sheet");
    check(nowAll, "Now Playing: cover, text, timeline, transport, volume, Up next stacked without overlap");
    check(colAll, "Queue / Lyrics: the Now column (cover, text, timeline, transport) beside the content");
    check(barAll, "Small: the player bar (cover, title, |< Play >|, times) under the content, the timeline over it");
    check(queueAll, "queue: inside the content box, rows / grips / edit / Save targets >= 1.6 degrees");
    check(itemsAll, "queue: at least 4 items show on Wide / Medium (4 tracks on Wide), 2 on Small");
    check(lyrAll, "lyrics: status line, the line held 40 % down, the Current line pill inside the content");
    check(hitAll, "hit tests match the drawn layout on every tab (tabs, Minimize, transport, timeline, volume, "
                  "Up next, rows, Save, lyrics)");
    check(tinyAll, "Tiny: Now Playing whatever the tab");
    if (!firstFail.empty()) std::printf("      first failing cases:%s\n", firstFail.c_str());
    std::printf("      classes: Wide %d, Medium %d, Small %d, Tiny %d\n", classes[0], classes[1], classes[2], classes[3]);
    check(classes[0] > 0 && classes[1] > 0 && classes[2] > 0 && classes[3] > 0, "the cases cover all four classes");

    // Real screens: the default 1.8 m at 3 m is Wide at every Text Size up to 140 %; a three-screen row from 3 m
    // (1.0 m high) is Medium or Small, never Tiny, at 120 %.
    bool wideDefault = true;
    for (float ts : {0.85f, 1.0f, 1.2f, 1.4f}) {
        wideDefault = wideDefault && computeMusicViewLayout(ts).cls == MusicScreenClass::Wide;
    }
    check(wideDefault, "the default screen (1.8 m at 3 m) is Wide up to Text Size 140 %");
    const MusicViewLayout three = computeMusicViewLayout(1.0f, 3.0f, 1.2f, nullptr);
    check(three.cls == MusicScreenClass::Medium || three.cls == MusicScreenClass::Small,
          "a 1.0 m screen at 3 m keeps its lists (Medium / Small)");

    // The display title of an untagged file.
    check(musicDisplayTitle("01_Midnight_City.mp3") == "01 Midnight City" &&
              musicDisplayTitle("A  B__C .flac") == "A B C" && musicDisplayTitle("Wait....MP3") == "Wait..." &&
              musicDisplayTitle("Live.at.Wembley") == "Live.at.Wembley" && musicDisplayTitle("___") == "___" &&
              musicDisplayTitle("song.mp3.txt") == "song.mp3.txt",
          "musicDisplayTitle: underscores to spaces, runs collapsed, the audio extension dropped");
    check(musicTrackDisplayTitle("01_Intro", "/m/a/01_Intro.flac") == "01 Intro" &&
              musicTrackDisplayTitle("My_Tag_Title", "/m/a/01_Intro.flac") == "My_Tag_Title" &&
              musicTrackDisplayTitle("", "/m/a/x.mp3").empty(),
          "musicTrackDisplayTitle: only a title that is the file name is tidied (tags stay as they are)");
}

// R2 / R3 (docs/concepts/MUSIC_PLAYER_REDESIGN.md): MusicQueue::moveTrackTo (drag and drop moves, never swaps).
static void testMoveTrackTo() {
    std::printf("== Queue drag and drop: moveTrackTo\n");
    auto rowPaths = [](const MusicQueue& q) {
        std::vector<std::string> out;
        for (int i = 0; i < q.size(); ++i) out.push_back(q.track(i).path);
        return out;
    };
    const std::vector<std::string> abcde = {"/m/a.mp3", "/m/b.mp3", "/m/c.mp3", "/m/d.mp3", "/m/e.mp3"};
    {
        MusicQueue q;
        q.set(abcde, 2, nullptr, MusicQueue::Probe::Defer);
        const uint64_t rev = q.editRevision();
        check(q.moveTrackTo(0, 3) &&
                  rowPaths(q) == std::vector<std::string>{"/m/b.mp3", "/m/c.mp3", "/m/d.mp3", "/m/a.mp3", "/m/e.mp3"},
              "moveTrackTo forward: the row lands at `to`, the rows between move up one");
        check(q.current() == 1 && q.track(q.current()).path == "/m/c.mp3", "moveTrackTo keeps the playing track");
        check(q.editRevision() > rev, "moveTrackTo is an edit (Edited / Save)");
        check(q.moveTrackTo(4, 0) &&
                  rowPaths(q) == std::vector<std::string>{"/m/e.mp3", "/m/b.mp3", "/m/c.mp3", "/m/d.mp3", "/m/a.mp3"},
              "moveTrackTo backward: the row lands at `to`, the rows between move down one");
        check(q.track(q.current()).path == "/m/c.mp3" && q.current() == 2, "the playing track follows a move above it");
        check(q.moveTrackTo(2, 4) && q.current() == 4 && q.track(4).path == "/m/c.mp3",
              "the playing row itself can be dragged");
        check(q.paths() == rowPaths(q), "without Shuffle the play order is the row order after a move");
        const uint64_t rev2 = q.editRevision();
        check(!q.moveTrackTo(1, 1) && !q.moveTrackTo(-1, 2) && !q.moveTrackTo(0, 5) && !q.moveTrackTo(5, 0) &&
                  q.editRevision() == rev2,
              "moveTrackTo: no-op and out-of-range moves change nothing");
    }
    {
        MusicQueue q;
        q.set(abcde, 0, nullptr, MusicQueue::Probe::Defer);
        q.setShuffle(true);
        const std::vector<std::string> before = q.paths();
        const std::string playing = q.track(q.current()).path;
        check(q.moveTrackTo(0, 4) && q.moveTrackTo(3, 1), "moveTrackTo with Shuffle on");
        check(q.paths() == before && q.track(q.current()).path == playing,
              "with Shuffle on a move keeps the shuffled play order and the playing track");
    }
    {
        MusicQueue q;
        q.set({"/m/x.mp3", "/m/y.mp3", "/m/x.mp3"}, 0, nullptr, MusicQueue::Probe::Defer);
        check(q.moveTrackTo(2, 0) && q.current() == 1 && q.track(1).path == "/m/x.mp3" &&
                  rowPaths(q) == std::vector<std::string>{"/m/x.mp3", "/m/x.mp3", "/m/y.mp3"},
              "duplicates: the playing row is followed by position, not by path");
    }
}

// R2: the queue list's items (Played bar folding, Now Playing, Next up), placement, hit tests, drops, scroll.
static void testMusicQueueList() {
    std::printf("== Queue list (R2 / R3): items, fold, layout, hits, drops\n");
    using K = MusicQueueItemKind;
    {
        const MusicQueueState f{10, 4, true, 0};
        const MusicQueueState u{10, 4, false, 0};
        check(musicQueueItemCount(f) == 8 && musicQueueItemCount(u) == 12, "item counts folded / unfolded");
        check(musicQueueItemAt(f, 0).kind == K::PlayedBar && musicQueueItemAt(f, 1).kind == K::NowRow &&
                  musicQueueItemAt(f, 1).index == 4 && musicQueueItemAt(f, 2).kind == K::NextHeader &&
                  musicQueueItemAt(f, 3).kind == K::Row && musicQueueItemAt(f, 3).index == 5 &&
                  musicQueueItemAt(f, 7).index == 9 && musicQueueItemAt(f, 8).kind == K::Empty,
              "folded: Played bar, Now Playing, Next up, the rows after it");
        check(musicQueueItemAt(u, 1).kind == K::PlayedRow && musicQueueItemAt(u, 1).index == 0 &&
                  musicQueueItemAt(u, 4).index == 3 && musicQueueItemAt(u, 5).kind == K::NowRow &&
                  musicQueueNowItem(u) == 5 && musicQueueNowItem(f) == 1,
              "unfolded: the played rows follow the bar, in queue order");
        const MusicQueueState first{10, 0, true, 0};
        check(musicQueueItemCount(first) == 11 && musicQueueItemAt(first, 0).kind == K::NowRow,
              "first track playing: no Played bar");
        const MusicQueueState last{10, 9, true, 0};
        check(musicQueueItemCount(last) == 3 && musicQueueItemAt(last, 2).kind == K::Empty,
              "last track playing: the empty state after Now Playing");
        const MusicQueueState none{3, -1, true, 0};
        check(musicQueueItemCount(none) == 4 && musicQueueItemAt(none, 0).kind == K::NextHeader &&
                  musicQueueItemAt(none, 3).index == 2,
              "no current track: Next up and every row");
        // Folding keeps what is on view.
        MusicQueueState before{10, 4, true, 3};
        const int unfoldedFirst = musicQueueFirstAfterFold(before, false);
        MusicQueueState after{10, 4, false, unfoldedFirst};
        check(musicQueueItemAt(after, unfoldedFirst).index == musicQueueItemAt(before, 3).index,
              "unfolding the Played bar keeps the top row in place");
        check(musicQueueFirstAfterFold(after, true) == 3 && musicQueueFirstAfterFold({10, 4, false, 2}, true) == 0 &&
                  musicQueueFirstAfterFold({10, 4, true, 0}, false) == 0,
              "folding: back to the same row, or the bar when a played row was at the top");
    }
    auto checkLayout = [&](const MusicQueueLayout& L, const std::string& tag) {
        const float eps = 1e-4f;
        check(L.valid && L.viewTop > L.viewBottom + L.nowH + L.rowH, "queue viewport holds Now Playing and a row" + tag);
        const float minT = L.minTarget - eps;
        check(L.rowH - L.itemGap >= minT && L.playedH - L.itemGap >= minT && 2.0f * L.editHalf >= minT &&
                  L.gripR - L.gripL >= minT && 2.0f * L.footerHh >= minT && L.saveNewR - L.saveNewL >= minT,
              "queue targets keep 1.6 degrees (rows, bar, grip, edit buttons, Save)" + tag);
        check(L.gripBoxHw() <= 0.5f * (L.gripR - L.gripL) && L.gripBoxHw() >= 0.42f * (L.gripR - L.gripL) &&
                  L.gripBoxHh(0.5f * (L.rowH - L.itemGap)) >= 0.4f * (L.rowH - L.itemGap) && L.gripDotsHw() < L.gripBoxHw() &&
                  1.5f * L.gripDotsHw() < L.gripBoxHh(0.5f * (L.rowH - L.itemGap)),
              "the drag handle fills its column and the row, its dots inside it" + tag);
        check(L.compact ? L.titleH <= L.rowH - L.itemGap : L.titleH + L.artistH <= L.rowH - L.itemGap + eps,
              "row text fits its row" + tag);
        check(L.gripR <= L.coverCx - L.coverHalf + eps && L.coverCx + L.coverHalf <= L.textL + eps &&
                  L.textL < L.editLeft() && L.editX[2] + L.editHalf <= L.right + eps &&
                  L.editX[0] + L.editHalf <= L.editX[1] - L.editHalf + eps &&
                  L.editX[1] + L.editHalf <= L.editX[2] - L.editHalf + eps && L.timeR <= L.right + eps,
              "row columns: grip, cover, text, edit buttons side by side" + tag);
        // (a maximized screen's one-row source line: the round Save buttons are in it, there is no footer)
        check((L.iconSave ? L.footerY - L.footerHh >= L.viewTop - eps
                          : L.footerY + L.footerHh <= L.footerDivY + eps && L.footerDivY <= L.viewBottom + eps) &&
                  L.saveR <= L.saveNewL + eps && L.sourceInfoY > L.viewTop,
              "source line above the list, Save footer below it (or in it)" + tag);
        // Placement and hits.
        const MusicQueueState s{40, 12, true, 0};
        const std::vector<MusicQueuePlaced> placed = placeMusicQueue(L, s);
        bool placeOk = !placed.empty();
        float y = L.viewTop;
        for (const MusicQueuePlaced& p : placed) {
            placeOk = placeOk && std::fabs(p.cy + 0.5f * L.itemH(p.kind) - y) < 1e-3f &&
                      p.cy - p.hh >= L.viewBottom - eps;
            y = p.cy - 0.5f * L.itemH(p.kind);
        }
        check(placeOk, "items placed top down inside the view, no overlaps" + tag);
        bool hitOk = true;
        for (const MusicQueuePlaced& p : placed) {
            const int h = hitTestMusicQueue(L, s, 0.5f * (L.textL + L.editLeft()), p.cy, true);
            if (p.kind == K::PlayedBar) hitOk = hitOk && h == kMusicHitPlayedBar;
            else if (musicQueueItemIsRow(p.kind)) {
                int gr = -1, er = -1, ea = -1;
                hitOk = hitOk && h == p.index;
                hitOk = hitOk && decodeMusicQueueGripHit(hitTestMusicQueue(L, s, 0.5f * (L.gripL + L.gripR), p.cy, true), gr) &&
                        gr == p.index;
                for (int a = 0; a < 3; ++a) {
                    hitOk = hitOk && decodeMusicQueueEditHit(hitTestMusicQueue(L, s, L.editX[a], p.cy, true), er, ea) &&
                            er == p.index && ea == a;
                }
            } else hitOk = hitOk && h == kMusicHitList;
        }
        hitOk = hitOk && hitTestMusicQueue(L, s, 0.5f * (L.saveL + L.saveR), L.footerY, true) == kMusicHitSavePlaylist &&
                hitTestMusicQueue(L, s, 0.5f * (L.saveL + L.saveR), L.footerY, false) == kMusicHitList &&
                hitTestMusicQueue(L, s, 0.5f * (L.saveNewL + L.saveNewR), L.footerY, false) == kMusicHitSaveNewPlaylist;
        check(hitOk, "hits: Played bar, rows, grips, edit buttons, Save (linked only), Save as new" + tag);
        // Drops: above a row's centre lands before it, below its centre after it.
        bool dropOk = true;
        for (const MusicQueuePlaced& p : placed) {
            if (p.kind != K::Row) continue;
            dropOk = dropOk && musicQueueDropAt(L, s, p.cy + 0.25f * p.hh).gap == p.index &&
                     musicQueueDropAt(L, s, p.cy - 0.25f * p.hh).gap == p.index + 1;
        }
        dropOk = dropOk && musicQueueDropAt(L, s, placed.front().cy).gap == 12;  // (the folded bar: before Now Playing)
        dropOk = dropOk && musicQueueDropAt(L, s, L.viewTop - 0.5f * L.edgeScroll).edge == -1 &&
                 musicQueueDropAt(L, s, L.viewBottom + 0.5f * L.edgeScroll).edge == 1 &&
                 musicQueueDropAt(L, s, 0.5f * (L.viewTop + L.viewBottom)).edge == 0;
        check(dropOk, "drop gaps by row halves, edge scroll at the view's top / bottom" + tag);
        // Scroll: a reveal shows Now Playing; the end of the list fills the view.
        MusicQueueScrollState st;
        st.first = 0;
        st.revealPending = true;
        const MusicQueueState deep{40, 30, false, 0};
        const int f = syncMusicQueueItemScroll(st, &L, deep);
        bool nowShown = false;
        for (const MusicQueuePlaced& p : placeMusicQueue(L, {40, 30, false, f})) nowShown = nowShown || p.kind == K::NowRow;
        check(nowShown && !st.revealPending, "a track change scrolls Now Playing into view" + tag);
        st.first = 1000;
        const int maxFirst = syncMusicQueueItemScroll(st, &L, deep);
        const std::vector<MusicQueuePlaced> end = placeMusicQueue(L, {40, 30, false, maxFirst});
        check(!end.empty() && end.back().item == musicQueueItemCount(deep) - 1 && maxFirst > 0,
              "scroll clamps so the last row is the view's last" + tag);
    };
    for (float ts : {0.9f, 1.2f, 1.75f}) {
        char tag[48];
        std::snprintf(tag, sizeof(tag), " (panel, ts %.2f)", ts);
        checkLayout(computeMusicQueuePanelLayout(ts), tag);
        const MusicPanelLayout p = computeMusicPanelLayout(1.9f, ts);
        check(p.queue.valid && p.queue.left >= -p.hw && p.queue.right <= p.hw && p.queue.footerY - p.queue.footerHh >= -p.hh &&
                  p.queue.sourceNameY + 0.5f * p.queue.nameH <= p.dividerY,
              std::string("panel queue inside the panel under its header") + tag);
        const MusicViewLayout ml = computeMusicViewLayout(ts);
        std::snprintf(tag, sizeof(tag), " (screen, ts %.2f)", ts);
        if (ml.cls != MusicScreenClass::Tiny) {
            const MusicScreenLayout& S = ml.scr;
            const MusicBox& c = S.content;
            checkLayout(ml.queue, tag);
            check(ml.queue.left >= c.l && ml.queue.right <= c.r &&
                      ml.queue.footerY - ml.queue.footerHh >= c.bottom - 1e-4f &&
                      ml.queue.sourceNameY + 0.5f * ml.queue.nameH <= c.top + 1e-4f && c.top <= S.barY - S.barHh,
                  std::string("screen queue inside its content box under the header") + tag);
            check(hitTestMusicScreen(ml, S.tabCx(1), S.barY, {10, 0, true, 0}, false, MusicPanelTab::Now, true, false) ==
                          kMusicHitTabQueue &&
                      hitTestMusicScreen(ml, S.tabCx(2), S.barY, {10, 0, true, 0}, false, MusicPanelTab::Queue, true,
                                         false) == kMusicHitTabLyrics,
                  std::string("screen hit test: the top bar's Queue / Lyrics tabs") + tag);
        } else {
            check(false, std::string("maximized screen shows the queue") + tag);
        }
    }
    check(musicQueueDropTarget(2, 5, 10) == 4 && musicQueueDropTarget(5, 2, 10) == 2 &&
              musicQueueDropTarget(3, 3, 10) == 3 && musicQueueDropTarget(3, 4, 10) == 3 &&
              musicQueueDropTarget(9, 10, 10) == 9 && musicQueueDropTarget(0, 10, 10) == 9,
          "drop gap to moveTrackTo target (the gaps next to the row: no move)");
    int gr = -1, er = -1, ea = -1;
    check(decodeMusicQueueGripHit(musicQueueGripHit(1234), gr) && gr == 1234 &&
              !decodeMusicQueueEditHit(musicQueueGripHit(3), er, ea) && !decodeMusicQueueGripHit(musicQueueEditHit(3, 2), gr),
          "grip and edit hit ids never mix");
}

// R2: row cover keys, the square thumbnails and the background worker (injected loader: no disk, no network).
static void testMusicRowCovers() {
    std::printf("== Queue row covers\n");
    check(musicRowCoverKey("/music/a/1.flac") == "/music/a/1.flac" &&
              musicRowCoverKey("smb://nas/music/album/1.flac") == "smb://nas/music/album/" &&
              musicRowCoverKey("smb://nas/music/album/2.flac") == musicRowCoverKey("smb://nas/music/album/1.flac") &&
              musicRowCoverKey("https://example.invalid/a.mp3").empty() && musicRowCoverKey("").empty() &&
              musicRowCoverKey("/music/secret.pvrv").empty(),
          "cover keys: local per file, shares per folder, none for web / encrypted files");
    {
        std::vector<uint8_t> src(200 * 100 * 4);
        for (int y = 0; y < 100; ++y) {
            for (int x = 0; x < 200; ++x) {
                uint8_t* px = &src[(static_cast<std::size_t>(y) * 200 + x) * 4];
                px[0] = x < 50 ? 0 : 255;  // the left quarter is cropped away
                px[1] = 0;
                px[2] = 0;
                px[3] = 255;
            }
        }
        std::vector<uint8_t> out;
        squareCoverThumb(src.data(), 200, 100, 32, 0.2f, out);
        const auto at = [&](int x, int y) { return &out[(static_cast<std::size_t>(y) * 32 + x) * 4]; };
        check(out.size() == 32u * 32u * 4u && at(16, 16)[0] == 255 && at(16, 16)[3] == 255 && at(1, 16)[0] == 255 &&
                  at(0, 0)[3] == 0 && at(31, 31)[3] == 0,
              "square thumbnail: centre crop, rounded corners");
    }
    using namespace std::chrono_literals;
    std::atomic<bool> busy{true};
    std::atomic<int> loads{0};
    MusicRowCovers covers(
        [&](const std::string& path, MusicRowCovers::Source, std::vector<uint8_t>& rgba, int& w, int& h,
            const std::function<bool()>&, const std::function<bool()>&, bool*) {
            ++loads;
            if (path.find("none") != std::string::npos) return false;
            w = 4;
            h = 4;
            rgba.assign(4 * 4 * 4, 200);
            return true;
        },
        [&](const std::string& uri) { return uri.rfind("smb://", 0) == 0 && busy.load(); });
    const std::string share = "smb://nas/music/album/1.flac";
    const std::string local = "/music/album/1.flac";
    const std::string none = "/music/none/1.flac";
    auto pump = [&](const std::string& key, const std::string& path, std::chrono::milliseconds limit) {
        const auto end = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < end) {
            covers.request(key, path);
            if (covers.state(key) != 0) return covers.state(key);
            std::this_thread::sleep_for(20ms);
        }
        return covers.state(key);
    };
    check(pump(musicRowCoverKey(local), local, 3000ms) == 1, "a local track's cover is made");
    std::vector<uint8_t> px;
    check(covers.get(musicRowCoverKey(local), px) && px.size() == std::size_t(MusicRowCovers::kSize) * MusicRowCovers::kSize * 4,
          "the thumbnail is kSize x kSize RGBA");
    check(pump(musicRowCoverKey(none), none, 3000ms) == 2 && !covers.get(musicRowCoverKey(none), px),
          "a track without a cover is remembered as none");
    const int before = loads.load();
    check(pump(musicRowCoverKey(share), share, 600ms) == 0 && loads.load() == before,
          "a share's cover waits while the share is busy with playback");
    busy = false;
    check(pump(musicRowCoverKey(share), share, 3000ms) == 1, "and is fetched once the share is free");
    covers.clear();
    check(covers.state(musicRowCoverKey(local)) == 0 && !covers.get(musicRowCoverKey(local), px),
          "clear() forgets every picture");

    // The lookup's own reads count as network activity (netplay::Waiting): the wait rule turning true while
    // the loader reads must not cancel it (it would cancel itself forever on SFTP / WebDAV).
    {
        std::atomic<bool> netBusy{false};
        std::atomic<bool> sawCancel{false};
        MusicRowCovers c2(
            [&](const std::string&, MusicRowCovers::Source, std::vector<uint8_t>& rgba, int& w, int& h,
                const std::function<bool()>& cancelled, const std::function<bool()>& mayUseNetwork, bool* interrupted) {
                if (mayUseNetwork && !mayUseNetwork()) {
                    if (interrupted) *interrupted = true;
                    return false;
                }
                netBusy = true;  // "our own read is running"
                for (int i = 0; i < 5; ++i) {
                    if (cancelled && cancelled()) sawCancel = true;
                    std::this_thread::sleep_for(5ms);
                }
                netBusy = false;
                if (sawCancel.load()) return false;
                w = h = 4;
                rgba.assign(4 * 4 * 4, 120);
                return true;
            },
            [&](const std::string&) { return netBusy.load(); });
        const std::string sftp = "sftp://host/music/album/1.flac";
        const auto end = std::chrono::steady_clock::now() + 4000ms;
        while (std::chrono::steady_clock::now() < end && c2.state(c2.keyFor(sftp)) == 0) {
            c2.request(c2.keyFor(sftp), sftp);
            std::this_thread::sleep_for(20ms);
        }
        check(c2.state(c2.keyFor(sftp)) == 1 && !sawCancel.load(),
              "a share cover still arrives when the wait rule turns true during its own reads");
    }
    // A lookup cut short by a stream that lost its cushion is no answer, also when the cushion is back before the
    // loader has ended (a seek in a short track) and the loader does not say why it ended.
    {
        std::atomic<int> tries{0};
        MusicRowCovers c4(
            [&](const std::string&, MusicRowCovers::Source, std::vector<uint8_t>& rgba, int& w, int& h,
                const std::function<bool()>& cancelled, const std::function<bool()>&, bool*) {
                if (++tries == 1) {
                    netplay::streamOpened();
                    const bool cut = cancelled();
                    netplay::streamClosed();
                    return !cut;  // (w = h = 0: no picture)
                }
                w = h = 4;
                rgba.assign(4 * 4 * 4, 120);
                return true;
            },
            [](const std::string&) { return false; });
        const std::string smb = "smb://nas/music/album/1.flac";
        const auto end = std::chrono::steady_clock::now() + 5000ms;
        while (std::chrono::steady_clock::now() < end && c4.state(c4.keyFor(smb)) == 0) {
            c4.request(c4.keyFor(smb), smb);
            std::this_thread::sleep_for(20ms);
        }
        check(c4.state(c4.keyFor(smb)) == 1 && tries.load() == 2, "a share cover cut short by playback is asked for again (" + std::to_string(tries.load()) + " tries)");
    }
    // One share request that must wait never holds up the others (a local cover is made meanwhile), and a
    // share folder without a cover file gives its tracks their own keys (no one track's picture on every row).
    {
        std::atomic<bool> smbBusy{true};
        std::atomic<int> folderAsks{0}, embeddedAsks{0};
        MusicRowCovers c3(
            [&](const std::string& path, MusicRowCovers::Source src, std::vector<uint8_t>& rgba, int& w, int& h,
                const std::function<bool()>&, const std::function<bool()>&, bool*) {
                if (src == MusicRowCovers::Source::FolderFile) {
                    ++folderAsks;
                    return false;  // the folder has no cover file
                }
                if (src == MusicRowCovers::Source::Embedded) ++embeddedAsks;
                w = h = 4;
                rgba.assign(4 * 4 * 4, path.find("2.flac") != std::string::npos ? 30 : 220);
                return true;
            },
            [&](const std::string& uri) { return uri.rfind("smb://", 0) == 0 && smbBusy.load(); });
        const std::string s1 = "smb://nas/singles/1.flac", s2 = "smb://nas/singles/2.flac";
        const std::string loc = "/music/other/1.flac";
        const auto end = std::chrono::steady_clock::now() + 3000ms;
        while (std::chrono::steady_clock::now() < end && c3.state(loc) == 0) {
            c3.request(c3.keyFor(s1), s1, 0);  // the most urgent, but its share is busy
            c3.request(loc, loc, 5);
            std::this_thread::sleep_for(20ms);
        }
        check(c3.state(loc) == 1 && c3.state(musicRowCoverKey(s1)) == 0,
              "a share request that must wait never blocks a local cover");
        smbBusy = false;
        const auto end2 = std::chrono::steady_clock::now() + 4000ms;
        while (std::chrono::steady_clock::now() < end2 && (c3.state(c3.keyFor(s1)) != 1 || c3.state(c3.keyFor(s2)) != 1)) {
            c3.request(c3.keyFor(s1), s1, 0);
            c3.request(c3.keyFor(s2), s2, 1);
            std::this_thread::sleep_for(20ms);
        }
        std::vector<uint8_t> p1, p2;
        check(c3.state(musicRowCoverKey(s1)) == 3 && c3.keyFor(s1) == s1 && c3.keyFor(s2) == s2 &&
                  c3.get(s1, p1) && c3.get(s2, p2) && p1 != p2 && folderAsks.load() == 1 && embeddedAsks.load() == 2,
              "a share folder without a cover file: each track gets its own embedded cover");
    }
    // The most urgent request first (the App: the rows on view from the top), not the last one asked.
    {
        std::atomic<bool> release{false};
        std::mutex orderMutex;
        std::vector<std::string> order;
        MusicRowCovers c4(
            [&](const std::string& path, MusicRowCovers::Source, std::vector<uint8_t>& rgba, int& w, int& h,
                const std::function<bool()>&, const std::function<bool()>&, bool*) {
                if (path == "/m/block.flac") {
                    while (!release.load()) std::this_thread::sleep_for(5ms);
                } else {
                    std::lock_guard<std::mutex> lk(orderMutex);
                    order.push_back(path);
                }
                w = h = 4;
                rgba.assign(4 * 4 * 4, 90);
                return true;
            },
            [](const std::string&) { return false; });
        c4.request("/m/block.flac", "/m/block.flac", 0);
        std::this_thread::sleep_for(100ms);  // (the worker sits in the blocking load)
        for (int i = 0; i < 5; ++i) {
            const std::string p = "/m/" + std::to_string(i) + ".flac";
            c4.request(p, p, i);  // asked top to bottom: the bottom row is the newest
        }
        release = true;
        const auto end = std::chrono::steady_clock::now() + 3000ms;
        while (std::chrono::steady_clock::now() < end) {
            {
                std::lock_guard<std::mutex> lk(orderMutex);
                if (order.size() >= 5) break;
            }
            for (int i = 0; i < 5; ++i) {
                const std::string p = "/m/" + std::to_string(i) + ".flac";
                c4.request(p, p, i);
            }
            std::this_thread::sleep_for(10ms);
        }
        std::lock_guard<std::mutex> lk(orderMutex);
        check(order.size() == 5 && order.front() == "/m/0.flac" && order.back() == "/m/4.flac",
              "row covers are made top row first (priority), not newest request first");
    }
    check(musicOnlineLyricsTitle("Song", "List title") == "Song" && musicOnlineLyricsTitle(" ", "List title") == "List title" &&
              musicOnlineLyricsTitle("", "").empty(),
          "online lyrics title: the tag, else the playlist's title, never the file name");
}


// ---------------------------------------------------------------------------------------------
// Online lyrics (LRCLIB, owner request 2026-12-21): JSON answers, the cache, the worker with a fake
// fetcher (never the network), the privacy rules, the empty tab's Search online button.
// ---------------------------------------------------------------------------------------------
static const char* kLrcSyncedRecord =
    R"({"id":3396226,"trackName":"I Want to Live","artistName":"Borislav Slavov","albumName":"Baldur's Gate 3",)"
    R"("duration":233,"instrumental":false,"hasWordSync":false,"plainLyrics":"I feel your breath\nBurning in me",)"
    R"("syncedLyrics":"[00:17.12] I feel your breath\n[00:47.10] Burning in me\n[01:10.00] ","lyricsfile":"x"})";

static void testOnlineLyricsParse() {
    std::printf("== Online lyrics: LRCLIB answers\n");
    OnlineLyricsResult r = parseLrclibRecord(kLrcSyncedRecord);
    check(r.status == OnlineLyricsStatus::Found && r.lyrics.available && r.lyrics.synced &&
              r.lyrics.lines.size() >= 2 && r.lyrics.lines[0].text == "I feel your breath" &&
              std::fabs(r.lyrics.lines[1].time - 47.10) < 0.01,
          "lrclib: a record with syncedLyrics gives synced lines (preferred over plainLyrics)");
    r = parseLrclibRecord(R"({"id":1,"duration":200,"instrumental":false,"plainLyrics":"Line one\r\nLine two\r\n",)"
                          R"("syncedLyrics":null})");
    check(r.status == OnlineLyricsStatus::Found && r.lyrics.available && !r.lyrics.synced &&
              r.lyrics.plain == "Line one\nLine two",
          "lrclib: syncedLyrics null -> plainLyrics (CRLF normalised, trailing newline dropped)");
    r = parseLrclibRecord(R"({"id":2,"duration":200,"instrumental":true,"plainLyrics":null,"syncedLyrics":null})");
    check(r.status == OnlineLyricsStatus::Instrumental && !r.lyrics.available, "lrclib: the instrumental flag");
    r = parseLrclibRecord(R"({"id":3,"duration":200,"instrumental":false,"plainLyrics":"","syncedLyrics":"  "})");
    check(r.status == OnlineLyricsStatus::NotFound, "lrclib: a record without lyrics is not found");
    r = parseLrclibRecord(R"({"message":"Failed to find specified track","name":"TrackNotFound","statusCode":404})");
    check(r.status == OnlineLyricsStatus::NotFound, "lrclib: the 404 error body carries no lyrics");
    check(parseLrclibRecord("<html>oops").status == OnlineLyricsStatus::Failed &&
              parseLrclibRecord("[1,2]").status == OnlineLyricsStatus::Failed,
          "lrclib: a body that is not a record fails");
    const std::string search =
        R"([{"id":10,"trackName":"Near","artistName":"Someone","duration":200,"instrumental":false,"plainLyrics":"far","syncedLyrics":null},)"
        R"({"id":11,"trackName":"Near","artistName":"Someone","duration":241.0,"instrumental":false,"plainLyrics":"plain near","syncedLyrics":null},)"
        R"({"id":12,"trackName":"Near","artistName":"Someone","duration":243,"instrumental":false,"plainLyrics":"p","syncedLyrics":"[00:01.00]synced near"},)"
        R"({"id":13,"trackName":"Near","artistName":"Someone","duration":242,"instrumental":false,"plainLyrics":null,"syncedLyrics":null}])";
    OnlineLyricsQuery sq;
    sq.artist = "Someone";
    sq.title = "Near";
    auto at = [&](double d) {
        OnlineLyricsQuery x = sq;
        x.duration = d;
        return x;
    };
    r = parseLrclibSearch(search, at(242.0));
    check(r.status == OnlineLyricsStatus::Found && r.lyrics.synced && r.lyrics.lines.size() == 1 &&
              r.lyrics.lines[0].text == "synced near" && r.id == 12,
          "lrclib search: within +-2 s, a synced record beats a plain one at the same distance; empty ones skipped");
    r = parseLrclibSearch(search, at(241.2));
    check(r.status == OnlineLyricsStatus::Found && !r.lyrics.synced && r.lyrics.plain == "plain near",
          "lrclib search: the closest length wins");
    check(parseLrclibSearch(search, at(300.0)).status == OnlineLyricsStatus::NotFound,
          "lrclib search: nothing within +-2 s is not found");
    check(parseLrclibSearch("[]", at(100.0)).status == OnlineLyricsStatus::NotFound &&
              parseLrclibSearch("{\"a\":1}", at(100.0)).status == OnlineLyricsStatus::Failed &&
              parseLrclibSearch("Failed to deserialize query string", at(100.0)).status == OnlineLyricsStatus::Failed,
          "lrclib search: an empty array is not found, a non-array (plain-text error) fails");
    check(parseLrclibSearch(search, at(0.0)).status == OnlineLyricsStatus::Found,
          "lrclib search: an unknown length takes a record whose title and artist match");
    check(parseLrclibSearch(search, at(242.0), {12}).id == 11, "lrclib search: an excluded record is skipped");

    // Requests.
    OnlineLyricsQuery q;
    q.artist = " AC/DC ";
    q.title = "Back in Black";
    q.album = "Back in Black";
    q.duration = 255.4;
    const std::string get = lrclibGetUrl(q);
    check(get.rfind("https://lrclib.net/api/get?", 0) == 0 && get.find("artist_name=AC%2FDC&") != std::string::npos &&
              get.find("track_name=Back%20in%20Black") != std::string::npos &&
              get.find("album_name=Back%20in%20Black") != std::string::npos &&
              get.find("duration=255") != std::string::npos,
          "lrclib: /api/get carries artist, track, album and the rounded duration, percent-encoded");
    const std::string srch = lrclibSearchUrl(q);
    check(srch.rfind("https://lrclib.net/api/search?track_name=Back%20in%20Black", 0) == 0 &&
              srch.find("artist_name=AC%2FDC") != std::string::npos && srch.find("album") == std::string::npos &&
              srch.find("duration") == std::string::npos,
          "lrclib: /api/search sends title and artist only");
    q.duration = 0.0;
    check(lrclibGetUrl(q).find("duration") == std::string::npos, "lrclib: an unknown duration is not sent");
    check(lrclibUrlEncode("\xC3\xA9 &=?") == "%C3%A9%20%26%3D%3F", "lrclib: UTF-8 and reserved characters encoded");
    const std::string ua = lrclibUserAgent();
    check(ua.rfind("PixelVRPlayer/", 0) == 0 && ua.find("(https://github.com/Pixelplanet/Pixel-VR-Player)") !=
                                                    std::string::npos &&
              ua.find('@') == std::string::npos && ua.find("/v") == std::string::npos,
          "lrclib: the User-Agent names the app, its version and the project page only (" + ua + ")");
}

static void testOnlineLyricsCache() {
    std::printf("== Online lyrics: cache keys and entries\n");
    OnlineLyricsQuery a;
    a.artist = "Daft Punk";
    a.title = "Something About Us";
    a.album = "Discovery";
    a.duration = 231.6;
    OnlineLyricsQuery b = a;
    b.artist = "  daft punk ";
    b.title = "SOMETHING ABOUT US";
    b.duration = 232.4;
    const std::string ka = onlineLyricsCacheKey(a);
    bool hex = ka.size() == 16;
    for (char c : ka) hex = hex && std::isxdigit(static_cast<unsigned char>(c));
    check(hex, "cache key: 16 hex digits");
    check(ka == onlineLyricsCacheKey(b), "cache key: case, spaces and sub-second length differences match");
    OnlineLyricsQuery c = a;
    c.duration = 240.0;
    OnlineLyricsQuery d = a;
    d.album = "";
    check(ka != onlineLyricsCacheKey(c) && ka != onlineLyricsCacheKey(d), "cache key: length and album count");
    const std::string lowerKa = ka;
    check(lowerKa.find("daft") == std::string::npos && lowerKa.find("punk") == std::string::npos,
          "cache key: no readable name");

    const int64_t now = 1'800'000'000;
    OnlineLyricsResult synced = parseLrclibRecord(kLrcSyncedRecord);
    OnlineLyricsResult back;
    const std::string sText = serializeOnlineLyricsCache(synced, now);
    check(parseOnlineLyricsCache(sText, now + 10, back) && back.status == OnlineLyricsStatus::Found &&
              back.fromCache && back.lyrics.synced && back.lyrics.lines.size() == synced.lyrics.lines.size() &&
              back.lyrics.lines[1].text == "Burning in me" && std::fabs(back.lyrics.lines[1].time - 47.10) < 0.011,
          "cache: synced lyrics round-trip");
    OnlineLyricsResult plain = parseLrclibRecord(R"({"plainLyrics":"One\nTwo","syncedLyrics":null})");
    check(parseOnlineLyricsCache(serializeOnlineLyricsCache(plain, now), now, back) &&
              back.status == OnlineLyricsStatus::Found && !back.lyrics.synced && back.lyrics.plain == "One\nTwo",
          "cache: plain lyrics round-trip");
    OnlineLyricsResult nf;
    nf.status = OnlineLyricsStatus::NotFound;
    const std::string nfText = serializeOnlineLyricsCache(nf, now);
    check(parseOnlineLyricsCache(nfText, now + kNotFoundTtlSec - 60, back) &&
              back.status == OnlineLyricsStatus::NotFound,
          "cache: 'not found' is remembered for a while");
    check(!parseOnlineLyricsCache(nfText, now + kNotFoundTtlSec + 60, back), "cache: 'not found' expires (a week)");
    check(parseOnlineLyricsCache(sText, now + kNotFoundTtlSec + 60, back) &&
              !parseOnlineLyricsCache(sText, now + kFoundTtlSec + 60, back),
          "cache: found lyrics outlive a 'not found' and expire too");
    OnlineLyricsResult inst;
    inst.status = OnlineLyricsStatus::Instrumental;
    check(parseOnlineLyricsCache(serializeOnlineLyricsCache(inst, now), now, back) &&
              back.status == OnlineLyricsStatus::Instrumental,
          "cache: instrumental round-trip");
    OnlineLyricsResult failed;
    failed.status = OnlineLyricsStatus::Failed;
    check(serializeOnlineLyricsCache(failed, now).empty() &&
              serializeOnlineLyricsCache(OnlineLyricsResult{}, now).empty(),
          "cache: a failure (or nothing) is never stored");
    check(!parseOnlineLyricsCache("garbage", now, back) && !parseOnlineLyricsCache("PVRLYRICS 1\nstatus found\n", now, back),
          "cache: broken entries are ignored");
    check(defaultOnlineLyricsCacheDir() == std::string(std::getenv("HOME")) + "/.cache/pixelvr/lyrics",
          "cache: ~/.cache/pixelvr/lyrics (the test's own HOME)");
}

static void testOnlineLyricsWorker(const std::string& home) {
    std::printf("== Online lyrics: worker with a fake fetcher (no network)\n");
    const std::string dir = home + "/lyrics-cache-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    struct Fake {
        std::mutex m;
        std::vector<std::string> urls;
        std::function<int(const std::string&, std::string&)> answer;
        std::atomic<bool> block{false};
    };
    auto fake = std::make_shared<Fake>();
    auto fetcher = [fake](const std::string& url, std::string& body, const std::function<bool()>& cancelled,
                          int& retryAfter) {
        retryAfter = 0;
        {
            std::lock_guard<std::mutex> lk(fake->m);
            fake->urls.push_back(url);
        }
        while (fake->block.load()) {
            if (cancelled()) return -2;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::lock_guard<std::mutex> lk(fake->m);
        return fake->answer(url, body);
    };
    auto urls = [&] {
        std::lock_guard<std::mutex> lk(fake->m);
        return fake->urls;
    };
    auto resetUrls = [&] {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->urls.clear();
    };
    OnlineLyrics ol(dir, fetcher);
    // A search answer naming the asked title and artist (the matcher checks them).
    auto echoRecord = [](const std::string& url, int id, double dur, const char* lyrics) {
        auto param = [&](const char* key) {
            const std::string k = std::string(key) + "=";
            std::size_t p = url.find(k);
            if (p == std::string::npos) return std::string();
            p += k.size();
            std::string out;
            for (; p < url.size() && url[p] != '&'; ++p) {
                if (url[p] == '%' && p + 2 < url.size()) {
                    out += static_cast<char>(std::stoi(url.substr(p + 1, 2), nullptr, 16));
                    p += 2;
                } else {
                    out += url[p];
                }
            }
            return out;
        };
        return std::string("{\"id\":") + std::to_string(id) + ",\"trackName\":\"" + param("track_name") +
               "\",\"artistName\":\"" + param("artist_name") + "\",\"duration\":" + std::to_string(dur) +
               ",\"instrumental\":false,\"plainLyrics\":\"x\",\"syncedLyrics\":\"" + lyrics + "\"}";
    };
    OnlineLyricsQuery q;
    q.artist = "Borislav Slavov";
    q.title = "I Want to Live";
    q.album = "Baldur's Gate 3";
    q.duration = 233.0;
    auto run = [&](uint64_t token, const OnlineLyricsQuery& qq, bool cacheOnly, bool force, OnlineLyricsResult& out) {
        ol.request(0, token, qq, cacheOnly, force);
        if (!ol.waitIdleForTest(5000)) return false;
        uint64_t t = 0;
        return ol.take(0, t, out) && t == token;
    };
    OnlineLyricsResult r;
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->answer = [](const std::string& url, std::string& body) {
            if (url.find("/api/get?") != std::string::npos) {
                body = kLrcSyncedRecord;
                return 200;
            }
            return 500;
        };
    }
    // A cache-only check never goes to the network.
    check(run(1, q, true, false, r) && r.status == OnlineLyricsStatus::None && urls().empty(),
          "worker: a cache-only lookup with nothing cached sends nothing");
    check(run(2, q, false, false, r) && r.status == OnlineLyricsStatus::Found && r.lyrics.synced && !r.fromCache &&
              urls().size() == 1 && urls()[0].find("/api/get?") != std::string::npos,
          "worker: /api/get answers with synced lyrics (one request)");
    bool fileNamed = false, fileThere = false;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        fileThere = true;
        const std::string n = e.path().filename().string();
        fileNamed = fileNamed || n.find("Want") != std::string::npos || n.find("Slavov") != std::string::npos;
    }
    check(fileThere && !fileNamed, "worker: the answer is cached under a hashed name");
    resetUrls();
    check(run(3, q, true, false, r) && r.status == OnlineLyricsStatus::Found && r.fromCache && urls().empty(),
          "worker: the next lookup (even cache-only) comes from the cache, nothing sent");

    // 404 -> the search, the closest duration.
    OnlineLyricsQuery q2 = q;
    q2.title = "Other Song";
    q2.duration = 242.0;
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->answer = [echoRecord](const std::string& url, std::string& body) {
            if (url.find("/api/get?") != std::string::npos) {
                body = R"({"message":"Failed to find specified track","name":"TrackNotFound","statusCode":404})";
                return 404;
            }
            body = "[" + echoRecord(url, 1, 243, "[00:02.00]near") + "]";
            return 200;
        };
    }
    resetUrls();
    check(run(4, q2, false, false, r) && r.status == OnlineLyricsStatus::Found && r.lyrics.synced &&
              urls().size() == 2 && urls()[1].find("/api/search?") != std::string::npos,
          "worker: a 404 from /api/get falls back to /api/search");

    // A blank artist: no lookup at all (lyrics plan 2.1: a title alone matches too many songs); a 400 from
    // /api/get falls back to the search.
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->answer = [echoRecord](const std::string& url, std::string& body) {
            if (url.find("/api/get?") != std::string::npos) return 400;
            body = "[" + echoRecord(url, 1, 243, "[00:02.00]near") + "]";
            return 200;
        };
    }
    OnlineLyricsQuery q2b = q2;
    q2b.title = "Blank Artist";
    q2b.artist = "   ";
    resetUrls();
    check(run(41, q2b, false, true, r) && r.status == OnlineLyricsStatus::None && urls().empty(),
          "worker: a blank artist sends nothing (not even the search)");
    OnlineLyricsQuery q2c = q2;
    q2c.title = "Bad Request";
    resetUrls();
    check(run(42, q2c, false, false, r) && r.status == OnlineLyricsStatus::Found && urls().size() == 2 &&
              urls()[1].find("/api/search?") != std::string::npos,
          "worker: a 400 from /api/get falls back to /api/search");

    // Not found -> cached; Search online (force) asks again.
    OnlineLyricsQuery q3 = q;
    q3.title = "Nowhere";
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->answer = [](const std::string& url, std::string& body) {
            if (url.find("/api/get?") != std::string::npos) return 404;
            body = "[]";
            return 200;
        };
    }
    resetUrls();
    check(run(5, q3, false, false, r) && r.status == OnlineLyricsStatus::NotFound && urls().size() == 2,
          "worker: nothing found anywhere");
    resetUrls();
    check(run(6, q3, false, false, r) && r.status == OnlineLyricsStatus::NotFound && r.fromCache && urls().empty(),
          "worker: 'not found' comes from the cache (no request)");
    check(run(7, q3, false, true, r) && r.status == OnlineLyricsStatus::NotFound && !r.fromCache && urls().size() == 2,
          "worker: Search online (force) asks again despite a cached 'not found'");

    // A server error is not cached.
    OnlineLyricsQuery q4 = q;
    q4.title = "Broken";
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->answer = [](const std::string&, std::string& body) {
            body = R"({"message":"x","name":"UnknownError","statusCode":500})";
            return 500;
        };
    }
    resetUrls();
    check(run(8, q4, false, false, r) && r.status == OnlineLyricsStatus::Failed && urls().size() == 1,
          "worker: a server error fails");
    check(run(9, q4, true, false, r) && r.status == OnlineLyricsStatus::None, "worker: a failure is not cached");

    // A query without a title is never sent.
    OnlineLyricsQuery q5;
    q5.artist = "Someone";
    resetUrls();
    check(run(10, q5, false, true, r) && r.status == OnlineLyricsStatus::None && urls().empty(),
          "worker: no title, no request");

    // Cancel: a running lookup stops, its result never comes.
    OnlineLyricsQuery q6 = q;
    q6.title = "Slow";
    fake->block = true;
    resetUrls();
    ol.request(0, 11, q6, false, false);
    for (int i = 0; i < 400 && urls().empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ol.cancel(0);
    const bool idle = ol.waitIdleForTest(3000);
    fake->block = false;
    uint64_t tok = 0;
    check(idle && !urls().empty() && !ol.take(0, tok, r), "worker: a cancelled lookup stops and delivers nothing");

    // 429: Failed, and nothing more is sent until Retry-After has passed.
    OnlineLyricsQuery q7 = q;
    q7.title = "Busy";
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->answer = [](const std::string&, std::string&) { return 429; };
    }
    resetUrls();
    check(run(12, q7, false, false, r) && r.status == OnlineLyricsStatus::Failed && urls().size() == 1,
          "worker: a 429 fails");
    OnlineLyricsQuery q8 = q;
    q8.title = "After busy";
    check(run(13, q8, false, false, r) && r.status == OnlineLyricsStatus::Failed && urls().size() == 1,
          "worker: while rate limited nothing is sent");
    fs::remove_all(dir, ec);
}

static void testOnlineLyricsPrivacy(const std::string& home) {
    std::printf("== Online lyrics: privacy rules\n");
    const std::string local = home + "/Music/song.mp3";
    check(onlineLyricsAllowed(local, false), "privacy: a plain local track may be looked up (when asked)");
    check(!onlineLyricsAllowed(local, true), "privacy: a vault track never");
    check(!onlineLyricsAllowed(home + "/x/track.pvrv", false), "privacy: an encrypted .pvrv never");
    check(!onlineLyricsAllowed("https://example.com/a.mp3", false) && !onlineLyricsAllowed("", false),
          "privacy: web addresses and empty paths never");
    {
        SettingsMenu s;
        check(!s.lyricsOnline(), "privacy: Look Up Lyrics Online is off by default");
    }
    {
        SettingsMenu s;
        s.setLyricsOnline(true);
    }
    {
        SettingsMenu s;
        check(s.lyricsOnline(), "settings: lyrics_online=1 is saved and read back");
        s.setLyricsOnline(false);
    }
    {
        SettingsMenu s;
        check(!s.lyricsOnline(), "settings: and back off");
    }
    MusicAppTest::onlineLyrics(home, local);
}

// The empty Lyrics tab's "Search online" button: a 1.6 degree target inside the area, under the message.
static void testOnlineLyricsLayout() {
    std::printf("== Online lyrics: the Search online button\n");
    const float eps = 1e-4f;
    auto checkL = [&](const MusicLyricsLayout& L, const std::string& tag) {
        const float blockTop = L.emptyMidOnline + 1.6f * L.emptyTitleH + 0.45f * L.emptyTitleH;
        const float blockBottom = L.emptyMidOnline - 1.1f * L.emptyTitleH -
                                  (kMusicLyricsEmptyHintLines - 1) * 1.45f * L.emptyHintH - 0.5f * L.emptyHintH;
        const bool ok = L.onlineHw > 0.0f && 2.0f * L.onlineHh >= L.minTarget - eps &&
                        L.onlineCx - L.onlineHw >= L.left - eps && L.onlineCx + L.onlineHw <= L.right + eps &&
                        L.onlineY - L.onlineHh >= L.bodyBottom - 0.02f && blockBottom >= L.onlineY + L.onlineHh &&
                        blockTop <= L.areaTop + 0.02f && L.emptyMidOnline >= L.emptyMid - eps;
        check(ok, "online button: target, inside, under the message" + tag);
        check(hitTestMusicLyrics(L, L.onlineCx, L.onlineY, false, true) == kMusicHitLyricsOnline &&
                  hitTestMusicLyrics(L, L.onlineCx, L.onlineY, false, false) != kMusicHitLyricsOnline,
              "online button: hit only while shown" + tag);
    };
    for (const float ts : {0.85f, 0.9f, 1.2f, 1.4f, 1.75f}) {
        const MusicPanelLayout p = computeMusicPanelLayout(1.9f, ts);
        char tag[48];
        std::snprintf(tag, sizeof(tag), " (panel, ts %.2f)", ts);
        checkL(p.lyrics, tag);
        const MusicQueueState qs{3, 0, false, 0};
        check(hitTestMusicPanel(p, MusicPanelTab::Lyrics, p.lyrics.onlineCx, p.lyrics.onlineY, qs, false, false, true) ==
                  kMusicHitLyricsOnline,
              std::string("online button: the panel routes it") + tag);
    }
    for (const float ts : {0.85f, 1.2f, 1.75f}) {
        const MusicViewLayout ml = computeMusicViewLayout(kMusicScreenModelH, 3.0f, ts);
        if (ml.cls == MusicScreenClass::Tiny || !ml.scr.lyrics.valid) continue;
        char tag[48];
        std::snprintf(tag, sizeof(tag), " (screen, ts %.2f)", ts);
        checkL(ml.scr.lyrics, tag);
        const MusicQueueState qs{3, 0, false, 0};
        check(hitTestMusicScreen(ml, ml.scr.lyrics.onlineCx, ml.scr.lyrics.onlineY, qs, false, MusicPanelTab::Lyrics,
                                 true, false, true) == kMusicHitLyricsOnline,
              std::string("online button: the screen routes it") + tag);
    }
}

// ---------------------------------------------------------------------------------------------
// Lyrics plan 2026-12-21: the matcher (public, well-known songs only), the cache v2, the timing nudge,
// "Wrong lyrics", the smooth view's maths and the tools' layout. No network: LRCLIB answers are canned.
// ---------------------------------------------------------------------------------------------
static std::string lrcRec(int id, const char* track, const char* artist, double dur, bool synced = true,
                          const char* album = "") {
    const std::string lyr = synced ? "\"[00:01.00]line " + std::to_string(id) + "\"" : std::string("null");
    char buf[1024];
    std::snprintf(buf, sizeof(buf),
                  R"({"id":%d,"trackName":"%s","artistName":"%s","albumName":"%s","duration":%.1f,"instrumental":false,)"
                  R"("plainLyrics":"line %d","syncedLyrics":%s})",
                  id, track, artist, album, dur, id, lyr.c_str());
    return buf;
}

static void testLyricsMatcher() {
    std::printf("== Lyrics: the LRCLIB matcher\n");
    check(lyricsFoldText("Beyonc\xC3\xA9 & Jay-Z") == "beyonce and jay z" && lyricsFoldText("Don't Stop") == "dont stop" &&
              lyricsFoldText("Stra\xC3\x9F" "e \xC5\x81\xC3\xB3" "d\xC5\xBA") == "strasse lodz",
          "matcher: fold (accents, &, apostrophes, punctuation)");
    std::vector<std::string> vw;
    check(lyricsNormTitle("Smells Like Teen Spirit (2021 Remaster)") == "smells like teen spirit" &&
              lyricsNormTitle("Yesterday - Remastered 2009") == "yesterday" &&
              lyricsNormTitle("Song (feat. Someone)") == "song" && lyricsNormTitle("Song [Single Version]") == "song",
          "matcher: noise parts are dropped (remaster, feat., single version)");
    check(lyricsNormTitle("Hotel California (Live)", &vw) == "hotel california live" && vw.size() == 1 && vw[0] == "live",
          "matcher: a version part is kept and named");
    vw.clear();
    check(lyricsNormTitle("Live Forever", &vw) == "live forever" && vw.empty(),
          "matcher: a version word in the main title is just a word (Live Forever)");
    check(lyricsNormTitle("(Don't Fear) The Reaper") == "dont fear the reaper",
          "matcher: a leading bracket that is not noise stays");
    check(lyricsCleanTitle("Smells Like Teen Spirit (2021 Remaster)") == "Smells Like Teen Spirit" &&
              lyricsCleanTitle("Hotel California - Live") == "Hotel California (Live)" &&
              lyricsCleanTitle("Yesterday") == "Yesterday",
          "matcher: the title sent keeps its casing, loses the noise");
    check(lyricsPrimaryArtist("Queen feat. David Bowie") == "Queen" && lyricsPrimaryArtist("Simon & Garfunkel") == "Simon" &&
              lyricsPrimaryArtist("The Beatles") == "The Beatles" && lyricsPrimaryArtist("A, B") == "A",
          "matcher: the primary artist of a credit");
    const std::vector<std::string> names = lyricsArtistNames("The Weeknd feat. Daft Punk");
    check(names.size() == 2 && names[0] == "weeknd" && names[1] == "daft punk", "matcher: artist names split, 'the' dropped");
    check(std::fabs(lyricsTokenDice("a b c", "a b d") - 2.0 / 3.0) < 1e-9 && lyricsTokenDice("", "") == 1.0,
          "matcher: token dice");

    OnlineLyricsQuery bo;
    bo.artist = "Queen";
    bo.title = "Bohemian Rhapsody";
    bo.album = "A Night at the Opera";
    bo.duration = 354.0;
    const std::string bohemian = "[" + lrcRec(101, "Bohemian Rhapsody (Live Aid)", "Queen", 355.0) + "," +
                                 lrcRec(102, "Bohemian Rhapsody", "Queen Karaoke Band", 354.0) + "," +
                                 lrcRec(103, "Bohemian Rhapsody", "Panic! At The Disco", 355.0) + "," +
                                 lrcRec(104, "Bohemian Rhapsody", "Queen", 354.3, true, "A Night at the Opera") + "]";
    std::vector<int64_t> ranked;
    OnlineLyricsResult r = parseLrclibSearch(bohemian, bo, {}, &ranked);
    check(r.status == OnlineLyricsStatus::Found && r.id == 104 && ranked.size() == 1,
          "matcher: Bohemian Rhapsody: only the original wins (not Live Aid, a karaoke band or a cover)");
    check(parseLrclibSearch(bohemian, bo, {104}).status == OnlineLyricsStatus::NotFound,
          "matcher: with the original rejected nothing else is taken");
    OnlineLyricsQuery ye;
    ye.artist = "The Beatles";
    ye.title = "Yesterday - Remastered 2009";
    ye.duration = 125.0;
    const std::string yesterday = "[" + lrcRec(201, "Yesterday", "Boyz II Men", 125.5) + "," +
                                  lrcRec(202, "Yesterday", "Ray Charles", 124.0) + "," +
                                  lrcRec(203, "Yesterday", "The Beatles", 125.8) + "]";
    r = parseLrclibSearch(yesterday, ye);
    check(r.id == 203, "matcher: Yesterday: the Beatles, not the covers at +-1 s (and the remaster tag matches)");
    OnlineLyricsQuery hc;
    hc.artist = "Eagles";
    hc.title = "Hotel California";
    hc.duration = 391.0;
    check(parseLrclibSearch("[" + lrcRec(301, "Hotel California (Live)", "Eagles", 391.0) + "]", hc).status ==
              OnlineLyricsStatus::NotFound,
          "matcher: Hotel California vs Hotel California (Live) is rejected");
    OnlineLyricsQuery hcl = hc;
    hcl.title = "Hotel California (Live)";
    check(parseLrclibSearch("[" + lrcRec(301, "Hotel California (Live)", "Eagles", 391.0) + "]", hcl).id == 301,
          "matcher: ... but a live tag takes the live record");
    OnlineLyricsQuery ts;
    ts.artist = "Nirvana";
    ts.title = "Smells Like Teen Spirit (2021 Remaster)";
    ts.duration = 301.0;
    check(parseLrclibSearch("[" + lrcRec(401, "Smells Like Teen Spirit", "Nirvana", 301.5) + "]", ts).id == 401,
          "matcher: a remaster tag title matches the plain record");
    OnlineLyricsQuery weak = ye;
    weak.duration = 0.0;
    weak.title = "Yesterday Once More";
    check(parseLrclibSearch(yesterday, weak).status == OnlineLyricsStatus::NotFound,
          "matcher: an unknown length and a weak title are rejected");
    weak.title = "Yesterday";
    check(parseLrclibSearch(yesterday, weak).id == 203, "matcher: an unknown length with an exact title and artist matches");
    // Ties: the exact distance decides (0.6 s and 1.4 s used to round to the same second).
    OnlineLyricsQuery tie = bo;
    tie.album = "";
    const std::string ties = "[" + lrcRec(501, "Bohemian Rhapsody", "Queen", 355.4) + "," +
                             lrcRec(502, "Bohemian Rhapsody", "Queen", 354.6) + "]";
    check(parseLrclibSearch(ties, tie).id == 502, "matcher: the closer length wins, exactly (not rounded)");
    LrclibRecordInfo far;
    far.id = 9;
    far.track = "Bohemian Rhapsody";
    far.artist = "Queen";
    far.duration = 357.0;
    far.synced = true;
    check(!lrclibMatchScore(bo, far).ok, "matcher: more than 2 s off is rejected");
    // /api/get answers are checked too.
    check(parseLrclibRecord(lrcRec(601, "Bohemian Rhapsody (Live Aid)", "Queen", 355.0), bo).status ==
                  OnlineLyricsStatus::NotFound &&
              parseLrclibRecord(lrcRec(602, "Bohemian Rhapsody", "Queen", 354.0), bo).id == 602 &&
              parseLrclibRecord(lrcRec(602, "Bohemian Rhapsody", "Queen", 354.0), bo, {602}).status ==
                  OnlineLyricsStatus::NotFound,
          "matcher: an /api/get answer for another version (or a rejected one) is not taken");
    // A Radio Edit / Extended Mix tag matches the plain record of the same length; a remix tag does not.
    OnlineLyricsQuery re;
    re.artist = "Some Artist";
    re.title = "Song (Radio Edit)";
    re.duration = 200.0;
    check(parseLrclibSearch("[" + lrcRec(701, "Song", "Some Artist", 200.5) + "]", re).id == 701,
          "matcher: 'Song (Radio Edit)' takes the plain 'Song' at the same length");
    re.title = "Blinding Lights (Extended Mix)";
    check(parseLrclibSearch("[" + lrcRec(702, "Blinding Lights", "Some Artist", 200.0) + "]", re).id == 702,
          "matcher: 'Blinding Lights (Extended Mix)' takes the plain record");
    re.title = "Song (Club Remix)";
    check(parseLrclibSearch("[" + lrcRec(703, "Song", "Some Artist", 200.0) + "]", re).status == OnlineLyricsStatus::NotFound,
          "matcher: a remix tag still never takes the plain record");
    check(lyricsMainTitle("Song (Radio Edit)") == "Song" && lyricsMainTitle("Song (Live) [Radio Edit]") == "Song (Live)" &&
              lyricsMainTitle("Song (2011 Remaster)") == "Song",
          "matcher: the main title drops edit / mix parts (the fallback search)");
    // Artists: one shared first name, or a name inside another act, is not the same artist.
    OnlineLyricsQuery ar;
    ar.title = "Same Title";
    ar.duration = 180.0;
    const auto artistOk = [&](const char* q, const char* rec) {
        ar.artist = q;
        return parseLrclibSearch("[" + lrcRec(801, "Same Title", rec, 180.0) + "]", ar).status == OnlineLyricsStatus::Found;
    };
    check(!artistOk("Paul Simon", "Paul McCartney") && !artistOk("John Legend", "John Mayer") &&
              !artistOk("Earth, Wind & Fire", "Arcade Fire") && !artistOk("Tyler, The Creator", "Tyler Childers"),
          "matcher: a shared given name or one word of another act is another artist");
    check(artistOk("Simon & Garfunkel", "Simon and Garfunkel") && artistOk("Earth, Wind & Fire", "Earth Wind and Fire") &&
              artistOk("Calvin Harris", "Calvin Harris, Dua Lipa, Young Thug") && artistOk("Bob Marley", "Bob Marley & The Wailers") &&
              artistOk("Florence + The Machine", "Florence and the Machine") && artistOk("Queen feat. David Bowie", "David Bowie"),
          "matcher: the same act written another way still matches");
    OnlineLyricsQuery noArtist = bo;
    noArtist.artist = " ";
    check(!onlineLyricsQueryUsable(noArtist) && onlineLyricsQueryUsable(bo), "matcher: no artist, no lookup");
}

static void testLyricsCacheV2(const std::string& home) {
    std::printf("== Lyrics: cache v2, nudge, Wrong lyrics (worker with a fake fetcher)\n");
    const int64_t now = 1'800'000'000;
    OnlineLyricsResult a = parseLrclibRecord(kLrcSyncedRecord);
    a.nudgeMs = 1500;
    a.rejected = {7, 9};
    const std::string text = serializeOnlineLyricsCache(a, now);
    OnlineLyricsResult back;
    check(text.rfind("PVRLYRICS 2\n", 0) == 0 && parseOnlineLyricsCache(text, now, back) && back.id == 3396226 &&
              back.nudgeMs == 1500 && back.rejected.size() == 2 && back.rejected[1] == 9 && !back.recheck,
          "cache v2: id, nudge and rejected records round-trip");
    a.rejectedText = {0x0123456789abcdefull, 42};
    check(parseOnlineLyricsCache(serializeOnlineLyricsCache(a, now), now, back) && back.rejectedText.size() == 2 &&
              back.rejectedText[0] == 0x0123456789abcdefull && back.rejectedText[1] == 42,
          "cache v2: rejected texts (records without an id) round-trip");
    const std::string v1 = "PVRLYRICS 1\nstatus found\ntime " + std::to_string(now) + "\nsynced 1\n---\n[00:01.00]old\n";
    check(parseOnlineLyricsCache(v1, now, back) && back.status == OnlineLyricsStatus::Found && back.recheck &&
              back.id == 0 && back.lyrics.lines.size() == 1,
          "cache v2: a v1 entry is still read (and marked for one recheck)");
    const std::string nn = ownLyricsNudgeFileName(home + "/Music/My Song.flac");
    check(nn.rfind("nudge-", 0) == 0 && nn.size() == 6 + 16 + 4 && nn.find("Song") == std::string::npos,
          "own nudge: the file is named by a hash of the path only");

    const std::string dir = home + "/lyrics-cache-v2";
    std::error_code ec;
    fs::remove_all(dir, ec);
    struct Fake {
        std::mutex m;
        std::vector<std::string> urls;
        std::string search;
        int getStatus = 404;
        std::string getBody;
    };
    auto fake = std::make_shared<Fake>();
    auto fetcher = [fake](const std::string& url, std::string& body, const std::function<bool()>&, int& retry) {
        retry = 0;
        std::lock_guard<std::mutex> lk(fake->m);
        fake->urls.push_back(url);
        if (url.find("/api/get?") != std::string::npos) {
            body = fake->getBody;
            return fake->getStatus;
        }
        body = fake->search;
        return 200;
    };
    auto urls = [&] {
        std::lock_guard<std::mutex> lk(fake->m);
        return fake->urls;
    };
    auto resetUrls = [&] {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->urls.clear();
    };
    OnlineLyrics ol(dir, fetcher);
    auto run = [&](uint64_t token, const OnlineLyricsQuery& qq, bool cacheOnly, bool force, OnlineLyricsResult& out,
                   bool another = false) {
        ol.request(0, token, qq, cacheOnly, force, another);
        if (!ol.waitIdleForTest(5000)) return false;
        uint64_t t = 0;
        return ol.take(0, t, out) && t == token;
    };
    OnlineLyricsQuery bo;
    bo.artist = "Queen feat. Someone";
    bo.title = "Bohemian Rhapsody (2011 Remaster)";
    bo.album = "A Night at the Opera";
    bo.duration = 354.0;
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->search = "[" + lrcRec(11, "Bohemian Rhapsody", "Queen", 354.2) + "," +
                       lrcRec(12, "Bohemian Rhapsody", "Queen", 355.5) + "," +
                       lrcRec(13, "Bohemian Rhapsody", "Queen Karaoke Band", 354.0) + "]";
    }
    OnlineLyricsResult r;
    check(run(1, bo, false, false, r) && r.status == OnlineLyricsStatus::Found && r.id == 11 && urls().size() == 2 &&
              urls()[1].find("track_name=Bohemian%20Rhapsody&") != std::string::npos &&
              urls()[1].find("artist_name=Queen") != std::string::npos && urls()[1].find("Someone") == std::string::npos &&
              urls()[1].find("Remaster") == std::string::npos,
          "worker: the search sent is cleaned (no remaster suffix, the primary artist only); the best match wins");
    check(urls().size() == 2 && urls()[0].find("/api/get?") != std::string::npos &&
              urls()[0].find("artist_name=Queen%20feat.%20Someone&") != std::string::npos &&
              urls()[0].find("Remaster") != std::string::npos,
          "worker: the exact lookup (/api/get) sends the tag's own artist and title");
    // The nudge is remembered in the entry.
    ol.saveOnlineNudge(bo, 500);
    ol.waitIdleForTest(3000);
    resetUrls();
    check(run(2, bo, true, false, r) && r.status == OnlineLyricsStatus::Found && r.nudgeMs == 500 && urls().empty(),
          "nudge: kept in the cache entry (online lyrics)");
    ol.saveOnlineNudge(bo, -1000);
    ol.saveOnlineNudge(bo, -1500);
    ol.waitIdleForTest(3000);
    check(run(3, bo, true, false, r) && r.nudgeMs == -1500, "nudge: the last of quick presses is kept");
    // Wrong lyrics > Try another match: the next best one, the shown one rejected; then none left.
    resetUrls();
    check(run(4, bo, false, true, r, true) && r.status == OnlineLyricsStatus::Found && r.id == 12 && r.nudgeMs == 0 &&
              !urls().empty(),
          "wrong lyrics: Try another match takes the next candidate (nudge reset)");
    check(run(5, bo, true, false, r) && r.id == 12 && r.rejected.size() == 1 && r.rejected[0] == 11,
          "wrong lyrics: the rejected record is kept in the entry");
    check(run(6, bo, false, true, r, true) && r.status == OnlineLyricsStatus::NotFound,
          "wrong lyrics: with no candidate left, no other match");
    check(run(7, bo, true, false, r) && r.status == OnlineLyricsStatus::Found && r.id == 12 && r.rejected.size() == 1 &&
              r.rejected[0] == 11,
          "wrong lyrics: no other match leaves the entry as it was (the lyrics shown stay, nothing more rejected)");
    // Remove: the entry becomes not found with the record rejected.
    OnlineLyricsQuery hc;
    hc.artist = "Eagles";
    hc.title = "Hotel California";
    hc.duration = 391.0;
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->search = "[" + lrcRec(21, "Hotel California", "Eagles", 391.0) + "]";
    }
    check(run(8, hc, false, false, r) && r.id == 21, "worker: found");
    ol.removeOnline(hc);
    ol.waitIdleForTest(3000);
    check(run(9, hc, true, false, r) && r.status == OnlineLyricsStatus::NotFound && r.rejected.size() == 1 &&
              r.rejected[0] == 21,
          "wrong lyrics: Remove leaves 'not found' with the record rejected");
    check(run(10, hc, false, true, r) && r.status == OnlineLyricsStatus::NotFound,
          "wrong lyrics: Search online after Remove does not bring the same record back");
    // Remove on a v1 entry (no id): its text is kept as rejected, so Search online does not bring it back.
    OnlineLyricsQuery v1q;
    v1q.artist = "Eagles";
    v1q.title = "Take It Easy";
    v1q.duration = 211.0;
    fs::create_directories(dir, ec);
    {
        std::ofstream f(dir + "/" + onlineLyricsCacheKey(v1q) + ".lrcache", std::ios::binary);
        f << "PVRLYRICS 1\nstatus found\ntime " << static_cast<long long>(std::time(nullptr))
          << "\nsynced 1\n---\n[00:01.00]line 41\n";
    }
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->search = "[" + lrcRec(41, "Take It Easy", "Eagles", 211.0) + "]";
    }
    ol.removeOnline(v1q);
    ol.waitIdleForTest(3000);
    check(run(40, v1q, true, false, r) && r.status == OnlineLyricsStatus::NotFound && r.rejected.empty() &&
              r.rejectedText.size() == 1,
          "wrong lyrics: Remove on an entry without an id keeps its text as rejected");
    check(run(41, v1q, false, true, r) && r.status == OnlineLyricsStatus::NotFound,
          "wrong lyrics: ... and Search online does not bring that record back (matched by its text)");
    // Try another on a v1 entry with a replacement: the shown text is kept as rejected.
    {
        std::ofstream f(dir + "/" + onlineLyricsCacheKey(v1q) + ".lrcache", std::ios::binary);
        f << "PVRLYRICS 1\nstatus found\ntime " << static_cast<long long>(std::time(nullptr))
          << "\nsynced 1\n---\n[00:01.00]line 41\n";
    }
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->search = "[" + lrcRec(41, "Take It Easy", "Eagles", 211.0) + "," + lrcRec(42, "Take It Easy", "Eagles", 211.5) + "]";
    }
    check(run(42, v1q, false, true, r, true) && r.status == OnlineLyricsStatus::Found && r.id == 42 &&
              r.rejectedText.size() == 1 && run(43, v1q, true, false, r) && r.rejectedText.size() == 1,
          "wrong lyrics: Try another on an entry without an id takes the next one and keeps the old text rejected");
    // A v1 entry: shown from the cache at once, checked again once a network lookup is allowed.
    OnlineLyricsQuery ye;
    ye.artist = "The Beatles";
    ye.title = "Yesterday";
    ye.duration = 125.0;
    fs::create_directories(dir, ec);
    {
        std::ofstream f(dir + "/" + onlineLyricsCacheKey(ye) + ".lrcache", std::ios::binary);
        f << "PVRLYRICS 1\nstatus found\ntime " << static_cast<long long>(std::time(nullptr))
          << "\nsynced 1\n---\n[00:01.00]old\n";
    }
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->search = "[" + lrcRec(31, "Yesterday", "Boyz II Men", 125.0) + "," +
                       lrcRec(32, "Yesterday", "The Beatles", 125.4) + "]";
    }
    resetUrls();
    check(run(11, ye, true, false, r) && r.status == OnlineLyricsStatus::Found && r.recheck && urls().empty(),
          "recheck: a v1 entry shows from the cache (cache-only, nothing sent)");
    check(run(12, ye, false, false, r) && r.status == OnlineLyricsStatus::Found && r.id == 32 && !r.recheck &&
              !urls().empty(),
          "recheck: the next network lookup checks it with the new matcher");
    resetUrls();
    check(run(13, ye, false, false, r) && r.id == 32 && r.fromCache && urls().empty(),
          "recheck: once (the new entry is v2)");
    // A query whose cleaned title finds nothing: one more search with the full tag title.
    OnlineLyricsQuery dash;
    dash.artist = "Eagles";
    dash.title = "Hotel California (Live) [Remastered]";
    dash.duration = 391.0;
    {
        std::lock_guard<std::mutex> lk(fake->m);
        fake->search = "[]";
    }
    resetUrls();
    check(run(14, dash, false, false, r) && r.status == OnlineLyricsStatus::NotFound && urls().size() == 3 &&
              urls()[2].find("Remastered") != std::string::npos,
          "worker: nothing for the cleaned title -> one more search with the full tag title");
    // The own lyrics' nudge file.
    const std::string track = home + "/Music/own-track.flac";
    ol.saveOwnNudge(track, 1000);
    ol.waitIdleForTest(3000);
    ol.loadOwnNudge(1, 77, track);
    ol.waitIdleForTest(3000);
    uint64_t tok = 0;
    int ms = 0;
    const bool got = ol.takeOwnNudge(1, tok, ms);
    bool readable = false;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        readable = readable || e.path().filename().string().find("own-track") != std::string::npos;
    }
    check(got && tok == 77 && ms == 1000 && !readable, "own nudge: saved and loaded (a hashed file name)");
    ol.saveOwnNudge(track, 0);
    ol.waitIdleForTest(3000);
    check(!fs::exists(dir + "/" + ownLyricsNudgeFileName(track)), "own nudge: back to 0 removes the file");
    ol.loadOwnNudge(1, 78, home + "/Music/never-saved.flac");
    ol.waitIdleForTest(3000);
    check(ol.takeOwnNudge(1, tok, ms) && tok == 78 && ms == 0, "own nudge: none saved -> 0");
    fs::remove_all(dir, ec);
}

static void testSmoothLyricsMath() {
    std::printf("== Lyrics: smooth scroll, emphasis, spring, free view\n");
    // A song: normal lines, a fast run, a long gap followed by a short one, an instrumental break.
    const std::vector<double> t = {5.0, 8.0, 11.5, 12.3, 12.9, 13.4, 20.0, 20.35, 24.0, 31.0, 34.0};
    const int n = static_cast<int>(t.size());
    check(lyricScrollTarget(t, 0.0) == 0.0 && lyricScrollTarget(t, 4.9) == 0.0, "scroll: line 0 before the first move");
    check(std::fabs(lyricScrollTarget(t, 999.0) - (n - 1)) < 1e-9, "scroll: the last line after the song");
    bool centred = true;
    for (int k = 1; k < n; ++k) {
        const double d = lyricMoveDuration(t, k);
        centred = centred && std::fabs(lyricScrollTarget(t, t[static_cast<std::size_t>(k)] + 0.5 * d) - k) < 1e-9 &&
                  d >= 1e-3 && d <= kLyricMoveMax;
    }
    check(centred, "scroll: P(t_k + D_k / 2) == k for every line");
    double prev = lyricScrollTarget(t, 0.0), maxStep = 0.0;
    bool mono = true;
    for (double x = 0.0; x <= 40.0; x += 0.001) {
        const double p = lyricScrollTarget(t, x);
        mono = mono && p >= prev - 1e-12;
        maxStep = std::max(maxStep, p - prev);
        prev = p;
    }
    check(mono, "scroll: never goes back while the song plays");
    check(maxStep < 0.05, "scroll: continuous, no jump at a line change (largest step over 1 ms: " +
                              std::to_string(maxStep) + " lines)");
    check(std::fabs(lyricMoveDuration(t, 1) - kLyricMoveMax) < 1e-9 && lyricMoveDuration(t, 3) < 0.55 &&
              lyricMoveDuration(t, 7) <= 0.35 + 1e-9 && lyricMoveDuration(t, 6) <= 0.35 + 1e-9,
          "scroll: short lines move faster; a long gap before a short one never overlaps the next move");
    // The 90 Hz frame-to-frame step stays small on a 3 s line (smooth pursuit).
    double maxFrame = 0.0;
    for (double x = 7.0; x < 9.0; x += 1.0 / 90.0) {
        maxFrame = std::max(maxFrame, lyricScrollTarget(t, x + 1.0 / 90.0) - lyricScrollTarget(t, x));
    }
    check(maxFrame < 0.06, "scroll: a 3 s line glides (largest step per 90 Hz frame " + std::to_string(maxFrame) + ")");
    // Emphasis: tied to the singing; at most one line lit; hand-over.
    bool sumOk = true, oneLit = true;
    for (double x = 0.0; x <= 40.0; x += 0.005) {
        double sum = 0.0;
        int lit = 0;
        for (int k = 0; k < n; ++k) {
            const float e = lyricEmphasis(t, k, x);
            sum += e;
            lit += e > 0.999f ? 1 : 0;
        }
        sumOk = sumOk && sum <= 1.0 + 1e-6;
        oneLit = oneLit && lit <= 1;
    }
    check(sumOk && oneLit, "emphasis: the lines' sum <= 1, never two lines fully lit");
    check(lyricEmphasis(t, 1, 8.0 - 0.09) == 0.0f && lyricEmphasis(t, 1, 8.0 + 0.15) > 0.999f &&
              lyricEmphasis(t, 1, 9.5) > 0.999f && lyricEmphasis(t, 0, 9.5) == 0.0f,
          "emphasis: a line lights from 80 ms before its start, fully 140 ms after; the one before goes out");
    const float mid0 = lyricEmphasis(t, 0, 8.0 + 0.03), mid1 = lyricEmphasis(t, 1, 8.0 + 0.03);
    check(mid0 > 0.0f && mid1 > 0.0f && std::fabs(mid0 + mid1 - 1.0f) < 1e-4f, "emphasis: a cross-fade, not a switch");
    std::vector<char> empty(static_cast<std::size_t>(n), 0);
    empty[8] = 1;  // 24 s: an instrumental break until 31 s
    check(std::fabs(lyricEmphasis(t, 7, 27.0, &empty) - 0.5f) < 1e-4f && lyricEmphasis(t, 8, 27.0, &empty) == 0.0f,
          "emphasis: an empty timed line leaves the line before it at half emphasis");
    check(lyricFadeAt(0.0f) == 1.0f && std::fabs(lyricFadeAt(0.5f) - 0.86f) < 1e-4f && lyricFadeAt(9.0f) == 0.16f,
          "emphasis: the distance fade is interpolated");
    // Spring: settles within 0.4 s, no overshoot, the jump cap, a huge dt is clamped.
    LyricSpring sp;
    sp.kick(10.0f, 0.0f);
    check(sp.o == kLyricJumpCap, "spring: a jump is capped at 3 lines");
    bool over = false;
    float settleAt = -1.0f;
    for (int i = 0; i < 90; ++i) {
        sp.step(1.0f / 90.0f);
        over = over || sp.o < -1e-4f;
        if (settleAt < 0.0f && std::fabs(sp.o) < 0.02f) settleAt = (i + 1) / 90.0f;
    }
    check(!over && settleAt > 0.0f && settleAt < 0.41f && sp.settled(),
          "spring: critically damped (no overshoot), within 0.02 line after " + std::to_string(settleAt) + " s, then at rest");
    LyricSpring big;
    big.kick(3.0f, 0.0f);
    big.step(5.0f);
    check(std::isfinite(big.o) && big.o >= 0.0f && big.o < 3.0f, "spring: a long hitch (dt clamped) does not explode it");
    // The view: steady playback follows P(t), a seek slides <= 3 lines, a pause freezes, the stick's free view.
    LyricScrollState st;
    LyricScrollFrame f = stepLyricScroll(st, t, 7.5, 0.0, 1, 0.0f, false);
    check(f.alpha == 0.0f && f.displayed == static_cast<float>(lyricScrollTarget(t, 7.5)), "view: new lyrics fade in, no slide");
    double x = 7.5;
    float last = f.displayed, maxJump = 0.0f;
    for (int i = 0; i < 400; ++i) {
        x += 1.0 / 90.0;
        f = stepLyricScroll(st, t, x, 1.0 / 90.0, 1, 0.0f, false);
        maxJump = std::max(maxJump, std::fabs(f.displayed - last));
        last = f.displayed;
    }
    check(f.alpha == 1.0f && maxJump < 0.06f && std::fabs(f.displayed - lyricScrollTarget(t, x)) < 1e-5,
          "view: playback follows the song smoothly");
    f = stepLyricScroll(st, t, 32.0, 1.0 / 90.0, 1, 0.0f, false);  // seek forward across 7 lines
    check(std::fabs(f.displayed - lyricScrollTarget(t, 32.0)) <= kLyricJumpCap + 1e-4f && f.animating,
          "view: a seek slides in over at most 3 lines");
    last = f.displayed;
    maxJump = 0.0f;
    for (int i = 0; i < 60; ++i) {
        f = stepLyricScroll(st, t, 32.0, 1.0 / 90.0, 1, 0.0f, false);  // (paused at 32 s)
        maxJump = std::max(maxJump, std::fabs(f.displayed - last));
        last = f.displayed;
    }
    check(maxJump < 0.25f && std::fabs(f.displayed - lyricScrollTarget(t, 32.0)) < 1e-4f && !f.animating,
          "view: the slide is smooth and settles; paused, nothing animates (no panel redraws)");
    // Free view: the stick moves it, the song does not; the pill; back with Current line, or after 8 s.
    f = stepLyricScroll(st, t, 32.0, 1.0 / 90.0, 1, -2.0f, false);
    const float anchor = f.displayed;
    check(std::fabs(anchor - (lyricScrollTarget(t, 32.0) - 2.0)) < 1e-4f && f.pill && f.animating,
          "free view: the stick glides the view (up = earlier), the Current line pill shows");
    for (int i = 0; i < 90; ++i) f = stepLyricScroll(st, t, 32.0 + i * 0.02, 1.0 / 90.0, 1, 0.0f, false);
    check(f.displayed == anchor && st.free, "free view: holds while the song plays on");
    f = stepLyricScroll(st, t, 34.0, 1.0 / 90.0, 1, 0.0f, true);
    check(!st.free && std::fabs(f.displayed - anchor) < 0.2f && !f.pill, "free view: Current line returns with a slide");
    for (int i = 0; i < 60; ++i) f = stepLyricScroll(st, t, 34.0, 1.0 / 90.0, 1, 0.0f, false);
    check(std::fabs(f.displayed - lyricScrollTarget(t, 34.0)) < 1e-4f, "free view: ... and lands on the sounding line");
    f = stepLyricScroll(st, t, 34.0, 1.0 / 90.0, 1, 1.5f, false);
    for (int i = 0; i < 10 * 90; ++i) f = stepLyricScroll(st, t, 34.0, 1.0 / 90.0, 1, 0.0f, false);
    check(st.free, "free view: paused, it stays (10 s without the stick: the song is not moving)");
    for (int i = 0; i < 8 * 90 + 10; ++i) f = stepLyricScroll(st, t, 34.0 + (i + 1) / 90.0, 1.0 / 90.0, 1, 0.0f, false);
    check(!st.free, "free view: goes back by itself after 8 s of playback without the stick");
    f = stepLyricScroll(st, t, 34.0, 1.0 / 90.0, 1, -1.0f, false);
    f = stepLyricScroll(st, t, 1.0, 1.0 / 90.0, 2, 0.0f, false);
    check(!st.free && f.alpha < 0.05f && f.displayed == 0.0f, "free view: new lyrics (a track change) leave it, with a fade-in");
    f = stepLyricScroll(st, t, 1.0, 1.0 / 90.0, 2, -50.0f, false);
    check(f.displayed == 0.0f, "free view: clamped to the first line");
    // A small step of the lyric time (a 0.5 s timing nudge just before a line's move) slides too: no
    // frame moves the view by more than a spring step, though P itself moves almost a whole line.
    {
        LyricScrollState ns;
        const double tk = t[1] - 0.5 * lyricMoveDuration(t, 1) - 0.05;  // just before line 1's move
        stepLyricScroll(ns, t, tk - 1.0, 0.0, 9, 0.0f, false);
        for (double y = tk - 1.0; y < tk; y += 1.0 / 90.0) stepLyricScroll(ns, t, y, 1.0 / 90.0, 9, 0.0f, false);
        const float before = ns.displayed;
        const double nudged = tk + 0.5;  // (+0.5 s: P moves almost the whole line at once)
        const float pJump = static_cast<float>(lyricScrollTarget(t, nudged)) - before;
        LyricScrollFrame nf = stepLyricScroll(ns, t, nudged, 1.0 / 90.0, 9, 0.0f, false);
        float worst = std::fabs(nf.displayed - before), lastD = nf.displayed;
        for (int i = 1; i < 90; ++i) {
            nf = stepLyricScroll(ns, t, nudged + i / 90.0, 1.0 / 90.0, 9, 0.0f, false);
            worst = std::max(worst, std::fabs(nf.displayed - lastD));
            lastD = nf.displayed;
        }
        check(pJump > 0.9f && pJump <= kLyricJumpLines && worst < 0.25f &&
                  std::fabs(nf.displayed - static_cast<float>(lyricScrollTarget(t, nudged + 89 / 90.0))) < 1e-3f,
              "view: a nudge's one-line step slides (largest frame step " + std::to_string(worst) + " of " +
                  std::to_string(pJump) + " lines) and lands");
    }
    // Nudge.
    check(lyricNudgeAfter(0, 1) == 500 && lyricNudgeAfter(9800, 1) == 10000 && lyricNudgeAfter(-10000, -1) == -10000,
          "nudge: 0.5 s a press, +-10 s at most");
    check(lyricNudgeLabel(500) == "+0.5 s" && lyricNudgeLabel(-1500) == "-1.5 s" && lyricNudgeLabel(0) == "0.0 s",
          "nudge: its label");
}

static void testLyricsToolsLayout() {
    std::printf("== Lyrics: the tools button and row at every Text Size\n");
    const float eps = 1e-4f;
    const int all = kLyricsToolsButton | kLyricsToolsOpen | kLyricsToolsNudge | kLyricsToolsWrong;
    auto checkL = [&](const MusicLyricsLayout& L, const std::string& tag) {
        const float chipL = L.chipCx - L.chipHw;
        bool ok = L.toolCx + L.toolHitR <= chipL + eps && L.toolCx - L.toolHitR > L.left + 0.1f * (L.right - L.left) &&
                  2.0f * L.toolHitR >= L.minTarget - eps;
        check(ok, "tools button: left of the chip, a full target" + tag);
        ok = 2.0f * L.rowHh >= L.minTarget - eps && L.minusCx - L.stepHw >= L.left - eps &&
             L.minusCx + L.stepHw <= L.valueCx - L.valueHw + eps && L.valueCx + L.valueHw <= L.plusCx - L.stepHw + eps &&
             L.anotherCx + L.anotherHw <= L.removeCx - L.removeHw + eps && L.removeCx + L.removeHw <= L.right + eps &&
             L.anotherCx - L.anotherHw >= L.left - eps && L.rowY + L.rowHh <= L.areaTop + eps;
        if (!L.wrongOwnRow) ok = ok && L.plusCx + L.stepHw <= L.anotherCx - L.anotherHw + eps;
        else ok = ok && L.wrongY + L.rowHh <= L.rowY - L.rowHh + eps;
        check(ok, "tools row: targets inside, nothing overlaps" + tag);
        const MusicLyricsLayout o = musicLyricsWithTools(L, all);
        const float rowBottom = (L.wrongOwnRow ? L.wrongY : L.rowY) - L.rowHh;
        ok = o.areaTop <= rowBottom + eps && o.focusY < o.areaTop && o.focusY > o.areaBottom &&
             (o.areaTop - o.areaBottom) > 3.0f * L.pitch && musicLyricsWithTools(L, kLyricsToolsButton).areaTop == L.areaTop;
        check(ok, "tools row: the lines start under it, still room for 3+ lines" + tag);
        ok = hitTestMusicLyrics(L, L.toolCx, L.toolY, false, false, kLyricsToolsButton) == kMusicHitLyricsTools &&
             hitTestMusicLyrics(L, L.toolCx, L.toolY, false, false, 0) != kMusicHitLyricsTools &&
             hitTestMusicLyrics(L, L.minusCx, L.rowY, false, false, all) == kMusicHitLyricsNudgeMinus &&
             hitTestMusicLyrics(L, L.plusCx, L.rowY, false, false, all) == kMusicHitLyricsNudgePlus &&
             hitTestMusicLyrics(L, L.valueCx, L.rowY, false, false, all) == kMusicHitLyricsNudgeReset &&
             hitTestMusicLyrics(L, L.anotherCx, L.wrongY, false, false, all) == kMusicHitLyricsAnother &&
             hitTestMusicLyrics(L, L.removeCx, L.wrongY, false, false, all) == kMusicHitLyricsRemove &&
             hitTestMusicLyrics(L, L.anotherCx, L.wrongY, false, false, all & ~kLyricsToolsWrong) != kMusicHitLyricsAnother &&
             hitTestMusicLyrics(L, L.minusCx, L.rowY, false, false, kLyricsToolsButton | kLyricsToolsNudge) == kMusicHitList &&
             hitTestMusicLyrics(L, L.cx, o.focusY, false, false, all) == kMusicHitList;
        check(ok, "tools: hits only while shown; the open row is not the list body" + tag);
    };
    for (const float ts : {0.85f, 1.0f, 1.2f, 1.4f, 1.6f, 1.75f}) {
        const MusicPanelLayout p = computeMusicPanelLayout(1.9f, ts);
        char tag[48];
        std::snprintf(tag, sizeof(tag), " (panel, ts %.2f)", ts);
        checkL(p.lyrics, tag);
        const MusicQueueState qs{3, 0, false, 0};
        check(hitTestMusicPanel(p, MusicPanelTab::Lyrics, p.lyrics.toolCx, p.lyrics.toolY, qs, false, false, false,
                                kLyricsToolsButton) == kMusicHitLyricsTools,
              std::string("tools: the panel routes the button") + tag);
    }
    for (const float ts : {0.85f, 1.2f, 1.75f}) {
        const MusicViewLayout ml = computeMusicViewLayout(kMusicScreenModelH, 3.0f, ts);
        if (ml.cls == MusicScreenClass::Tiny || !ml.scr.lyrics.valid) continue;
        char tag[48];
        std::snprintf(tag, sizeof(tag), " (screen, ts %.2f)", ts);
        checkL(ml.scr.lyrics, tag);
        const MusicQueueState qs{3, 0, false, 0};
        check(hitTestMusicScreen(ml, ml.scr.lyrics.toolCx, ml.scr.lyrics.toolY, qs, false, MusicPanelTab::Lyrics, true,
                                 false, false, true, kLyricsToolsButton) == kMusicHitLyricsTools,
              std::string("tools: the screen routes the button") + tag);
    }
}

#ifdef PIXELVR_HAVE_PULSE
// The heard clock (lyrics plan 2.2) with the capture sink: no output latency, continuous, frozen while paused.
static void testHeardClock() {
    std::printf("== Lyrics: the heard clock (MediaEngine, capture sink)\n");
    if (!haveTool("ffmpeg")) {
        skip("ffmpeg CLI not available: skipping the heard clock checks");
        return;
    }
    const std::string fixture = g_dir + "/heard-clock.flac";
    if (!runCmd("ffmpeg -v error -y -f lavfi -i \"sine=frequency=440:sample_rate=44100:duration=4\" -ac 2 -c:a flac \"" +
                fixture + "\"")) {
        skip("ffmpeg failed to make the heard clock fixture");
        return;
    }
    MediaEngine e;
    e.setAudioSinkForTest([](const int16_t*, size_t) {});
    if (!e.open(fixture)) {
        check(false, "heard clock: the fixture opens");
        return;
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < until && e.position() < 0.3) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    double prev = e.heardPosition(), maxStep = 0.0, maxDiff = 0.0;
    bool mono = true;
    int distinct = 0, posDistinct = 0;
    double prevPos = e.position();
    for (int i = 0; i < 400; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const double h = e.heardPosition(), p = e.position();
        mono = mono && h >= prev - 1e-6;
        maxStep = std::max(maxStep, h - prev);
        maxDiff = std::max(maxDiff, std::fabs(h - p));
        distinct += h != prev ? 1 : 0;
        posDistinct += p != prevPos ? 1 : 0;
        prev = h;
        prevPos = p;
    }
    check(e.audioOutputSkew() == 0.0, "heard clock: no output latency with the capture sink");
    check(mono && maxDiff < 0.26, "heard clock: monotone and within a chunk of position() (" + std::to_string(maxDiff) + " s)");
    check(distinct > posDistinct && maxStep < 0.06,
          "heard clock: continuous between audio chunks (" + std::to_string(distinct) + " vs " +
              std::to_string(posDistinct) + " changes, largest step " + std::to_string(maxStep) + " s)");
    check(!e.trackChangeAudible(), "heard clock: no gapless change pending");
    e.setPaused(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const double a = e.heardPosition();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    check(e.heardPosition() == a && e.paused(), "heard clock: frozen while paused");
    e.close();
}
#endif

// --online: one real request to lrclib.net (opt-in; never part of the normal run).
static void testOnlineLyricsReal(const std::string& home) {
    std::printf("== Online lyrics: one real lookup (--online)\n");
    OnlineLyrics ol(home + "/lyrics-online-real");
    OnlineLyricsQuery q;
    q.artist = "Rick Astley";
    q.title = "Never Gonna Give You Up";
    q.album = "Whenever You Need Somebody";
    q.duration = 213.0;
    ol.request(0, 1, q, false, true);
    const bool idle = ol.waitIdleForTest(15000);
    uint64_t t = 0;
    OnlineLyricsResult r;
    const bool got = ol.take(0, t, r);
    std::printf("  status %d, synced %d, lines %zu, requests %d\n", static_cast<int>(r.status),
                r.lyrics.synced ? 1 : 0, r.lyrics.lines.size(), ol.fetchCountForTest());
    check(idle && got && r.status == OnlineLyricsStatus::Found && r.lyrics.available,
          "online: lrclib.net answers a well-known track with lyrics");
}

int main(int argc, char** argv) {
    // (browser_host.cpp re-runs /proc/self/exe with "--pvr-browser" to be the browser helper; a test
    // binary is not one: exit at once instead of running the suite again with that as the scratch dir.)
    if (argc > 1 && std::string(argv[1]) == "--pvr-browser") return 0;
    if (argc < 2) {
        std::printf("usage: music_test <scratch dir> [--online] [--quick]\n");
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

    bool online = false, quick = false;
    for (int i = 2; i < argc; ++i) {
        online = online || std::string(argv[i]) == "--online";
        quick = quick || std::string(argv[i]) == "--quick";
    }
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
    testButtonLabelsMusicOnly();
    testMusicViewAdaptive();
    testSettingsRoundTrip(home);
    testPlaylistStage3(home);
    testPlaylistLinks(home);
    MusicAppTest::rowCoverSlots();
    MusicAppTest::progressBarRoom();
    MusicAppTest::steadyLayout();
    MusicAppTest::screenSize(home);
    MusicAppTest::swapEyes(home);
    MusicAppTest::fisheyeRow(home);
    MusicAppTest::run(home);
    MusicAppTest::background(home);
    testGaplessPlan();
#ifdef PIXELVR_HAVE_PULSE
    // (--quick leaves out the real-time splice: ~50 s of playing tones into the capture sink. --full runs it.)
    if (quick) skip("gapless splice (real time): only in --full");
    else testGaplessSplice();
#endif
    testFormatLine();
#ifdef PIXELVR_HAVE_MEDIA
    testFisheyeMetadata();
    MusicAppTest::fisheyeBoundsOpens(home);
#endif
    testFisheyeMemory(home);
    testFolderCover();
    testLrcParser();
    testSidecarLyrics();
    testMusicPanelLayout(false);
    testHubStrip();
    testStickOwner();
    testMusicPanelLayout(true);
    testMusicScreenLayout();
    testMoveTrackTo();
    testMusicQueueList();
    testMusicRowCovers();
    testOnlineLyricsParse();
    testOnlineLyricsCache();
    testOnlineLyricsWorker(home);
    testOnlineLyricsPrivacy(home);
    testOnlineLyricsLayout();
    testLyricsMatcher();
    testLyricsCacheV2(home);
    testSmoothLyricsMath();
    testLyricsToolsLayout();
#ifdef PIXELVR_HAVE_PULSE
    testHeardClock();
#endif
    if (online) testOnlineLyricsReal(home);

    std::printf("\n%d checks, %d failed, %d skipped\n", checks, failures, skips);
    return failures == 0 ? 0 : 1;
}
