// Button navigation on the hub (D-pad / stick, A, B, Y), next to the laser:
//  - feedback that every menu screen gets without doing anything itself: a light tick when a
//    D-pad / stick step moved the focus, two short ticks when the step hit the end of a list, and
//    for A the click ring on the focused element plus one standard tick;
//  - the rail and the Files header row as focus zones (reached at the content's edge);
//  - the Downloads tab's focused card, its main action on A and its Options menu on Y.

#include "app/app.hpp"
#include "app/vault_manager.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <cmath>

namespace pixelvr {

namespace {
using VR = VulkanRenderer;
// A path inside a folder (the same check app.cpp's Move / Delete use).
bool dlPathUnder(const std::string& p, const std::string& dir) {
    return p == dir || (p.size() > dir.size() && p.compare(0, dir.size(), dir) == 0 && p[dir.size()] == '/');
}
}  // namespace

// ---------------------------------------------------------------------------
// Feedback

int App::navHand() const {
    // The laser hand: with one controller that is the one in the hand. (Which button was pressed
    // is not known per hand: the actions are bound in SteamVR.)
    const int h = renderer_.pointerHand();
    if (h == 0 || h == 1) return h;
    if (renderer_.laserOn(1)) return 1;
    if (renderer_.laserOn(0)) return 0;
    return 1;
}

void App::navFocusTick() {
    if (settings_.hoverHapticsEnabled()) xr_.triggerHaptic(navHand(), 0.008f, 0.0f, settings_.hoverHapticsStrength());
}

void App::navEndTick() {
    if (!settings_.hoverHapticsEnabled()) return;
    xr_.triggerHaptic(navHand(), 0.004f, 0.0f, settings_.hoverHapticsStrength());
    navEndTickPending_ = true;  // the second one a moment later (navFeedbackBegin)
    navEndTickAt_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(70);
}

void App::navActivateTick() { xr_.triggerHaptic(navHand(), 0.020f, 0.0f, 0.4f); }

std::vector<int> App::navFocusSnapshot() const {
    // Everything a D-pad / stick step can move or change. Equal before and after a step = it hit an
    // end. (Settings: its section list, the colour picker's focus, the selected row's value and a
    // list's page; the share form: its Type and Sign in choices.)
    std::vector<int> s = {actionMenu_.visible ? 1 : 0, actionMenu_.page, actionMenu_.selectedOption,
                          settings_.isOpen() ? 1 : 0, settings_.section(), settings_.selected(),
                          downloadsWindow_ ? 1 : 0, dlFocus_, hubNavZone_, hubNavId_,
                          settings_.railFocusPos(), settings_.pickerFocus(), settings_.pickerGrab(),
                          settings_.pluginPage()};
    {
        const auto& rows = settings_.rows();
        const int sr = settings_.selected();
        s.push_back(sr >= 0 && sr < static_cast<int>(rows.size()) ? rows[static_cast<std::size_t>(sr)].stepIdx : -1);
    }
    s.push_back(smbModal_.anon ? 1 : 0);
    s.push_back(smbModal_.savePass ? 1 : 0);
    s.push_back(smbModal_.vault ? 1 : 0);  // (the share form's "Vault share" switch)
    s.push_back(shareLogin_.savePass ? 1 : 0);  // (the sign-in dialog's switch)
    {
        static const char* const kProtocols[4] = {"smb", "sftp", "dav", "davs"};
        int proto = -1;
        for (int k = 0; k < 4; ++k) {
            if (smbModal_.protocol == kProtocols[k]) proto = k;
        }
        s.push_back(proto);
    }
#ifdef PIXELVR_HAVE_FREETYPE
    s.push_back(browser_.isOpen() ? 1 : 0);
    s.push_back(browser_.selected());
    s.push_back(renderer_.browserFirst());
    s.push_back(musicTabShown() ? 1 : 0);
    {
        const musiclib::Page& p = musicLibraryView_.page();
        s.insert(s.end(), {static_cast<int>(p.kind), p.focus, p.button, p.firstLine});
    }
#endif
    return s;
}

void App::navFeedbackBegin(const XrInputState& in, std::chrono::steady_clock::time_point now) {
    if (navEndTickPending_ && now >= navEndTickAt_) {
        navEndTickPending_ = false;
        xr_.triggerHaptic(navHand(), 0.004f, 0.0f, settings_.hoverHapticsStrength());
    }
    navBefore_ = navFocusSnapshot();
    navStepFired_ = false;
    navStickOwned_ = false;
    if (!in.select && !in.togglePlay) return;
    bool menus = settings_.isOpen() || downloadsWindow_ || actionMenu_.visible || smbModal_.active;
#ifdef PIXELVR_HAVE_FREETYPE
    menus = menus || browser_.isOpen();
#endif
    menus = menus && !textEntry_.active;  // (the keyboard's keys are pointed at)
    // A acts on what the laser points at only while the laser owns the focus (LaserFocus, updated
    // just before this); else on the button focus, and the ring shows there.
    const bool onTarget = renderer_.laserOnPanelTarget() && (in.select || laserFocus_.laserOwns());
    if (!menus || in.select || onTarget) {
        // The trigger, or A with the laser owning the focus and on what it acts on: the ring under
        // the laser (the renderer checks the laser is on the panel; on the dock it also dips the button).
        renderer_.notifyPress();
        if (menus && onTarget) navActivateTick();
        return;
    }
    // A with the laser elsewhere: it acts on the focused element, so the ring shows there.
    if (renderer_.notifyFocusPress()) navActivateTick();
}

void App::navFeedbackEnd() {
    if (!navStepFired_) return;
    navStepFired_ = false;
    if (navFocusSnapshot() != navBefore_) navFocusTick();
    else navEndTick();
}

// ---------------------------------------------------------------------------
// Rail and header zones

namespace {
// The rail hover id of section entry `sub` (the same as the renderer's hub::subHoverId: the 7th and
// 8th entry in Files / Settings have their own ids, 9 is Lock Vault).
int railSubId(int sub) { return sub < 6 ? 3 + sub : VR::kSettingsRail7HoverId + sub - 6; }
// The other way round: the section entry a rail id is (-1: not a section entry).
int railSubOf(int id) {
    if (id == VR::kSettingsRail7HoverId || id == VR::kSettingsRail7HoverId + 1) return 6 + id - VR::kSettingsRail7HoverId;
    return (id >= 3 && id <= 8) ? id - 3 : -1;
}
}  // namespace

std::vector<int> App::railNavItems() const {
    // Top to bottom as drawn: the power button (the top row, right of the PIXEL VR name), Files,
    // (Music,) Downloads, Settings, the web shortcuts, the page's sections (the same count the rail
    // draws), Lock Vault.
    std::vector<int> items;
    items.push_back(hub_rail::kPowerId);
    const hub_rail::Rail rail{settings_.musicLibraryOn(), renderer_.railShortcutCount()};
    for (int p = 0; p < rail.tabs(); ++p) items.push_back(rail.idAt(p));
    for (int s = 0; s < renderer_.railSubCount(); ++s) items.push_back(railSubId(s));
    if (renderer_.vaultUnlocked()) items.push_back(9);
    return items;
}

std::vector<int> App::headerNavItems() const {
    std::vector<int> items;
#ifdef PIXELVR_HAVE_FREETYPE
    if (musicTabShown()) return musicLibraryFrame_.headerHits();  // sort, or an artist's Play, Shuffle ...
    // Left to right as drawn, with the ids the renderer draws and hit-tests (hub::headerButton): the
    // three Sort segments (10..12), the three View segments (13..15), Bookmark, + Folder; choosing a
    // folder: Cancel (left end), + Folder, Move here (Copy here / Use this folder).
    if (picking()) {
        items.push_back(8);
        if (browser_.canCreateFolder()) items.push_back(6);
        items.push_back(7);
    } else {
        items = {10, 11, 12, 13, 14, 15, 3};
        if (browser_.canCreateFolder()) items.push_back(6);
    }
#endif
    return items;
}

int App::railEntryId() const {
    // The place / filter / section in use, else the tab in use.
    const int sub = renderer_.railActiveSub();
    if (sub >= 0) return railSubId(sub);
    return settings_.isOpen() ? 2 : (downloadsWindow_ ? 1 : (musicTabShown() ? hub_rail::kMusicId : 0));
}

void App::hubNavLeaveContent(int edge) {
#ifdef PIXELVR_HAVE_FREETYPE
    if (edge == kNavEdgeLeft) {
        hubNavZone_ = VR::kNavRail;  // the place / filter in use, else the tab
        hubNavId_ = railEntryId();
    } else if (edge == kNavEdgeUp) {
        const std::vector<int> items = headerNavItems();
        if (!items.empty()) {
            hubNavZone_ = VR::kNavHeader;
            hubNavId_ = renderer_.headerButtonAbove(items);  // the button drawn above the card
        } else {  // no header buttons (an album's page): straight to the path
            const std::vector<int> levels = renderer_.browserCrumbLevels();
            if (!musicTabShown() || levels.empty()) return;  // (the focus stays on the cards)
            hubNavZone_ = VR::kNavCrumb;
            hubNavId_ = levels.back();
        }
    } else {
        return;
    }
    navStickOwned_ = true;  // the rest of this frame's stick belongs to the new zone
    renderer_.setHubNavFocus(hubNavZone_, hubNavId_);
#else
    (void)edge;
#endif
}

void App::takeSettingsRailExit() {
#ifdef PIXELVR_HAVE_FREETYPE
    const int exit = settings_.takeRailExit();
    if (exit == SettingsMenu::kRailExitNone) return;
    const std::vector<int> items = railNavItems();
    int id = -1;
    if (exit == SettingsMenu::kRailExitLeft) {
        id = 2;  // the Settings tab
    } else if (exit == SettingsMenu::kRailExitUp) {
        const auto it = std::find(items.begin(), items.end(), railSubId(0));
        id = (it != items.end() && it != items.begin()) ? *(it - 1) : 2;  // the tab / shortcut just above
    } else if (renderer_.vaultUnlocked()) {
        id = 9;  // Down from the last section: Lock Vault
    }
    if (id < 0) return;  // nothing there: the focus stays on the list (the step hit the end)
    settings_.leaveRail();
    hubNavZone_ = VR::kNavRail;
    hubNavId_ = id;
    navStickOwned_ = true;
    renderer_.setHubNavFocus(hubNavZone_, hubNavId_);
#endif
}

int App::updateHubNav(XrInputState& in, std::chrono::steady_clock::time_point now, int sbHover, bool hubActive) {
    headerPress_ = -1;
    crumbPress_ = -1;
    int press = -1;
#ifdef PIXELVR_HAVE_FREETYPE
    const bool hubShown = browser_.isOpen() || settings_.isOpen() || downloadsWindow_;
    if (!hubShown) hubNavZone_ = VR::kNavContent;  // the hub opens with the focus in the content
    if (!hubActive || textEntry_.active) {  // a dialog / the keyboard has the buttons (no focus drawn then)
        hubNavHoverSeen_ = sbHover;
        renderer_.setHubNavFocus(hubNavZone_, hubNavId_);
        return -1;
    }
    const bool files = browser_.isOpen() && !downloadsWindow_ && !settings_.isOpen();
    const bool headerZone = hubNavZone_ == VR::kNavHeader || hubNavZone_ == VR::kNavCrumb;
    // A trigger click acts where the laser points: the focus goes back to the content (a click on
    // the rail itself keeps the rail).
    if (in.select && !(hubNavZone_ == VR::kNavRail && sbHover >= 0)) hubNavZone_ = VR::kNavContent;
    if (headerZone && (!files || (browser_.isScanning() && !musicTabShown()))) hubNavZone_ = VR::kNavContent;
    // Another tab came up (bumpers, a click): a focused section item meant the old tab's list.
    const int page = settings_.isOpen() ? 2 : (downloadsWindow_ ? 1 : (musicTabShown() ? 3 : 0));
    if (hubNavZone_ == VR::kNavRail && page != hubNavPage_ &&
        ((hubNavId_ >= 3 && hubNavId_ <= 9) || hubNavId_ == VR::kSettingsRail7HoverId ||
         hubNavId_ == VR::kSettingsRail7HoverId + 1)) {
        hubNavId_ = railEntryId();
    }
    hubNavPage_ = page;
    // The laser moving onto another rail item while the rail has the focus takes the focus along
    // (sbHover is -1 while the buttons own the focus: a resting beam does not undo D-pad steps).
    if (hubNavZone_ == VR::kNavRail && sbHover >= 0 && sbHover != hubNavHoverSeen_) hubNavId_ = sbHover;
    hubNavHoverSeen_ = sbHover;
    // Last input wins: a laser that took the focus back and points at the page (not the rail) takes it
    // out of the rail / header zone too, so A acts where the ring shows. The header zone keeps it while
    // the laser is on a header button or path part.
    if (hubNavZone_ != VR::kNavContent && laserFocus_.laserOwns() && sbHover < 0 && renderer_.laserOnPanelTarget() &&
        !(headerZone && (renderer_.browserPageBtnHovered() >= 0 || renderer_.browserCrumbHovered() >= 0))) {
        hubNavZone_ = VR::kNavContent;
    }

    auto laserOnHeader = [&]() {  // the laser owns the focus and is on a header button / path part
        return laserFocus_.laserOwns() &&
               (renderer_.browserPageBtnHovered() >= 0 || renderer_.browserCrumbHovered() >= 0);
    };
    auto consumeStick = [&]() {  // the content must not move while the focus is outside it
        in.thumbstickX = 0.0f;
        in.thumbstickY = 0.0f;
        navStickOwned_ = true;  // (a zeroed stick would re-arm navStep's repeat: it steps every frame)
    };

    if (hubNavZone_ == VR::kNavContent) {
        // The pages decide where their edge is and hand the focus over themselves: Files in
        // moveBrowserFocus, Settings on its section list (takeSettingsRailExit). The Downloads rows
        // step up / down, Right opens a folder's files and Left closes them; a fresh Left that
        // closes nothing goes onto the rail (a held one does nothing).
        if (downloadsWindow_ && !settings_.isOpen()) {
            // (Only a push that is mostly sideways: the stick is held down for seconds to scroll, and a
            // little tilt must not close the folder under it.)
            const bool sideways = std::fabs(in.thumbstickX) > std::fabs(in.thumbstickY);
            // (Skipped, not read as let go: that would count one push as two.)
            const int dx = sideways || std::fabs(in.thumbstickX) < 0.20f ? navStepX(in.thumbstickX, now) : 0;
            if (dx != 0 && downloadsNavHorizontal(dx)) {
                consumeStick();
            } else if (dx < 0 && navLastFresh_) {
                hubNavLeaveContent(kNavEdgeLeft);
                consumeStick();
            }
        }
    } else if (hubNavZone_ == VR::kNavRail) {
        const std::vector<int> items = railNavItems();
        const bool onIncog = hubNavId_ >= 20 && hubNavId_ < VR::kSettingsRail7HoverId &&
                             renderer_.railShortcutHasIncog(hubNavId_ - 20);
        int base = onIncog ? hubNavId_ - 10 : hubNavId_;  // the shortcut tab an Incog badge belongs to
        auto it = std::find(items.begin(), items.end(), base);
        if (it == items.end()) {  // gone (another tab, the vault locked): the item in use
            base = hubNavId_ = railEntryId();
            it = std::find(items.begin(), items.end(), base);
        }
        const int pos = (it == items.end()) ? 0 : static_cast<int>(it - items.begin());
        if (const int dy = navStep(in.thumbstickY, now)) {
            const int np = std::clamp(pos + dy, 0, static_cast<int>(items.size()) - 1);
            hubNavId_ = items[static_cast<std::size_t>(np)];
        }
        if (const int dx = navStepX(in.thumbstickX, now)) {
            if (dx > 0 && !onIncog && base >= 10 && base < 20 && renderer_.railShortcutHasIncog(base - 10)) {
                hubNavId_ = base + 10;  // Right on a browser shortcut: its Incog badge first
            } else if (dx > 0) {
                hubNavZone_ = VR::kNavContent;  // Right: back into the content
            } else if (onIncog) {
                hubNavId_ = base;
            }
        }
        consumeStick();
        // Settings: its section list is its part of the rail and has its own focus. The hub's rail
        // focus reaching a section entry (a step, the laser, a tab switch) hands over to it, so
        // there is only ever one rail focus.
        if (settings_.isOpen() && hubNavZone_ == VR::kNavRail) {
            const int sub = railSubOf(hubNavId_);
            if (sub >= 0) {
                settings_.focusRail(sub);
                hubNavZone_ = VR::kNavContent;
            }
        }
        if (hubNavZone_ == VR::kNavRail && in.togglePlay && sbHover < 0) press = hubNavId_;
    } else if (hubNavZone_ == VR::kNavHeader) {
        const std::vector<int> items = headerNavItems();
        auto it = std::find(items.begin(), items.end(), hubNavId_);
        if (items.empty()) {
            hubNavZone_ = VR::kNavContent;
        } else {
            if (it == items.end()) {
                hubNavId_ = items.front();
                it = items.begin();
            }
            const int pos = static_cast<int>(it - items.begin());
            if (const int dx = navStepX(in.thumbstickX, now)) {
                hubNavId_ = items[static_cast<std::size_t>(std::clamp(pos + dx, 0, static_cast<int>(items.size()) - 1))];
            }
            if (const int dy = navStep(in.thumbstickY, now)) {
                const std::vector<int> levels = renderer_.browserCrumbLevels();
                if (dy > 0) {
                    hubNavZone_ = VR::kNavContent;  // Down: back to the cards
                } else if (!levels.empty()) {
                    hubNavZone_ = VR::kNavCrumb;  // Up: the folder path, starting at the parent
                    hubNavId_ = levels.back();
                }
            }
            // A presses the focused button (a segment does what its click does), unless the laser
            // owns the focus and points at a header button / path part (then that one, App::run).
            if (hubNavZone_ == VR::kNavHeader && in.togglePlay && sbHover < 0 && !laserOnHeader()) {
                headerPress_ = hubNavId_;
            }
        }
        consumeStick();
    } else if (hubNavZone_ == VR::kNavCrumb) {
        const std::vector<int> levels = renderer_.browserCrumbLevels();
        auto it = std::find(levels.begin(), levels.end(), hubNavId_);
        if (levels.empty()) {
            hubNavZone_ = VR::kNavHeader;
            hubNavId_ = -1;  // (the first header button, next frame)
        } else {
            if (it == levels.end()) {
                hubNavId_ = levels.back();
                it = levels.end() - 1;
            }
            const int pos = static_cast<int>(it - levels.begin());
            if (const int dx = navStepX(in.thumbstickX, now)) {
                hubNavId_ = levels[static_cast<std::size_t>(std::clamp(pos + dx, 0, static_cast<int>(levels.size()) - 1))];
            }
            if (const int dy = navStep(in.thumbstickY, now); dy > 0) {
                const std::vector<int> items = headerNavItems();
                hubNavZone_ = items.empty() ? VR::kNavContent : VR::kNavHeader;  // Down: the buttons again
                hubNavId_ = items.empty() ? -1 : items.front();
            }
            if (hubNavZone_ == VR::kNavCrumb && in.togglePlay && sbHover < 0 && !laserOnHeader()) {
                crumbPress_ = hubNavId_;
                hubNavZone_ = VR::kNavContent;  // that folder opens: its cards next
            }
        }
        consumeStick();
    }
    renderer_.setHubNavFocus(hubNavZone_, hubNavId_);
#else
    (void)in;
    (void)now;
    (void)sbHover;
    (void)hubActive;
#endif
    return press;
}

bool App::hubNavBack(XrInputState& in) {
    if (!in.back || hubNavZone_ == VR::kNavContent || actionMenu_.visible || textEntry_.active) return false;
    bool hubShown = settings_.isOpen() || downloadsWindow_;
#ifdef PIXELVR_HAVE_FREETYPE
    hubShown = hubShown || browser_.isOpen();
#endif
    if (!hubShown) return false;
    in.back = false;
    hubNavZone_ = VR::kNavContent;  // one step back: from the rail / header into the content
    renderer_.setHubNavFocus(hubNavZone_, hubNavId_);
    xr_.triggerHaptic(navHand(), 0.025f, 0.0f, 0.5f);
    return true;
}

// ---------------------------------------------------------------------------
// Downloads

void App::toggleDownloadExpanded(uint64_t jobId) {
    if (jobId == 0) return;
    const auto it = dlExpanded_.find(jobId);
    if (it != dlExpanded_.end()) dlExpanded_.erase(it);
    else dlExpanded_.insert(jobId);
    xr_.triggerHaptic(navHand(), 0.020f, 0.0f, 0.4f);
}

// The focused row's identity (its job's uri and file's rel), so a rebuild of the rows cannot move
// the focus onto another row.
void App::setDlFocusRow(int row) {
    dlFocus_ = row;
    dlFocusUri_.clear();
    dlFocusRel_.clear();
    const auto& jobs = browser_.downloadJobs();
    if (row < 0 || row >= static_cast<int>(dlRows_.size())) return;
    const dlmodel::Row r = dlRows_[static_cast<std::size_t>(row)];
    if (r.job < 0 || r.job >= static_cast<int>(jobs.size())) return;
    const auto& j = jobs[static_cast<std::size_t>(r.job)];
    dlFocusUri_ = j.uri;
    if (r.file >= 0 && r.file < static_cast<int>(j.files.size())) {
        dlFocusRel_ = j.files[static_cast<std::size_t>(r.file)].rel;
    }
}

// Right / Left on the Downloads rows: Right opens a folder's files (or steps into them), Left
// closes them. True when the step was used (the focus stays in the list; else Left leaves it).
bool App::downloadsNavHorizontal(int dx) {
#ifdef PIXELVR_HAVE_FREETYPE
    const auto& jobs = browser_.downloadJobs();
    if (dlFocus_ < 0 || dlFocus_ >= static_cast<int>(dlRows_.size())) return false;
    const dlmodel::Row r = dlRows_[static_cast<std::size_t>(dlFocus_)];
    if (r.job < 0 || r.job >= static_cast<int>(jobs.size())) return false;
    const auto& j = jobs[static_cast<std::size_t>(r.job)];
    const bool expandable = j.isDir && !j.listFailed && (!j.files.empty() || j.listing);
    const bool open = dlExpanded_.find(j.id) != dlExpanded_.end();
    if (dx > 0) {
        if (r.file < 0 && expandable && !open) {
            toggleDownloadExpanded(j.id);
            return true;
        }
        if (r.file < 0 && expandable && open) {
            // Already open: step into its first file row.
            for (int k = dlFocus_ + 1; k < static_cast<int>(dlRows_.size()); ++k) {
                const dlmodel::Row n = dlRows_[static_cast<std::size_t>(k)];
                if (n.job != r.job) break;
                if (n.file == 0) {
                    setDlFocusRow(k);
                    return true;
                }
            }
        }
        return false;
    }
    if (r.file >= 0) {
        // On a file row: close the folder and go back to its own row.
        dlExpanded_.erase(j.id);
        for (int k = dlFocus_ - 1; k >= 0; --k) {
            const dlmodel::Row n = dlRows_[static_cast<std::size_t>(k)];
            if (n.job == r.job && n.file < 0) {
                setDlFocusRow(k);
                break;
            }
        }
        xr_.triggerHaptic(navHand(), 0.020f, 0.0f, 0.4f);
        return true;
    }
    if (expandable && open) {
        toggleDownloadExpanded(j.id);
        return true;
    }
    return false;  // nothing to close: Left leaves the list, as before
#else
    (void)dx;
    return false;
#endif
}

void App::updateDownloadsNav(XrInputState& in, std::chrono::steady_clock::time_point now, int sbHover) {
#ifdef PIXELVR_HAVE_FREETYPE
    const auto& jobs = browser_.downloadJobs();
    const std::vector<int> shown = renderer_.downloadsShownJobs();  // row indexes, in list order
    auto shownPos = [&](int row) {
        const auto it = std::find(shown.begin(), shown.end(), row);
        return it == shown.end() ? -1 : static_cast<int>(it - shown.begin());
    };
    // The focused row by index, checked against its job and file (indexes move when rows go).
    auto rowMatches = [&](int row) {
        if (row < 0 || row >= static_cast<int>(dlRows_.size())) return false;
        const dlmodel::Row r = dlRows_[static_cast<std::size_t>(row)];
        if (r.job < 0 || r.job >= static_cast<int>(jobs.size())) return false;
        const auto& j = jobs[static_cast<std::size_t>(r.job)];
        if (j.uri != dlFocusUri_) return false;
        if (r.file < 0) return dlFocusRel_.empty();
        return r.file < static_cast<int>(j.files.size()) &&
               j.files[static_cast<std::size_t>(r.file)].rel == dlFocusRel_;
    };
    if (!rowMatches(dlFocus_)) {
        int found = -1;
        for (int k = 0; k < static_cast<int>(dlRows_.size()) && found < 0; ++k) {
            const dlmodel::Row r = dlRows_[static_cast<std::size_t>(k)];
            if (r.job < 0 || r.job >= static_cast<int>(jobs.size())) continue;
            const auto& j = jobs[static_cast<std::size_t>(r.job)];
            if (j.uri != dlFocusUri_) continue;
            if (r.file < 0 && dlFocusRel_.empty()) { found = k; break; }
            if (r.file >= 0 && r.file < static_cast<int>(j.files.size()) &&
                j.files[static_cast<std::size_t>(r.file)].rel == dlFocusRel_) {
                found = k;
            }
        }
        dlFocus_ = found;
    }
    if (shownPos(dlFocus_) < 0) {  // gone or filtered out: the row now in its place
        dlFocus_ = shown.empty() ? -1 : shown[static_cast<std::size_t>(std::clamp(dlFocusPos_, 0, static_cast<int>(shown.size()) - 1))];
    }
    // The row under the laser takes the focus while the laser owns it (LaserFocus: it moved since
    // the last D-pad step), so a laser resting on one does not undo D-pad steps.
    // (Not while the scrollbar is held: the beam may slide over the rows beside it.)
    const int hov = renderer_.downloadsHovered();
    if (hov >= 0 && !dlScrollDrag_ && laserFocus_.laserOwns() && shownPos(hov) >= 0) dlFocus_ = hov;
    dlHoverSeen_ = hov;
    renderer_.setDownloadsFocus(dlFocus_);  // (before any scrolling: it brings a new focus into view)
    int pos = std::max(0, shownPos(dlFocus_));
    bool scrolled = false;
    // The scrollbar: grabbed with the trigger and pulled. On the thumb it keeps the place it was
    // grabbed at; beside it the thumb comes to the laser first.
    if (in.select && sbHover < 0 && renderer_.downloadsScrollbarHovered()) {
        float at = 0.0f;
        dlScrollDrag_ = renderer_.downloadsScrollbarPointer(at);
        dlScrollGrab_ = renderer_.downloadsScrollbarOnThumb() ? renderer_.downloadsScrollPos() - at : 0.0f;
        in.select = false;
        in.togglePlay = false;
        xr_.triggerHaptic(renderer_.pointerHand() == 0 ? 0 : 1, 0.015f, 0.0f, 0.4f);
    }
    if (dlScrollDrag_ && !in.selectHeld) dlScrollDrag_ = false;
    renderer_.setDownloadsScrollDragged(dlScrollDrag_);
    if (float at = 0.0f; dlScrollDrag_ && renderer_.downloadsScrollbarPointer(at)) {
        renderer_.scrollDownloadsTo(at + dlScrollGrab_);
        scrolled = true;
    }
    // The stick while the laser points at the list: it scrolls the rows under the laser, like a wheel
    // (the further it is pushed the faster). A row under a resting laser would else take the focus
    // back after every step, and the list never moved on. The D-pad always steps from row to row.
    const bool dpad = in.dpadUpHeld || in.dpadDownHeld || in.dpadLeftHeld || in.dpadRightHeld;
    const bool wheel = !dlScrollDrag_ && !dpad && hubNavZone_ == VR::kNavContent && !navStickOwned_ &&
                       renderer_.downloadsListPointed() && renderer_.downloadMaxFirst() > 0;
    // Pushed sideways: a folder opens / closes, nothing scrolls. (Not a stick at rest, which is never
    // exactly 0 / 0: the wheel must see that it was let go.)
    const bool tilted = std::fabs(in.thumbstickX) >= 0.25f && std::fabs(in.thumbstickX) > std::fabs(in.thumbstickY);
    const float wheelDt = std::clamp(std::chrono::duration<float>(now - dlWheelAt_).count(), 0.0f, 0.1f);
    dlWheelAt_ = now;
    if (wheel) {
        if (const int rows = tilted ? 0 : dlmodel::wheelRows(in.thumbstickY, wheelDt, dlWheelAccum_)) {
            renderer_.scrollDownloads(rows);
            laserFocus_.take();  // (the row that comes under the laser is the marked one)
            scrolled = true;
        }
        // (Still held when the laser leaves the list: no row step at once.)
        navArmed_ = std::fabs(in.thumbstickY) < 0.20f;
        navNextRepeat_ = now + std::chrono::milliseconds(350);
    } else {
        dlWheelAccum_ = 0.0f;
        if (!dlScrollDrag_ && hubNavZone_ == VR::kNavContent && !shown.empty()) {
            if (const int dy = navStep(in.thumbstickY, now)) {
                pos = std::clamp(pos + dy, 0, static_cast<int>(shown.size()) - 1);
                dlFocus_ = shown[static_cast<std::size_t>(pos)];
            }
        }
    }
    // The marked row stays on the panel: after scrolling past it, the nearest row that is shown.
    if (int firstRow = 0, lastRow = 0; scrolled && renderer_.downloadsVisibleRows(firstRow, lastRow)) {
        dlFocus_ = std::clamp(dlFocus_, firstRow, lastRow);
        if (shownPos(dlFocus_) < 0) dlFocus_ = firstRow;
        pos = std::max(0, shownPos(dlFocus_));
    }
    dlFocusPos_ = pos;
    // Keep the focus's identity with the row (Right / Left may have moved it earlier this frame).
    if (dlFocus_ >= 0 && dlFocus_ < static_cast<int>(dlRows_.size())) {
        const dlmodel::Row r = dlRows_[static_cast<std::size_t>(dlFocus_)];
        if (r.job >= 0 && r.job < static_cast<int>(jobs.size())) {
            dlFocusUri_ = jobs[static_cast<std::size_t>(r.job)].uri;
            dlFocusRel_.clear();
            if (r.file >= 0 && r.file < static_cast<int>(jobs[static_cast<std::size_t>(r.job)].files.size())) {
                dlFocusRel_ = jobs[static_cast<std::size_t>(r.job)].files[static_cast<std::size_t>(r.file)].rel;
            }
        }
    } else {
        dlFocusUri_.clear();
        dlFocusRel_.clear();
    }
    renderer_.setDownloadsFocus(dlFocus_);
    // A: the focused row's main action, unless the laser owns the focus and points at a row or
    // button (then the laser's click path below acts on that one).
    const bool laserOnCards = renderer_.downloadsHovered() >= 0 || renderer_.downloadsButtonHovered() >= 0;
    if (in.togglePlay && hubNavZone_ == VR::kNavContent && sbHover < 0 && dlFocus_ >= 0 &&
        (!laserFocus_.laserOwns() || !laserOnCards)) {
        downloadPrimaryAction(dlFocus_, in);
        in.togglePlay = false;
    } else if (in.togglePlay && hubNavZone_ == VR::kNavContent && sbHover < 0 && hov >= 0 && hov == dlFocus_ && !dlScrollDrag_ &&
               renderer_.downloadsJobButtonHovered() < 0 && renderer_.downloadsArrowHovered() < 0 &&
               hov < static_cast<int>(dlRows_.size())) {
        // A with the laser on a row, beside its buttons: its menu (a finished download opens below).
        // Never Pause at once: the press was not on that button.
        const dlmodel::Row r = dlRows_[static_cast<std::size_t>(hov)];
        const bool unfinishedJob = r.file < 0 && r.job >= 0 && r.job < static_cast<int>(jobs.size()) &&
                                   jobs[static_cast<std::size_t>(r.job)].state != 1;
        if (unfinishedJob || fileRowHasControls(r)) {
            openDownloadMenu();
            in.togglePlay = false;
            xr_.triggerHaptic(navHand(), 0.020f, 0.0f, 0.4f);
        }
    }
#else
    (void)in;
    (void)now;
    (void)sbHover;
#endif
}

bool App::fileRowHasControls(const dlmodel::Row& r) const {
#ifdef PIXELVR_HAVE_FREETYPE
    // (Only the running job's files: the per-file commands go to the running download, and another
    // job's row 3 is not its file 3.)
    const auto& jobs = browser_.downloadJobs();
    if (r.file < 0 || r.job < 0 || r.job >= static_cast<int>(jobs.size()) || r.job != browser_.activeDownloadJob()) return false;
    const auto& j = jobs[static_cast<std::size_t>(r.job)];
    if (j.state != 0 || r.file >= static_cast<int>(j.files.size())) return false;
    const int fs = j.files[static_cast<std::size_t>(r.file)].state;
    return fs != Browser::kFileDone && fs != Browser::kFileFailed;
#else
    (void)r;
    return false;
#endif
}

void App::downloadPrimaryAction(int row, XrInputState& in) {
#ifdef PIXELVR_HAVE_FREETYPE
    const auto& jobs = browser_.downloadJobs();
    if (row < 0 || row >= static_cast<int>(dlRows_.size())) return;
    const dlmodel::Row r = dlRows_[static_cast<std::size_t>(row)];
    if (r.job < 0 || r.job >= static_cast<int>(jobs.size())) return;
    const auto& j = jobs[static_cast<std::size_t>(r.job)];
    if (r.file >= 0) {
        // A file row: A opens its menu (Pause / Resume, Stop). The row itself never pauses anything:
        // only its buttons and that menu do.
        if (!fileRowHasControls(r)) return;
        openDownloadMenu();
        xr_.triggerHaptic(navHand(), 0.020f, 0.0f, 0.4f);
        return;
    }
    const int state = j.state;
    if (state == 1) {
        openFinishedDownload(r.job, in);  // Play (a folder: open it)
    } else if (state == 0) {
        browser_.pauseOrResumeDownload();
        xr_.triggerHaptic(navHand(), 0.020f, 0.0f, 0.4f);
    } else if ((state == 2 || state == 3) && dlmodel::jobRetryable(j)) {
        browser_.retryJob(r.job);  // same place as before; refused while its SD card is out
        xr_.triggerHaptic(navHand(), 0.020f, 0.0f, 0.4f);
    }
    // (Queued: nothing to do until it starts; Y > Remove from Queue takes it out.)
#else
    (void)row;
    (void)in;
#endif
}

void App::openFinishedDownload(int job, XrInputState& in) {
#ifdef PIXELVR_HAVE_FREETYPE
    const auto& jobs = browser_.downloadJobs();
    if (job < 0 || job >= static_cast<int>(jobs.size())) return;
    const Browser::DownloadJob j = jobs[static_cast<std::size_t>(job)];  // (a copy: the list may change)
    if (j.state != 1 || j.localPath.empty()) return;
    // Never a plain copy in the vault's download folder (a vault download opens the vault folder
    // that holds its encrypted copy once it is settled), nor a file a download still writes.
    if (refuseUnfinishedDownload(j.localPath)) return;
    if (j.isDir) {
        browser_.openPath(j.localPath);
        downloadsWindow_ = false;
    } else {
        // Like a file from the file browser: the screen picker / VR question appear in the Files hub.
        downloadsWindow_ = false;
        browser_.setOpen(true);
        playFromBrowser(j.localPath);
#ifdef PIXELVR_HAVE_MEDIA
        // A song goes to the side panel and asks nothing: the page stays where it was.
        const ScreenState& bg = screens_[kBackgroundMusicSlot];
        if (backgroundRestoreSlot_ >= 0 && bg.opening && bg.path == j.localPath && hubIsOpen()) downloadsWindow_ = true;
#endif
        // The picker it may open must not take this press too.
        in.select = false;
        in.togglePlay = false;
    }
#else
    (void)job;
    (void)in;
#endif
}

bool App::refuseUnfinishedDownload(const std::string& path) {
#ifdef PIXELVR_HAVE_FREETYPE
    if (!browser_.isUnfinishedDownload(path)) return false;
    if (!VaultManager::isPrivatePath(path)) PIXELVR_LOG_INFO("Not opened: its download is not finished");
    // (Private only for a file on its way into the vault: a private notice goes at once while the vault
    // is locked, so nobody saw this one.)
    showNotice("This file isn't finished yet: it can be played once its download is complete", true,
               VaultManager::isPrivatePath(path));
    return true;
#else
    (void)path;
    return false;
#endif
}

void App::openDownloadMenu() {
#ifdef PIXELVR_HAVE_FREETYPE
    const auto& jobs = browser_.downloadJobs();
    bool anyFinished = false;
    for (const auto& j : jobs) anyFinished = anyFinished || j.state == 1 || j.state == 2 || j.state == 3;
    const bool haveRow = dlFocus_ >= 0 && dlFocus_ < static_cast<int>(dlRows_.size());
    if (!haveRow && !anyFinished) return;  // nothing to offer
    actionMenu_.visible = true;
    actionMenu_.page = menupage::DownloadJob;
    actionMenu_.title = "Download Options";
    actionMenu_.subtitle.clear();
    actionMenu_.options.clear();
    actionMenu_.optionKinds.clear();
    actionMenu_.editingRow = -1;
    actionMenu_.selectedOption = 0;
    dlMenuJobId_ = 0;
    dlMenuRel_.clear();
    if (haveRow) {
        const dlmodel::Row r = dlRows_[static_cast<std::size_t>(dlFocus_)];
        if (r.job >= 0 && r.job < static_cast<int>(jobs.size())) {
            const auto& j = jobs[static_cast<std::size_t>(r.job)];
            dlMenuJobId_ = j.id;
            if (r.file >= 0 && r.file < static_cast<int>(j.files.size())) {
                // A file's own menu: pause / resume / stop it (no question: nothing whole is lost).
                const auto& f = j.files[static_cast<std::size_t>(r.file)];
                dlMenuRel_ = f.rel;
                actionMenu_.subtitle = dlmodel::fileDisplayName(f);
                if (j.state == 0) {
                    const int fs = f.state;
                    if (fs == Browser::kFilePaused || fs == Browser::kFileStopped) {
                        actionMenu_.options.push_back("Resume File");
                    } else if (fs == Browser::kFileWaiting || fs == Browser::kFileActive) {
                        actionMenu_.options.push_back("Pause File");
                    }
                    if (fs == Browser::kFileWaiting || fs == Browser::kFileActive || fs == Browser::kFilePaused) {
                        actionMenu_.options.push_back("Stop File");
                    }
                }
            } else {
                actionMenu_.subtitle = j.name;
                if (j.state == 1) {
                    actionMenu_.options.push_back(j.isDir ? "Open Folder" : "Play");
                    if (j.isDir && j.filesStopped > 0 && !j.vaultStored) {
                        // A folder that finished with files passed over: fetch just what is missing.
                        // (Not one whose files went into the vault: a retry cannot tell what is
                        // missing there — it would fetch everything again.)
                        actionMenu_.options.push_back("Fetch Missing Files");
                    }
                    actionMenu_.options.push_back("Remove from List");
                } else if (j.state == 0) {
                    actionMenu_.options.push_back(browser_.downloadHeld() ? "Resume" : "Pause");
                    actionMenu_.options.push_back("Stop Download");  // asks first: its part is deleted
                } else if (j.state == 2 || j.state == 3) {
                    // (No Retry when the job's files were stored in the vault: a retry cannot tell
                    // what is missing there. A stopped job that never settled retries.)
                    if (dlmodel::jobRetryable(j)) actionMenu_.options.push_back("Retry");
                    actionMenu_.options.push_back("Remove from List");
                } else {
                    actionMenu_.options.push_back("Remove from Queue");
                }
            }
        }
    }
    if (anyFinished) actionMenu_.options.push_back("Clear Completed");
    actionMenu_.options.push_back("Cancel");
#endif
}

void App::chooseDownloadMenu(const std::string& opt, XrInputState& in) {
#ifdef PIXELVR_HAVE_FREETYPE
    actionMenu_.visible = false;
    in.select = in.togglePlay = false;  // (a question it opens must not take this press)
    if (opt == "Cancel") return;
    if (opt == "Clear Completed") {
        browser_.clearFinished();
        xr_.triggerHaptic(navHand(), 0.030f, 0.0f, 0.5f);
        return;
    }
    const auto& jobs = browser_.downloadJobs();
    int job = -1;
    for (int k = 0; k < static_cast<int>(jobs.size()) && job < 0; ++k) {
        if (jobs[static_cast<std::size_t>(k)].id == dlMenuJobId_) job = k;  // (two rows may share the uri)
    }
    if (job < 0) return;  // gone meanwhile
    const int state = jobs[static_cast<std::size_t>(job)].state;
    if (opt == "Pause File" || opt == "Resume File" || opt == "Stop File") {
        // The file the menu was opened for (by its path inside the folder, so a rebuild cannot
        // move it onto another file).
        if (state == 0) {
            const auto& j = jobs[static_cast<std::size_t>(job)];
            for (int f = 0; f < static_cast<int>(j.files.size()); ++f) {
                if (j.files[static_cast<std::size_t>(f)].rel != dlMenuRel_) continue;
                if (opt == "Pause File") browser_.pauseFile(f);
                else if (opt == "Resume File") browser_.resumeFile(f);
                else browser_.stopFile(f);
                break;
            }
        }
        xr_.triggerHaptic(navHand(), 0.020f, 0.0f, 0.4f);
        return;
    }
    if (opt == "Play" || opt == "Open Folder") {
        openFinishedDownload(job, in);
        return;
    }
    if (opt == "Stop Download") {
        if (state == 0) askStopDownload();
        return;
    }
    if (opt == "Resume" && state == 0) {
        browser_.resumeDownload();
    } else if (opt == "Pause" && state == 0) {
        if (!browser_.downloadHeld()) browser_.togglePause();
    } else if (opt == "Retry" || opt == "Fetch Missing Files") {
        browser_.retryJob(job);
    } else if (opt == "Remove from List" || opt == "Remove from Queue") {
        browser_.removeJob(job);  // a finished file stays on disk; queued ones just leave the queue
    }
    xr_.triggerHaptic(navHand(), 0.020f, 0.0f, 0.4f);
#else
    (void)opt;
    (void)in;
#endif
}

void App::askStopDownload() {
#ifdef PIXELVR_HAVE_FREETYPE
    const auto& jobs = browser_.downloadJobs();
    int job = -1;
    for (int k = 0; k < static_cast<int>(jobs.size()); ++k) {
        if (jobs[static_cast<std::size_t>(k)].state == 0) {
            job = k;
            break;
        }
    }
    if (job < 0) return;  // nothing running any more
    const Browser::DownloadJob j = jobs[static_cast<std::size_t>(job)];  // (a copy: the list may change)
    const uint64_t jobId = j.id;  // (two rows may share the uri: the id says which transfer is meant)
    // The name as the row shows it: the question must fit at every text size (a long name would cut
    // off the end of the text — the part that says what happens to the files).
    const std::string nm = dlmodel::fitName(j.name);
    // A folder that already has finished files asks what happens to them (the unfinished
    // file always goes). Delete removes only what this run wrote, never a file that was there before.
    int finishedWritten = 0;
    if (j.isDir) {
        for (const Browser::DownloadFile& f : j.files) {
            if (f.state == Browser::kFileDone && !f.existed) ++finishedWritten;
        }
    }
    if (j.isDir && finishedWritten > 0) {
        // Into the vault: kept files are encrypted into it, never left as plain copies.
        const std::string what = j.intoVault ? " Kept files are stored in the vault." : "";
        askChoice("Stop Download?", "Keep the finished files of \"" + nm + "\", or delete them?" + what,
                  {"Keep Files", "Delete Files", "Cancel"}, 2,
                  [this, jobId](int pick) {
                      if (pick < 0 || pick == 2) return;  // Cancel: the download goes on
                      const int mode = pick == 0 ? 1 : 2;  // Keep Files / Delete Files
                      if (mode == 2) {
                            // Never a file the user has open now (as Delete in the browser refuses):
                            // a video on a screen, or the song playing as background music.
                            for (const auto& jn : browser_.downloadJobs()) {
                                if (jn.id != jobId) continue;
                                for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
                                    if (slotActive(i) && !screens_[i].path.empty() &&
                                        dlPathUnder(screens_[i].path, jn.localPath)) {
                                        showNotice("Stop the video first: it is playing", true);
                                        return;  // (the download goes on, as with Cancel)
                                    }
                                }
#ifdef PIXELVR_HAVE_MEDIA
                                const ScreenState& bg = screens_[kBackgroundMusicSlot];
                                if ((bg.open || bg.opening) && !bg.path.empty() &&
                                    dlPathUnder(bg.path, jn.localPath)) {
                                    showNotice("Stop the music first: it is playing", true);
                                    return;
                                }
#endif
                                break;
                            }
                      }
                      for (const auto& jn : browser_.downloadJobs()) {  // still the same transfer?
                          if (jn.state == 0 && jn.id == jobId) {
                              browser_.stopDownload(mode);
                              break;
                          }
                      }
                  });
        return;
    }
    // No finished file yet, or a single file: the plain question as before.
    const bool keeps = browser_.stopKeepsFinished(j.isDir);
    askConfirm("Stop Download?",
               "Stop \"" + nm + "\"? " + (keeps ? "Files that are already finished stay." : "The unfinished file is deleted."),
               "Yes, Stop",
               [this, jobId, keeps] {
                   for (const auto& jn : browser_.downloadJobs()) {  // still the same transfer?
                       if (jn.state != 0 || jn.id != jobId) continue;
                       // Files may have finished while the question was open — and the text said what
                       // is unfinished is deleted. Ask what happens to them now, before stopping.
                       int finishedNow = 0;
                       if (jn.isDir) {
                           for (const Browser::DownloadFile& f : jn.files) {
                               if (f.state == Browser::kFileDone && !f.existed) ++finishedNow;
                           }
                       }
                       if (dlmodel::stopPlainStep(keeps, jn.isDir, finishedNow) == dlmodel::StopPlainStep::kAskAgain) {
                           askStopDownload();  // (now it offers Keep Files / Delete Files)
                           return;
                       }
                       browser_.stopDownload(0);
                       return;
                   }
               });
#endif
}

// ---------------------------------------------------------------------------
// Close Player (the rail's power button)

bool App::mediaPlayingNow() const {
    for (int i = 0; i < VulkanRenderer::kMaxVideoSlots; ++i) {
        if (slotActive(i)) return true;
    }
#ifdef PIXELVR_HAVE_MEDIA
    const ScreenState& bg = screens_[kBackgroundMusicSlot];
    if (bg.open || bg.opening) return true;
#endif
    return false;
}

void App::askClosePlayer() {
#ifdef PIXELVR_HAVE_FREETYPE
    const bool storing = VaultManager::instance().storingDownloads();
    if (closeWhenDone_ || closeWhenStored_) {
        // A close is already pending: the button offers to cancel it. While the close waits only for
        // the vault's storing, "Close Now" cannot hurry it (closing now would lose the plain
        // copies), so that state offers no close-now button at all.
        if (closeWhenStored_) {
            askChoice("Close Player?",
                      "The player closes when the files are stored.",
                      {"Cancel Close", "Cancel"}, 1,
                      [this](int pick) {
                          if (pick == 0) {
                              closeWhenDone_ = false;
                              closeWhenStored_ = false;
                          }
                      });
        } else {
            askChoice("Close Player?",
                      "The player closes when the downloads are finished.",
                      {"Close Now", "Cancel Close", "Cancel"}, 2,
                      [this](int pick) {
                          if (pick == 0) {
                              requestCloseNow();
                          } else if (pick == 1) {
                              closeWhenDone_ = false;
                              closeWhenStored_ = false;
                          }
                      });
        }
        return;
    }
    const bool running = browser_.downloadActive() || browser_.hasQueuedDownloads();
    if (!running && !storing) {
        askConfirm("Close Player?", "Close the player now?", "Close Player", [this] { beginClose(); });
        return;
    }
    if (!running) {
        // Only the storing is left: the player cannot close now (that would lose the plain copies),
        // so the button says what actually happens.
        askChoice("Close Player?",
                  "The finished files are being stored. The player closes when they are.",
                  {"Close When Stored", "Cancel"}, 1,
                  [this](int pick) {
                      if (pick == 0) requestCloseNow();
                  });
        return;
    }
    askChoice("Close Player?",
              "Downloads are still running. Finished files stay.",
              {"Close Now", "Finish Downloads, Then Close", "Cancel"}, 2,
              [this](int pick) {
                  if (pick == 0) {
                      requestCloseNow();
                  } else if (pick == 1) {
                      closeWhenDone_ = true;
                      closeWhenStored_ = false;
                      closeFailMark_ = browser_.failureSerial();  // (only a NEW failure stops the close)
                      browser_.resumeDownload();  // "Finish" resumes paused transfers
                  }
              });
#endif
}

// Close now. Finished files stay — but a vault download's finished files are plain copies in its
// download folder until the vault has encrypted them, and closing now would stop that pass and lose
// them (they go with the folder at the next unlock). So while a vault download runs or the vault is
// storing, "Close Now" stops the running transfer as Keep Files and drops the queue (it never waits
// for a download), and the close waits only until the storing is done (closeWhenStored_, the note).
void App::requestCloseNow() {
    closeWhenDone_ = false;
    closeWhenStored_ = false;
    const bool vaultDl = browser_.downloadingIntoVault();
    const bool storing = VaultManager::instance().storingDownloads();
    if (vaultDl || storing) {
        if (browser_.downloadActive()) browser_.stopDownload(1);  // Keep Files: stored, not lost
        browser_.dropQueuedDownloads();  // (queued ones never started: nothing of theirs is on disk)
        closeWhenStored_ = true;
        closeFailMark_ = browser_.failureSerial();
        return;  // (the frame loop closes once the storing is done)
    }
    beginClose();
}

// The player closes. A download that runs is stopped first, and removing its unfinished file can take
// a second or more (gigabytes on a busy disk): meanwhile the frames go on and the hub says so, instead
// of a picture that stands still (run() ends the frame loop once the download has ended).
void App::beginClose() {
    if (closing_) return;
    closing_ = true;
    closingAt_ = std::chrono::steady_clock::now();
#ifdef PIXELVR_HAVE_FREETYPE
    browser_.beginShutdownDownloads();
    if (browser_.downloadActive()) {
        PIXELVR_LOG_INFO("Closing: waiting for the download to stop");
        showNotice("Closing the player...", false, false, 60.0);
        return;
    }
#endif
    requestExit();
}

}  // namespace pixelvr
