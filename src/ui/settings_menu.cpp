#include "ui/settings_menu.hpp"
#include "ui/settings_layout.hpp"
#include "ui/settings_picker.hpp"
#include "ui/ui_colors.hpp"
#include "util/sdcard.hpp"
#include "app/vault_manager.hpp"
#include "app/subtitle_pick.hpp"
#include "net/smb_credentials.hpp"
#include "plugins/plugin_host.hpp"
#include "plugins/plugin_repo.hpp"
#include "xr/vr_keyboard.hpp"

#include "util/logging.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace pixelvr {

namespace {

// The sections in rail order (settings_layout::kSectionNames); the last one only while the vault is open.
constexpr int kRailSections[] = {0, SettingsMenu::kPassthroughSection, 2, SettingsMenu::kFilesWebSection, 1, 3,
                                 SettingsMenu::kPluginsLogsSection, 4};
static_assert(std::size(kRailSections) == settings_layout::kSectionCount);

// (The same text is status_'s first value in settings_menu.hpp.)
const char* const kDefaultStatus = "Up / Down: Select  |  Left / Right or A: Change  |  B: Close";
// Buttons are assigned in SteamVR only (OpenXR can't open that page for us); the Buttons pages say
// so above their table.
const char* const kButtonsStatus =
    "Buttons are assigned in SteamVR > Controllers > Bindings.  |  Hold a bumper: the buttons act as the other hand's.";
const char* const kButtonsPagesStatus =
    "Buttons are assigned in SteamVR > Controllers > Bindings.  |  Hold a bumper: the buttons act as the other hand's.  |  "
    "Bumpers or < >: Page";
#ifdef PIXELVR_ENABLE_DEPTH3D
// (The model comes with the player; the one in the user's folder is for own builds and own models.)
const char* const kDepth3DNoModel =
    "The depth model is missing or damaged: install the player again to restore it. A model in "
    "~/.local/share/pixelvr/depth3d/ is used instead of the player's own.";
// (Installing again does not touch that folder, and which model is used is decided at start.)
const char* const kDepth3DUserModelBad =
    "The depth model in ~/.local/share/pixelvr/depth3d/ is missing or damaged. Delete that folder and "
    "restart the player to use the model that comes with it.";
#endif
const char* kDownloadDirs[] = {"~/media", "~/Downloads", "~/Videos", "SD card"};  // SD card: <card>/Downloads
constexpr int kDownloadDirCount = 4;

// Web destinations the two lower rail tabs can open. Streaming services open
// as a kiosk screen (just the page); "Browser" is the full browser.
// Built-in defaults for the shortcut list (and the meaning of the old rail_shortcuts bits).
struct DefaultShortcut {
    const char* name;
    const char* url;
    bool kiosk;
};
const DefaultShortcut kRailShortcuts[] = {
    {"YouTube", "https://www.youtube.com", true},
    {"Netflix", "https://www.netflix.com", true},
    {"Disney+", "https://www.disneyplus.com", true},
    {"Prime Video", "https://www.primevideo.com", true},
    {"Twitch", "https://www.twitch.tv", true},
    {"Browser", "https://www.google.com", false},
    // Appended (not sorted) so saved rail_shortcuts bitmasks keep their meaning.
    {"Plex", "https://app.plex.tv", true},
    {"Jellyfin", "", true},  // no fixed URL: the user's server, asked for on first use
    // Added later (v1.19.4): offered switched off, also to lists saved before it existed.
    {"YouTube Music", "https://music.youtube.com", true},
};
constexpr int kRailShortcutCount = 9;

const char* kLangNames[] = {"Auto",    "English",  "German",  "French",
                           "Spanish", "Japanese", "Italian", "Russian",
                           "Chinese"};
const char* kLangCodes[] = {"",    "eng", "deu", "fra", "spa",
                           "jpn", "ita", "rus", "chi"};
constexpr int kLangCount = 9;

const char* kCurvatureNames[] = {"Flat (0%)", "Gentle (25%)", "Cinema (50%)",
                                 "Deep Curve (75%)", "IMAX Wrap (100%)"};
const float kCurvatureValues[] = {0.0f, 0.25f, 0.50f, 0.75f, 1.00f};
constexpr int kCurvatureCount = 5;

const char* kUiTextScaleNames[] = {"Compact (90%)", "Standard (105%)",
                                   "Large (120%)", "Extra Large (140%)"};
const float kUiTextScaleValues[] = {0.90f, 1.05f, 1.20f, 1.40f};
constexpr int kUiTextScaleCount = 4;  // (a saved 4, the former Huge, loads as Extra Large)

// A colour row's value: the swatch's name, or the hex value of a colour of one's own.
std::string colorRowValue(bool accent, uint32_t rgb) {
    const int i = uicolor::swatchIndex(accent, rgb);
    return i >= 0 ? std::string(uicolor::swatches(accent)[i].name) : "#" + uicolor::toHex(rgb);
}

const char* kUiDistanceNames[] = {"Near (1.5 m)", "Comfort (1.9 m)",
                                  "Medium (2.3 m)", "Far (2.8 m)"};
const float kUiDistanceValues[] = {1.5f, 1.9f, 2.3f, 2.8f};
constexpr int kUiDistanceCount = 4;

const char* kHoverHapticsStrengthNames[] = {
    "Subtle (25%)", "Medium (50%)", "Strong (75%)", "Maximum (100%)"};
const float kHoverHapticsStrengthValues[] = {0.08f, 0.15f, 0.28f, 0.50f};
constexpr int kHoverHapticsStrengthCount = 4;

const char* kAmbilightNames[] = {"Off", "Subtle", "Medium", "Strong"};
const float kAmbilightValues[] = {0.0f, 0.30f, 0.55f, 0.85f};
constexpr int kAmbilightCount = 4;
// How far the glow reaches from the screen's edge (in screen heights; Wide = as before).
const char* kGlowReachNames[] = {"Tight", "Short", "Medium", "Wide"};
const float kGlowReachValues[] = {0.14f, 0.24f, 0.34f, 0.46f};
constexpr int kGlowReachCount = 4;

// Panel style: Solid = opaque; Frosted = the screens behind, blurred, under a
// tinted slab; Glass = see-through (the compositor blends it over everything).
// The value is the glass slab's opacity factor.
const char* kUiOpacityNames[] = {"Solid", "Frosted", "Glass"};
const float kUiOpacityValues[] = {1.0f, 0.60f, 0.45f};
constexpr int kUiOpacityCount = 3;

const char* kPanelCurveNames[] = {"Flat", "Gentle", "Wrap"};
const float kPanelCurveValues[] = {0.0f, 0.45f, 1.0f};
constexpr int kPanelCurveCount = 3;

// Default flat-screen distance presets: 1.5 m .. 5.0 m in 0.5 m steps.
constexpr float kDistanceMin = 2.0f;  // closer and the screen sits in front of the menus
constexpr float kDistanceStep = 0.5f;
constexpr int kDistanceSteps = 8;

std::string getConfigPath() {
#ifdef _WIN32
    const char* appData = std::getenv("APPDATA");
    if (appData) {
        return std::string(appData) + "/PixelVR/settings.conf";
    }
#else
    const char* home = std::getenv("HOME");
    if (home) {
        return std::string(home) + "/.config/pixelvr/settings.conf";
    }
#endif
    return "pixelvr_settings.conf";
}

const std::vector<PluginHost::Plugin>& pluginList(const PluginHost* host) {
    static const std::vector<PluginHost::Plugin> none;
    return host ? host->plugins() : none;
}

} // namespace

SettingsMenu::SettingsMenu() {
    loadConfig();
    ensureShortcuts();
    if (firstStart_) saveConfig();  // (so the next start does not take a new install for an old one)
    refresh();
}

SettingsMenu::~SettingsMenu() {
    vaultMeasureStop_ = true;
    if (measureThread_.joinable()) measureThread_.join();
}

void SettingsMenu::measureVault() {
    vaultMeasureStop_ = true;  // a walk still running is for an older state: start over
    if (measureThread_.joinable()) measureThread_.join();
    vaultMeasureStop_ = false;
    const std::string dir = VaultManager::instance().vaultDir();
    vaultSizeBytes_ = 0;
    vaultFileCount_ = 0;
    if (dir.empty()) return;
    vaultMeasuring_ = true;
    vaultMeasureDone_ = false;
    measureThread_ = std::thread([this, dir] {
        uint64_t bytes = 0;
        int files = 0;
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 dir, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (vaultMeasureStop_.load()) break;
            std::error_code ec2;
            if (!it->is_regular_file(ec2)) continue;
            const std::string name = it->path().filename().string();
            if (!name.empty() && name[0] == '.') continue;
            bytes += it->file_size(ec2);
            ++files;
        }
        vaultSizeBytes_ = bytes;
        vaultFileCount_ = files;
        vaultMeasuring_ = false;
        vaultMeasureDone_ = true;
    });
}

void SettingsMenu::pollVaultMeasure() {
    if (vaultMeasureDone_.exchange(false) && section_ == kVaultMoveSection) refresh();
}

void SettingsMenu::tickVaultMoveNotice() {
    if (vaultMoveNotice_.empty() || std::chrono::steady_clock::now() < vaultMoveNoticeUntil_) return;
    vaultMoveNotice_.clear();
    if (section_ == 4 || section_ == kVaultMoveSection) refresh();
}

void SettingsMenu::showStatus(const std::string& s, std::chrono::milliseconds atLeast) {
    status_ = s;
    message_ = atLeast.count() > 0 ? s : std::string();
    messageUntil_ = std::chrono::steady_clock::now() + atLeast;
}

void SettingsMenu::openPluginsPage() {
    section_ = kPluginsLogsSection;
    selected_ = 0;
    open_ = true;
    refresh();
    if (pluginListUsed_) {  // (there is only the "All Plugins" row: the list itself)
        section_ = kPluginsSection;
        refresh();
    }
}

void SettingsMenu::open() {
    open_ = true;
    // Sub-pages reopen at their section; the Vault section is only reachable while the vault is unlocked.
    while (parentOf(section_) >= 0) section_ = parentOf(section_);
    if (section_ == kPluginsLogsSection && plugins_) plugins_->rescan();
    railFocus_ = false;
    pickGrab_ = -1;
    if (section_ == 4 && !VaultManager::instance().isUnlocked()) section_ = 0;
    shownSection_ = -1;  // (an old message does not come back with the page)
    refresh();
}

std::string SettingsMenu::editingPluginText() const {
    if (!plugins_ || editingPluginSetting_ < 0 || pluginIdx_ >= static_cast<int>(plugins_->plugins().size())) return {};
    const auto& p = plugins_->plugins()[static_cast<size_t>(pluginIdx_)];
    if (editingPluginSetting_ >= static_cast<int>(p.settings.size())) return {};
    const auto& s = p.settings[static_cast<size_t>(editingPluginSetting_)];
    const auto it = p.values.find(s.key);
    return it == p.values.end() ? s.def : it->second;
}

void SettingsMenu::submitPluginText(const std::string& text) {
    if (plugins_ && editingPluginSetting_ >= 0) plugins_->setTextSetting(pluginIdx_, editingPluginSetting_, text);
    editingPluginSetting_ = -1;
    refresh();
}

void SettingsMenu::setSelected(int s) {
    const int n = static_cast<int>(rows_.size());
    const int to = (n <= 0) ? 0 : (s < 0 ? 0 : (s >= n ? n - 1 : s));
    if (to != selected_) dropMessage();
    selected_ = to;
}

void SettingsMenu::dropMessage() {
    if (rows_.empty() || rows_[0].group.empty()) return;
    status_ = pageHint_.empty() ? kDefaultStatus : pageHint_;
}

void SettingsMenu::move(int delta) {
    if (!compactPage() || delta == 0) {
        setSelected(selected_ + delta);
        return;
    }
    // List pages: one row per step, skipping text paragraphs and disabled rows.
    const int n = static_cast<int>(rows_.size());
    const int dir = delta > 0 ? 1 : -1;
    for (int i = selected_ + dir; i >= 0 && i < n; i += dir) {
        const Row& r = rows_[static_cast<std::size_t>(i)];
        if (r.enabled && r.kind != Kind::Paragraph) {
            setSelected(i);
            return;
        }
    }
}

int SettingsMenu::parentOf(int s) const {
    if (s >= kButtonsSection) return 3;           // Controller Buttons -> Controllers
    if (s == 12) return 2;                        // language lists -> Playback
    if (s == 13 || s == 21 || s == 22) return kFilesWebSection;  // Download Folder, List View Columns, Shortcuts
    if (s == kTextColorSection || s == kAccentColorSection) return 1;  // colour pickers -> Menus
    if (s == 17) return 22;                       // one shortcut -> Shortcuts
    if (s == kPluginsSection || s == kStoreSection) return kPluginsLogsSection;
    if (s == kPluginSection) return pluginListUsed_ ? kPluginsSection : kPluginsLogsSection;
    if (s == kStoreItemSection) return storeUpdate_ ? kPluginSection : kStoreSection;
    if (s == kVaultMoveSection) return 4;
#ifdef PIXELVR_ENABLE_DEPTH3D
    if (s == kDepth3DSection) return 0;
#endif
    return -1;
}

int SettingsMenu::parentSection() const { return parentOf(section_); }

std::vector<int> SettingsMenu::crumbTargets() const {
    // "Settings > [ancestors...] > this page": only the ancestors lead somewhere.
    std::vector<int> up;
    for (int p = parentOf(section_); p >= 0 && up.size() < 4; p = parentOf(p)) up.push_back(p);
    std::vector<int> out{-1};
    out.insert(out.end(), up.rbegin(), up.rend());
    out.push_back(-1);  // the page itself
    return out;
}

bool SettingsMenu::navigateUpTo(int section) {
    bool isAncestor = false;
    for (int p = parentOf(section_), n = 0; p >= 0 && n < 4; p = parentOf(p), ++n) isAncestor = isAncestor || p == section;
    if (!isAncestor) return false;
    for (int n = 0; n < 4 && section_ != section; ++n) {
        if (!navigateBack()) break;
    }
    return section_ == section;
}

bool SettingsMenu::navigateBack() {
    if (pickerRelease()) return true;  // B first lets go of a grabbed colour marker
    railFocus_ = false;
    const int p = parentSection();
    if (p < 0) return false;
    const auto [action, data] = openedBy(section_);
    pickerCommit();  // Back on a colour picker page keeps the colour
    if ((p == kPluginsSection || p == kPluginsLogsSection) && plugins_) plugins_->rescan();
    section_ = p;
    selected_ = 0;
    deleteArmedIdx_ = -1;
    vaultMoveArmed_ = false;
    refresh();
    selectRowWithAction(action, data);  // back on the row the page was opened from
    return true;
}

std::pair<SettingsMenu::Action, int> SettingsMenu::openedBy(int s) const {
    switch (s) {
        case kTextColorSection: return {Action::OpenUiTextColor, -1};
        case kAccentColorSection: return {Action::OpenUiAccentColor, -1};
        case 12: return {subLangList_ ? Action::EnterSubLangList : Action::EnterLangList, -1};
        case 13: return {Action::EnterDownloadFolder, -1};
#ifdef PIXELVR_ENABLE_DEPTH3D
        case kDepth3DSection: return {Action::EnterDepth3D, -1};
#endif
        case kPluginsSection: return {Action::EnterPlugins, -1};
        case kPluginSection: return {Action::OpenPlugin, pluginIdx_};
        case 17: return {Action::OpenShortcut, shortcutIdx_};
        case kStoreSection: return {Action::OpenStore, -1};
        case kStoreItemSection: return {storeUpdate_ ? Action::OpenPluginUpdate : Action::OpenStorePlugin, -1};
        case kVaultMoveSection: return {Action::MoveVault, -1};
        case 21: return {Action::EnterListColsConfig, -1};
        case 22: return {Action::EnterRailShortcuts, -1};
        default: return {Action::EnterButtons, -1};
    }
}

void SettingsMenu::selectRowWithAction(Action a, int data) {
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        if (rows_[i].action == a && (data < 0 || rows_[i].data == data)) {
            selected_ = static_cast<int>(i);
            return;
        }
    }
}

const std::string& SettingsMenu::status() const {
    static const std::string kSubStatus = "Up / Down: Select  |  Left / Right or A: Change  |  B: Back";
    static const std::string kRailStatus = "Up / Down: Section  |  A or Right: Open  |  Left: Tabs  |  B: Close";
    static const std::string kGrabStatus = "Stick: Move the marker  |  A or B: Done";
    if (pickGrab_ >= 0) return kGrabStatus;
    if (!message_.empty() && std::chrono::steady_clock::now() < messageUntil_) return message_;
    if (pageHintFirst_ && status_ == pageHint_) return status_;
    // The page's own hint gives way to what the selected row has to say (why it is off, what it does).
    const bool pageText = status_ == kDefaultStatus || (!pageHint_.empty() && status_ == pageHint_);
    if (railFocus_ && pageText) return kRailStatus;
    if (pageText && selected_ >= 0 && selected_ < static_cast<int>(rows_.size())) {
        const Row& r = rows_[static_cast<std::size_t>(selected_)];
        if (!r.enabled && !r.reason.empty()) return r.reason;
        if (!r.note.empty()) return r.note;
    }
    return (status_ == kDefaultStatus && parentSection() >= 0) ? kSubStatus : status_;
}

void SettingsMenu::refresh() {
    rows_.clear();
    if (section_ >= kButtonsSection && !showingButtons()) section_ = kButtonsSection;
    if (section_ != shownSection_) {  // a message belongs to the page it came up on
        shownSection_ = section_;
        status_ = kDefaultStatus;
        message_.clear();
    }
    // Page hints belong to their page; transient messages stay.
    if (!pageHint_.empty() && status_ == pageHint_) status_ = kDefaultStatus;
    pageHint_.clear();
    pageHintFirst_ = false;
    // (first: shown whatever row is selected, else its note comes first)
    auto hint = [&](const std::string& s, bool first = false) {
        status_ = s;
        pageHint_ = s;
        pageHintFirst_ = first;
    };
    // The rows from here on stand under this heading (settings_layout.hpp).
    std::vector<std::pair<std::size_t, const char*>> groups;
    auto group = [&](const char* name) { groups.emplace_back(rows_.size(), name); };
    auto note = [&](const std::string& s) { rows_.back().note = s; };

    // (names: each step's name, shown while the laser is on that step of the slider)
    auto choice = [&](const std::string& label, const std::string& value, int steps,
                      int idx, Action act, bool enabled = true, const char* const* names = nullptr) {
        Row r{label, value, act, enabled};
        r.kind = Kind::Choice;
        r.steps = steps;
        r.stepIdx = idx;
        for (int s = 0; names && s < steps; ++s) r.options.push_back(names[s]);
        rows_.push_back(r);
    };
    // A disabled row says why it is off: instead of its value, and on the status line.
    auto offBecause = [&](const std::string& why) {
        if (!rows_.empty() && !rows_.back().enabled) rows_.back().reason = why;
    };
    auto toggle = [&](const std::string& label, bool on, Action act,
                      bool enabled = true) {
        Row r{label, on ? "On" : "Off", act, enabled};
        r.kind = Kind::Toggle;
        r.stepIdx = on ? 1 : 0;
        rows_.push_back(r);
    };
    auto binding = [&](const std::string& label, const std::string& value, Action act, bool enabled = true) {
        Row r{label, value, act, enabled};
        r.kind = Kind::Binding;
        rows_.push_back(r);
    };
    auto color = [&](const std::string& label, const std::string& value, int steps,
                     int idx, Action act, bool enabled = true) {
        Row r{label, value, act, enabled};
        r.kind = Kind::Color;
        r.steps = steps;
        r.stepIdx = idx;
        rows_.push_back(r);
    };
    auto segmented = [&](const std::string& label, std::vector<std::string> opts, int idx,
                         Action act, bool enabled = true) {
        Row r{label, opts.empty() ? std::string() : opts[static_cast<std::size_t>(idx) % opts.size()], act, enabled};
        r.kind = Kind::Segmented;
        r.steps = static_cast<int>(opts.size());
        r.stepIdx = idx;
        r.options = std::move(opts);
        rows_.push_back(r);
    };
    auto option = [&](const std::string& label, bool active, Action act, int data) {
        Row r{label, active ? "Active" : "", act};
        r.kind = Kind::Option;
        r.stepIdx = active ? 1 : 0;
        r.data = data;
        rows_.push_back(r);
    };

    if (section_ == 0) {
        title_ = "Settings > Screens";
        const bool flat = projectionMode_ == 0;
        const bool glowOn = ambilightIdx_ % kAmbilightCount > 0;
        group("Size & Position");
        std::vector<std::string> distNames;
        for (int s = 0; s < kDistanceSteps; ++s) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%.1f m", static_cast<double>(kDistanceMin + kDistanceStep * static_cast<float>(s)));
            distNames.push_back(buf);
        }
        char dist[16];
        std::snprintf(dist, sizeof(dist), "%.1f m", static_cast<double>(screenDistance_));
        choice("Default Screen Distance", dist, kDistanceSteps,
               std::clamp(static_cast<int>(std::lround((screenDistance_ - kDistanceMin) / kDistanceStep)), 0, kDistanceSteps - 1),
               Action::CycleDistance);
        rows_.back().options = distNames;
        note("How far away a screen opens.");
        choice("Screen Curve", kCurvatureNames[curvatureIdx_ % kCurvatureCount],
               kCurvatureCount, curvatureIdx_ % kCurvatureCount, Action::CycleCurvature, true, kCurvatureNames);
        note("Bends flat screens around you.");
        toggle("Multiple Screens", multiScreen_, Action::ToggleMultiScreen);
        note("Up to three screens at the same time.");
        group("Picture");
        toggle("Remove Black Bars", removeBlackBars_, Action::ToggleRemoveBlackBars);
        note("Leaves the black bars of a film out of the screen.");
        toggle("Soften Highlights", softHighlights_, Action::ToggleSoftHighlights);
        note("Very bright spots end a little below white with a soft edge.");
        toggle("Fix HDR Colors", hdrVideos_, Action::ToggleHdrVideos);
        note("Stops HDR films from looking pale and flat.");
        static const char* const kHdrBrightnessNames[] = {"Darker", "Normal", "Brighter"};
        choice("HDR Brightness", kHdrBrightnessNames[hdrBrightness_ + 1], 3, hdrBrightness_ + 1,
               Action::CycleHdrBrightness, hdrVideos_, kHdrBrightnessNames);
        offBecause("Turn on Fix HDR Colors");
        note("How bright HDR films look.");
#ifdef PIXELVR_ENABLE_DEPTH3D
        rows_.push_back({"2D to 3D", !depth3dModelPresent_ ? "Model unavailable" : (depth3dEnabled() ? "On" : "Off"),
                         Action::EnterDepth3D});
        note(depth3dModelPresent_ ? "Show flat videos and pictures in 3D and tune the depth live." : depth3dNoModelNote());
#endif
        group("Glow");
        choice("Screen Glow", kAmbilightNames[ambilightIdx_ % kAmbilightCount],
               kAmbilightCount, ambilightIdx_ % kAmbilightCount, Action::CycleAmbilight,
               flat, kAmbilightNames);
        offBecause("Flat screens only");
        note("The picture's colors light up the room around the screen.");
        choice("Glow Reach", kGlowReachNames[glowReachIdx_ % kGlowReachCount], kGlowReachCount,
               glowReachIdx_ % kGlowReachCount, Action::CycleGlowReach, flat && glowOn, kGlowReachNames);
        offBecause(!flat ? "Flat screens only" : "Turn on Screen Glow");
        note("How far the glow spreads.");
        segmented("Glow Around", {"Selected Screen", "All Screens"}, ambilightAllScreens_ ? 1 : 0,
                  Action::CycleAmbilightScope, flat && multiScreen_ && glowOn);
        offBecause(!flat ? "Flat screens only" : (!glowOn ? "Turn on Screen Glow" : "Needs Multiple Screens"));
        note("Which screens glow when several are open.");
    } else if (section_ == kPassthroughSection) {
        title_ = "Settings > Room & Passthrough";
        const bool have = passthroughOffered_;
        const char* const why = passthroughRefused_ ? "Refused by the headset" : "Not offered by the headset";
        static const char* const kDimNames[passthrough::kDimSteps] = {"0%",  "10%", "20%", "30%", "40%",
                                                                      "50%", "60%", "70%", "80%", "90%"};
        static const char* const kScreenNames[] = {"0%", "10%", "20%", "35%", "50%"};
        static_assert(std::size(kScreenNames) == std::size(passthrough::kScreenSteps));
        const bool button = have && passthroughButton_, always = have && passthrough_;
        group("See Your Room With Y");
        toggle("Passthrough Button (Y)", button, Action::TogglePassthroughButton, have);
        offBecause(why);
        note("Y while something plays shows your real room. Y again brings everything back.");
        toggle("Pause Playback", passthroughPause_, Action::TogglePassthroughPause, button);
        offBecause(have ? "Turn on the button" : why);
        note("Everything that plays pauses while you see your room, and goes on afterwards.");
        int step = 0;
        while (passthrough::kScreenSteps[step] != passthrough::correctedScreens(passthroughScreens_)) ++step;
        choice("Screens Stay Visible", kScreenNames[step], static_cast<int>(std::size(kScreenNames)), step,
               Action::CyclePassthroughScreens, button, kScreenNames);
        offBecause(have ? "Turn on the button" : why);
        note("How much of the screens is left over your room. 0% hides them.");
        step = passthrough::correctedDim(passthroughLookDim_) / passthrough::kDimStep;
        choice("Dim Your Room", kDimNames[step], passthrough::kDimSteps, step, Action::CyclePassthroughLookDimming,
               button, kDimNames);
        offBecause(have ? "Turn on the button" : why);
        note("How much darker your room looks while the button shows it.");
        group("Around the Screens");
        segmented("Room Color", {"Midnight", "Black", "Slate", "Warm"}, roomIdx_ % 4, Action::CycleRoom);
        note(always ? "Not in use while Always Show Real Room is on." : "The color around the screens.");
        toggle("Always Show Real Room", always, Action::TogglePassthrough, have);
        offBecause(why);
        note("Your real room around flat screens all the time, in place of the color. 180 and 360 videos stay black.");
        step = passthrough::correctedDim(passthroughDim_) / passthrough::kDimStep;
        choice("Real Room Dimming", kDimNames[step], passthrough::kDimSteps, step, Action::CyclePassthroughDimming, always,
               kDimNames);
        offBecause(have ? "Room is not shown" : why);
        note("How much darker your room looks all the time.");
    } else if (section_ == 1) {
        title_ = "Settings > Menus";
        group("Look");
        choice("Text Size", kUiTextScaleNames[uiTextScaleIdx_ % kUiTextScaleCount],
               kUiTextScaleCount, uiTextScaleIdx_ % kUiTextScaleCount, Action::CycleUiTextScale, true, kUiTextScaleNames);
        note("The size of all text in menus.");
        // (The renderer draws a swatch of the colour in these two rows, telling them apart by the word
        // "Accent" in the label; a click opens the picker.)
        color("Text Color", colorRowValue(false, uiTextRgb_), 0, 0, Action::OpenUiTextColor);
        note("The color of the text.");
        color("Accent Color", colorRowValue(true, uiAccentRgb_), 0, 0, Action::OpenUiAccentColor);
        note("The color of everything selected.");
        segmented("Menu Transparency", {kUiOpacityNames[0], kUiOpacityNames[1], kUiOpacityNames[2]},
                  uiOpacityIdx_ % kUiOpacityCount, Action::CycleUiOpacity);
        note("How much of the video shows through the menus.");
        group("Position");
        choice("Menu Distance", kUiDistanceNames[uiDistanceIdx_ % kUiDistanceCount],
               kUiDistanceCount, uiDistanceIdx_ % kUiDistanceCount, Action::CycleUiDistance, true, kUiDistanceNames);
        note("How far away the menus are.");
        segmented("Menu Curve",
                  {kPanelCurveNames[0], kPanelCurveNames[1], kPanelCurveNames[2]},
                  panelCurveIdx_ % kPanelCurveCount, Action::CyclePanelCurve);
        note("Bends the menus around you.");
        segmented("Menu in 360 / 180", {"Fixed", "Follow Gaze"}, uiFollowMode_ % 2,
                  Action::CycleUiFollowMode);
        note("Whether the menu stays in place or follows where you look.");
        // With the controls hidden, do these bring them back? Shown as "on" = they do; saved as the
        // old "keeps them hidden" values (silent = !shown), so a saved file keeps its meaning.
        group("Bring Back Hidden Controls");
        const char* const kShowNote = "Off: the controls stay hidden; only Show / Hide UI brings them back.";
        toggle("When Scrubbing", !silentScrub_, Action::ToggleSilentScrub);
        note(kShowNote);
        toggle("When Zooming", !silentZoom_, Action::ToggleSilentZoom);
        note(kShowNote);
        toggle("When Recentering", !silentRecenter_, Action::ToggleSilentRecenter);
        note(kShowNote);
        // Off: a hand that moves does not bring faded controls back.
        toggle("When a Controller Moves", moveShowsUi_, Action::ToggleMoveShowsUi);
        note("Off: rolling over in bed does not bring the controls back.");
    } else if (section_ == kFilesWebSection) {
        title_ = "Settings > Files & Web";
        group("Files");
        {
            // The SD card is offered while one is inserted; the label shows the free space where files go.
            const bool card = !sdCardMount().empty();
            const bool custom = !downloadCustom_.empty();
            const bool sdChosen = !custom && downloadDirIdx_ % kDownloadDirCount == 3;
            std::vector<std::string> opts{kDownloadDirs[0], kDownloadDirs[1], kDownloadDirs[2]};
            if (card || sdChosen) opts.push_back(kDownloadDirs[3]);
            opts.push_back("Other...");
            const int idx = custom ? static_cast<int>(opts.size()) - 1 : downloadDirIdx_ % kDownloadDirCount;
            const std::string dir = downloadDir();
            const uint64_t freeB = freeBytes(std::filesystem::exists(dir) ? dir : std::filesystem::path(dir).parent_path().string());
            const std::string sep = "  \xC2\xB7  ";
            const std::string freeTxt = freeB ? sep + gigabytes(freeB) + " free" : std::string();
            // One row that opens its own page: five folder names don't fit side by side. The label stays
            // "Download Folder"; the value is the folder and the free space there.
            std::string value = custom ? downloadCustom_ : std::string(opts[static_cast<std::size_t>(idx)]);
            if (const char* home = std::getenv("HOME"); custom && home && *home && value.rfind(home, 0) == 0) {
                value = "~" + value.substr(std::strlen(home));
            }
            if (!custom && idx == 3) value = "SD card";
            if (sdChosen && !card) {
                value = "No SD card: saving to ~/Downloads";
            } else if (custom && removableMissing(downloadCustom_)) {
                value += sep + "drive removed";
            } else {
                value += freeTxt;
            }
            rows_.push_back({"Download Folder", value, Action::EnterDownloadFolder});
        }
        note("Where downloads are saved.");
        {
            // What the list view shows besides the name (like the Shortcuts row lists the rail's shortcuts).
            std::string cols;
            auto add = [&](bool on, const char* name) {
                if (on) cols += (cols.empty() ? "" : ", ") + std::string(name);
            };
            add(listShowFormat_, "Format");
            add(listShowRes_, "Resolution");
            add(listShowSize_, "Size");
            add(listShowDuration_, "Duration");
            rows_.push_back({"List View Columns", cols.empty() ? "Name only" : cols, Action::EnterListColsConfig});
        }
        note("What the list view shows besides the name.");
        group("Web");
        {
            std::string on;
            for (const RailShortcut& r : railShortcuts()) on += (on.empty() ? "" : ", ") + r.name;
            rows_.push_back({"Shortcuts", on.empty() ? "None on the rail" : on, Action::EnterRailShortcuts});
        }
        note("Web pages in the menu on the left.");
        toggle("Private Browsing", privateBrowsing_, Action::TogglePrivateBrowsing);
        note("The full browser opens incognito.");
    } else if (section_ == 2) {
        title_ = "Settings > Playback";
        group("When You Take the Headset Off");
        toggle("Pause Playback", pauseOnRemoval_, Action::TogglePauseOnRemoval);
        note("Videos and music pause when you take the headset off.");
        toggle("Pause Livestreams Too", pauseLivestreams_, Action::TogglePauseLivestreams, pauseOnRemoval_);
        offBecause("Needs Pause Playback");
        note("Off: a livestream keeps running, so you do not fall behind.");
        group("Audio & Subtitles");
        rows_.push_back({"Preferred Audio Language",
                         kLangNames[audioLangIdx_ % kLangCount],
                         Action::EnterLangList});
        note("The audio track a video starts with. For one video: Tracks on the control panel.");
        segmented("Subtitles", {"Off", "Foreign Parts Only", "Always"}, subtitleMode_ % 3, Action::CycleSubtitleMode);
        note("What a video starts with. For one video: Tracks on the control panel.");
        rows_.push_back({"Subtitle Language", kSubtitleLanguages[subLangIdx_ % kSubtitleLanguageCount].name,
                         Action::EnterSubLangList});
        note("The subtitle track a video starts with.");
        group("Slideshow");
        segmented("Time per Picture", {"3 s", "5 s", "10 s", "20 s"}, slideshowIntervalIdx_ % 4,
                  Action::CycleSlideshowInterval);
        note("Time each picture stays on screen while a slideshow is playing.");
        segmented("GIFs & Clips", {"Play Once", "Loop"}, slideshowGifLoop_ ? 1 : 0, Action::CycleSlideshowGif);
        note("Play Once: the slideshow moves on after one full play. Loop: after the time per picture.");
        toggle("Progress Bar", slideshowProgress_, Action::ToggleSlideshowProgress);
        note("A thin bar under a picture fills up until the next one.");
        group("Music");
        toggle("Background Music", musicOn_, Action::ToggleMusic);
        note(musicLibraryAvailable()
                 ? "Music plays on in the background, with a side panel and a strip under the controls. Also the Music tab."
                 : "Music plays on in the background, with a side panel and a strip under the controls.");
        // Online lyrics (owner request 2026-12-21): opt-in, nothing is sent while it is off.
        toggle("Look Up Lyrics Online", lyricsOnline_, Action::ToggleLyricsOnline, musicOn_);
        offBecause("Needs Background Music");
        note(std::string("Sends artist, title, album and length to lrclib.net. Never for ") +
             (VaultManager::instance().isUnlocked() ? "vault or private files." : "private files."));
    } else if (section_ == 3) {
        title_ = "Settings > Controllers";
        group("Buttons");
        rows_.push_back({"Controller Buttons", "Assigned in SteamVR", Action::EnterButtons});
        note("Shows what every button does. You change it in SteamVR.");
        toggle("Button Labels", buttonLabels_, Action::ToggleButtonLabels);
        note("Floating labels next to the buttons.");
        toggle("Controller Models", drawModels_, Action::ToggleModels);
        note("Shows your controllers.");
        group("Laser & Rumble");
        segmented("Laser Smoothing", {"Off", "Low", "Medium", "High"}, laserSmoothing_ % 4,
                  Action::CycleLaserSmoothing);
        note("Takes the shake out of the laser.");
        // (Also the tick of a D-pad / stick step in the menus.)
        toggle("Rumble in Menus", hoverHapticsEnabled_, Action::ToggleHoverHaptics);
        note("A short tick when you move onto a button.");
        choice("Rumble Strength", hoverHapticsStrengthStr(), kHoverHapticsStrengthCount,
               hoverHapticsStrengthIdx_ % kHoverHapticsStrengthCount,
               Action::CycleHoverHapticsStrength, hoverHapticsEnabled_, kHoverHapticsStrengthNames);
        offBecause("Turn on Rumble in Menus");
        note("How strong the tick is.");
        group("Keyboard");
        segmented("Keyboard Layout", {"English (US)", "Deutsch", "English (UK)", "Fran\xC3\xA7" "ais", "Nordic"},
                  keyboardLayout_ % 5, Action::CycleKeyboardLayout);
        note("The keys of the in-app keyboard.");
        rows_.back().optionNotes = {"QWERTY, US English.",
                                    "QWERTZ with \xC3\xA4 \xC3\xB6 \xC3\xBC \xC3\x9F.",
                                    "QWERTY with \xC2\xA3 on Shift+3 and # next to Enter.",
                                    "AZERTY with \xC3\xA9 \xC3\xA8 \xC3\xA7 \xC3\xA0 \xC3\xB9 on the keys.",
                                    "Swedish / Finnish QWERTY with \xC3\xA5 \xC3\xA4 \xC3\xB6 (\xC3\xA6 \xC3\xB8 on the symbols page)."};
    } else if (section_ == kPluginsLogsSection) {
        title_ = "Settings > Plugins & Logs";
        group("Plugins");
        addPluginRows(false);
        if (repo_) {
            rows_.push_back({"Install Plugins", "From the plugin repository", Action::OpenStore});
            note("Everything the repository offers.");
        }
        group("For Troubleshooting");
        toggle("Debug Statistics", showStats_, Action::ToggleStats);
        note("Shows frame times and decoder details.");
        toggle("Detailed Logs", detailedLogs_, Action::ToggleDetailedLogs);
        note("The log also names files, folders, addresses and titles. Turn it off before sharing a log.");
        toggle("Power Log", powerLog_, Action::TogglePowerLog);
        note("Writes the watts and what the player is doing to a file once a second.");
    } else if (section_ == kPluginsSection) {
        title_ = pluginsTitle();
        addPluginRows(true);
        // The header button as a line too, so the buttons alone reach it.
        if (repo_) rows_.push_back({"Install Plugins...", "From the plugin repository", Action::OpenStore});
        status_ = "Switch plugins on and off here. Install Plugins (top right) adds more.";
    } else if (section_ == kStoreSection || section_ == kStoreItemSection || section_ == kVaultMoveSection) {
        // Install plugins, a plugin's details and its update share one dialog layout: a text panel
        // (paragraph rows) and buttons below it (the main one in the accent colour).
        auto para = [&](const std::string& t, bool heading = false) {
            Row r{t, "", Action::None, false};
            r.kind = Kind::Paragraph;
            r.stepIdx = heading ? 1 : 0;
            rows_.push_back(r);
        };
        auto button = [&](const std::string& t, Action a, bool primary, int data = 0, bool enabled = true) {
            Row r{t, "", a, enabled};
            r.kind = Kind::Button;
            r.stepIdx = primary ? 1 : 0;
            r.data = data;
            rows_.push_back(r);
        };
        // Wraps at ~84 characters (** markers don't count). Lines after the first of a "- " or "1. " item
        // start with two spaces (drawn indented); a bold run split by the wrap is closed and reopened.
        auto wrapped = [&](const std::string& text, std::vector<std::string>& out) {
            const bool item = text.rfind("- ", 0) == 0 ||
                              (text.size() > 2 && std::isdigit(static_cast<unsigned char>(text[0])) && text.find(". ") < 3);
            std::string line, word;
            size_t visible = 0;
            bool bold = false;
            auto vis = [](const std::string& w) {
                size_t n = w.size();
                for (size_t at = w.find("**"); at != std::string::npos; at = w.find("**", at + 2)) n -= 2;
                return n;
            };
            auto flush = [&] {
                if (line.empty()) return;
                if (bold) line += "**";
                out.push_back(line);
                line = (item ? "  " : "") + std::string(bold ? "**" : "");
                visible = item ? 2 : 0;
            };
            for (size_t i = 0; i <= text.size(); ++i) {
                const char ch = i < text.size() ? text[i] : ' ';
                if (ch != ' ') {
                    word += ch;
                    continue;
                }
                if (word.empty()) continue;
                const size_t wv = vis(word);
                if (visible + wv + 1 > 84 && visible > (item ? 2u : 0u)) flush();
                const bool lead = line.empty() || line == "  " || line == "**" || line == "  **";
                line += (lead ? "" : " ") + word;
                visible += wv + (lead ? 0 : 1);
                for (size_t at = word.find("**"); at != std::string::npos; at = word.find("**", at + 2)) bold = !bold;
                word.clear();
            }
            if (!line.empty() && line != "  " && line != "**" && line != "  **") {
                out.push_back(line);
            }
        };
        const auto& list = pluginList(plugins_);
        const std::vector<PluginRepo::Entry> entries = repo_ ? repo_->entries() : std::vector<PluginRepo::Entry>{};
        if (section_ == kStoreSection) {
            title_ = "Settings > Plugins & Logs > Install Plugins";
            int shown = 0;
            if (repo_) repo_->refresh();
            for (size_t ei = 0; ei < entries.size(); ++ei) {
                const PluginRepo::Entry& e = entries[ei];
                bool have = false;
                for (const auto& pl : list) have = have || pl.id == e.id;
                if (have) continue;  // installed ones are under Plugins & Logs (updates: their Update button)
                Row r{e.name, repo_->downloading(e.id)               ? std::string("Downloading...")
                              : !PluginHost::appNewEnough(e.minApp) ? "Needs Pixel VR Player " + e.minApp + " or newer"
                              : e.summary.empty()                   ? e.description
                                                                    : e.summary,
                      Action::OpenStorePlugin};
                r.data = static_cast<int>(ei);
                rows_.push_back(r);
                ++shown;
            }
            if (shown == 0) {
                const std::string st = repo_ ? repo_->state() : std::string("The plugin repository is not available in this build.");
                if (!st.empty() && entries.empty()) {
                    para(st, true);
                    para("Check that the headset is online. The list is loaded again in a minute.");
                } else {
                    para("You have every available plugin installed", true);
                    para("New plugins show up here as soon as they are published. Updates for your plugins");
                    para("get a green **Update** button under Plugins & Logs.");
                    para("");
                    para("Missing a plugin? Request it at **github.com/Pixelplanet/Pixel-VR-Player-Plugins**");
                }
            }
            status_ = shown ? "Pick a plugin to see what it does. New plugins start switched off." : "";
            button("Back to Plugins & Logs", Action::Back, false);
        } else if (section_ == kStoreItemSection) {
            const PluginRepo::Entry* e = nullptr;
            int ei = -1;
            for (size_t i = 0; i < entries.size(); ++i) {
                if (entries[i].id == storeId_) e = &entries[i], ei = static_cast<int>(i);
            }
            if (!e) {
                section_ = kPluginsLogsSection;
                refresh();
                return;
            }
            const PluginHost::Plugin* have = nullptr;
            for (const auto& pl : list) {
                if (pl.id == e->id) have = &pl;
            }
            storeUpdate_ = storeUpdate_ && have != nullptr;
            const bool update = storeUpdate_;
            std::vector<std::pair<std::string, bool>> text;  // line, heading
            auto add = [&](const std::string& t, bool heading) {
                std::vector<std::string> ls;
                wrapped(t, ls);
                for (const auto& l : ls) text.push_back({l, heading});
            };
            if (update) {
                title_ = pluginsTitle() + " > " + have->name + " > Update to " + e->version;
                status_ = "Installed: " + have->version + "   |   Available: " + e->version;
                for (const auto& ch : e->changelog) {
                    if (PluginHost::compareVersions(ch.first, have->version) <= 0) continue;
                    if (!text.empty()) text.push_back({"", false});
                    add("What's new in " + ch.first, true);
                    for (const std::string& l : ch.second) add("- " + l, false);
                }
                if (text.empty()) add("No change notes were published for this update.", false);
            } else {
                title_ = "Settings > Plugins & Logs > Install Plugins > " + e->name;
                status_ = e->name + " " + e->version;
                add("What it does", true);
                for (const std::string& l : e->about) add(l, false);
                if (e->about.empty()) add(e->description, false);
                if (!e->howto.empty()) {
                    text.push_back({"", false});
                    add("How to use it", true);
                    int n = 1;
                    for (const std::string& l : e->howto) add(std::to_string(n++) + ". " + l, false);
                }
            }
            for (size_t i = 0; i < text.size() && i < 15; ++i) para(text[i].first, text[i].second);
            const bool busy = repo_->downloading(e->id);
            const bool fits = PluginHost::appNewEnough(e->minApp);
            if (!fits) status_ = "Needs Pixel VR Player " + e->minApp + " or newer. Update the player first.";
            button(busy ? "Downloading..." : (update ? "Update to " + e->version : "Install"), Action::InstallRepoPlugin, true, ei, !busy && fits);
            button("Back", Action::Back, false);
        } else if (section_ == kVaultMoveSection) {
            VaultManager& vm = VaultManager::instance();
            const bool onCard = vm.location() == VaultManager::Location::SdCard;
            const std::string card = sdCardMount();
            const bool moving = !vaultMoveStatus_.empty();
            auto fmtBytes = [](uint64_t b) -> std::string {
                char buf[48];
                if (b == 0) return "0 MB";
                if (b < (1ull << 20)) std::snprintf(buf, sizeof(buf), "%.0f KB", static_cast<double>(b) / 1024.0);
                else if (b < (1ull << 30)) std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(b) / static_cast<double>(1ull << 20));
                else std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(b) / static_cast<double>(1ull << 30));
                return buf;
            };
            const uint64_t internalFree = freeBytes(vm.internalVaultDir());
            const uint64_t cardFree = card.empty() ? 0 : freeBytes(card);
            const uint64_t destFree = onCard ? internalFree : cardFree;
            const bool measuring = vaultMeasuring_.load();
            const uint64_t vaultBytes = vaultSizeBytes_.load();
            const int vaultFiles = vaultFileCount_.load();
            const uint64_t neededBytes = vaultBytes + (64ull << 20);
            const bool enoughSpace = destFree == 0 || destFree >= neededBytes;
            const bool canMove = !moving && !measuring && vm.available() && (onCard || !card.empty()) && !vm.migrating() && enoughSpace;
            title_ = "Settings > Vault > Move Vault";
            std::vector<std::pair<std::string, bool>> text;
            auto add = [&](const std::string& t, bool heading) {
                std::vector<std::string> ls;
                wrapped(t, ls);
                for (const auto& l : ls) text.push_back({l, heading});
            };
            add(moving ? "Moving Encrypted Vault..."
                       : (onCard ? "Move Vault to Headset (Internal Storage)" : "Move Vault to SD Card"), true);
            add("- **Current Location:** " + std::string(onCard ? "SD Card" : "Headset (Internal Storage)"), false);
            add("- **Destination:** " + std::string(onCard ? "Headset (Internal Storage)"
                                                           : (card.empty() ? "SD Card (not inserted)" : "SD Card (" + card + ")")), false);
            add(measuring ? std::string("- **Vault Size:** measuring...")
                          : "- **Vault Size:** " + fmtBytes(vaultBytes) + " (" + std::to_string(vaultFiles) +
                                (vaultFiles == 1 ? " encrypted file)" : " encrypted files)"), false);
            add("- **Headset Free Space:** " + (internalFree ? fmtBytes(internalFree) + " available" : std::string("Unknown")), false);
            add("- **SD Card Free Space:** " + (card.empty() ? std::string("No SD card inserted")
                                                             : (cardFree ? fmtBytes(cardFree) + " available" : std::string("Unknown"))), false);
            text.push_back({"", false});
            add("- **Headset Auto-Lock:** Automatically paused while the vault moves, so you can take the headset off and set it down without interrupting the transfer.", false);
            add("- **Security:** All files remain AES-256 encrypted on the destination drive; your unlock key stays on the headset.", false);
            if (moving) {
                text.push_back({"", false});
                add("- **Progress:** " + vaultMoveStatus_, false);
                hint(vaultMoveStatus_);
            } else if (!enoughSpace) {
                text.push_back({"", false});
                add("- **Warning:** Not enough free space on the destination drive (needs at least " + fmtBytes(neededBytes) + ").", false);
                hint("Not enough free space on destination drive.");
            } else if (!vaultMoveNotice_.empty() && std::chrono::steady_clock::now() < vaultMoveNoticeUntil_) {
                text.push_back({"", false});
                add("- **Status:** " + vaultMoveNotice_, false);
                hint(vaultMoveNotice_);
            } else if (measuring) {
                hint("Measuring the vault...");
            } else {
                hint("Choose whether the vault should lock automatically once the transfer finishes.");
            }
            for (size_t i = 0; i < text.size() && i < 15; ++i) para(text[i].first, text[i].second);
            if (moving) {
                button("Cancel Move", Action::CancelVaultMove, true, 0, true);
                button("Back", Action::Back, false, 0, true);
            } else {
                button("Move & Lock When Done", Action::StartVaultMoveLock, true, 0, canMove);
                button("Move & Stay Unlocked", Action::StartVaultMoveUnlock, false, 0, canMove);
                button("Back", Action::Back, false, 0, true);
            }
        }
    } else if (section_ == kPluginSection) {
        const auto& list = pluginList(plugins_);
        if (pluginIdx_ < 0 || pluginIdx_ >= static_cast<int>(list.size())) {
            section_ = kPluginsLogsSection;
            refresh();
            return;
        }
        const PluginHost::Plugin& p = list[static_cast<size_t>(pluginIdx_)];
        title_ = pluginsTitle() + " > " + p.name + (p.version.empty() ? "" : " " + p.version);
        const std::string busy = plugins_->busy(p.id);
        status_ = (busy.empty() ? p.status : busy) + (p.description.empty() ? "" : "  |  " + p.description);
        std::vector<Row> lines;
        if (!p.manifestError.empty()) {
            lines.push_back({"Cannot run: " + p.manifestError, "", Action::None, false});
        } else {
            // options[0] names the control a plain list line shows: "switch" (stepIdx 1 = on), "pill"
            // (a value that changes on a press) or "button" (runs something / opens the keyboard).
            Row en{"Enabled", p.enabled ? "On" : "Off", Action::TogglePluginEnabled};
            en.options = {"switch"};
            en.stepIdx = p.enabled ? 1 : 0;
            lines.push_back(en);
            findPluginPackages();
            if (const PluginUpdate u = pluginUpdate(pluginIdx_); !u.version.empty()) {
                Row up{"Version " + u.version + " Is Available", u.package < 0 ? "See What Is New" : "Update",
                       u.package < 0 ? Action::OpenPluginUpdate : Action::InstallPluginPackage};
                up.data = u.package;
                up.options = {"button"};
                lines.push_back(up);
            }
            for (size_t si = 0; si < p.settings.size(); ++si) {
                const PluginHost::Setting& st = p.settings[si];
                std::string value = plugins_->settingValueLabel(pluginIdx_, static_cast<int>(si));
                if (st.type == "action") value = p.enabled ? "Press to run" : "Turn the plugin on first";
                Row r{st.label, value, st.type == "text" ? Action::EditPluginText : Action::PluginSetting,
                      p.enabled};
                r.data = static_cast<int>(si);
                if (st.type == "toggle") {
                    r.options = {"switch"};
                    r.stepIdx = value == "On" ? 1 : 0;
                } else if (st.type == "action") {
                    r.options = {"button"};
                    if (p.enabled) r.value = "Run";
                } else if (st.type == "text") {
                    r.options = {"button"};
                } else {
                    r.options = {"pill"};
                }
                lines.push_back(r);  // a press cycles the value / runs the action / edits the text
            }
            if (VaultManager::instance().isUnlocked() && p.hasPermission("playback") && !p.neverVault) {
                Row vg{"Use With Vault Videos", p.vaultGrant ? "On" : "Off", Action::PluginVaultGrant, p.enabled};
                vg.options = {"switch"};
                vg.stepIdx = p.vaultGrant ? 1 : 0;
                lines.push_back(vg);
            }
            Row rs{"Restart Plugin", p.pid > 0 ? "Restart" : "Not Running", Action::PluginRestart, p.pid > 0};
            if (p.pid > 0) rs.options = {"button"};
            lines.push_back(rs);
        }
        std::string perms;
        for (const std::string& perm : p.permissions) perms += (perms.empty() ? "" : ", ") + perm;
        lines.push_back({"Permissions", perms.empty() ? "None" : perms, Action::None, false});
        {
            Row del{"Delete Plugin", "", Action::RemovePlugin};
            del.options = {"danger"};  // drawn in red: the one destructive row of the page
            lines.push_back(del);
        }
        constexpr int kPerPage = 11;  // + the way back = the 12 compact lines
        pluginPages_ = std::max(1, (static_cast<int>(lines.size()) + kPerPage - 1) / kPerPage);
        pluginPage_ = std::clamp(pluginPage_, 0, pluginPages_ - 1);
        for (int i = pluginPage_ * kPerPage; i < std::min(static_cast<int>(lines.size()), (pluginPage_ + 1) * kPerPage); ++i) {
            rows_.push_back(lines[static_cast<size_t>(i)]);
        }
        rows_.push_back({pluginListUsed_ ? "Back to All Plugins" : "Back to Plugins & Logs", "", Action::Back});
        // (Which page is shown: the header pager says it.)
    } else if (section_ == 4) {
        title_ = "Settings > Vault";
        VaultManager& vm = VaultManager::instance();
        const std::string sep = "  \xC2\xB7  ";
        group("Opening");
        binding("Unlock Combination",
                vm.isRecordingCombo() ? "Recording " + std::to_string(vm.recordedCount()) + " / 6"
                                      : "Set" + sep + "press to record",
                Action::RecordVaultCombo);
        std::string rec = vm.recoveryFile();
        if (const char* home = std::getenv("HOME"); home != nullptr && *home && rec.rfind(home, 0) == 0) {
            rec = "~" + rec.substr(std::strlen(home));
        }
        note("The buttons that open the vault. Forgot them? They are written down in " + rec + ".");
        segmented("Combo Feedback", {"Every Press", "Correct Steps", "Unlock Only", "Off"},
                  static_cast<int>(vm.comboFeedback()) % 4, Action::CycleVaultComboFeedback);
        note("How entering the combination feels in the controllers.");
        rows_.back().optionNotes = {
            "The same tick for every button, right or wrong: nobody can tell from it how far you got.",
            "A tick for right buttons only. Easier to enter, but someone could find the combination by trying.",
            "No tick while you enter it: only opening and locking the vault rumble.",
            "No rumble at all."};
        group("Locking");
        toggle("When You Take the Headset Off", vm.autoLockHeadsetOff(), Action::CycleVaultAutoLockHeadset);
        note("Locks the vault when the headset comes off.");
        const int toSec = vm.autoLockTimeoutSec();
        const int toIdx = (toSec == 120) ? 1 : (toSec == 300) ? 2 : (toSec == 600) ? 3 : 0;
        const char* toNames[4] = {"Off", "2 Minutes", "5 Minutes", "10 Minutes"};
        choice("When Nothing Happens", toNames[toIdx], 4, toIdx, Action::CycleVaultTimeout, true, toNames);
        note("Locks the vault after this time without input.");
        group("Privacy & Storage");
        toggle("Private Browsing While Open", vaultForceIncognito_, Action::ToggleVaultForceIncognito);
        note("The browser opens incognito while the vault is open.");
        {
            // SD2: the vault on the SD card (key, combination and thumbnails stay on the headset).
            const bool onCard = vm.location() == VaultManager::Location::SdCard;
            const std::string card = sdCardMount();
            const bool moving = !vaultMoveStatus_.empty();
            const bool canOpenMove = moving || (onCard ? vm.available() : !card.empty());
            // Where it is, and what a press does.
            const std::string value = moving ? "Moving... (Options / Cancel)"
                : (onCard ? "SD Card" + sep + (vm.available() ? "Move to Headset..." : "SD card not inserted")
                          : "Headset" + sep + (!card.empty() ? "Move to SD Card..." : "No SD card inserted"));
            rows_.push_back({"Vault Location", value, Action::MoveVault, canOpenMove});
            note(onCard && !vm.available() ? "The vault is on the SD card: insert it to see your files."
                                           : "Where the encrypted files are.");
        }
        // What goes on right now comes before the rows' notes.
        if (vm.isRecordingCombo()) {
            hint("Press 6 buttons (A, B, X, Y). Pull the trigger on this row to cancel.", true);
        } else if (!vaultMoveStatus_.empty()) {
            hint(vaultMoveStatus_, true);
        } else if (!vaultMoveNotice_.empty() && std::chrono::steady_clock::now() < vaultMoveNoticeUntil_) {
            hint(vaultMoveNotice_, true);
        } else if (vm.migrating() && vm.migrationTotal() > 0) {
            hint("Encrypting vault files in the background: " + std::to_string(vm.migrationDone()) + " / " +
                 std::to_string(vm.migrationTotal()) + ". The vault stays usable meanwhile.", true);
        }
    } else if (showingButtons()) {
        // Read-only: one row per action with the buttons SteamVR binds to it, drawn as a table (the status
        // line says where buttons are changed); the header pager (< n / m >) turns pages.
        const int page = section_ - kButtonsSection;
        title_ = "Settings > Controllers > Buttons";
        hint(!controlsNotice_.empty() ? controlsNotice_ : (buttonsPages() > 1 ? std::string(kButtonsPagesStatus) : std::string(kButtonsStatus)));
        const int n = static_cast<int>(controlsInfo_.size());
        for (int i = page * kButtonsPerPage; i < std::min(n, (page + 1) * kButtonsPerPage); ++i) {
            Row r{controlsInfo_[static_cast<std::size_t>(i)].first,
                  controlsInfo_[static_cast<std::size_t>(i)].second, Action::None};
            r.kind = Kind::ReadOnly;  // plain value text, no control
            rows_.push_back(r);
        }
    } else if (section_ == 22) {
        title_ = "Settings > Files & Web > Shortcuts";
        // One line per shortcut, in rail order: grab handle, on / off, name, address, Edit, Delete.
        hint("Hold a shortcut's handle and drag it to reorder. The rail shows the first " +
             std::to_string(kMaxRailShortcuts) + " that are on.");
        const bool armed = deleteArmedIdx_ >= 0 && std::chrono::steady_clock::now() < deleteArmedUntil_;
        for (size_t i = 0; i < shortcuts_.size(); ++i) {
            const Shortcut& sc = shortcuts_[i];
            std::string where = sc.url;
            if (const size_t p = where.find("://"); p != std::string::npos) where = where.substr(p + 3);
            while (!where.empty() && where.back() == '/') where.pop_back();
            Row r{sc.name, where, Action::OpenShortcut};
            r.kind = Kind::Shortcut;
            r.data = static_cast<int>(i);
            r.stepIdx = sc.onRail ? 1 : 0;
            r.steps = (armed && deleteArmedIdx_ == static_cast<int>(i)) ? 1 : 0;
            rows_.push_back(r);
        }
        {
            const bool full = shortcuts_.size() >= static_cast<size_t>(kMaxShortcuts);
            Row add{"Add Shortcut", full ? "The list is full" : "Name and address", Action::AddShortcut};
            add.enabled = !full;
            rows_.push_back(add);
        }
        rows_.push_back({"Back to Files & Web", "", Action::Back});
    } else if (section_ == 17) {
        if (shortcutIdx_ < 0 || shortcutIdx_ >= static_cast<int>(shortcuts_.size())) shortcutIdx_ = 0;
        const Shortcut& sc = shortcuts_.empty() ? Shortcut{} : shortcuts_[static_cast<size_t>(shortcutIdx_)];
        title_ = "Settings > Files & Web > Shortcuts > " + sc.name;
        hint("Name and address open the keyboard.");
        rows_.push_back({"Name", sc.name, Action::EditShortcutName});
        rows_.push_back({"Address", sc.url.empty() ? std::string("Asked on first use") : sc.url, Action::EditShortcutUrl});
        toggle("Show on the Rail", sc.onRail, Action::ToggleShortcutRail);
        segmented("Opens As", {"Page Only", "Full Browser"}, sc.kiosk ? 0 : 1, Action::CycleShortcutKiosk);
        {
            const bool armed = deleteArmedIdx_ == shortcutIdx_ && std::chrono::steady_clock::now() < deleteArmedUntil_;
            (void)armed;
            Row del{"Delete Shortcut", "", Action::RemoveShortcut};
            del.options = {"danger"};  // drawn in red: the one destructive row of the page
            rows_.push_back(del);
        }
        rows_.push_back({"Back to Shortcuts", "", Action::Back});
    } else if (colorPickerTarget() >= 0) {
        // No rows: the renderer draws the picker (suggested colours, square, hue strip, Reset, Back).
        title_ = section_ == kTextColorSection ? "Settings > Menus > Text Color"
                                               : "Settings > Menus > Accent Color";
        hint("Stick: Choose  |  A or Trigger: Pick (square / strip: then move it with the stick, or drag)  |  "
             "B: Back (the color is kept)");
    } else if (section_ == 21) {
        title_ = "Settings > Files & Web > List View Columns";
        toggle("Format / VR Badge", listShowFormat_, Action::ToggleListColFormat);
        toggle("Resolution & FPS", listShowRes_, Action::ToggleListColRes);
        toggle("File Size", listShowSize_, Action::ToggleListColSize);
        toggle("Video Duration", listShowDuration_, Action::ToggleListColDuration);
        rows_.push_back({"Back to Files & Web", "", Action::Back});
    } else if (section_ == 13) {
        // Download Folder: one full-width line per choice (a list page), each with the free space
        // of the drive it is on.
        title_ = "Settings > Files & Web > Download Folder";
        const std::string card = sdCardMount();
        const bool custom = !downloadCustom_.empty();
        const int cur = downloadDirIdx_ % kDownloadDirCount;
        const char* home = std::getenv("HOME");
        const std::string base = home ? home : ".";
        auto freeOf = [](const std::string& dir) {
            std::error_code ec;
            std::string d = dir;
            while (d.size() > 1 && !std::filesystem::exists(d, ec)) d = std::filesystem::path(d).parent_path().string();
            const uint64_t b = freeBytes(d);
            return b ? gigabytes(b) + " free" : std::string();
        };
        // The folder in use is an active option (accent card and a checkmark, like the track lists).
        auto line = [&](const std::string& label, bool active, const std::string& free, Action act, int data, bool enabled = true) {
            Row r{label, free, act, enabled};
            r.kind = Kind::Option;
            r.stepIdx = active ? 1 : 0;
            r.data = data;
            rows_.push_back(r);
        };
        for (int i = 0; i < 3; ++i) {
            line(kDownloadDirs[i], !custom && cur == i, freeOf(base + (kDownloadDirs[i] + 1)), Action::PickDownloadPreset, i);
        }
        if (!card.empty()) {
            line("SD card (Downloads folder)", !custom && cur == 3, freeOf(card), Action::PickDownloadPreset, 3);
        } else if (!custom && cur == 3) {
            line("SD card (not inserted: saving to ~/Downloads)", true, freeOf(base), Action::PickDownloadPreset, 3, false);
        }
        if (custom) {
            std::string shown = downloadCustom_;
            if (home && *home && shown.rfind(home, 0) == 0) shown = "~" + shown.substr(std::strlen(home));
            line(shown, true, removableMissing(downloadCustom_) ? std::string("drive removed") : freeOf(downloadCustom_),
                 Action::PickDownloadFolder, 0);
        }
        rows_.push_back({"Other Folder...", "Choose in the file browser", Action::PickDownloadFolder});
        rows_.push_back({"Back to Files & Web", "", Action::Back});
        hint("Downloads are saved to the checked folder.");
#ifdef PIXELVR_ENABLE_DEPTH3D
    } else if (section_ == kDepth3DSection) {
        const Depth3DParams curP = depth3dParams();
        title_ = "Settings > Screens > 2D to 3D";
        group("Turn On For");
        toggle("Videos", depth3dEnabled(), Action::ToggleDepth3D);
        note(depth3dModelPresent_ ? "Also on the control panel." : depth3dNoModelNote());
        toggle("Pictures", depth3dPicturesEnabled(), Action::ToggleDepth3DPictures);
        note(depth3dModelPresent_ ? "Also on the control panel of a picture." : depth3dNoModelNote());
        group("Depth");
        static constexpr Action kSliderActions[kDepth3DSliderCount] = {
            Action::CycleDepth3DStrength,
            Action::CycleDepth3DPlane,
            Action::CycleDepth3DNearCap,
            Action::CycleDepth3DFarCap,
            Action::CycleDepth3DSmoothing,
            Action::CycleDepth3DEdgeGuard,
        };
        for (int i = 0; i < kDepth3DSliderCount; ++i) {
            const Depth3DSliderSpec& spec = depth3dSliderSpec(i);
            const int stepIdx = depth3dSliderStepForParams(curP, i);
            choice(spec.label, depth3dSliderFormatValue(curP, i), spec.count, stepIdx, kSliderActions[i], true,
                   spec.names);
            note(spec.explanation);
        }
        rows_.push_back({"Reset Depth", "Restore defaults", Action::ResetDepth3DDefaults});
        note("Sets the sliders above back. Videos and Pictures stay as they are.");
#endif
    } else if (subLangList_) {  // section_ == 12, opened from Subtitle Language
        title_ = "Settings > Playback > Subtitle Language";
        for (int i = 0; i < kSubtitleLanguageCount; ++i) {
            option(kSubtitleLanguages[i].name, i == subLangIdx_, Action::PickSubtitleLanguage, i);
        }
        rows_.push_back({"Back to Playback", "", Action::Back});
    } else {  // section_ == 12: preferred-language list
        title_ = "Settings > Playback > Preferred Audio Language";
        for (int i = 0; i < kLangCount; ++i) {
            option(kLangNames[i], i == audioLangIdx_, Action::PickLanguage, i);
        }
        rows_.push_back({"Back to Playback", "", Action::Back});
    }
    if (onPluginPage() && !pluginNotice_.empty() && std::chrono::steady_clock::now() < pluginNoticeUntil_) {
        hint(pluginNotice_, true);
    }
    paginateList();  // (every branch above falls through to here)
    for (std::size_t g = 0; g < groups.size(); ++g) {
        const std::size_t end = g + 1 < groups.size() ? groups[g + 1].first : rows_.size();
        for (std::size_t i = groups[g].first; i < end; ++i) rows_[i].group = groups[g].second;
    }
    applyPickers();
    // A card page shows at most 12 cards (6 rows of 2; a 7th row would sit on the status line):
    // more rows than that would be invisible and still selectable. Pages longer than that must be
    // shortened or paged.
    if (!compactPage() && groups.empty() && static_cast<int>(rows_.size()) > 12) {
        static int warned = -1;
        if (warned != section_) PIXELVR_LOG_WARN("Settings page %d has %d rows: only 12 are shown", section_, static_cast<int>(rows_.size()));
        warned = section_;
    }
    if (!groups.empty()) selected_ = std::clamp(selected_, 0, static_cast<int>(rows_.size()) - 1);
    fixListSelection();
}

void SettingsMenu::findPluginPackages() {
    pluginPackages_.clear();
    if (!plugins_) return;
    std::vector<std::string> roots{downloadDir()}, files;
    if (const char* home = std::getenv("HOME")) roots.push_back(std::string(home) + "/Downloads");
    auto isPkg = [](const std::filesystem::path& f) {
        std::string e = f.extension().string();
        for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return e == ".pvrplugin";
    };
    for (size_t r = 0; r < roots.size(); ++r) {  // the folders and their subfolders
        if (std::find(roots.begin(), roots.begin() + static_cast<long>(r), roots[r]) != roots.begin() + static_cast<long>(r)) continue;
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(roots[r], ec)) {
            std::error_code ec2;
            if (e.is_regular_file(ec2) && isPkg(e.path())) files.push_back(e.path().string());
            if (e.is_directory(ec2)) {
                for (const auto& f : std::filesystem::directory_iterator(e.path(), ec2)) {
                    std::error_code ec3;
                    if (f.is_regular_file(ec3) && isPkg(f.path())) files.push_back(f.path().string());
                }
            }
        }
    }
    std::sort(files.begin(), files.end());
    for (const std::string& file : files) {
        PluginHost::PackageInfo info;
        if (!plugins_->probePackage(file, info)) continue;  // not a readable package
        const auto& list = plugins_->plugins();
        if (std::any_of(list.begin(), list.end(), [&](const PluginHost::Plugin& p) {
                return p.id == info.id && PluginHost::compareVersions(info.version, p.version) <= 0;
            })) {
            continue;  // installed
        }
        const auto same = std::find_if(pluginPackages_.begin(), pluginPackages_.end(),
                                       [&](const PluginPackage& k) { return k.id == info.id; });
        if (same == pluginPackages_.end()) pluginPackages_.push_back({file, info.id, info.name, info.version});
        else if (PluginHost::compareVersions(info.version, same->version) > 0) *same = {file, info.id, info.name, info.version};
    }
}

SettingsMenu::PluginUpdate SettingsMenu::pluginUpdate(int pluginIdx) const {
    PluginUpdate u;
    const auto& list = pluginList(plugins_);
    if (pluginIdx < 0 || pluginIdx >= static_cast<int>(list.size())) return u;
    const PluginHost::Plugin& p = list[static_cast<size_t>(pluginIdx)];
    if (!plugins_->busy(p.id).empty()) return u;  // (being updated or removed)
    for (size_t i = 0; i < pluginPackages_.size(); ++i) {
        if (pluginPackages_[i].id == p.id) u = {pluginPackages_[i].version, static_cast<int>(i)};
    }
    if (repo_) {
        for (const auto& e : repo_->entries()) {
            if (e.id == p.id && PluginHost::appNewEnough(e.minApp) && PluginHost::compareVersions(e.version, u.version.empty() ? p.version : u.version) > 0) u = {e.version, -1};
        }
    }
    return u;
}

SettingsMenu::Action SettingsMenu::pressPluginUpdate(int i) {
    const PluginUpdate u = pluginUpdate(i);
    if (u.version.empty()) return Action::None;
    if (u.package < 0) {
        openPluginUpdate(i);  // what is new, and the button that downloads it
        return Action::OpenPluginUpdate;
    }
    pluginPackageToInstall_ = pluginPackages_[static_cast<size_t>(u.package)].file;
    return Action::InstallPluginPackage;
}

// One row per installed plugin (with its Update button), then one per new plugin waiting in the download
// folders. As lines of the plugin list, or as rows of Plugins & Logs: more than it has room for become one
// row that opens the list.
void SettingsMenu::addPluginRows(bool lines) {
    const auto& list = pluginList(plugins_);
    findPluginPackages();
    int updates = 0, fresh = 0;
    for (size_t i = 0; i < list.size(); ++i) {
        // (The name only: the version is in the plugin page's title.)
        Row r{list[i].name,
              list[i].enabled || !list[i].manifestError.empty() ? list[i].status : std::string("Off"), Action::OpenPlugin};
        r.data = static_cast<int>(i);
        const std::string busy = plugins_->busy(list[i].id);
        if (!busy.empty()) r.value = busy;
        const PluginUpdate update = pluginUpdate(static_cast<int>(i));
        if (!update.version.empty()) {
            ++updates;
            r.options = {"update"};  // (the green Update button)
        }
        if (!lines) {
            // The note has the status again: beside a long name the row has no room for all of it.
            if (r.value.empty()) r.value = "On";
            r.note = r.value + (std::strchr(".!?", r.value.back()) ? " " : ". ") +
                     (!update.version.empty() ? "Version " + update.version + " is available." : "Opens the plugin's own page.");
        }
        if (lines) {
            r.kind = Kind::PluginLine;
            r.stepIdx = list[i].enabled ? 1 : 0;
            r.steps = pluginRemoveArmed_ == static_cast<int>(i) ? 1 : 0;
        }
        rows_.push_back(r);
    }
    for (size_t k = 0; k < pluginPackages_.size() && fresh < 8; ++k) {  // one press installs
        const PluginPackage& info = pluginPackages_[k];
        if (std::any_of(list.begin(), list.end(), [&](const PluginHost::Plugin& p) { return p.id == info.id; })) continue;  // (an update: above)
        ++fresh;
        const std::string folder = std::filesystem::path(info.file).parent_path().filename().string();
        const std::string busy = plugins_->busy(info.id);
        Row r{"Install " + info.name + " " + info.version, busy.empty() ? "From " + folder : busy, Action::InstallPluginPackage};
        r.data = static_cast<int>(k);
        if (!lines) {  // (a row: the name left, what a press does right; the note says the rest)
            r.note = r.label + " from a file in the folder \"" + folder + "\".";
            r.label = info.name;
            r.value = busy.empty() ? "Install " + info.version : busy;
        }
        rows_.push_back(r);
    }
    if (repo_) repo_->refresh();  // for the updates and the Install Plugins page
    pluginListUsed_ = static_cast<int>(rows_.size()) > kMaxPluginRows;
    if (lines || !pluginListUsed_) return;
    const std::string sep = "  \xC2\xB7  ";
    std::string value = std::to_string(list.size()) + " installed";
    if (updates > 0) value += sep + std::to_string(updates) + (updates == 1 ? " update" : " updates");
    if (fresh > 0) value += sep + std::to_string(fresh) + " to install";
    Row all{"All Plugins", value, Action::EnterPlugins};
    if (updates > 0) all.options = {"updates"};  // (a green mark: the buttons are in the list)
    all.note = "Switch plugins on and off, and open their pages.";
    rows_ = {all};
}

std::string SettingsMenu::pluginsTitle() const {
    return std::string("Settings > Plugins & Logs") + (pluginListUsed_ || section_ == kPluginsSection ? " > All Plugins" : "");
}

void SettingsMenu::paginateList() {
    const bool list = section_ == 12 || section_ == kPluginsSection ||
                      section_ == kStoreSection;
    // The last row stays on every page when it is the way back (the plugin list has none: header button).
    const int tail = (list && section_ != kPluginsSection && !rows_.empty()) ? 1 : 0;
    const int kPerPage = 12 - tail;  // the 12 cards / lines a page shows
    const int n = static_cast<int>(rows_.size()) - tail;
    const bool optionList = section_ == 12;
    if (!list || n <= kPerPage) {
        listPages_ = 1;
        listPage_ = 0;
        if (!list) listPageSection_ = -1;
        return;
    }
    listPages_ = (n + kPerPage - 1) / kPerPage;
    if (optionList) {
        if (listPageSection_ != section_) {  // just opened: the page with the active option
            listPageSection_ = section_;
            listPage_ = 0;
            for (int i = 0; i < n; ++i) {
                if (rows_[static_cast<size_t>(i)].stepIdx != 0) listPage_ = i / kPerPage;
            }
        }
    } else {
        // The plugin list and the store: the page last shown there (stepIdx is a plugin's on / off
        // switch on these, not "the active one"), also after a visit to a plugin's own page.
        int& kept = section_ == kPluginsSection ? pluginsListPage_ : storeListPage_;
        if (listPageSection_ == section_) kept = listPage_;  // the user turned the page
        listPageSection_ = section_;
        listPage_ = kept;
    }
    listPage_ = std::clamp(listPage_, 0, listPages_ - 1);
    std::vector<Row> page(rows_.begin() + listPage_ * kPerPage,
                          rows_.begin() + std::min(n, (listPage_ + 1) * kPerPage));
    if (tail) page.push_back(rows_.back());
    rows_ = std::move(page);
    if (optionList && status_ == kDefaultStatus) {  // (the plugin pages keep their own text; a message stays)
        // (Which page is shown: the header pager says it.)
        status_ = "Up / Down: Select  |  A: Pick  |  Bumpers or Left / Right: Page  |  B: Back";
        pageHint_ = status_;
    }
}

SettingsMenu::Action SettingsMenu::activate() {
    if (selected_ < 0 || selected_ >= static_cast<int>(rows_.size())) {
        return Action::None;
    }
    if (!rows_[static_cast<size_t>(selected_)].enabled) {
        // (status() shows the row's reason while it is selected.)
        return Action::None;
    }
    if (rows_[static_cast<size_t>(selected_)].picker && !stepping_) {
        return Action::OpenSettingPicker;  // the app opens the picker dialog for this row
    }
    const Action act = rows_[selected_].action;
    switch (act) {
        case Action::EnterLangList:  subLangList_ = false; section_ = 12; selected_ = 0; refresh(); break;
        case Action::EnterSubLangList: subLangList_ = true; section_ = 12; selected_ = 0; refresh(); break;
        case Action::Back:
            navigateBack();
            break;
#ifdef PIXELVR_ENABLE_DEPTH3D
        case Action::EnterDepth3D:
            section_ = kDepth3DSection;
            selected_ = 0;
            refresh();
            break;
        case Action::ToggleDepth3D:
            depth3dEnabled_ = !depth3dEnabled();
            depth3dSessionForceOn_ = false;
            saveConfig();
            refresh();
            break;
        case Action::ToggleDepth3DPictures:
            setDepth3dPicturesEnabled(!depth3dPicturesEnabled_);
            break;
        case Action::CycleDepth3DStrength:
        case Action::CycleDepth3DPlane:
        case Action::CycleDepth3DNearCap:
        case Action::CycleDepth3DFarCap:
        case Action::CycleDepth3DSmoothing:
        case Action::CycleDepth3DEdgeGuard: {
            int sliderIdx = 0;
            if (act == Action::CycleDepth3DPlane) sliderIdx = static_cast<int>(Depth3DSliderId::ScreenPlane);
            else if (act == Action::CycleDepth3DNearCap) sliderIdx = static_cast<int>(Depth3DSliderId::PopOutLimit);
            else if (act == Action::CycleDepth3DFarCap) sliderIdx = static_cast<int>(Depth3DSliderId::BackgroundLimit);
            else if (act == Action::CycleDepth3DSmoothing) sliderIdx = static_cast<int>(Depth3DSliderId::Smoothing);
            else if (act == Action::CycleDepth3DEdgeGuard) sliderIdx = static_cast<int>(Depth3DSliderId::EdgeSoftness);
            const Depth3DSliderSpec& spec = depth3dSliderSpec(sliderIdx);
            const int curStep = depth3dSliderStepForParams(depth3dParams(), sliderIdx);
            setDepth3dSliderStep(sliderIdx, (curStep + 1) % spec.count, true);
            if (!isOpen()) refresh();
            break;
        }
        case Action::ResetDepth3DDefaults:
            resetDepth3DDefaults();
            break;
#endif
        case Action::InstallRepoPlugin:
            repoEntryToInstall_ = rows_[static_cast<size_t>(selected_)].data;  // index into the repository entries
            break;  // the app downloads and installs it
        case Action::OpenStore:
            openPluginStore();
            break;
        case Action::OpenStorePlugin: {
            const int i = rows_[static_cast<size_t>(selected_)].data;
            const auto entries = repo_ ? repo_->entries() : std::vector<PluginRepo::Entry>{};
            if (i >= 0 && i < static_cast<int>(entries.size())) {
                storeId_ = entries[static_cast<size_t>(i)].id;
                storeUpdate_ = false;
                section_ = kStoreItemSection;
                selected_ = 0;
                refresh();
            }
            break;
        }
        case Action::ToggleRemoveBlackBars:
            removeBlackBars_ = !removeBlackBars_;
            saveConfig();
            refresh();
            break;
        case Action::InstallPluginPackage: {
            const int i = rows_[static_cast<size_t>(selected_)].data;
            pluginPackageToInstall_ = (i >= 0 && i < static_cast<int>(pluginPackages_.size()))
                                          ? pluginPackages_[static_cast<size_t>(i)].file
                                          : std::string();
            break;  // the app installs it, then reopens this page with the result
        }
        case Action::EnterButtons:
            section_ = kButtonsSection;
            selected_ = 0;
            refresh();
            break;
        case Action::OpenShortcut:
            shortcutIdx_ = rows_[static_cast<size_t>(selected_)].data;
            section_ = 17;
            selected_ = 0;
            refresh();
            break;
        case Action::AddShortcut:
            if (shortcuts_.size() >= static_cast<size_t>(kMaxShortcuts)) break;
            shortcuts_.push_back({"New shortcut", "", false, true});
            shortcutIdx_ = static_cast<int>(shortcuts_.size()) - 1;
            saveConfig();
            section_ = 17;
            selected_ = 0;  // Name: the app opens the keyboard for it at once
            refresh();
            break;
        case Action::ToggleShortcutRail:
        case Action::CycleShortcutKiosk:
        case Action::RemoveShortcut: {
            if (shortcutIdx_ < 0 || shortcutIdx_ >= static_cast<int>(shortcuts_.size())) break;
            const size_t i = static_cast<size_t>(shortcutIdx_);
            if (act == Action::ToggleShortcutRail) shortcuts_[i].onRail ^= true;
            if (act == Action::CycleShortcutKiosk) shortcuts_[i].kiosk ^= true;
            if (act == Action::RemoveShortcut) break;  // the app asks first, then calls shortcutDelete()
            saveConfig();
            refresh();
            break;
        }
        case Action::EnterDownloadFolder:
            section_ = 13;
            selected_ = 0;
            refresh();
            break;
        case Action::PickDownloadPreset: {
            const int i = rows_[static_cast<std::size_t>(selected_)].data;
            if (i >= 0 && i < kDownloadDirCount && !(i == 3 && sdCardMount().empty())) {
                downloadDirIdx_ = i;
                downloadCustom_.clear();
                saveConfig();
            }
            navigateBack();
            break;
        }
        case Action::CycleDownloadDir:
            if (!downloadCustom_.empty()) {
                downloadCustom_.clear();  // from "Other..." back to the first preset
                downloadDirIdx_ = 0;
            } else {
                downloadDirIdx_ = (downloadDirIdx_ + 1) % kDownloadDirCount;
                if (downloadDirIdx_ == 3 && sdCardMount().empty()) downloadDirIdx_ = 0;  // no card: skip it
            }
            saveConfig();
            refresh();
            break;
        case Action::MoveVault:
            vaultMoveArmed_ = false;
            measureVault();
            section_ = kVaultMoveSection;
            selected_ = 0;
            refresh();
            break;
        case Action::ToggleModels:
            drawModels_ = !drawModels_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleButtonLabels:
            buttonLabels_ = !buttonLabels_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleStats:
            showStats_ = !showStats_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleDetailedLogs:
            detailedLogs_ = !detailedLogs_;
            log::set_detailed(detailedLogs_);
            saveConfig();
            refresh();
            break;
        case Action::TogglePowerLog:
            powerLog_ = !powerLog_;
            saveConfig();
            refresh();
            break;
        case Action::CycleDistance: {
            const int idx = static_cast<int>(
                std::lround((screenDistance_ - kDistanceMin) / kDistanceStep));
            const int next = (std::clamp(idx, 0, kDistanceSteps - 1) + 1) % kDistanceSteps;
            screenDistance_ = kDistanceMin + kDistanceStep * static_cast<float>(next);
            saveConfig();
            refresh();
            break;
        }
        case Action::CycleCurvature:
            curvatureIdx_ = (curvatureIdx_ + 1) % kCurvatureCount;
            saveConfig();
            refresh();
            break;
        case Action::CycleUiTextScale:
            uiTextScaleIdx_ = (uiTextScaleIdx_ + 1) % kUiTextScaleCount;
            saveConfig();
            refresh();
            break;
        case Action::OpenUiTextColor:
        case Action::OpenUiAccentColor:
            section_ = act == Action::OpenUiTextColor ? kTextColorSection : kAccentColorSection;
            selected_ = 0;
            pickerLoad();
            // The button focus starts on the suggested colour in use (else the first one).
            pickFocus_ = std::max(0, uicolor::swatchIndex(act == Action::OpenUiAccentColor,
                                                          act == Action::OpenUiAccentColor ? uiAccentRgb_ : uiTextRgb_));
            pickGrab_ = -1;
            refresh();
            break;
        case Action::CycleUiDistance:
            uiDistanceIdx_ = (uiDistanceIdx_ + 1) % kUiDistanceCount;
            saveConfig();
            refresh();
            break;
        case Action::CycleUiFollowMode:
            uiFollowMode_ = (uiFollowMode_ + 1) % 2;
            saveConfig();
            refresh();
            break;
        case Action::ToggleHoverHaptics:
            hoverHapticsEnabled_ = !hoverHapticsEnabled_;
            saveConfig();
            refresh();
            break;
        case Action::CycleHoverHapticsStrength:
            hoverHapticsStrengthIdx_ = (hoverHapticsStrengthIdx_ + 1) % kHoverHapticsStrengthCount;
            saveConfig();
            refresh();
            break;
        case Action::CycleAmbilight:
            ambilightIdx_ = (ambilightIdx_ + 1) % kAmbilightCount;
            saveConfig();
            refresh();
            break;
        case Action::CycleGlowReach:
            glowReachIdx_ = (glowReachIdx_ + 1) % kGlowReachCount;
            saveConfig();
            refresh();
            break;
        case Action::CycleAmbilightScope:
            ambilightAllScreens_ = !ambilightAllScreens_;
            saveConfig();
            refresh();
            break;
        case Action::CycleLaserSmoothing:
            laserSmoothing_ = (laserSmoothing_ + 1) % 4;
            saveConfig();
            refresh();
            break;
        case Action::CycleRoom:
            roomIdx_ = (roomIdx_ + 1) % 4;
            saveConfig();
            refresh();
            break;
        case Action::TogglePassthrough:
            passthrough_ = !passthrough_;
            saveConfig();
            refresh();
            break;
        case Action::CyclePassthroughDimming:
            passthroughDim_ = (passthrough::correctedDim(passthroughDim_) + passthrough::kDimStep) %
                              (passthrough::kDimMax + passthrough::kDimStep);
            saveConfig();
            refresh();
            break;
        case Action::TogglePassthroughButton:
            passthroughButton_ = !passthroughButton_;
            saveConfig();
            refresh();
            break;
        case Action::TogglePassthroughPause:
            passthroughPause_ = !passthroughPause_;
            saveConfig();
            refresh();
            break;
        case Action::CyclePassthroughScreens: {
            constexpr int n = static_cast<int>(std::size(passthrough::kScreenSteps));
            int step = 0;
            while (step < n - 1 && passthrough::kScreenSteps[step] < passthroughScreens_) ++step;
            passthroughScreens_ = passthrough::kScreenSteps[(step + 1) % n];
            saveConfig();
            refresh();
            break;
        }
        case Action::CyclePassthroughLookDimming:
            passthroughLookDim_ = (passthrough::correctedDim(passthroughLookDim_) + passthrough::kDimStep) %
                                  (passthrough::kDimMax + passthrough::kDimStep);
            saveConfig();
            refresh();
            break;
        case Action::PickLanguage:
            audioLangIdx_ = rows_[selected_].data;
            saveConfig();
            navigateBack();
            break;
        case Action::CycleSubtitleMode:
            subtitleMode_ = (subtitleMode_ + 1) % 3;
            saveConfig();
            refresh();
            break;
        case Action::CycleSlideshowInterval:
            slideshowIntervalIdx_ = (slideshowIntervalIdx_ + 1) % 4;
            saveConfig();
            refresh();
            break;
        case Action::CycleSlideshowGif:
            slideshowGifLoop_ = !slideshowGifLoop_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleSlideshowProgress:
            slideshowProgress_ = !slideshowProgress_;
            saveConfig();
            refresh();
            break;
        case Action::PickSubtitleLanguage:
            subLangIdx_ = std::clamp(rows_[selected_].data, 0, kSubtitleLanguageCount - 1);
            saveConfig();
            navigateBack();
            break;
        case Action::CycleVaultComboFeedback:
            VaultManager::instance().setComboFeedback(static_cast<VaultManager::ComboFeedback>(
                (static_cast<int>(VaultManager::instance().comboFeedback()) + 1) % 4));
            refresh();
            break;
        case Action::CycleVaultAutoLockHeadset:
            VaultManager::instance().setAutoLockHeadsetOff(!VaultManager::instance().autoLockHeadsetOff());
            refresh();
            break;
        case Action::CycleVaultTimeout: {
            int to = VaultManager::instance().autoLockTimeoutSec();
            if (to == 0) to = 120;
            else if (to == 120) to = 300;
            else if (to == 300) to = 600;
            else to = 0;
            VaultManager::instance().setAutoLockTimeoutSec(to);
            refresh();
            break;
        }
        case Action::RecordVaultCombo:
            message_.clear();  // (the combination from before)
            if (VaultManager::instance().isRecordingCombo()) {
                VaultManager::instance().cancelRecordingCombo();
                status_ = "Recording cancelled: the combination stays as it was.";
            } else {
                VaultManager::instance().startRecordingCombo();
            }
            refresh();
            break;
        case Action::EnterListColsConfig:
            section_ = 21;
            selected_ = 0;
            refresh();
            break;
        case Action::EnterRailShortcuts:
            section_ = 22;
            selected_ = 0;
            refresh();
            break;
        case Action::ToggleListColFormat:
            listShowFormat_ = !listShowFormat_;
            refresh();
            saveConfig();
            break;
        case Action::ToggleListColRes:
            listShowRes_ = !listShowRes_;
            refresh();
            saveConfig();
            break;
        case Action::ToggleListColSize:
            listShowSize_ = !listShowSize_;
            refresh();
            saveConfig();
            break;
        case Action::ToggleListColDuration:
            listShowDuration_ = !listShowDuration_;
            refresh();
            saveConfig();
            break;
        case Action::ToggleMultiScreen:
            multiScreen_ = !multiScreen_;
            saveConfig();
            refresh();
            break;
        case Action::CycleKeyboardLayout:
            keyboardLayout_ = (keyboardLayout_ + 1) % 5;
            saveConfig();
            refresh();
            break;
        case Action::ToggleSilentScrub:
            silentScrub_ = !silentScrub_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleSilentZoom:
            silentZoom_ = !silentZoom_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleSilentRecenter:
            silentRecenter_ = !silentRecenter_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleMoveShowsUi:
            moveShowsUi_ = !moveShowsUi_;
            saveConfig();
            refresh();
            break;
        case Action::TogglePauseOnRemoval:
            pauseOnRemoval_ = !pauseOnRemoval_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleSoftHighlights:
            softHighlights_ = !softHighlights_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleHdrVideos:
            hdrVideos_ = !hdrVideos_;
            saveConfig();
            refresh();
            break;
        case Action::CycleHdrBrightness:
            hdrBrightness_ = (hdrBrightness_ + 2) % 3 - 1;  // Darker -> Normal -> Brighter -> Darker
            saveConfig();
            refresh();
            break;
        case Action::ToggleMusic:
            musicOn_ = !musicOn_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleLyricsOnline:
            lyricsOnline_ = !lyricsOnline_;
            saveConfig();
            refresh();
            break;
        case Action::TogglePauseLivestreams:
            pauseLivestreams_ = !pauseLivestreams_;
            saveConfig();
            refresh();
            break;
        case Action::TogglePrivateBrowsing:
            privateBrowsing_ = !privateBrowsing_;
            saveConfig();
            refresh();
            break;
        case Action::ToggleVaultForceIncognito:
            vaultForceIncognito_ = !vaultForceIncognito_;
            saveConfig();
            refresh();
            break;
        case Action::CycleUiOpacity:
            uiOpacityIdx_ = (uiOpacityIdx_ + 1) % kUiOpacityCount;
            saveConfig();
            refresh();
            break;
        case Action::CyclePanelCurve:
            panelCurveIdx_ = (panelCurveIdx_ + 1) % kPanelCurveCount;
            saveConfig();
            refresh();
            break;
        case Action::EnterPlugins:
            if (plugins_) plugins_->rescan();
            section_ = kPluginsSection;
            selected_ = 0;
            refresh();
            break;
        case Action::OpenPlugin:
            pluginIdx_ = rows_[static_cast<size_t>(selected_)].data;
            pluginPage_ = 0;
            section_ = kPluginSection;
            selected_ = 0;
            refresh();
            break;
        case Action::OpenPluginUpdate:
            openPluginUpdate(pluginIdx_);
            break;
        case Action::TogglePluginEnabled:
            if (plugins_ && pluginIdx_ < static_cast<int>(plugins_->plugins().size())) {
                plugins_->setEnabled(pluginIdx_, !plugins_->plugins()[static_cast<size_t>(pluginIdx_)].enabled);
            }
            refresh();
            break;
        case Action::PluginSetting:
            if (plugins_) plugins_->activateSetting(pluginIdx_, rows_[static_cast<size_t>(selected_)].data);
            refresh();
            break;
        case Action::EditPluginText:
            editingPluginSetting_ = rows_[static_cast<size_t>(selected_)].data;
            break;
        case Action::PluginVaultGrant:
            if (plugins_ && pluginIdx_ < static_cast<int>(plugins_->plugins().size())) {
                plugins_->setVaultGrant(pluginIdx_, !plugins_->plugins()[static_cast<size_t>(pluginIdx_)].vaultGrant);
            }
            refresh();
            break;
        case Action::PluginRestart:
            if (plugins_) plugins_->restart(pluginIdx_);
            refresh();
            break;
        default:
            break;
    }
    return act;
}

SettingsMenu::Action SettingsMenu::activateSegment(int segment) {
    if (selected_ < 0 || selected_ >= static_cast<int>(rows_.size())) return Action::None;
    const Row& row = rows_[static_cast<std::size_t>(selected_)];
    if (!row.enabled) return Action::None;
    if (segment == 0 && row.action == Action::OpenPlugin) return pressPluginUpdate(row.data);  // its Update button
    const bool direct = row.kind == Kind::Segmented || ((row.kind == Kind::Choice || row.kind == Kind::Color) && row.steps > 1);
    if (!direct || segment < 0 || segment >= row.steps) return activate();
    if (row.action == Action::CycleDownloadDir) {
        // The options depend on the card being in: pick by name, not by stepping.
        const std::string opt = row.options[static_cast<std::size_t>(segment)];
        if (opt == "Other...") return Action::PickDownloadFolder;
        for (int i = 0; i < kDownloadDirCount; ++i) {
            if (opt == kDownloadDirs[i]) {
                downloadDirIdx_ = i;
                downloadCustom_.clear();
                saveConfig();
                refresh();
                return Action::CycleDownloadDir;
            }
        }
        return Action::None;
    }
    Action act = Action::None;
    // Each activation advances by one option; stop on the requested one.
    const int steps = row.steps;
    holdSaves_ = true;  // one write for the whole jump, not one per step
    stepping_ = true;   // (a picker row: change it, no dialog)
    for (int guard = 0; guard < steps + 1; ++guard) {
        if (selected_ < 0 || selected_ >= static_cast<int>(rows_.size())) break;
        if (rows_[static_cast<std::size_t>(selected_)].stepIdx == segment) break;
        act = activate();
    }
    stepping_ = false;
    holdSaves_ = false;
    saveConfig();
    return act;
}

// Which choices open the picker dialog (settings_picker.hpp): more than 4 options, options that each
// have an explanation, or option names wider than their pill at the Text Size in use (a slider: a
// step name wider than the value's room even at Caption). The list pages have their own layout.
void SettingsMenu::applyPickers() {
    if (compactPage()) return;
    const float well = !rows_.empty() && !rows_[0].group.empty() ? settings_layout::kWellHalfW : settings_picker::kWellHalfW;
    const float ts = uiTextScale();
    settings_picker::Measure value, caption;
    if (measure_) {
        value = [&](const std::string& t) { return measure_(kMeasureSecondary, ts, t); };
        caption = [&](const std::string& t) { return measure_(kMeasureCaption, ts, t); };
    }
    for (Row& r : rows_) {
        if (r.kind == Kind::Segmented && !r.options.empty()) {
            r.picker = settings_picker::segmentedNeedsPicker(r.options, !r.optionNotes.empty(), value, well, ts) !=
                       settings_picker::Reason::None;
        } else if (r.kind == Kind::Choice && r.steps > 1 && static_cast<int>(r.options.size()) == r.steps) {
            r.picker = settings_picker::sliderNeedsPicker(r.options, caption) != settings_picker::Reason::None;
        }
    }
}

SettingsMenu::Action SettingsMenu::pickOption(Action rowAction, int option) {
    for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
        const Row& r = rows_[static_cast<std::size_t>(i)];
        if (r.action != rowAction || !r.enabled || option < 0 || option >= r.steps) continue;
        selected_ = i;
        if (r.stepIdx == option) return Action::None;  // already the one in use
        return activateSegment(option);
    }
    return Action::None;
}

float SettingsMenu::uiOpacity() const {
    return kUiOpacityValues[uiOpacityIdx_ % kUiOpacityCount];
}

float SettingsMenu::panelCurve() const {
    return kPanelCurveValues[panelCurveIdx_ % kPanelCurveCount];
}

void SettingsMenu::setStreams(
    const std::vector<std::pair<int, std::string>>& video,
    const std::vector<std::pair<int, std::string>>& audio, int currentVideo,
    int currentAudio) {
    videoStreams_ = video;
    audioStreams_ = audio;
    videoSel_ = 0;
    for (std::size_t i = 0; i < video.size(); ++i)
        if (video[i].first == currentVideo) videoSel_ = static_cast<int>(i);
    audioSel_ = 0;
    for (std::size_t i = 0; i < audio.size(); ++i)
        if (audio[i].first == currentAudio) audioSel_ = static_cast<int>(i);
    if (open_) refresh();
}

int SettingsMenu::selectedVideoStream() const {
    return (videoSel_ >= 0 && videoSel_ < static_cast<int>(videoStreams_.size()))
               ? videoStreams_[videoSel_].first
               : -1;
}

int SettingsMenu::selectedAudioStream() const {
    return (audioSel_ >= 0 && audioSel_ < static_cast<int>(audioStreams_.size()))
               ? audioStreams_[audioSel_].first
               : -1;
}

void SettingsMenu::setSelectedVideoStream(int containerIndex) {
    for (std::size_t i = 0; i < videoStreams_.size(); ++i) {
        if (videoStreams_[i].first == containerIndex) {
            videoSel_ = static_cast<int>(i);
            break;
        }
    }
    if (open_) refresh();
}

void SettingsMenu::setSelectedAudioStream(int containerIndex) {
    for (std::size_t i = 0; i < audioStreams_.size(); ++i) {
        if (audioStreams_[i].first == containerIndex) {
            audioSel_ = static_cast<int>(i);
            break;
        }
    }
    if (open_) refresh();
}

namespace {
constexpr int kSlideshowSeconds[4] = {3, 5, 10, 20};
}

int SettingsMenu::slideshowIntervalSec() const { return kSlideshowSeconds[slideshowIntervalIdx_ % 4]; }

void SettingsMenu::setSlideshowIntervalSec(int sec) {
    const int idx = sec <= 3 ? 0 : sec <= 5 ? 1 : sec <= 10 ? 2 : 3;
    if (idx == slideshowIntervalIdx_) return;
    slideshowIntervalIdx_ = idx;
    saveConfig();
}

void SettingsMenu::setSlideshowGifLoop(bool on) {
    if (on == slideshowGifLoop_) return;
    slideshowGifLoop_ = on;
    saveConfig();
    if (isOpen()) refresh();  // (the settings page, if it is showing, follows the dock's pill)
}

#ifdef PIXELVR_ENABLE_DEPTH3D
void SettingsMenu::setDepth3dEnabled(bool on) {
    const bool changed = (on != depth3dEnabled()) || depth3dSessionForceOn_;
    depth3dSessionForceOn_ = false;
    depth3dEnabled_ = on;
    if (!changed) return;
    saveConfig();
    if (isOpen()) refresh();
}

void SettingsMenu::setDepth3dPicturesEnabled(bool on) {
    if (on == depth3dPicturesEnabled_) return;
    depth3dPicturesEnabled_ = on;
    saveConfig();
    if (isOpen()) refresh();
}

Depth3DParams SettingsMenu::depth3dParams() const {
    Depth3DParams p = depth3dParams_;
    if (depth3dSessionStrength_ >= 0.0f) {
        p.strength = depth3dSessionStrength_;
    }
    return depth3dClampParams(p);
}

void SettingsMenu::setDepth3dParams(const Depth3DParams& p) {
    depth3dSessionStrength_ = -1.0f;
    depth3dParams_ = depth3dClampParams(p);
    saveConfig();
    if (isOpen()) refresh();
}

bool SettingsMenu::setDepth3dSliderStep(int sliderIdx, int stepIdx, bool saveNow) {
    if (sliderIdx < 0 || sliderIdx >= kDepth3DSliderCount) return false;
    const Depth3DSliderSpec& spec = depth3dSliderSpec(sliderIdx);
    const int clampedStep = std::clamp(stepIdx, 0, spec.count - 1);
    const float nextVal = spec.values[clampedStep];
    const bool isStrength = (sliderIdx == static_cast<int>(Depth3DSliderId::Strength));
    const float curVal = depth3dSliderGetValue(depth3dParams(), sliderIdx);
    const bool clearingSession = isStrength && depth3dSessionStrength_ >= 0.0f;
    if (std::fabs(curVal - nextVal) <= 1e-6f && !clearingSession) return false;
    if (isStrength) depth3dSessionStrength_ = -1.0f;
    depth3dSliderSetValue(depth3dParams_, sliderIdx, nextVal);
    depth3dParams_ = depth3dClampParams(depth3dParams_);
    if (saveNow) saveConfig();
    if (isOpen()) refresh();
    return true;
}

void SettingsMenu::setDepth3dSessionOverrides(bool forceOn, float strengthOverride) {
    depth3dSessionForceOn_ = forceOn;
    depth3dSessionStrength_ = (strengthOverride >= 0.0f && std::isfinite(strengthOverride))
                                  ? std::clamp(strengthOverride, 0.0f, kDepth3DMaxStrength)
                                  : -1.0f;
    if (isOpen() && (section_ == 0 || section_ == kDepth3DSection)) refresh();
}

void SettingsMenu::resetDepth3DDefaults() {
    depth3dSessionStrength_ = -1.0f;
    depth3dParams_ = Depth3DParams{};
    saveConfig();
    refresh();
    status_ = "2D to 3D tuning reset to defaults.";
}

bool SettingsMenu::onResettableDepth3DRow() const {
    if (section_ != kDepth3DSection || railFocus_) return false;
    if (selected_ < 0 || selected_ >= static_cast<int>(rows_.size())) return false;
    switch (rows_[static_cast<std::size_t>(selected_)].action) {
        case Action::CycleDepth3DStrength:
        case Action::CycleDepth3DPlane:
        case Action::CycleDepth3DNearCap:
        case Action::CycleDepth3DFarCap:
        case Action::CycleDepth3DSmoothing:
        case Action::CycleDepth3DEdgeGuard:
            return true;
        default:
            return false;
    }
}

bool SettingsMenu::resetSelectedDepth3DRow() {
    if (!onResettableDepth3DRow()) return false;
    const Action act = rows_[static_cast<std::size_t>(selected_)].action;
    std::string msg;
    switch (act) {
        case Action::CycleDepth3DStrength:
            depth3dSessionStrength_ = -1.0f;
            depth3dParams_.strength = kDepth3DDefaultStrength;
            msg = "Depth reset to default (0.30).";
            break;
        case Action::CycleDepth3DPlane:
            depth3dParams_.zeroPlane = kDepth3DDefaultZeroPlane;
            msg = "Screen distance reset to default (35% front).";
            break;
        case Action::CycleDepth3DNearCap:
            depth3dParams_.maxNearUv = kDepth3DDefaultMaxNearUv;
            msg = "Pop-out limit reset to default (0.15%).";
            break;
        case Action::CycleDepth3DFarCap:
            depth3dParams_.maxFarUv = kDepth3DDefaultMaxFarUv;
            msg = "Background depth reset to default (0.40%).";
            break;
        case Action::CycleDepth3DSmoothing:
            depth3dParams_.smoothing = kDepth3DDefaultSmoothing;
            msg = "Smoothness reset to default (Smooth).";
            break;
        case Action::CycleDepth3DEdgeGuard:
            depth3dParams_.edgeGuard = kDepth3DDefaultEdgeGuard;
            msg = "Edge softness reset to default (Strong).";
            break;
        default:
            return false;
    }
    saveConfig();
    refresh();
    status_ = msg;
    return true;
}

const char* SettingsMenu::depth3dNoModelNote() const {
    return depth3dUserModel_ ? kDepth3DUserModelBad : kDepth3DNoModel;
}

void SettingsMenu::setDepth3dModelPresent(bool present, bool userModel) {
    if (depth3dModelPresent_ == present && depth3dUserModel_ == userModel) return;
    depth3dModelPresent_ = present;
    depth3dUserModel_ = userModel;
    if (isOpen() && (section_ == 0 || section_ == kDepth3DSection)) refresh();
}
#endif

std::string SettingsMenu::audioLanguage() const {
    return kLangCodes[audioLangIdx_ % kLangCount];
}

std::string SettingsMenu::subtitleLanguage() const {
    return kSubtitleLanguages[subLangIdx_ % kSubtitleLanguageCount].code;
}

void SettingsMenu::setControlsInfo(std::vector<std::pair<std::string, std::string>> info,
                                   std::string notice) {
    // Re-read about once a second: rebuild the rows only when something changed.
    if (info == controlsInfo_ && notice == controlsNotice_) return;
    controlsInfo_ = std::move(info);
    controlsNotice_ = std::move(notice);
    if (open_ && showingButtons()) {
        const int sel = selected_;
        refresh();
        setSelected(sel);
    }
}

bool SettingsMenu::turnButtonsPage(int delta, bool wrap) {
    if (section_ == kPluginSection && pluginPages_ > 1 && delta != 0) {
        int page = pluginPage_ + delta;
        if (wrap) page = ((page % pluginPages_) + pluginPages_) % pluginPages_;
        else if (page < 0 || page >= pluginPages_) return false;
        pluginPage_ = page;
        selected_ = 0;
        refresh();
        return true;
    }
    if (listPages_ > 1 && delta != 0 && section_ != kPluginSection && !showingButtons()) {
        int page = listPage_ + delta;
        if (wrap) page = ((page % listPages_) + listPages_) % listPages_;
        else if (page < 0 || page >= listPages_) return false;
        listPage_ = page;
        selected_ = 0;
        refresh();
        return true;
    }
    if (!showingButtons() || delta == 0) return false;
    const int n = buttonsPages();
    int page = section_ - kButtonsSection + delta;
    if (wrap) {
        page = ((page % n) + n) % n;
    } else if (page < 0 || page >= n) {
        return false;
    }
    if (page == section_ - kButtonsSection) return false;
    section_ = kButtonsSection + page;
    selected_ = 0;
    refresh();
    return true;
}

// Colour picker pages. The markers (hue, saturation, brightness) are kept as the user set them;
// the colour the UI uses is the one they give, brightened when it would be too dark on the panels.
void SettingsMenu::pickerLoad() {
    const int t = colorPickerTarget();
    if (t < 0) return;
    float c[3];
    uicolor::toFloat(t == 1 ? uiAccentRgb_ : uiTextRgb_, c);
    uicolor::rgbToHsv(c, pickH_, pickS_, pickV_);  // (a grey keeps the hue the strip was on)
    pickAdjusted_ = false;
}

void SettingsMenu::pickerApply() {
    const int t = colorPickerTarget();
    if (t < 0) return;
    float c[3];
    uicolor::hsvToRgb(pickH_, pickS_, pickV_, c);
    const uint32_t picked = uicolor::fromFloat(c);
    const uint32_t used = uicolor::usable(t == 1, picked);
    pickAdjusted_ = used != picked;
    uint32_t& dst = t == 1 ? uiAccentRgb_ : uiTextRgb_;
    if (dst != used) pickDirty_ = true;
    dst = used;
}

void SettingsMenu::pickerSetHue(float h) {
    pickH_ = std::clamp(h, 0.0f, 1.0f);
    pickerApply();
}

void SettingsMenu::pickerSetSatVal(float s, float v) {
    pickS_ = std::clamp(s, 0.0f, 1.0f);
    pickV_ = std::clamp(v, 0.0f, 1.0f);
    pickerApply();
}

void SettingsMenu::pickerCommit() {
    if (!pickDirty_) return;
    pickDirty_ = false;
    saveConfig();
}

void SettingsMenu::pickerPickSwatch(int i) {
    const int t = colorPickerTarget();
    if (t < 0 || i < 0 || i >= uicolor::kSwatchCount) return;
    (t == 1 ? uiAccentRgb_ : uiTextRgb_) = uicolor::swatches(t == 1)[i].rgb;
    pickerLoad();
    pickDirty_ = true;
    pickerCommit();
}

void SettingsMenu::pickerReset() { pickerPickSwatch(colorPickerTarget() == 1 ? 4 : 0); }  // Crimson Red / Pure White

void SettingsMenu::close() {
    open_ = false;
    message_.clear();
    pickerCommit();
    // A combo recording only makes sense on the Vault page: leaving Settings by
    // any route (Main Menu, a rail tab, a web shortcut) cancels it, so later face
    // presses during playback are never saved as a new unlock combo.
    if (VaultManager::instance().isRecordingCombo()) VaultManager::instance().cancelRecordingCombo();
}

void SettingsMenu::setButtonLabels(bool on) {
    if (buttonLabels_ == on) return;
    buttonLabels_ = on;
    saveConfig();
    refresh();
}

void SettingsMenu::openButtons() {
    open_ = true;
    section_ = kButtonsSection;
    selected_ = 0;
    refresh();
}

void SettingsMenu::ensureShortcuts() {
    if (!shortcuts_.empty()) {
        // A saved list: built-in shortcuts added since it was saved are appended once, switched off
        // (not when the user already made one for the same address or name).
        if (shortcutDefaultsSeen_ >= kRailShortcutCount) return;
        auto lower = [](std::string t) {
            for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return t;
        };
        for (int i = std::max(0, shortcutDefaultsSeen_); i < kRailShortcutCount; ++i) {
            const std::string host = std::string(kRailShortcuts[i].url).substr(std::string(kRailShortcuts[i].url).find("://") == std::string::npos
                                                                                   ? 0 : std::string(kRailShortcuts[i].url).find("://") + 3);
            bool have = false;
            for (const Shortcut& sc : shortcuts_) {
                have = have || lower(sc.name) == lower(kRailShortcuts[i].name) ||
                       (!host.empty() && lower(sc.url).find(lower(host)) != std::string::npos);
            }
            if (!have && shortcuts_.size() < static_cast<size_t>(kMaxShortcuts)) {
                shortcuts_.push_back({kRailShortcuts[i].name, kRailShortcuts[i].url, kRailShortcuts[i].kiosk, false});
            }
        }
        shortcutDefaultsSeen_ = kRailShortcutCount;
        saveConfig();
        return;
    }
    shortcutDefaultsSeen_ = kRailShortcutCount;
    // First start with the shortcut list: the built-in services, with the old rail choice
    // (rail_shortcuts bits) and the old Jellyfin address carried over.
    for (int i = 0; i < kRailShortcutCount; ++i) {
        Shortcut sc{kRailShortcuts[i].name, kRailShortcuts[i].url, kRailShortcuts[i].kiosk,
                    ((railShortcutMask_ >> i) & 1) != 0};
        if (sc.url.empty() && sc.name == "Jellyfin" && !legacyJellyfinUrl_.empty()) sc.url = legacyJellyfinUrl_ + "/web/";
        shortcuts_.push_back(sc);
    }
}

void SettingsMenu::setShortcutName(int idx, const std::string& in) {
    if (idx < 0 || idx >= static_cast<int>(shortcuts_.size())) return;
    std::string name;
    for (const char c : in) {
        if (c != '|' && static_cast<unsigned char>(c) >= 0x20) name += c;  // one line, no field separator
    }
    while (!name.empty() && name.back() == ' ') name.pop_back();
    while (!name.empty() && name.front() == ' ') name.erase(0, 1);
    if (name.empty()) return;
    shortcuts_[static_cast<size_t>(idx)].name = name.substr(0, 40);
    saveConfig();
    refresh();
}

void SettingsMenu::setShortcutUrl(int idx, const std::string& in) {
    if (idx < 0 || idx >= static_cast<int>(shortcuts_.size())) return;
    // "192.168.1.10:8096" -> "http://192.168.1.10:8096"; a Jellyfin server opens at /web/.
    std::string url;
    for (const char c : in) {
        if (c != '|' && c != ' ' && static_cast<unsigned char>(c) >= 0x20) url += c;
    }
    if (!url.empty() && url.find("://") == std::string::npos) url = "http://" + url;
    Shortcut& sc = shortcuts_[static_cast<size_t>(idx)];
    if (sc.name == "Jellyfin" && !url.empty() && url.find("/web") == std::string::npos) {
        while (!url.empty() && url.back() == '/') url.pop_back();
        url += "/web/";
    }
    sc.url = url;
    saveConfig();
    refresh();
}

void SettingsMenu::shortcutToggle(int idx) {
    if (idx < 0 || idx >= static_cast<int>(shortcuts_.size())) return;
    shortcuts_[static_cast<size_t>(idx)].onRail ^= true;
    saveConfig();
    refresh();
}

void SettingsMenu::shortcutMove(int from, int to) {
    const int n = static_cast<int>(shortcuts_.size());
    if (from < 0 || from >= n || to < 0 || to >= n || from == to) return;
    const Shortcut moved = shortcuts_[static_cast<size_t>(from)];
    shortcuts_.erase(shortcuts_.begin() + from);
    shortcuts_.insert(shortcuts_.begin() + to, moved);
    deleteArmedIdx_ = -1;
    selected_ = to;
    saveConfig();
    refresh();
}

bool SettingsMenu::shortcutDelete(int idx) {
    if (idx < 0 || idx >= static_cast<int>(shortcuts_.size())) return false;
    // (The app asked in the shared confirm dialog first.)
    const bool fromItsPage = section_ == 17;
    if (fromItsPage) section_ = 22;  // from the shortcut's own page: back to the list
    const std::string removed = "Removed \"" + shortcuts_[static_cast<size_t>(idx)].name + "\".";
    shortcuts_.erase(shortcuts_.begin() + idx);
    deleteArmedIdx_ = -1;
    saveConfig();
    // The neighbour takes the selection (the row that was selected on the other page is gone).
    if (fromItsPage) selected_ = std::clamp(idx, 0, std::max(0, static_cast<int>(shortcuts_.size()) - 1));
    refresh();
    status_ = removed;  // (refresh() puts the page hint there)
    return true;
}

void SettingsMenu::shortcutEdit(int idx) {
    if (idx < 0 || idx >= static_cast<int>(shortcuts_.size())) return;
    shortcutIdx_ = idx;
    deleteArmedIdx_ = -1;
    section_ = 17;
    selected_ = 0;
    refresh();
}

void SettingsMenu::showPluginNotice(const std::string& n) {
    pluginNotice_ = n;
    pluginNoticeUntil_ = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    if (open_ && onPluginPage()) refresh();
}

void SettingsMenu::openPluginStore() {
    section_ = kStoreSection;
    selected_ = 0;
    if (repo_) repo_->refresh(true);
    refresh();
}

void SettingsMenu::openPluginUpdate(int i) {
    if (!plugins_ || i < 0 || i >= static_cast<int>(plugins_->plugins().size())) return;
    pluginIdx_ = i;  // (Back leads to its page)
    storeId_ = plugins_->plugins()[static_cast<size_t>(i)].id;
    storeUpdate_ = true;
    section_ = kStoreItemSection;
    selected_ = 0;
    refresh();
}

void SettingsMenu::pluginToggle(int i) {
    if (!plugins_ || i < 0 || i >= static_cast<int>(plugins_->plugins().size())) return;
    plugins_->setEnabled(i, !plugins_->plugins()[static_cast<size_t>(i)].enabled);
    refresh();
}

void SettingsMenu::pluginEdit(int i) {
    if (!plugins_ || i < 0 || i >= static_cast<int>(plugins_->plugins().size())) return;
    pluginIdx_ = i;
    pluginPage_ = 0;
    pluginRemoveArmed_ = -1;
    section_ = kPluginSection;
    selected_ = 0;
    refresh();
}

bool SettingsMenu::pluginRemoveArmed(int i) {
    if (pluginRemoveArmed_ == i && std::chrono::steady_clock::now() < pluginRemoveUntil_) {
        pluginRemoveArmed_ = -1;
        return true;
    }
    pluginRemoveArmed_ = i;
    pluginRemoveUntil_ = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    refresh();
    return false;
}

void SettingsMenu::tickPlugins() {
    if (pluginRemoveArmed_ >= 0 && std::chrono::steady_clock::now() >= pluginRemoveUntil_) {
        pluginRemoveArmed_ = -1;
        if (section_ == kPluginsSection) refresh();
    }
}

void SettingsMenu::tickShortcuts() {
    if (deleteArmedIdx_ >= 0 && std::chrono::steady_clock::now() >= deleteArmedUntil_) {
        deleteArmedIdx_ = -1;
        if (section_ == 22 || section_ == 17) refresh();
    }
}

void SettingsMenu::openShortcutsPage(const std::string& hintText) {
    section_ = 22;
    selected_ = 0;
    open_ = true;
    refresh();
    if (!hintText.empty()) status_ = hintText;
}

std::vector<SettingsMenu::RailShortcut> SettingsMenu::railShortcuts() const {
    std::vector<RailShortcut> out;
    for (size_t i = 0; i < shortcuts_.size() && out.size() < static_cast<size_t>(kMaxRailShortcuts); ++i) {
        const Shortcut& sc = shortcuts_[i];
        if (sc.onRail) out.push_back({static_cast<int>(i), sc.name, sc.url, sc.kiosk});
    }
    return out;
}

void SettingsMenu::setCustomDownloadDir(const std::string& dir) {
    downloadCustom_ = dir;
    saveConfig();
    refresh();
}

std::string SettingsMenu::downloadDir() const {
    if (!downloadCustom_.empty()) return downloadCustom_;
    const char* home = std::getenv("HOME");
    const std::string base = home ? home : ".";
    if (downloadDirIdx_ % kDownloadDirCount == 3) {
        const std::string card = sdCardMount();
        return card.empty() ? base + "/Downloads" : card + "/Downloads";  // card removed: the home Downloads
    }
    const char* d = kDownloadDirs[downloadDirIdx_ % kDownloadDirCount];
    return d[0] == '~' ? base + (d + 1) : std::string(d);
}

float SettingsMenu::screenCurvature() const {
    return kCurvatureValues[curvatureIdx_ % kCurvatureCount];
}

void SettingsMenu::setCurvatureIdx(int idx) {
    curvatureIdx_ = ((idx % kCurvatureCount) + kCurvatureCount) % kCurvatureCount;
    saveConfig();
    refresh();
}

float SettingsMenu::uiTextScale() const {
    return kUiTextScaleValues[uiTextScaleIdx_ % kUiTextScaleCount];
}

float SettingsMenu::uiDistance() const {
    return kUiDistanceValues[uiDistanceIdx_ % kUiDistanceCount];
}

float SettingsMenu::hoverHapticsStrength() const {
    return kHoverHapticsStrengthValues[hoverHapticsStrengthIdx_ % kHoverHapticsStrengthCount];
}

const char* SettingsMenu::hoverHapticsStrengthStr() const {
    return kHoverHapticsStrengthNames[hoverHapticsStrengthIdx_ % kHoverHapticsStrengthCount];
}

void SettingsMenu::setPassthroughOffered(bool offered, bool refused) {
    if (offered == passthroughOffered_ && refused == passthroughRefused_) return;
    passthroughOffered_ = offered;
    passthroughRefused_ = refused;
    if (open_) refresh();
}

float SettingsMenu::glowReach() const { return kGlowReachValues[glowReachIdx_ % kGlowReachCount]; }

float SettingsMenu::ambilightIntensity() const {
    return kAmbilightValues[ambilightIdx_ % kAmbilightCount];
}

const float* SettingsMenu::roomColor() const {
    static const float kRooms[4][3] = {
        {0.020f, 0.020f, 0.050f},  // Midnight (the original navy)
        {0.000f, 0.000f, 0.000f},  // Black: cinema, nothing else
        {0.036f, 0.040f, 0.046f},  // Slate: neutral grey
        {0.052f, 0.033f, 0.022f},  // Warm: dim amber
    };
    return kRooms[std::clamp(roomIdx_, 0, 3)];
}


// The defaults up to v1.24.0, for whoever comes from there: an update changes nothing for anyone.
void SettingsMenu::keepOldDefaults() {
    screenDistance_ = 4.0f;
    curvatureIdx_ = 0;
    uiAccentRgb_ = 0x40C7FF;
    silentScrub_ = silentZoom_ = silentRecenter_ = false;
    moveShowsUi_ = true;
    glowReachIdx_ = 3;
    slideshowIntervalIdx_ = 1;
#ifdef PIXELVR_ENABLE_DEPTH3D
    depth3dEnabled_ = false;
#endif
}

void SettingsMenu::loadConfig() {
    const std::string path = getConfigPath();
    std::ifstream file(path);
    if (!file.is_open()) {
        // (An earlier version wrote the file only once a setting was changed. What it left otherwise: the
        // SteamVR manifest of every start from Steam, written after this on a first start, and what was played.)
        const std::filesystem::path dir = std::filesystem::path(path).parent_path();
        for (const char* left : {"pixelvr.vrmanifest", "playback_state.tsv", "picture_orientation.tsv", "vault.conf",
                                 "smb_shares.json", "bookmarks.json"}) {
            std::error_code ec;
            if (!std::filesystem::exists(dir / left, ec)) continue;
            keepOldDefaults();
            break;
        }
        firstStart_ = true;
        return;
    }
    keepOldDefaults();  // (for the keys the file does not have)
    std::string line;
    // Before the colour picker the two UI colours were saved as an index into five fixed colours.
    int oldTextColorIdx = -1, oldAccentColorIdx = -1;
    bool textRgbSeen = false, accentRgbSeen = false;
    auto readRgb = [](std::string v, bool accent, uint32_t& rgb) {
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
        uint32_t c = 0;
        if (!uicolor::parseHex(v, c)) return false;
        rgb = uicolor::usable(accent, c);  // also a hand-edited value stays readable
        return true;
    };
    bool panelStyleSeen = false;
    int oldOpacityIdx = -1;
    auto noteLegacyBinding = [this](bool custom) {
        legacyBindingsSeen_ = true;
        legacyBindingsCustom_ = legacyBindingsCustom_ || custom;
    };
    while (std::getline(file, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        // A malformed value (hand edit, truncated write) must not abort startup:
        // skip that key and keep its default.
        try {
            if (key == "projection") projectionMode_ = std::clamp(std::stoi(val), 0, 2);
            else if (key == "stereo") stereoMode_ = std::clamp(std::stoi(val), 0, 3);
            else if (key == "remove_bars") removeBlackBars_ = val != "0";
            else if (key == "draw_models") drawModels_ = (val == "1");
            else if (key == "button_labels") buttonLabels_ = (val == "1");
            else if (key == "show_stats") showStats_ = (val == "1");
            else if (key == "power_log") powerLog_ = (val == "1");
            else if (key == "detailed_logs") detailedLogs_ = (val == "1");
            else if (key == "distance") screenDistance_ = std::clamp(std::stof(val), kDistanceMin, 10.0f);
            // Old press-to-bind keys: buttons are assigned in SteamVR now, so
            // these are only read to tell the user custom choices were reset.
            // Defaults: play A (0), menu B (1), recenter Bumper (6; a saved
            // Grip 8 already meant the default), bookmarks stick click (7).
            else if (key == "bind_play_btn") noteLegacyBinding(std::stoi(val) != 0);
            else if (key == "bind_menu_btn") noteLegacyBinding(std::stoi(val) != 1);
            else if (key == "bind_recenter_btn") {
                const int b = std::stoi(val);
                noteLegacyBinding(b != 6 && b != 8);
            }
            else if (key == "bind_quick_path_btn") noteLegacyBinding(std::stoi(val) != 7);
            else if (key == "download_dir") downloadDirIdx_ = std::clamp(std::stoi(val), 0, kDownloadDirCount - 1);
            else if (key == "download_dir_custom") downloadCustom_ = val;
            else if (key == "rail_shortcuts") railShortcutMask_ = std::stoi(val) & ((1 << kRailShortcutCount) - 1);
            else if (key == "jellyfin_url") legacyJellyfinUrl_ = val;
            else if (key == "shortcut_defaults") shortcutDefaultsSeen_ = std::clamp(std::stoi(val), 0, kRailShortcutCount);
            else if (key == "shortcut") {  // onRail|kiosk|name|url
                const size_t a = val.find('|'), b = val.find('|', a + 1), c = val.find('|', b + 1);
                if (a != std::string::npos && b != std::string::npos && c != std::string::npos) {
                    shortcuts_.push_back({val.substr(b + 1, c - b - 1), val.substr(c + 1), val.substr(a + 1, b - a - 1) == "1",
                                          val.substr(0, a) == "1"});
                }
            }
            else if (key == "audio_lang") audioLangIdx_ = std::clamp(std::stoi(val), 0, kLangCount - 1);
            else if (key == "subtitle_mode") subtitleMode_ = std::clamp(std::stoi(val), 0, 2);
            else if (key == "slideshow_interval") {
                const int sec = std::stoi(val);
                slideshowIntervalIdx_ = sec <= 3 ? 0 : sec <= 5 ? 1 : sec <= 10 ? 2 : 3;
            } else if (key == "slideshow_gif_loop") slideshowGifLoop_ = (val == "1" || val == "true");
            else if (key == "slideshow_progress") slideshowProgress_ = (val == "1" || val == "true");
            else if (key == "subtitle_lang") {  // the language's code ("audio" = same as the audio track)
                subLangIdx_ = 0;
                for (int i = 1; i < kSubtitleLanguageCount; ++i) {
                    if (val == kSubtitleLanguages[i].code) subLangIdx_ = i;
                }
            }
            else if (key == "curvature") curvatureIdx_ = std::clamp(std::stoi(val), 0, kCurvatureCount - 1);
            else if (key == "ui_text_scale") uiTextScaleIdx_ = std::clamp(std::stoi(val), 0, kUiTextScaleCount - 1);
            else if (key == "ui_text_color") oldTextColorIdx = std::clamp(std::stoi(val), 0, uicolor::kSwatchCount - 1);
            else if (key == "ui_accent_color") oldAccentColorIdx = std::clamp(std::stoi(val), 0, uicolor::kSwatchCount - 1);
            else if (key == "ui_text_rgb") textRgbSeen = readRgb(val, false, uiTextRgb_) || textRgbSeen;
            else if (key == "ui_accent_rgb") accentRgbSeen = readRgb(val, true, uiAccentRgb_) || accentRgbSeen;
            else if (key == "ui_distance") uiDistanceIdx_ = std::clamp(std::stoi(val), 0, kUiDistanceCount - 1);
            else if (key == "ui_follow_mode") uiFollowMode_ = std::clamp(std::stoi(val), 0, 1);
            else if (key == "browser_view_mode") browserViewMode_ = std::clamp(std::stoi(val), 0, 2);
            else if (key == "list_show_format") listShowFormat_ = (val == "1" || val == "true");
            else if (key == "list_show_res") listShowRes_ = (val == "1" || val == "true");
            else if (key == "list_show_size") listShowSize_ = (val == "1" || val == "true");
            else if (key == "list_show_dur") listShowDuration_ = (val == "1" || val == "true");
            else if (key == "quick_path") quickPath_ = val;
            else if (key == "hover_haptics") hoverHapticsEnabled_ = (val == "1" || val == "true");
            else if (key == "hover_haptics_strength") hoverHapticsStrengthIdx_ = std::clamp(std::stoi(val), 0, kHoverHapticsStrengthCount - 1);
            else if (key == "ambilight") ambilightIdx_ = std::clamp(std::stoi(val), 0, kAmbilightCount - 1);
            else if (key == "ambilight_all") ambilightAllScreens_ = (val == "1");
            else if (key == "glow_reach") glowReachIdx_ = std::clamp(std::stoi(val), 0, kGlowReachCount - 1);
            else if (key == "laser_smoothing") laserSmoothing_ = std::clamp(std::stoi(val), 0, 3);
            else if (key == "room") roomIdx_ = std::clamp(std::stoi(val), 0, 3);
            else if (key == "passthrough") passthrough_ = (val == "1" || val == "true");
            else if (key == "passthrough_dimming") passthroughDim_ = passthrough::correctedDim(std::stoi(val));
            else if (key == "passthrough_button") passthroughButton_ = val != "0" && val != "false";
            else if (key == "passthrough_pause") passthroughPause_ = val != "0" && val != "false";
            else if (key == "passthrough_screens") passthroughScreens_ = passthrough::correctedScreens(std::stoi(val));
            else if (key == "passthrough_look_dimming") passthroughLookDim_ = passthrough::correctedDim(std::stoi(val));
            else if (key == "multi_screen") multiScreen_ = (val == "1" || val == "true");
            else if (key == "pause_on_removal") pauseOnRemoval_ = (val == "1" || val == "true");
            else if (key == "silent_scrub") silentScrub_ = (val == "1");
            else if (key == "silent_zoom") silentZoom_ = (val == "1");
            else if (key == "silent_recenter") silentRecenter_ = (val == "1");
            else if (key == "move_shows_ui") moveShowsUi_ = (val == "1");
            else if (key == "keyboard_layout") keyboardLayout_ = std::clamp(std::stoi(val), 0, 4);
            else if (key == "pause_livestreams") pauseLivestreams_ = (val == "1" || val == "true");
            else if (key == "soften_highlights") softHighlights_ = (val == "1");
            else if (key == "hdr_videos") hdrVideos_ = (val == "1");
            else if (key == "hdr_brightness") hdrBrightness_ = std::clamp(std::stoi(val), -1, 1);
            else if (key == "lyrics_online") lyricsOnline_ = (val == "1");
            else if (key == "private_browsing") privateBrowsing_ = (val == "1" || val == "true");
            else if (key == "vault_force_incognito") vaultForceIncognito_ = (val == "1" || val == "true");
            else if (key == "screen_numbers") screenNumbers_ = (val == "1");
            else if (key == "audio_follow") audioFollow_ = (val == "1" || val == "true");
            else if (key == "panel_style") {
                uiOpacityIdx_ = std::clamp(std::stoi(val), 0, kUiOpacityCount - 1);
                panelStyleSeen = true;
            } else if (key == "ui_opacity") oldOpacityIdx = std::stoi(val);  // before panel_style
            else if (key == "panel_curve") panelCurveIdx_ = std::clamp(std::stoi(val), 0, kPanelCurveCount - 1);
            else if (key == "browser_sort") browserSort_ = std::clamp(std::stoi(val), 0, 2);
            else if (key == "browser_sort_rev") browserSortRev_ = (val == "1");
            else if (key == "music_shuffle") musicShuffle_ = (val == "1" || val == "true");
            else if (key == "music_repeat") musicRepeat_ = std::clamp(std::stoi(val), 0, 2);
            else if (key == "music") musicOn_ = !(val == "0" || val == "false");  // (damaged: on)
            else if (key == "music_library_section") musicLibrarySection_ = std::clamp(std::stoi(val), -1, 4);
            else if (key == "music_album_sort") musicAlbumSort_ = std::clamp(std::stoi(val), 0, 2);
            else if (key == "music_playlist_sort") musicPlaylistSort_ = std::stoi(val) == 2 ? 2 : 0;
            else if (key == "music_panel_pin") musicPanelPin_ = (val == "1" || val == "true");
#ifdef PIXELVR_ENABLE_DEPTH3D
            else if (key == "depth3d_enabled") depth3dEnabled_ = (val == "1" || val == "true");
            else if (key == "depth3d_pictures_enabled") depth3dPicturesEnabled_ = (val == "1" || val == "true");
            else if (key == "depth3d_strength") depth3dParams_.strength = std::stof(val);
            else if (key == "depth3d_zero_plane") depth3dParams_.zeroPlane = std::stof(val);
            else if (key == "depth3d_near_cap") depth3dParams_.maxNearUv = std::stof(val);
            else if (key == "depth3d_far_cap") depth3dParams_.maxFarUv = std::stof(val);
            else if (key == "depth3d_smoothing") depth3dParams_.smoothing = std::stof(val);
            else if (key == "depth3d_edge_guard") depth3dParams_.edgeGuard = std::stof(val);
#endif
        } catch (const std::exception&) {
            PIXELVR_LOG_WARN("Ignoring malformed setting '%s' in %s", key.c_str(), path.c_str());
        }
    }
    // Older files had Panel Transparency (Solid / Frosted / Glass / Clear, the
    // translucent ones faked): keep an explicit Solid, everyone else gets
    // the new default Frosted.
    if (!panelStyleSeen) uiOpacityIdx_ = (oldOpacityIdx == 0) ? 0 : 1;
    // A file from before the picker: the saved choice becomes its colour (written as RGB from the next save on).
    if (!textRgbSeen && oldTextColorIdx >= 0) uiTextRgb_ = uicolor::kTextSwatches[oldTextColorIdx].rgb;
    if (!accentRgbSeen && oldAccentColorIdx >= 0) uiAccentRgb_ = uicolor::kAccentSwatches[oldAccentColorIdx].rgb;
#ifdef PIXELVR_ENABLE_DEPTH3D
    depth3dParams_ = depth3dClampParams(depth3dParams_);
#endif
    log::set_detailed(detailedLogs_);
    PIXELVR_LOG_INFO("Loaded settings from %s", path.c_str());
}

void SettingsMenu::saveConfig() const {
    if (holdSaves_ || benchNoSave_) return;
    const std::string path = getConfigPath();
    try {
        std::filesystem::path p(path);
        if (p.has_parent_path()) {
            std::filesystem::create_directories(p.parent_path());
        }
        std::ofstream file(path);
        if (file.is_open()) {
            file << "projection=" << projectionMode_ << "\n";
            file << "stereo=" << stereoMode_ << "\n";
            file << "remove_bars=" << (removeBlackBars_ ? 1 : 0) << "\n";
            file << "draw_models=" << (drawModels_ ? 1 : 0) << "\n";
            file << "button_labels=" << (buttonLabels_ ? 1 : 0) << "\n";
            file << "show_stats=" << (showStats_ ? 1 : 0) << "\n";
            file << "power_log=" << (powerLog_ ? 1 : 0) << "\n";
            file << "detailed_logs=" << (detailedLogs_ ? 1 : 0) << "\n";
            file << "distance=" << screenDistance_ << "\n";
            file << "download_dir=" << downloadDirIdx_ << "\n";
            if (!downloadCustom_.empty()) file << "download_dir_custom=" << downloadCustom_ << "\n";
            file << "rail_shortcuts=" << railShortcutMask_ << "\n";
            file << "shortcut_defaults=" << shortcutDefaultsSeen_ << "\n";
            for (const Shortcut& sc : shortcuts_) {
                file << "shortcut=" << (sc.onRail ? 1 : 0) << "|" << (sc.kiosk ? 1 : 0) << "|" << sc.name << "|" << sc.url << "\n";
            }
            file << "audio_lang=" << audioLangIdx_ << "\n";
            file << "subtitle_mode=" << subtitleMode_ << "\n";
            file << "slideshow_interval=" << kSlideshowSeconds[slideshowIntervalIdx_ % 4] << "\n";
            file << "slideshow_gif_loop=" << (slideshowGifLoop_ ? 1 : 0) << "\n";
            file << "slideshow_progress=" << (slideshowProgress_ ? 1 : 0) << "\n";
            file << "subtitle_lang=" << (subLangIdx_ > 0 ? subtitleLanguage() : std::string("audio")) << "\n";
            file << "curvature=" << curvatureIdx_ << "\n";
            file << "ui_text_scale=" << uiTextScaleIdx_ << "\n";
            file << "ui_text_rgb=" << uicolor::toHex(uiTextRgb_) << "\n";
            file << "ui_accent_rgb=" << uicolor::toHex(uiAccentRgb_) << "\n";
            file << "ui_distance=" << uiDistanceIdx_ << "\n";
            file << "ui_follow_mode=" << uiFollowMode_ << "\n";
            file << "browser_view_mode=" << browserViewMode_ << "\n";
            file << "list_show_format=" << (listShowFormat_ ? 1 : 0) << "\n";
            file << "list_show_res=" << (listShowRes_ ? 1 : 0) << "\n";
            file << "list_show_size=" << (listShowSize_ ? 1 : 0) << "\n";
            file << "list_show_dur=" << (listShowDuration_ ? 1 : 0) << "\n";
            file << "hover_haptics=" << (hoverHapticsEnabled_ ? 1 : 0) << "\n";
            file << "hover_haptics_strength=" << hoverHapticsStrengthIdx_ << "\n";
            file << "ambilight=" << ambilightIdx_ << "\n";
            file << "ambilight_all=" << (ambilightAllScreens_ ? 1 : 0) << "\n";
            file << "glow_reach=" << glowReachIdx_ << "\n";
            file << "laser_smoothing=" << laserSmoothing_ << "\n";
            file << "room=" << roomIdx_ << "\n";
            file << "passthrough=" << (passthrough_ ? 1 : 0) << "\n";
            file << "passthrough_dimming=" << passthroughDim_ << "\n";
            file << "passthrough_button=" << (passthroughButton_ ? 1 : 0) << "\n";
            file << "passthrough_pause=" << (passthroughPause_ ? 1 : 0) << "\n";
            file << "passthrough_screens=" << passthroughScreens_ << "\n";
            file << "passthrough_look_dimming=" << passthroughLookDim_ << "\n";
            file << "panel_curve=" << panelCurveIdx_ << "\n";
            file << "panel_style=" << uiOpacityIdx_ << "\n";
            file << "multi_screen=" << (multiScreen_ ? 1 : 0) << "\n";
            file << "pause_on_removal=" << (pauseOnRemoval_ ? 1 : 0) << "\n";
            file << "silent_scrub=" << (silentScrub_ ? 1 : 0) << "\n";
            file << "silent_zoom=" << (silentZoom_ ? 1 : 0) << "\n";
            file << "silent_recenter=" << (silentRecenter_ ? 1 : 0) << "\n";
            file << "move_shows_ui=" << (moveShowsUi_ ? 1 : 0) << "\n";
            file << "keyboard_layout=" << keyboardLayout_ << "\n";
            file << "pause_livestreams=" << (pauseLivestreams_ ? 1 : 0) << "\n";
            file << "soften_highlights=" << (softHighlights_ ? 1 : 0) << "\n";
            file << "hdr_videos=" << (hdrVideos_ ? 1 : 0) << "\n";
            file << "hdr_brightness=" << hdrBrightness_ << "\n";
            file << "lyrics_online=" << (lyricsOnline_ ? 1 : 0) << "\n";
            file << "private_browsing=" << (privateBrowsing_ ? 1 : 0) << "\n";
            file << "vault_force_incognito=" << (vaultForceIncognito_ ? 1 : 0) << "\n";
            file << "screen_numbers=" << (screenNumbers_ ? 1 : 0) << "\n";
            file << "audio_follow=" << (audioFollow_ ? 1 : 0) << "\n";
            file << "browser_sort=" << browserSort_ << "\n";
            file << "browser_sort_rev=" << (browserSortRev_ ? 1 : 0) << "\n";
            file << "music_shuffle=" << (musicShuffle_ ? 1 : 0) << "\n";
            file << "music_repeat=" << musicRepeat_ << "\n";
            file << "music=" << (musicOn_ ? 1 : 0) << "\n";
            if (musicLibraryAvailable()) {
                file << "music_library_section=" << musicLibrarySection_ << "\n";
                file << "music_album_sort=" << musicAlbumSort_ << "\n";
                file << "music_playlist_sort=" << musicPlaylistSort_ << "\n";
            }
            file << "music_panel_pin=" << (musicPanelPin_ ? 1 : 0) << "\n";
#ifdef PIXELVR_ENABLE_DEPTH3D
            file << "depth3d_enabled=" << (depth3dEnabled_ ? 1 : 0) << "\n";
            file << "depth3d_pictures_enabled=" << (depth3dPicturesEnabled_ ? 1 : 0) << "\n";
            file << "depth3d_strength=" << depth3dParams_.strength << "\n";
            file << "depth3d_zero_plane=" << depth3dParams_.zeroPlane << "\n";
            file << "depth3d_near_cap=" << depth3dParams_.maxNearUv << "\n";
            file << "depth3d_far_cap=" << depth3dParams_.maxFarUv << "\n";
            file << "depth3d_smoothing=" << depth3dParams_.smoothing << "\n";
            file << "depth3d_edge_guard=" << depth3dParams_.edgeGuard << "\n";
#endif
            if (!quickPath_.empty()) {
                file << "quick_path=" << quickPath_ << "\n";
            }
        }
    } catch (const std::exception& e) {
        PIXELVR_LOG_WARN("Could not save settings: %s", e.what());
    }
}

// ---------------------------------------------------------------------------
// Settings with the controller's buttons alone: Up / Down walk the rows and onto the section list
// on the rail, Left / Right change the selected value, A presses, B goes back one level.

int SettingsMenu::railSectionCount() const {
    return settings_layout::kSectionCount - (VaultManager::instance().isUnlocked() ? 0 : 1);
}

int SettingsMenu::railPosOf(int s) const {
    while (parentOf(s) >= 0) s = parentOf(s);
    const auto it = std::find(std::begin(kRailSections), std::end(kRailSections), s);
    return it == std::end(kRailSections) ? 0 : static_cast<int>(it - std::begin(kRailSections));
}

void SettingsMenu::openRailSection(int pos) {
    railFocus_ = false;
    pickerRelease();
    pickerCommit();  // (leaving a colour picker keeps the colour)
    if (pos < 0 || pos >= railSectionCount()) return;
    if (kRailSections[pos] == kPluginsLogsSection && plugins_) plugins_->rescan();
    setSection(kRailSections[pos]);
}

void SettingsMenu::enterRail() {
    railFocus_ = true;
    railFocusPos_ = std::clamp(railPos(), 0, railSectionCount() - 1);
}

void SettingsMenu::focusRail(int pos) {
    railFocus_ = true;
    railFocusPos_ = std::clamp(pos, 0, railSectionCount() - 1);
    railExit_ = kRailExitNone;
}

bool SettingsMenu::pressRail() {
    if (!railFocus_) return false;
    const int pos = std::clamp(railFocusPos_, 0, railSectionCount() - 1);
    railFocus_ = false;
    if (pos == railPos() && parentSection() < 0) return true;  // the page shown: back onto its rows
    openRailSection(pos);
    return true;
}

void SettingsMenu::notePointer(int hovered) {
    if (hovered >= 0 && hovered != lastPointerRow_) railFocus_ = false;
    lastPointerRow_ = hovered;
}

void SettingsMenu::navUpDown(int d) {
    if (d == 0) return;
    if (railFocus_) {
        const int to = railFocusPos_ + d;
        if (to < 0) railExit_ = kRailExitUp;  // above the first section: the hub's tabs
        else if (to >= railSectionCount()) railExit_ = kRailExitDown;  // below the last: Lock Vault
        else railFocusPos_ = to;
        return;
    }
    if (colorPickerTarget() >= 0) {
        pickerNav(0, d);
        return;
    }
    if (showingButtons() || rows_.empty()) {  // a read-only table: nothing to select there
        if (d < 0) enterRail();
        return;
    }
    if (compactPage()) {
        const int before = selected_;
        move(d);  // (the lines that can act)
        if (selected_ == before && d < 0) enterRail();
        return;
    }
    if (selected_ + d < 0) {
        enterRail();
        return;
    }
    setSelected(selected_ + d);  // reading order, across the groups
}

SettingsMenu::Action SettingsMenu::navLeftRight(int d, bool& changed) {
    changed = false;
    if (d == 0) return Action::None;
    if (railFocus_) {
        if (d > 0) pressRail();
        else railExit_ = kRailExitLeft;  // the edge of Settings: the hub's tabs (App::settingsButtons)
        return Action::None;
    }
    if (colorPickerTarget() >= 0) {
        pickerNav(d, 0);
        return Action::None;
    }
    if (showingButtons()) {
        if (!turnButtonsPage(d, true) && d < 0) enterRail();
        return Action::None;
    }
    const int n = static_cast<int>(rows_.size());
    if (selected_ >= 0 && selected_ < n) {
        const Row& r = rows_[static_cast<std::size_t>(selected_)];
        const bool wantOn = d > 0;
        if (!r.enabled && (r.kind == Kind::Choice || r.kind == Kind::Segmented || r.kind == Kind::Toggle)) {
            return Action::None;  // (the status line says why it is off)
        }
        if (r.enabled && (r.kind == Kind::Choice || r.kind == Kind::Segmented) && r.steps > 1) {
            const int to = std::clamp(r.stepIdx + d, 0, r.steps - 1);
            if (to == r.stepIdx) return Action::None;  // at an end: it stays there
            changed = true;
            return activateSegment(to);
        }
        if (r.enabled && r.kind == Kind::Toggle) {  // Left = off, Right = on
            if ((r.stepIdx != 0) == wantOn) return Action::None;
            changed = true;
            return activate();
        }
        if (r.enabled && compactPage() && (r.kind == Kind::Shortcut || r.kind == Kind::PluginLine)) {
            // The line's on / off switch (on the rail / plugin running).
            if ((r.stepIdx != 0) == wantOn) return Action::None;
            const int idx = r.data;
            if (r.kind == Kind::Shortcut) shortcutToggle(idx);
            else pluginToggle(idx);
            changed = true;
            return Action::None;
        }
        if (r.enabled && compactPage() && !r.options.empty() && r.options[0] == "switch") {  // a plugin's switch
            if ((r.stepIdx != 0) == wantOn) return Action::None;
            changed = true;
            return activate();
        }
        if (r.kind == Kind::Button) {  // dialog buttons sit side by side
            for (int i = selected_ + d; i >= 0 && i < n && rows_[static_cast<std::size_t>(i)].kind == Kind::Button; i += d) {
                if (rows_[static_cast<std::size_t>(i)].enabled) {
                    selected_ = i;
                    return Action::None;
                }
            }
        }
    }
    if (turnButtonsPage(d, true)) return Action::None;  // a paged list
    if (d < 0) enterRail();
    return Action::None;
}

SettingsMenu::Action SettingsMenu::press() {
    if (selected_ >= 0 && selected_ < static_cast<int>(rows_.size())) {
        const Row& r = rows_[static_cast<std::size_t>(selected_)];
        if (r.picker) return activate();  // the dialog, whatever step it is on
        if (r.enabled && r.kind == Kind::Choice && r.steps > 1 && r.stepIdx >= r.steps - 1) {
            return Action::None;  // the top step: no jump back to the first (Left lowers it)
        }
    }
    return activate();
}

void SettingsMenu::fixListSelection() {
    const int n = static_cast<int>(rows_.size());
    if (!compactPage() || n == 0) return;
    auto ok = [&](int i) {
        const Row& r = rows_[static_cast<std::size_t>(i)];
        return r.enabled && r.kind != Kind::Paragraph;
    };
    if (selected_ >= 0 && selected_ < n && ok(selected_)) return;
    // A dialog page (text, buttons below it) starts on its last button (Back), so a quick second
    // press never starts the main action (Install, Move Vault); a list on its first line.
    bool dialog = false;
    for (const Row& r : rows_) dialog = dialog || r.kind == Kind::Button;
    for (int k = 0; k < n; ++k) {
        const int i = dialog ? n - 1 - k : k;
        if (ok(i)) {
            selected_ = i;
            return;
        }
    }
}

// Colour picker zones (the renderer's): 0..4 suggested colours (a column on the right), 5 the
// square, 6 the hue strip, 7 Reset and 8 Back (below the column).
void SettingsMenu::pickerNav(int dx, int dy) {
    if (colorPickerTarget() < 0 || pickGrab_ >= 0) return;
    int z = pickFocus_;
    if (dy != 0) {
        if (z >= 0 && z < uicolor::kSwatchCount) {
            const int t = z + dy;
            if (t < 0) {
                enterRail();
                return;
            }
            z = t >= uicolor::kSwatchCount ? 7 : t;
        } else if (z == 7 || z == 8) {
            if (dy < 0) z = uicolor::kSwatchCount - 1;
        } else {  // the square or the strip
            if (dy < 0) {
                enterRail();
                return;
            }
            z = 7;
        }
    }
    if (dx != 0) {
        switch (z) {
            case 5:
                if (dx < 0) {
                    enterRail();
                    return;
                }
                z = 6;
                break;
            case 6: z = dx > 0 ? 0 : 5; break;
            case 7: z = dx > 0 ? 8 : 6; break;
            case 8:
                if (dx < 0) z = 7;
                break;
            default:  // a suggested colour
                if (dx < 0) z = 6;
                break;
        }
    }
    pickFocus_ = z;
}

bool SettingsMenu::pickerPress(int zone) {
    if (colorPickerTarget() < 0) return false;
    pickFocus_ = zone;
    if (zone == 5 || zone == 6) {  // the stick moves this marker now
        pickGrab_ = zone;
        pickNudgeAt_ = std::chrono::steady_clock::now();
        return false;
    }
    if (zone == 7) {
        pickerReset();
        return false;
    }
    if (zone == 8) {
        navigateBack();
        return true;
    }
    pickerPickSwatch(zone);
    return false;
}

void SettingsMenu::pickerNudge(float x, float y) {
    if (pickGrab_ < 0) return;
    if (colorPickerTarget() < 0) {
        pickGrab_ = -1;
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - pickNudgeAt_).count(), 0.0f, 0.1f);
    pickNudgeAt_ = now;
    auto dz = [](float v) { return std::fabs(v) < 0.15f ? 0.0f : v; };  // a resting stick does nothing
    constexpr float kRate = 0.5f;  // a full push crosses the square / strip in two seconds
    if (pickGrab_ == 6) {
        if (dz(y) != 0.0f) pickerSetHue(pickH_ - dz(y) * kRate * dt);  // the strip's top is hue 0
    } else if (dz(x) != 0.0f || dz(y) != 0.0f) {
        pickerSetSatVal(pickS_ + dz(x) * kRate * dt, pickV_ + dz(y) * kRate * dt);  // right: richer, up: brighter
    }
}

bool SettingsMenu::pickerRelease() {
    if (pickGrab_ < 0) return false;
    pickGrab_ = -1;
    pickerCommit();
    return true;
}

} // namespace pixelvr
