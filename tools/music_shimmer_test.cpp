// Shimmer of the maximized music player (headless, no OpenXR runtime, no headset): the real VulkanRenderer
// draws synthetic music views (no real titles, no files) through a stand-in XrContext on any Vulkan device
// (a software one will do: mesa's lavapipe), a small software compositor puts the eye image and the layers
// on a display grid as the headset does (one bilinear sample per display pixel), and the head turns by
// fractions of a pixel between frames. What should look the same in every frame then differs only by
// aliasing: the temporal standard deviation of each surface point's brightness (seen through the eye's own
// blur, a Gaussian of 0.9 display pixels) is the shimmer.
// Development tool, never released.
//
//   music_shimmer_test [--out <dir>] [--check] [--in-scene]
//   music_shimmer_test --dock <dir>
//   music_shimmer_test --stats <dir>
//   music_shimmer_test --library <dir>
//   music_shimmer_test --headers <dir>
//   music_shimmer_test --hub <dir>
//   music_shimmer_test --lookaround <dir>
//   music_shimmer_test --settings <dir>
//   music_shimmer_test --downloads <dir>
//   music_shimmer_test --pictures <dir> [<picture.ppm> <map.u16> <map width> <map height>]
//   music_shimmer_test --golden <dir>
//   music_shimmer_test --fisheye <dir>
//
// --pictures checks 2D to 3D on picture screens (the two eyes' images against the CPU reference warp, what is
// drawn when, portrait and big pictures, a clip in between) and writes both eyes of each case (.ppm); with a
// picture and its map (depth3d_test --still) also of that one.
// --stats checks the performance overlay over three screens (its own layers: in the same place as in the eye
// buffers for both eyes, on top, drawn only when the text changes, the fallbacks, the frame's layer count) and
// writes both eyes (.ppm).
// --lookaround checks the eye picture of the Passthrough Button (every screen in it at one opacity, over a
// transparent background, premultiplied; nothing left in a layer; the way in and out) with a flat, a curved, a
// letterboxed and a side-by-side video, 180, three screens, a music screen and a slideshow picture (2D to 3D too), and writes them before a made-up room (.ppm).
// --library writes pictures of the hub's Music tab: its pages with a made-up library, at several text sizes (.ppm).
// --headers writes pictures of the music controls' headers: the side panel's tabs, the maximized player's and the
// hub's Now Playing strip, at several text sizes and in the panel styles (.ppm).
// --hub checks the side panel beside the hub: where it is in every frame while the hub opens and closes, under
// dialogs and the keyboard, when it is redrawn, what the laser hits on it, on the strip and on the hub, flat and
// on the tightest Menu Curve; and writes pictures of the hub with the panel out, in and half way (.ppm).
// --settings checks the Settings pages at every Text Size, the vault locked and open: the laser finds every row,
// slider step and pill where the layout says and where they are drawn, and the section list; and writes pictures
// of the pages (.ppm). It works in a HOME of its own in <dir>.
// --downloads writes pictures of the Downloads list (a folder closed and open, its files in every state, at
// 90/105/140 % text), the Stop and Close Player questions, the pending-close note and the rail's power button
// (.ppm). It works in a HOME of its own in <dir>.
// --dock writes pictures of the dock's Now Playing strip and the side panel in their states (.ppm) and
// checks that the panel button is drawn where the layout says, and the drawer after the hub's closing animation.
// --bar <dir> measures the bar under a slideshow: its thickness and calm on screens of several sizes, the layer
// and the eye-buffer version alike (.ppm).
// --in-scene: composition layers off, everything is drawn into the eye buffers (the fallback).
// --out writes a crop of each case (.ppm). --check also tests how the player gets to the eyes (its own
// layer, redrawn only when something changed, one per screen, the in-scene fallback); without it the tool
// only measures, so the same file also builds against older sources for a comparison.
// --golden writes a hash and sample pixels of both eyes for the existing 360 / 180 formats (mono, side by
// side, top-bottom, swap, Focus, zoom, several head poses) with a fixed synthetic frame, so a run before
// and after a change can be diffed pixel for pixel. It uses only long-stable entry points and builds
// against older sources too.
// --fisheye checks the wide-angle formats (docs/VR_FISHEYE.md): fisheye circles of 180 / 190 / 200 / 220
// degrees and equirectangular front spans, mono / side by side / top-bottom, with swap, Focus, zoom,
// tilt, pan and a recenter. A synthetic frame whose luma encodes the direction (per eye, so the halves
// cannot mix) is rendered through the real sphere shader and compared, direction by direction, with the
// same frame rendered as the 360 equirectangular reference: inside the circle the two must agree within
// a few bytes, at the edge the soft edge must darken the last degree, outside it must be black, and the
// left eye must never show the right eye's picture. It also checks the 3D / VR Format dialog with all
// twelve rows at every Text Size (the laser hit-test for where the glass and the rows are, a render for
// that it is drawn) and writes pictures of the menu and of a few fisheye views (.ppm).

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// (The stand-in below fills in private members of XrContext.)
#define private public
#include "xr/xr_context.hpp"
#include "plugins/plugin_repo.hpp"
#undef private
#include "app/music_library_view.hpp"
#include "app/music_queue.hpp"
#include "app/vault_manager.hpp"
#include "gfx/dock_layout.hpp"
#include "gfx/hub_rail.hpp"
#include "gfx/hub_strip.hpp"
#include "gfx/vulkan_renderer.hpp"
#include "media/cover_art.hpp"
#include "plugins/plugin_host.hpp"
#include "ui/downloads_model.hpp"
#include "ui/settings_layout.hpp"
#include "ui/settings_menu.hpp"
#include "util/sphere_map.hpp"

// (The renderer's friend for tests: the button under the laser, set by hand.)
namespace pixelvr {
struct MusicAppTest {
    static void hover(VulkanRenderer& r, int id) { r.pointerButton_ = id; }
    static void textScale(VulkanRenderer& r, float s) { r.uiTextScale_ = s; }
    // The rail's power button x, as drawRailText measured it (to aim the laser at it).
    static void screenRow(VulkanRenderer& r, bool on) { r.screenControlsVisible_ = on; }
    static void hub(VulkanRenderer& r, bool on) { r.browserVisible_ = on; }
    // One page of the hub: 0 Files, 1 Music, 2 Settings, 3 Downloads (-1: the hub is closed).
    static void hubPage(VulkanRenderer& r, int page) {
        r.browserVisible_ = page == 0;
        r.musicLibVisible_ = page == 1;
        r.settingsVisible_ = page == 2;
        r.downloadsVisible_ = page == 3;
    }
    static bool hubClosing(const VulkanRenderer& r) { return r.closingHub_ && r.closeAnim_ > 0.0f; }
    static float alpha(const VulkanRenderer& r) { return r.musicPanelAlpha_; }
    static void panelHover(VulkanRenderer& r, int id) {
        r.musicHoverSlot_ = id >= 0 ? VulkanRenderer::kMusicPanelViewSlot : -1;
        r.musicHoverId_ = id;
    }
    static int layersCounted(const VulkanRenderer& r) { return r.statsOthers_; }
    static float drawer(const VulkanRenderer& r) { return r.musicPanelEase_; }
    static void setDrawer(VulkanRenderer& r, float t) { r.musicPanelAnim_ = t; }
    static XrSwapchain panelChain(const VulkanRenderer& r) { return r.musicPanelSwapchain_.handle; }
    static XrSwapchain uiChain(const VulkanRenderer& r) { return r.uiSwapchain_.handle; }
    static XrSwapchain beamChain(const VulkanRenderer& r) { return r.beamSwapchain_.handle; }
    static void accent(VulkanRenderer& r, float* get, const float* set) {
        for (int i = 0; i < 3; ++i) {
            if (get) get[i] = r.themeAccentRgb_[i];
            if (set) r.themeAccentRgb_[i] = set[i];
        }
    }
    static bool atPanelPoint(const VulkanRenderer& r, float& x, float& y) { return r.pointerOnPanel(x, y); }
    static bool panelDark(const VulkanRenderer& r) { return r.musicPanelBehind_; }
    // (The 360/180 viewpoint as the sphere draw folds it: pitch = tilt - the recenter's pitch,
    // yaw = the recenter's yaw + the pan offset (vulkan_renderer.cpp, the sphere push).)
    static void sphereAdjust(const VulkanRenderer& r, float& pitchTotal, float& yawTotal) {
        pitchTotal = r.spherePitch_ - r.recenterPitch_;
        yawTotal = r.sphereYaw_ + r.sphereYawOffset_;
    }
    // One row of the Downloads list as the renderer lays it out (panel metres), for the laser aim.
    struct DlRow {
        int row = -1;
        float cx = 0.0f, cy = 0.0f, hw = 0.0f, hh = 0.0f;
    };
    static void downloadRows(const VulkanRenderer& r, std::vector<DlRow>& out) {
        std::vector<VulkanRenderer::DownloadRowVis> vis;
        r.downloadRowsShown(vis);
        out.clear();
        for (const VulkanRenderer::DownloadRowVis& v : vis) out.push_back({v.row, v.cx, v.cy, v.hw, v.hh});
    }
    // The Downloads footer buttons in panel metres: their row's y and each button's centre x and
    // half-width. (kContentCx and hub::kDownloadsFooterY live in vulkan_renderer.cpp; the row stays
    // put while the pending-close note shows — the note has its own line under the PIXEL VR name.)
    static void downloadsFooter(const VulkanRenderer& r, float& y, std::vector<float>& cx, std::vector<float>& halfW) {
        r.downloadsButtonLayout(cx, halfW);
        y = -0.44f;
        for (float& x : cx) x += 0.205f;
    }
    static int downloadMaxFirst(const VulkanRenderer& r) { return r.downloadMaxFirst(); }
};
}  // namespace pixelvr
using namespace pixelvr;

namespace {
constexpr float kPi = 3.14159265f;
constexpr int kEyePx = 2160;          // Steam Frame, per eye
constexpr float kEyeHalfFovDeg = 55.0f;
constexpr float kDisplayPxPerDeg = 22.0f;  // the panel's density in the middle of the view

int g_failures = 0, g_checks = 0;
void check(bool ok, const std::string& what) {
    ++g_checks;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

struct Device {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
} g;

struct FakeSwapchain {
    int w = 0, h = 0;
    std::vector<VkImage> images;
    std::vector<VkDeviceMemory> mem;
    uint32_t next = 0;
    int shown = -1;     // last released image
    int acquired = 0;   // images drawn so far
};
std::map<uint64_t, FakeSwapchain> g_chains;
uint64_t g_nextHandle = 1;
bool g_refuseChains = false;
uint32_t g_maxLayers = 16;            // (SteamVR's limit)
bool g_viewSpace = true;
XrPosef g_eyeInHead[2] = {{{0, 0, 0, 1}, {0, 0, 0}}, {{0, 0, 0, 1}, {0, 0, 0}}};

uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(g.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return 0;
}

bool makeChain(int64_t format, uint32_t w, uint32_t h, int count, ViewSwapchain& out) {
    FakeSwapchain c;
    c.w = static_cast<int>(w);
    c.h = static_cast<int>(h);
    for (int i = 0; i < count; ++i) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = static_cast<VkFormat>(format);
        ii.extent = {w, h, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkImage img = VK_NULL_HANDLE;
        if (vkCreateImage(g.dev, &ii, nullptr, &img) != VK_SUCCESS) return false;
        VkMemoryRequirements rq{};
        vkGetImageMemoryRequirements(g.dev, img, &rq);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = rq.size;
        ai.memoryTypeIndex = memoryType(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory m = VK_NULL_HANDLE;
        if (vkAllocateMemory(g.dev, &ai, nullptr, &m) != VK_SUCCESS) return false;
        vkBindImageMemory(g.dev, img, m, 0);
        c.images.push_back(img);
        c.mem.push_back(m);
    }
    out = ViewSwapchain{};
    const uint64_t handle = g_nextHandle++;
    out.handle = reinterpret_cast<XrSwapchain>(handle);
    out.width = c.w;
    out.height = c.h;
    out.format = format;
    for (VkImage img : c.images) {
        XrSwapchainImageVulkan2KHR xi{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR};
        xi.image = img;
        out.images.push_back(xi);
    }
    g_chains[handle] = std::move(c);
    return true;
}
FakeSwapchain* chainOf(XrSwapchain h) {
    const auto it = g_chains.find(reinterpret_cast<uint64_t>(h));
    return it == g_chains.end() ? nullptr : &it->second;
}
}  // namespace

// ---- The stand-in XrContext: Vulkan straight from the loader, swapchains of plain images ----
namespace pixelvr {
XrContext::~XrContext() = default;
bool XrContext::vulkanGraphicsRequirements(XrGraphicsRequirementsVulkan2KHR&) { return true; }
bool XrContext::createVulkanInstance(const VkInstanceCreateInfo& ci, VkInstance& out, VkResult& r) {
    r = vkCreateInstance(&ci, nullptr, &out);
    g.instance = out;
    return r == VK_SUCCESS;
}
bool XrContext::vulkanPhysicalDevice(VkInstance instance, VkPhysicalDevice& out) {
    uint32_t n = 1;
    const VkResult r = vkEnumeratePhysicalDevices(instance, &n, &out);
    g.phys = out;
    return (r == VK_SUCCESS || r == VK_INCOMPLETE) && n > 0;
}
bool XrContext::createVulkanDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo& ci, VkDevice& out, VkResult& r) {
    r = vkCreateDevice(phys, &ci, nullptr, &out);
    g.dev = out;
    return r == VK_SUCCESS;
}
bool XrContext::createLayerSwapchain(int64_t format, uint32_t w, uint32_t h, ViewSwapchain& out) {
    destroyLayerSwapchain(out);
    if (g_refuseChains) return false;
    return makeChain(format, w, h, 3, out);
}
void XrContext::destroyLayerSwapchain(ViewSwapchain& sc) {
    if (FakeSwapchain* c = chainOf(sc.handle)) {
        for (VkImage i : c->images) vkDestroyImage(g.dev, i, nullptr);
        for (VkDeviceMemory m : c->mem) vkFreeMemory(g.dev, m, nullptr);
        g_chains.erase(reinterpret_cast<uint64_t>(sc.handle));
    }
    sc = ViewSwapchain{};
}
bool XrContext::acquireLayerImage(const ViewSwapchain& sc, uint32_t& index) {
    FakeSwapchain* c = chainOf(sc.handle);
    if (!c) return false;
    index = c->next;
    c->next = (c->next + 1) % static_cast<uint32_t>(c->images.size());
    ++c->acquired;
    return true;
}
uint32_t XrContext::maxLayerCount() { return g_maxLayers; }
bool XrContext::locateEyesInHead(XrPosef out[2]) {
    out[0] = g_eyeInHead[0];
    out[1] = g_eyeInHead[1];
    return g_viewSpace;
}
void XrContext::releaseLayerImage(const ViewSwapchain& sc) {
    if (FakeSwapchain* c = chainOf(sc.handle)) {
        c->shown = static_cast<int>((c->next + c->images.size() - 1) % c->images.size());
    }
}
const std::vector<XrVector2f>& XrContext::visibilityMaskVertices(uint32_t) const {
    static const std::vector<XrVector2f> none;
    return none;
}
const std::vector<uint32_t>& XrContext::visibilityMaskIndices(uint32_t) const {
    static const std::vector<uint32_t> none;
    return none;
}
}  // namespace pixelvr

namespace {
// ---- Image readback (linear light, premultiplied as the compositor takes it) ----
struct Image {
    int w = 0, h = 0;
    std::vector<float> px;  // rgba
    void sample(float x, float y, float out[4]) const {  // texel coordinates, clamped
        x = std::clamp(x - 0.5f, 0.0f, static_cast<float>(w - 1));
        y = std::clamp(y - 0.5f, 0.0f, static_cast<float>(h - 1));
        const int x0 = static_cast<int>(x), y0 = static_cast<int>(y);
        const int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
        const float fx = x - x0, fy = y - y0;
        const float* a = &px[(static_cast<std::size_t>(y0) * w + x0) * 4];
        const float* b = &px[(static_cast<std::size_t>(y0) * w + x1) * 4];
        const float* c = &px[(static_cast<std::size_t>(y1) * w + x0) * 4];
        const float* d = &px[(static_cast<std::size_t>(y1) * w + x1) * 4];
        for (int i = 0; i < 4; ++i) {
            out[i] = (a[i] * (1 - fx) + b[i] * fx) * (1 - fy) + (c[i] * (1 - fx) + d[i] * fx) * fy;
        }
    }
};

float srgbToLinear(int v) {
    static const std::array<float, 256> t = [] {
        std::array<float, 256> r{};
        for (int i = 0; i < 256; ++i) {
            const float c = i / 255.0f;
            r[i] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        return r;
    }();
    return t[v];
}

Image readImage(const FakeSwapchain& c, int index) {
    Image out;
    out.w = c.w;
    out.h = c.h;
    const VkDeviceSize size = static_cast<VkDeviceSize>(c.w) * c.h * 4;
    static VkBuffer buf = VK_NULL_HANDLE;
    static VkDeviceMemory mem = VK_NULL_HANDLE;
    static VkDeviceSize have = 0;
    if (have < size) {
        if (buf != VK_NULL_HANDLE) {
            vkDestroyBuffer(g.dev, buf, nullptr);
            vkFreeMemory(g.dev, mem, nullptr);
        }
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = size;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vkCreateBuffer(g.dev, &bi, nullptr, &buf);
        VkMemoryRequirements rq{};
        vkGetBufferMemoryRequirements(g.dev, buf, &rq);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = rq.size;
        ai.memoryTypeIndex =
            memoryType(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        vkAllocateMemory(g.dev, &ai, nullptr, &mem);
        vkBindBufferMemory(g.dev, buf, mem, 0);
        have = size;
    }
    vkResetCommandBuffer(g.cmd, 0);
    VkCommandBufferBeginInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(g.cmd, &cb);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = c.images[index];
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(g.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {static_cast<uint32_t>(c.w), static_cast<uint32_t>(c.h), 1};
    vkCmdCopyImageToBuffer(g.cmd, c.images[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &r);
    std::swap(b.oldLayout, b.newLayout);
    std::swap(b.srcAccessMask, b.dstAccessMask);
    vkCmdPipelineBarrier(g.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    vkEndCommandBuffer(g.cmd);
    VkSubmitInfo su{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    su.commandBufferCount = 1;
    su.pCommandBuffers = &g.cmd;
    vkQueueSubmit(g.queue, 1, &su, VK_NULL_HANDLE);
    vkQueueWaitIdle(g.queue);
    out.px.resize(static_cast<std::size_t>(size));
    void* p = nullptr;
    vkMapMemory(g.dev, mem, 0, size, 0, &p);
    const auto* s = static_cast<const uint8_t*>(p);
    for (std::size_t i = 0; i < static_cast<std::size_t>(size); i += 4) {
        for (int k = 0; k < 3; ++k) out.px[i + k] = srgbToLinear(s[i + k]);
        out.px[i + 3] = s[i + 3] / 255.0f;
    }
    vkUnmapMemory(g.dev, mem);
    return out;
}

// ---- Vectors ----
struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot3(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross3(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 rot(const XrQuaternionf& q, V3 v) {
    const V3 u{q.x, q.y, q.z};
    return u * (2.0f * dot3(u, v)) + v * (q.w * q.w - dot3(u, u)) + cross3(u, v) * (2.0f * q.w);
}
V3 unrot(const XrQuaternionf& q, V3 v) { return rot({-q.x, -q.y, -q.z, q.w}, v); }
XrQuaternionf mulQ(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
XrQuaternionf yawPitch(float yaw, float pitch) {
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {cy * sp, sy * cp, -sy * sp, cy * cp};
}

// A layer sampled along a ray (head space origin `o`, direction `d`): false when it misses.
bool sampleLayer(const CompositionLayer& cl, const Image& img, V3 o, V3 d, float out[4]) {
    const V3 pos{cl.pose.position.x, cl.pose.position.y, cl.pose.position.z};
    const V3 lo = unrot(cl.pose.orientation, o - pos), ld = unrot(cl.pose.orientation, d);
    float u, v;
    if (cl.cylinder) {
        const float a = ld.x * ld.x + ld.z * ld.z, b = 2 * (lo.x * ld.x + lo.z * ld.z);
        const float c = lo.x * lo.x + lo.z * lo.z - cl.radius * cl.radius;
        const float q = b * b - 4 * a * c;
        if (q < 0 || a < 1e-9f) return false;
        const float t = (-b + std::sqrt(q)) / (2 * a);  // the far wall, seen from inside
        if (t <= 0) return false;
        const V3 p = lo + ld * t;
        const float ang = std::atan2(p.x, -p.z);
        const float h = cl.radius * cl.centralAngle / cl.aspectRatio;
        u = ang / cl.centralAngle + 0.5f;
        v = 0.5f - p.y / h;
    } else {
        if (ld.z > -1e-6f) return false;
        const float t = -lo.z / ld.z;
        if (t <= 0) return false;
        const V3 p = lo + ld * t;
        u = p.x / cl.width + 0.5f;
        v = 0.5f - p.y / cl.height;
    }
    if (u < 0 || u > 1 || v < 0 || v > 1) return false;
    img.sample(cl.imageRect.offset.x + u * cl.imageRect.extent.width, cl.imageRect.offset.y + v * cl.imageRect.extent.height,
               out);
    return true;
}

struct Rig {
    XrContext xr;
    VulkanRenderer r;
    std::vector<ViewSwapchain> eyes;
    std::vector<CompositionLayer> layers;  // of the last frame
    std::map<uint64_t, std::pair<int, std::shared_ptr<Image>>> cache;  // layer images (by draws so far)
    Image eye;

    bool init() {
        r.prebuildFonts();
        if (!r.createDevice(xr)) return false;
        g.family = r.graphicsBinding().queueFamilyIndex;
        vkGetDeviceQueue(g.dev, g.family, 0, &g.queue);
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = g.family;
        vkCreateCommandPool(g.dev, &pi, nullptr, &g.pool);
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        vkAllocateCommandBuffers(g.dev, &ai, &g.cmd);
        const int64_t format = r.chooseColorFormat({VK_FORMAT_R8G8B8A8_SRGB});
        eyes.resize(2);
        for (ViewSwapchain& e : eyes) {
            if (!makeChain(format, kEyePx, kEyePx, 1, e)) return false;
        }
        xr.swapchains_ = eyes;
        xr.cylinderLayerEnabled_ = true;
        return r.createRenderResources(eyes) && r.createLayerResources(xr, format);
    }
    XrView views[2];                       // of the last frame
    // One frame with the head at the origin (plus `head`), turned by yaw / pitch. Both eyes sit together
    // (unless g_eyeInHead says otherwise).
    void frame(float yaw, float pitch, V3 head = {}) {
        XrView (&v)[2] = views;
        const XrQuaternionf hq = yawPitch(yaw, pitch);
        const float a = kEyeHalfFovDeg * kPi / 180.0f;
        const auto toApp = [&](const XrPosef& p) {
            const V3 at = head + rot(hq, {p.position.x, p.position.y, p.position.z});
            return XrPosef{mulQ(hq, p.orientation), {at.x, at.y, at.z}};
        };
        for (int i = 0; i < 2; ++i) {
            v[i] = XrView{XR_TYPE_VIEW};
            v[i].pose = toApp(g_eyeInHead[i]);
            v[i].fov = {-a, a, a, -a};
        }
        layers.clear();
        r.renderLayersBefore(xr, v, 2, layers);
        for (uint32_t i = 0; i < 2; ++i) r.renderView(i, 0, v[i], eyes[i]);
        r.renderLayersAfter(xr, v, 2, layers);
        for (CompositionLayer& cl : layers) {
            if (cl.headLocked) cl.pose = toApp(cl.pose);
        }
    }
    // What one eye sees along a direction of its own space: the scene (`img`, its eye buffer; null: black) and
    // the layers `pick` lets through, in their order.
    void eyeLook(int e, const Image* img, V3 dirEye, const std::function<bool(const CompositionLayer&)>& pick,
                 float out[3]) const {
        const float span = std::tan(kEyeHalfFovDeg * kPi / 180.0f);
        float c[4] = {0, 0, 0, 0};
        if (img) img->sample((dirEye.x / -dirEye.z / span * 0.5f + 0.5f) * img->w, (0.5f - dirEye.y / -dirEye.z / span * 0.5f) * img->h, c);
        for (int k = 0; k < 3; ++k) out[k] = c[k];
        const XrPosef& p = views[e].pose;
        const V3 o{p.position.x, p.position.y, p.position.z}, d = rot(p.orientation, dirEye);
        for (const CompositionLayer& cl : layers) {
            if (cl.eye == (e == 0 ? XR_EYE_VISIBILITY_RIGHT : XR_EYE_VISIBILITY_LEFT) || !pick(cl)) continue;
            const auto it = cache.find(reinterpret_cast<uint64_t>(cl.swapchain));
            if (it == cache.end() || !it->second.second || !sampleLayer(cl, *it->second.second, o, d, c)) continue;
            for (int k = 0; k < 3; ++k) out[k] = c[k] + out[k] * (cl.blend ? 1.0f - c[3] : 0.0f);
        }
    }
    void readBack() {
        r.waitIdle();
        eye = readImage(*chainOf(eyes[0].handle), 0);
        for (const CompositionLayer& cl : layers) {
            FakeSwapchain* c = chainOf(cl.swapchain);
            if (!c || c->shown < 0) continue;
            auto& e = cache[reinterpret_cast<uint64_t>(cl.swapchain)];
            if (!e.second || e.first != c->acquired) {
                e.first = c->acquired;
                e.second = std::make_shared<Image>(readImage(*c, c->shown));
            }
        }
    }
    // What the compositor shows along a head-space direction (linear rgb).
    void look(const XrQuaternionf& q, V3 head, V3 dirHead, float out[3]) const {
        const float span = std::tan(kEyeHalfFovDeg * kPi / 180.0f);
        const float tx = dirHead.x / -dirHead.z, ty = dirHead.y / -dirHead.z;
        float c[4];
        eye.sample((tx / span * 0.5f + 0.5f) * eye.w, (0.5f - ty / span * 0.5f) * eye.h, c);
        for (int k = 0; k < 3; ++k) out[k] = c[k];
        const V3 dw = rot(q, dirHead);
        for (const CompositionLayer& cl : layers) {
            if (cl.eye == XR_EYE_VISIBILITY_RIGHT) continue;
            const auto it = cache.find(reinterpret_cast<uint64_t>(cl.swapchain));
            if (it == cache.end() || !it->second.second) continue;
            if (!sampleLayer(cl, *it->second.second, head, dw, c)) continue;
            const float keep = cl.blend ? 1.0f - c[3] : 0.0f;
            for (int k = 0; k < 3; ++k) out[k] = c[k] + out[k] * keep;
        }
    }
};

// ---- Synthetic content ----
std::vector<uint8_t> coverPicture(int size, int seed) {
    std::vector<uint8_t> px(static_cast<std::size_t>(size) * size * 4);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            uint8_t* p = &px[(static_cast<std::size_t>(y) * size + x) * 4];
            const float u = static_cast<float>(x) / size, v = static_cast<float>(y) / size;
            const float ring = 0.5f + 0.5f * std::sin(40.0f * std::hypot(u - 0.5f, v - 0.4f) + seed);
            p[0] = static_cast<uint8_t>(40 + 170 * ring * u);
            p[1] = static_cast<uint8_t>(50 + 140 * (1 - v) * ring);
            p[2] = static_cast<uint8_t>(90 + 120 * v);
            if ((x * 64 / size + y * 64 / size) % 16 == 0) p[0] = p[1] = p[2] = 235;  // fine bright lines
            p[3] = 255;
        }
    }
    return px;
}

// The strips' cover as the app hands it over: the track's thumbnail card, the cover in its middle.
void updateStripCover(VulkanRenderer& r) {
    std::vector<uint8_t> card;
    composeAudioCard(coverPicture(256, 1), 256, 256, 384, 216, card);
    r.updateMiniPlayerCover("small", card.data(), 384, 216, 1);
}

VulkanRenderer::MusicView musicView(int tab) {
    VulkanRenderer::MusicView v;
    v.active = true;
    v.title = "Sample Title Number Five";
    v.artist = "Example Artist";
    v.album = "Synthetic Album";
    v.formatLine = "FLAC \xC2\xB7 24-bit / 96 kHz \xC2\xB7 Stereo";
    v.queueInfo = "Track 5 of 24  \xC2\xB7  1:32:16";
    v.count = 24;
    v.current = 4;
    v.nextIndex = 5;
    v.first = 0;
    for (int i = 0; i < 24; ++i) {
        VulkanRenderer::MusicView::Row row;
        row.title = "Sample Title Number " + std::to_string(i + 1);
        row.artist = i % 3 ? "Example Artist" : "Another Example Artist";
        row.duration = std::to_string(3 + i % 3) + ":" + std::to_string(10 + i);
        row.current = i == 4;
        row.coverKey = "cover" + std::to_string(i % 4);
        v.rows.push_back(row);
    }
    v.playedFolded = true;
    v.nowTimes = "1:48 / 4:12";
    v.canMinimize = true;
    v.paused = true;  // (still: only the head moves)
    v.tab = tab;
    v.elapsed = 108.0;
    v.duration = 252.0;
    v.hasUpNext = true;
    v.upNext = v.rows[5];
    v.coverKey = "big";
    v.volume = 0.7f;
    if (tab == 2) {
        v.lyricsTab = v.lyricsAvailable = v.lyricsSynced = true;
        const char* const words[] = {"First made up line of words", "Second line, a little longer than that",
                                     "Third", "The fourth line sits in the middle", "Fifth line after it",
                                     "Sixth and nearly done", "Seventh line, the end"};
        for (const char* w : words) v.lyricRows.push_back(w);
        v.lyricCount = 7;
        v.lyricActive = v.lyricFocus = 3;
        v.lyricDisplayed = 3.0f;
        v.lyricEmph = {0, 0, 0, 1, 0, 0, 0};
        v.lyricSerial = v.lyricContent = 1;
    }
    return v;
}

void parallel(int rows, const std::function<void(int)>& row) {
    constexpr int kThreads = 4;
    std::vector<std::thread> t;
    for (int k = 0; k < kThreads; ++k) {
        t.emplace_back([&, k] {
            for (int j = k; j < rows; j += kThreads) row(j);
        });
    }
    for (std::thread& x : t) x.join();
}

// ---- Pictures in 3D ----
struct Still {
    int w = 0, h = 0, dw = 0, dh = 0;
    std::vector<uint8_t> rgba;
    std::vector<uint16_t> depth;
};
// A chequered background far away, and a near box with a fine grid on it.
Still makeStill(int w, int h, int seed) {
    Still s;
    s.w = w, s.h = h;
    s.dw = w >= h ? 256 : 144, s.dh = w >= h ? 144 : 256;
    s.rgba.resize(static_cast<std::size_t>(w) * h * 4, 255);
    s.depth.resize(static_cast<std::size_t>(s.dw) * s.dh);
    const auto box = [](float u, float v) { return u > 0.30f && u < 0.62f && v > 0.25f && v < 0.80f; };
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* p = &s.rgba[(static_cast<std::size_t>(y) * w + x) * 4];
            const float u = (x + 0.5f) / w, v = (y + 0.5f) / h;
            const bool c = ((x * 24 / w) + (y * 14 / h) + seed) % 2 != 0;
            p[0] = c ? 60 : 110, p[1] = c ? 90 : 140, p[2] = c ? 150 : 90;
            if (box(u, v)) {
                const bool line = (x * 96 / w) % 8 == 0 || (y * 54 / h) % 8 == 0;
                p[0] = line ? 250 : 205, p[1] = line ? 240 : 80, p[2] = line ? 220 : 50;
            }
        }
    }
    for (int y = 0; y < s.dh; ++y) {
        for (int x = 0; x < s.dw; ++x) {
            const float u = (x + 0.5f) / s.dw, v = (y + 0.5f) / s.dh;
            s.depth[static_cast<std::size_t>(y) * s.dw + x] = static_cast<uint16_t>(65535.0f * (box(u, v) ? 0.95f : 0.10f + 0.2f * v));
        }
    }
    return s;
}

int layerDraws() {
    int n = 0;
    for (const auto& [h, c] : g_chains) n += c.acquired;
    return n;
}

const CompositionLayer* layerFor(const Rig& rig, XrEyeVisibility eye) {
    for (const CompositionLayer& cl : rig.layers) {
        if (cl.eye == eye) return &cl;
    }
    return nullptr;
}

// One eye's view of the screen (or the flat one), at w x h, as 0..255 sRGB.
std::vector<float> eyeImage(const Rig& rig, const CompositionLayer& cl, int w, int h) {
    const Image& img = *rig.cache.at(reinterpret_cast<uint64_t>(cl.swapchain)).second;
    std::vector<float> out(static_cast<std::size_t>(w) * h * 3);
    parallel(h, [&](int y) {
        for (int x = 0; x < w; ++x) {
            float c[4];
            // (The image has a transparent texel round each view.)
            img.sample(cl.imageRect.offset.x + 1 + (x + 0.5f) / w * (cl.imageRect.extent.width - 2),
                       cl.imageRect.offset.y + 1 + (y + 0.5f) / h * (cl.imageRect.extent.height - 2), c);
            for (int k = 0; k < 3; ++k) out[(static_cast<std::size_t>(y) * w + x) * 3 + k] = 255.0f * std::pow(std::max(c[k], 0.0f), 1.0f / 2.2f);
        }
    });
    return out;
}
double meanDiff(const std::vector<float>& a, const std::vector<float>& b) {
    double s = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) s += std::fabs(a[i] - b[i]);
    return s / static_cast<double>(std::max<std::size_t>(a.size(), 1));
}
void writePicture(const std::string& path, const std::vector<float>& px, int w, int h) {
    std::vector<uint8_t> b(px.size());
    for (std::size_t i = 0; i < b.size(); ++i) b[i] = static_cast<uint8_t>(std::clamp(px[i], 0.0f, 255.0f) + 0.5f);
    if (FILE* fp = std::fopen(path.c_str(), "wb")) {
        std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
        std::fwrite(b.data(), 1, b.size(), fp);
        std::fclose(fp);
    }
}
// What the eye should see, from the CPU version of the shader, at w x h.
#ifdef PIXELVR_ENABLE_DEPTH3D
std::vector<float> referenceEye(const Still& s, const Depth3DParams& p, int eye, int w, int h) {
    RgbImage src{s.w, s.h, std::vector<uint8_t>(static_cast<std::size_t>(s.w) * s.h * 3)}, warped;
    for (std::size_t i = 0; i < src.pixels.size() / 3; ++i) std::copy_n(&s.rgba[i * 4], 3, &src.pixels[i * 3]);
    depth3dReferenceWarp(src, s.depth.data(), s.depth.data(), s.dw, s.dh, 1.0f, p, 1.0f, eye, warped);
    std::vector<float> out(static_cast<std::size_t>(w) * h * 3);
    parallel(h, [&](int y) {
        for (int x = 0; x < w; ++x) {
            const int x0 = x * s.w / w, x1 = std::max(x0 + 1, (x + 1) * s.w / w), y0 = y * s.h / h, y1 = std::max(y0 + 1, (y + 1) * s.h / h);
            for (int k = 0; k < 3; ++k) {
                double sum = 0.0;
                for (int j = y0; j < y1; ++j) for (int i = x0; i < x1; ++i) sum += warped.pixels[(static_cast<std::size_t>(j) * s.w + i) * 3 + k];
                out[(static_cast<std::size_t>(y) * w + x) * 3 + k] = static_cast<float>(sum / ((x1 - x0) * (y1 - y0)));
            }
        }
    });
    return out;
}

void pictures3d(Rig& rig, const std::string& dir, const Still* given) {
    VulkanRenderer& r = rig.r;
    r.setControlBar(false);
    VulkanRenderer::ScreenPlacement place;
    place.active = true;
    place.center[2] = -3.0f;
    r.setScreenPlacement(0, place);
    Depth3DParams p;
    p.strength = 1.0f;  // (large shifts: easy to measure)
    const auto settle = [&](int n) {
        for (int i = 0; i < n; ++i) {
            r.advancePictureDepth(0, 0.05f);
            r.advanceVideoDepth(0, 0.05f);
            rig.frame(0, 0);
        }
    };
    const auto show = [&](const Still& s) { r.updateWebFrame(0, s.rgba.data(), s.w, s.h); };
    const auto map = [&](const Still& s, bool atOnce) { return r.updatePictureDepth(0, s.dw, s.dh, s.depth.data(), atOnce); };
    r.setPictureSlot(0, true);

    const Still wide = makeStill(1920, 1080, 0), tall = makeStill(1080, 1920, 1), big = makeStill(2560, 2560, 0);
    struct Kind {
        const char* name;
        const Still* s;
        float curvature;
    };
    std::vector<Kind> kinds = {{"wide", &wide, 0.0f}, {"portrait", &tall, 0.0f}, {"big_square_curved", &big, 0.6f}};
    if (given) kinds.push_back({"given", given, 0.0f});
    for (const Kind& k : kinds) {
        const std::string n = std::string(k.name) + ": ";
        const Still& s = *k.s;
        const int w = s.w >= s.h ? 960 : 960 * s.w / s.h, h = w * s.h / s.w;
        place.curvature = k.curvature;
        r.setScreenPlacement(0, place);
        r.setPictureDepthConfig(0, false, p);
        show(s);
        settle(3);
        rig.readBack();
        check(rig.layers.size() == 1 && rig.layers[0].eye == XR_EYE_VISIBILITY_BOTH, n + "flat: one layer for both eyes");
        const auto flat = eyeImage(rig, rig.layers[0], w, h);
        const float flatWidth = rig.layers[0].width, flatHeight = rig.layers[0].height;
        r.setPictureDepthConfig(0, true, p);
        settle(2);
        rig.readBack();
        const CompositionLayer* l = layerFor(rig, XR_EYE_VISIBILITY_LEFT);
        const CompositionLayer* e = layerFor(rig, XR_EYE_VISIBILITY_RIGHT);
        if (!l || !e || rig.layers.size() != 2) {
            check(false, n + "3D on: a layer per eye");
            continue;
        }
        check(std::fabs(l->width - flatWidth) < 1e-4f && std::fabs(l->height - flatHeight) < 1e-4f, n + "the screen keeps its size");
        const double waitL = meanDiff(eyeImage(rig, *l, w, h), flat), waitR = meanDiff(eyeImage(rig, *e, w, h), flat);
        check(waitL < 0.6 && waitR < 0.6, n + "before the map: both eyes flat (" + std::to_string(waitL) + ")");
        check(map(s, false), n + "map uploaded");
        settle(1);
        rig.readBack();
        const auto easeL = eyeImage(rig, *layerFor(rig, XR_EYE_VISIBILITY_LEFT), w, h);
        settle(10);
        rig.readBack();
        const auto left = eyeImage(rig, *layerFor(rig, XR_EYE_VISIBILITY_LEFT), w, h);
        const auto right = eyeImage(rig, *layerFor(rig, XR_EYE_VISIBILITY_RIGHT), w, h);
        check(meanDiff(easeL, flat) < meanDiff(left, flat) * 0.6, n + "it eases in");
        const auto refL = referenceEye(s, p, 0, w, h), refR = referenceEye(s, p, 1, w, h);
        const double ll = meanDiff(left, refL), rr = meanDiff(right, refR), lr = meanDiff(left, refR), rl = meanDiff(right, refL);
        std::printf("      eyes against the CPU warp: %.2f / %.2f (swapped %.2f / %.2f), against each other %.2f\n", ll, rr, lr, rl,
                    meanDiff(left, right));
        check(ll < 0.5 * lr && rr < 0.5 * rl, n + "each eye gets its own view");
        r.setSwapEyes(0, true);  // (for files with swapped views: not for these)
        settle(1);
        rig.readBack();
        check(meanDiff(eyeImage(rig, *layerFor(rig, XR_EYE_VISIBILITY_LEFT), w, h), left) < 0.3 &&
                  meanDiff(eyeImage(rig, *layerFor(rig, XR_EYE_VISIBILITY_RIGHT), w, h), right) < 0.3,
              n + "swapping the eyes leaves it alone");
        r.setSwapEyes(0, false);
        writePicture(dir + "/" + k.name + "_flat.ppm", flat, w, h);
        writePicture(dir + "/" + k.name + "_left.ppm", left, w, h);
        writePicture(dir + "/" + k.name + "_right.ppm", right, w, h);
        writePicture(dir + "/" + k.name + "_reference_left.ppm", refL, w, h);
        const int before = layerDraws();
        settle(6);
        check(layerDraws() == before, n + "at rest nothing is drawn");
        show(s);
        settle(1);
        rig.readBack();
        check(rig.layers.size() == 2 && meanDiff(eyeImage(rig, *layerFor(rig, XR_EYE_VISIBILITY_LEFT), w, h), flat) < 0.6,
              n + "the next picture starts flat");
        check(map(s, true), n + "map again");
        settle(1);
        rig.readBack();
        check(meanDiff(eyeImage(rig, *layerFor(rig, XR_EYE_VISIBILITY_LEFT), w, h), left) < 0.3, n + "a map made ahead shows at once");
        // Drawn into the scene (no layers): both eye buffers sit at one point, so only the depth sets them apart.
        r.setUiLayerEnabled(false);
        settle(3);
        r.waitIdle();
        const Image a = readImage(*chainOf(rig.eyes[0].handle), 0), b = readImage(*chainOf(rig.eyes[1].handle), 0);
        check(rig.layers.empty() && meanDiff(a.px, b.px) > 1e-4, n + "no layers: 3D in the eye buffers");
        r.setSwapEyes(0, true);
        settle(3);
        r.waitIdle();
        const Image sa = readImage(*chainOf(rig.eyes[0].handle), 0), sb = readImage(*chainOf(rig.eyes[1].handle), 0);
        check(meanDiff(sa.px, a.px) < 0.1 * meanDiff(a.px, b.px) && meanDiff(sb.px, b.px) < 0.1 * meanDiff(a.px, b.px),
              n + "... not swapped there either");
        r.setSwapEyes(0, false);
        r.setUiLayerEnabled(true);
        r.setPictureDepthConfig(0, false, p);
        settle(12);
        rig.readBack();
        check(rig.layers.size() == 1 && !r.pictureDepthShown(0) && meanDiff(eyeImage(rig, rig.layers[0], w, h), flat) < 0.3,
              n + "off: one flat layer again");
    }

    // The slideshow's progress bar is there in 3D too.
    r.setPictureDepthConfig(0, true, p);
    show(wide);
    map(wide, true);
    r.setScreenProgress(0, 0.5f);
    settle(3);
    check(rig.layers.size() == 3 && rig.layers[2].eye == XR_EYE_VISIBILITY_BOTH, "the progress bar: one more layer, for both eyes");
    r.setScreenProgress(0, -1.0f);

    // A clip of the slideshow: the still goes, the video path draws, with the video's own depth.
    std::vector<uint8_t> y(1280 * 720), uv(1280 * 360, 128);
    for (int i = 0; i < 1280 * 720; ++i) y[i] = static_cast<uint8_t>(((i % 1280) / 40 + i / 1280 / 40) % 2 ? 180 : 70);
    std::vector<uint16_t> ramp(kDepth3DWidth * kDepth3DHeight);
    for (std::size_t i = 0; i < ramp.size(); ++i) ramp[i] = static_cast<uint16_t>((i % kDepth3DWidth) < 256 ? 6000 : 60000);
    r.setVideoDepthConfig(0, true, p);
    check(!r.updateVideoDepth(0, kDepth3DWidth, kDepth3DHeight, ramp.data(), true) || (settle(2), rig.layers.size() == 2),
          "a video map does not reach a picture");
    r.clearVideoDepth(0);
    r.updateVideoTexture(1280, 720, y.data(), uv.data(), 1, false, 0);
    r.releasePictureTexture(0);
    settle(2);
    rig.readBack();
    // 2D-to-3D is on but the clip's own map is not there yet: the layer stays side by side (its size
    // does not flip flat <-> 3D on every slide) and both eyes are drawn flat until the map comes.
    const CompositionLayer* flatL = layerFor(rig, XR_EYE_VISIBILITY_LEFT);
    const CompositionLayer* flatR = layerFor(rig, XR_EYE_VISIBILITY_RIGHT);
    // (At 64x36 the one-texel asymmetry between the two eye viewports - pre-existing, invisible on real
    // content - washes out; on the checkerboard it alone would read as a difference at full size.)
    check(rig.layers.size() == 2 && flatL && flatR &&
              meanDiff(eyeImage(rig, *flatL, 64, 36), eyeImage(rig, *flatR, 64, 36)) < 0.3,
          "a clip: both eyes flat in the side-by-side layout until its own map");
    r.setVideoDepthConfig(0, true, p);
    r.updateVideoDepth(0, kDepth3DWidth, kDepth3DHeight, ramp.data(), true);
    settle(10);
    rig.readBack();
    const CompositionLayer* cl = layerFor(rig, XR_EYE_VISIBILITY_LEFT);
    const CompositionLayer* cr = layerFor(rig, XR_EYE_VISIBILITY_RIGHT);
    check(cl && cr && meanDiff(eyeImage(rig, *cl, 640, 360), eyeImage(rig, *cr, 640, 360)) > 1.0, "a clip in 3D on a picture screen");
    if (cl && cr) {
        const auto clipL = eyeImage(rig, *cl, 640, 360), clipR = eyeImage(rig, *cr, 640, 360);
        r.setSwapEyes(0, true);
        settle(1);
        rig.readBack();
        check(meanDiff(eyeImage(rig, *layerFor(rig, XR_EYE_VISIBILITY_LEFT), 640, 360), clipL) < 0.3 &&
                  meanDiff(eyeImage(rig, *layerFor(rig, XR_EYE_VISIBILITY_RIGHT), 640, 360), clipR) < 0.3,
              "swapping the eyes leaves a converted clip alone");
        r.setSwapEyes(0, false);
    }
    r.clearVideoDepth(0);
    r.clearVideo(0);
    show(wide);
    settle(3);
    rig.readBack();
    check(rig.layers.size() == 2 && meanDiff(eyeImage(rig, rig.layers[0], 960, 540), eyeImage(rig, rig.layers[1], 960, 540)) < 0.3,
          "a picture again: flat, waiting for its map");
    r.setPictureSlot(0, false);
    settle(2);
    check(!r.pictureDepthShown(0), "closed: the map is gone");
}
#else
void pictures3d(Rig&, const std::string&, const Still*) { std::printf("SKIP  built without 2D to 3D (PIXELVR_ENABLE_DEPTH3D)\n"); }
#endif

void setContent(VulkanRenderer& r, int slot, int tab) {
    // The backdrop: a dim, soft picture (NV12), as the app gives a track without video.
    const int w = 1280, h = 720;
    std::vector<uint8_t> y(static_cast<std::size_t>(w) * h), uv(static_cast<std::size_t>(w) * h / 2, 128);
    for (int j = 0; j < h; ++j) {
        for (int i = 0; i < w; ++i) y[static_cast<std::size_t>(j) * w + i] = static_cast<uint8_t>(22 + 24 * i / w + 12 * j / h);
    }
    r.updateVideoTexture(w, h, y.data(), uv.data(), 1, false, slot);
    r.setMusicView(slot, musicView(tab));
    const auto big = coverPicture(1000, 1);
    r.updateMusicCover(slot, "big", big.data(), 1000, 1000, 1);
    for (int i = 0; i < 4; ++i) {
        const auto c = coverPicture(160, 2 + i);
        r.updateMusicRowCover("cover" + std::to_string(i), c.data(), 160, 160);
    }
}

// ---- The measurement ----
struct Case {
    const char* name;
    int tab;
    float scale;      // 1 = 3.2 m wide
    float dist;       // metres
    float yaw;        // turned against the viewer (radians)
    float curvature;
    bool dock = false;  // measure the dock instead of the screen
    float roll = 0.0f;
};
struct Result {
    double mean = 0, p99 = 0, bad = 0;  // brightness steps of 255; share of points above 8
    double ideal = 0;                   // the same image without aliasing in the display step (4x4 samples)
    double detail = 0;                  // spatial contrast kept (rms of neighbouring points' differences)
    int draws = 0;                      // layer images drawn during the head movement
};

void placeScreen(VulkanRenderer& r, int slot, const Case& c, float x = 0.0f) {
    VulkanRenderer::ScreenPlacement p;
    p.active = true;
    p.center[0] = x;
    p.center[2] = -c.dist;
    p.yaw = c.yaw;
    p.roll = c.roll;
    p.scale = c.scale;
    p.curvature = c.curvature;
    r.setScreenPlacement(slot, p);
}

Result measure(Rig& rig, const Case& c, const std::string& outDir) {
    VulkanRenderer& r = rig.r;
    setContent(r, 0, c.tab);
    placeScreen(r, 0, c);
    r.setControlBar(c.dock);
    for (int i = 0; i < (c.dock ? 60 : 3); ++i) {  // settle (uploads, layout, sizes; the dock fades in)
        rig.frame(0.0f, c.dock ? -0.45f : 0.0f);
        if (c.dock) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // The measured surface points: a grid at the display's density over the middle of the screen.
    const float half = std::min(14.0f, 0.55f * std::atan(1.6f * c.scale / c.dist) * 2.0f * 180.0f / kPi);
    const float halfV = c.dock ? 5.0f : std::min(12.0f, 0.56f * half * 1.05f);
    const int n = static_cast<int>(2 * half * kDisplayPxPerDeg), m = static_cast<int>(2 * halfV * kDisplayPxPerDeg);
    const float basePitch = c.dock ? -0.45f : 0.0f;
    const XrQuaternionf baseQ = yawPitch(0.0f, basePitch);
    const float pxPerTan = kDisplayPxPerDeg * 180.0f / kPi;
    auto brightness = [](const float rgb[3]) {
        const float l = std::clamp(0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2], 0.0f, 1.0f);
        return 255.0f * std::pow(l, 1.0f / 2.2f);
    };
    std::vector<double> sum(n * m), sum2(n * m), isum(n * m), isum2(n * m);
    int drawsBefore = 0;
    for (const auto& [h, ch] : g_chains) drawsBefore += ch.acquired;
    constexpr int kFrames = 12;
    Result res;
    for (int f = 0; f < kFrames; ++f) {
        // Sub-pixel head turns spread over a few display pixels (golden-ratio steps). (No sideways movement:
        // its parallax would move the content itself.)
        const float px = 1.0f / pxPerTan;
        const float yaw = px * (3.0f * std::fmod(0.618034f * (f + 1), 1.0f) - 1.5f);
        const float pitch = basePitch + px * (3.0f * std::fmod(0.754878f * (f + 1), 1.0f) - 1.5f);
        const V3 head{};
        const XrQuaternionf q = yawPitch(yaw, pitch);
        rig.frame(yaw, pitch, head);
        rig.readBack();
        // The display: one bilinear sample per pixel (and 4x4 of them for the alias-free reference).
        const int dw = n + 16, dh = m + 16;
        std::vector<float> disp(static_cast<std::size_t>(dw) * dh * 3), ideal(disp.size());
        parallel(dh, [&](int j) {
            for (int i = 0; i < dw; ++i) {
                const float tx = (i - dw * 0.5f) / pxPerTan, ty = (dh * 0.5f - j) / pxPerTan;
                rig.look(q, head, {tx, ty, -1.0f}, &disp[(static_cast<std::size_t>(j) * dw + i) * 3]);
                float s[3] = {0, 0, 0};
                for (int k = 0; k < 16; ++k) {
                    float t[3];
                    rig.look(q, head, {tx + ((k % 4) - 1.5f) * 0.25f / pxPerTan, ty + ((k / 4) - 1.5f) * 0.25f / pxPerTan, -1.0f},
                             t);
                    for (int e = 0; e < 3; ++e) s[e] += t[e] / 16.0f;
                }
                std::memcpy(&ideal[(static_cast<std::size_t>(j) * dw + i) * 3], s, sizeof(s));
            }
        });
        if (f == 0 && !outDir.empty()) {
            if (FILE* fp = std::fopen((outDir + "/" + c.name + ".ppm").c_str(), "wb")) {
                std::fprintf(fp, "P6\n%d %d\n255\n", dw, dh);
                for (float v : disp) {
                    const float l = std::clamp(v, 0.0f, 1.0f);
                    std::fputc(static_cast<int>(255.0f * (l <= 0.0031308f ? 12.92f * l : 1.055f * std::pow(l, 1 / 2.4f) - 0.055f) + 0.5f), fp);
                }
                std::fclose(fp);
            }
        }
        // Each surface point's brightness where it is on this frame's display.
        auto at = [&](const std::vector<float>& img, float x, float y, float out[3]) {
            const int x0 = static_cast<int>(std::lround(x)), y0 = static_cast<int>(std::lround(y));
            float wx[7], wy[7], sw = 0.0f, sh = 0.0f;
            for (int k = -3; k <= 3; ++k) {
                sw += wx[k + 3] = std::exp(-0.5f * (x0 + k - x) * (x0 + k - x) / 0.81f);
                sh += wy[k + 3] = std::exp(-0.5f * (y0 + k - y) * (y0 + k - y) / 0.81f);
            }
            out[0] = out[1] = out[2] = 0.0f;
            for (int j = 0; j < 7; ++j) {
                const int yy = std::clamp(y0 + j - 3, 0, dh - 1);
                for (int i = 0; i < 7; ++i) {
                    const float w = wx[i] * wy[j] / (sw * sh);
                    const float* p = &img[(static_cast<std::size_t>(yy) * dw + std::clamp(x0 + i - 3, 0, dw - 1)) * 3];
                    for (int k = 0; k < 3; ++k) out[k] += w * p[k];
                }
            }
        };
        parallel(m, [&](int j) {
            for (int i = 0; i < n; ++i) {
                const V3 base = rot(baseQ, {(i - n * 0.5f) / pxPerTan, (m * 0.5f - j) / pxPerTan, -1.0f});
                const V3 d = unrot(q, base);
                const float x = d.x / -d.z * pxPerTan + dw * 0.5f, y = dh * 0.5f - d.y / -d.z * pxPerTan;
                float rgb[3];
                at(disp, x, y, rgb);
                const double b = brightness(rgb);
                sum[j * n + i] += b;
                sum2[j * n + i] += b * b;
                at(ideal, x, y, rgb);
                const double e = brightness(rgb);
                isum[j * n + i] += e;
                isum2[j * n + i] += e * e;
            }
        });
    }
    std::vector<double> sd(sum.size());
    double contrast = 0;
    for (std::size_t i = 0; i < sum.size(); ++i) {
        const double mu = sum[i] / kFrames;
        sd[i] = std::sqrt(std::max(0.0, sum2[i] / kFrames - mu * mu));
        res.mean += sd[i];
        res.bad += sd[i] > 8.0;
        const double im = isum[i] / kFrames;
        res.ideal += std::sqrt(std::max(0.0, isum2[i] / kFrames - im * im));
        if ((i + 1) % n != 0) contrast += std::pow(sum[i + 1] / kFrames - mu, 2);
    }
    const double count = static_cast<double>(sum.size());
    res.mean /= count;
    res.ideal /= count;
    res.bad = 100.0 * res.bad / count;
    res.detail = std::sqrt(contrast / count);
    std::nth_element(sd.begin(), sd.begin() + static_cast<long>(sd.size() * 99 / 100), sd.end());
    res.p99 = sd[sd.size() * 99 / 100];
    for (const auto& [h, ch] : g_chains) res.draws += ch.acquired;
    res.draws -= drawsBefore;
    return res;
}

int totalDraws() {
    int n = 0;
    for (const auto& [h, ch] : g_chains) n += ch.acquired;
    return n;
}

void functionalChecks(Rig& rig) {
    VulkanRenderer& r = rig.r;
    r.setControlBar(false);
    const Case c{"checks", 1, 1.0f, 3.0f, 0.0f, 0.0f};
    setContent(r, 0, 1);
    placeScreen(r, 0, c);
    for (int i = 0; i < 4; ++i) rig.frame(0, 0);
    check(rig.layers.size() == 1, "the maximized player is one composition layer (" + std::to_string(rig.layers.size()) + ")");
    if (rig.layers.empty()) return;
    const CompositionLayer cl = rig.layers[0];
    check(std::fabs(cl.width - 3.2f) < 0.01f && std::fabs(cl.height - 1.8f) < 0.01f && !cl.cylinder,
          "the layer is as large as the screen (3.2 x 1.8 m, flat)");
    const float deg = 2.0f * std::atan(1.6f / 3.0f) * 180.0f / kPi;
    std::printf("      image %dx%d for %.1f degrees across\n", cl.imageRect.extent.width, cl.imageRect.extent.height, deg);
    check(cl.imageRect.extent.width / deg >= 25.0f, "at least 25 texels per degree");

    int before = totalDraws();
    for (int i = 0; i < 20; ++i) rig.frame(0.002f * i, 0.001f * i, {0.002f * i, 0.0f, 0.001f * i});
    check(totalDraws() == before, "paused, the head moving 4 cm: the image is not drawn again (" +
                                      std::to_string(totalDraws() - before) + ")");
    before = totalDraws();
    auto mv = musicView(1);
    mv.elapsed += 1.0;
    mv.nowTimes = "1:49 / 4:12";
    r.setMusicView(0, mv);
    rig.frame(0, 0);
    rig.frame(0, 0);
    check(totalDraws() == before + 1, "a second later: drawn once");
    before = totalDraws();
    mv.title = "Another Title";
    r.setMusicView(0, mv);
    rig.frame(0, 0);
    mv.tab = 0;
    r.setMusicView(0, mv);
    rig.frame(0, 0);
    mv.volume = 0.3f;
    r.setMusicView(0, mv);
    rig.frame(0, 0);
    check(totalDraws() == before + 3, "title, tab, volume: drawn once each");

    Case curved = c;
    curved.curvature = 0.5f;
    placeScreen(r, 0, curved);
    for (int i = 0; i < 2; ++i) rig.frame(0, 0);
    check(rig.layers.size() == 1 && rig.layers[0].cylinder, "a curved screen: a cylinder layer");

    Case far = c;
    far.dist = 9.0f;
    placeScreen(r, 0, far);
    for (int i = 0; i < 2; ++i) rig.frame(0, 0);
    check(rig.layers.size() == 1 && rig.layers[0].imageRect.extent.width < cl.imageRect.extent.width / 2,
          "farther away: a smaller image, so the compositor never minifies it");

    placeScreen(r, 0, c, -3.3f);
    r.setMultiScreen(true, 0);
    for (int s = 1; s < 3; ++s) {
        setContent(r, s, s == 1 ? 2 : 0);
        placeScreen(r, s, c, s == 1 ? 0.0f : 3.3f);
    }
    for (int i = 0; i < 3; ++i) rig.frame(0, 0);
    check(rig.layers.size() == 3, "three music screens: three layers (" + std::to_string(rig.layers.size()) + ")");
    before = totalDraws();
    for (int i = 0; i < 5; ++i) rig.frame(0.001f * i, 0);
    check(totalDraws() == before, "three music screens at rest: nothing drawn");
    for (int s = 1; s < 3; ++s) {
        r.setScreenPlacement(s, {});
        r.setMusicView(s, {});
        r.clearVideo(s);
    }
    r.setMultiScreen(false, 0);

    // Music off: the same slot is a plain video layer again; and back.
    placeScreen(r, 0, c);
    r.setMusicView(0, {});
    for (int i = 0; i < 2; ++i) rig.frame(0, 0);
    check(rig.layers.size() == 1 && rig.layers[0].imageRect.extent.width == 1280, "music closed: the slot shows its video frame");
    setContent(r, 0, 1);
    g_refuseChains = true;
    Case near = c;
    near.dist = 2.0f;  // (needs a larger image than the swapchain the video had)
    placeScreen(r, 0, near);
    for (int i = 0; i < 3; ++i) rig.frame(0, 0);
    rig.readBack();
    float mid[3] = {0, 0, 0}, sumLuma = 0;
    for (int i = -40; i <= 40; ++i) {
        rig.look(yawPitch(0, 0), {}, {i * 0.004f, 0.02f, -1.0f}, mid);
        sumLuma += mid[0] + mid[1] + mid[2];
    }
    std::printf("      (no swapchain: %zu layers, the scene's brightness %.2f)\n", rig.layers.size(), sumLuma);
    check(rig.layers.empty() && sumLuma > 0.1f, "no swapchain: the player is drawn in the scene");
    // (A failed layer is tried again once the music view was closed.)
    g_refuseChains = false;
    r.setMusicView(0, {});
    for (int i = 0; i < 2; ++i) rig.frame(0, 0);
    r.setMusicView(0, musicView(1));
    for (int i = 0; i < 2; ++i) rig.frame(0, 0);
    check(rig.layers.size() == 1, "swapchains back: the player is a layer again");
}

// ---- The performance overlay ----
void statsOverlay(Rig& rig, const std::string& dir) {
    VulkanRenderer& r = rig.r;
    r.setControlBar(false);
    // Eyes 64 mm apart and turned outward by 4 degrees: each eye must still find the text at its own place.
    g_eyeInHead[0] = {yawPitch(0.07f, 0.01f), {-0.032f, 0.0f, 0.0f}};
    g_eyeInHead[1] = {yawPitch(-0.07f, 0.01f), {0.032f, 0.0f, 0.0f}};
    std::vector<std::string> lines = {"FPS 72.0   (13.9 ms)", "Eye 2160x2160 (native)", "CPU 31 %   GPU 545 / 800 MHz",
                                      "Power 10.88 W  (CPU 0.90  GPU 1.90  other 8.09)",
                                      "GPU eye 1.10  mdl 0.33  ui 0.83  vid 1.72 = 3.98 ms", "RAM 5210 / 15600 MB"};
    const int w = 900, h = 560;  // the part of the view the text is in, at the eye buffer's density
    const float px = 2.0f * std::tan(kEyeHalfFovDeg * kPi / 180.0f) / kEyePx;
    const auto dirAt = [&](int i, int j) { return V3{(i - 300 + 0.5f) * px, (260 - j + 0.5f) * px, -1.0f}; };
    const auto isStats = [](const CompositionLayer& cl) { return cl.headLocked; };
    const auto shot = [&](int e, const Image* img, const std::function<bool(const CompositionLayer&)>& pick) {
        std::vector<float> out(static_cast<std::size_t>(w) * h * 3);
        parallel(h, [&](int j) {
            for (int i = 0; i < w; ++i) {
                float c[3];
                rig.eyeLook(e, img, dirAt(i, j), pick, c);
                for (int k = 0; k < 3; ++k) out[(static_cast<std::size_t>(j) * w + i) * 3 + k] = c[k];
            }
        });
        return out;
    };
    // How much green text a view holds and its outline (pixels).
    struct Ink {
        double sum = 0;
        int l = 9999, r = -1, t = 9999, b = -1;
    };
    const auto ink = [&](const std::vector<float>& a) {
        Ink k;
        for (int j = 0; j < h; ++j) {
            for (int i = 0; i < w; ++i) {
                const float* c = &a[(static_cast<std::size_t>(j) * w + i) * 3];
                const float g2 = c[1] - 0.5f * (c[0] + c[2]);  // (the scene behind is grey)
                if (g2 < 0.08f) continue;
                k.sum += g2;
                k.l = std::min(k.l, i), k.r = std::max(k.r, i), k.t = std::min(k.t, j), k.b = std::max(k.b, j);
            }
        }
        return k;
    };
    // How far `b` is shifted against `a` (pixels; least squares over the brightness slopes, both a little blurred).
    const auto shift = [&](const std::vector<float>& a, const std::vector<float>& b, double& dx, double& dy) {
        const auto blur = [&](const std::vector<float>& s) {
            std::vector<double> o(static_cast<std::size_t>(w) * h);
            for (int j = 2; j < h - 2; ++j) {
                for (int i = 2; i < w - 2; ++i) {
                    double v = 0;
                    for (int y = -2; y <= 2; ++y) for (int x = -2; x <= 2; ++x) v += s[(static_cast<std::size_t>(j + y) * w + i + x) * 3 + 1];
                    o[static_cast<std::size_t>(j) * w + i] = v / 25;
                }
            }
            return o;
        };
        const auto p = blur(a), q = blur(b);
        double xx = 0, xy = 0, yy = 0, xt = 0, yt = 0;
        for (int j = 3; j < h - 3; ++j) {
            for (int i = 3; i < w - 3; ++i) {
                const std::size_t k = static_cast<std::size_t>(j) * w + i;
                const double gx = 0.5 * (p[k + 1] - p[k - 1]), gy = 0.5 * (p[k + w] - p[k - w]), t = p[k] - q[k];
                xx += gx * gx, xy += gx * gy, yy += gy * gy, xt += gx * t, yt += gy * t;
            }
        }
        const double det = xx * yy - xy * xy;
        dx = det > 0 ? (yy * xt - xy * yt) / det : 99;
        dy = det > 0 ? (xx * yt - xy * xt) / det : 99;
    };
    const auto save = [&](const std::string& name, std::vector<float> a) {
        for (float& v : a) v = 255.0f * std::pow(std::clamp(v, 0.0f, 1.0f), 1.0f / 2.2f);
        writePicture(dir + "/" + name + ".ppm", a, w, h);
    };
    const auto eyeImg = [&](int e) {
        r.waitIdle();
        return readImage(*chainOf(rig.eyes[e].handle), 0);
    };
    const auto statsCount = [&] {
        return static_cast<int>(std::count_if(rig.layers.begin(), rig.layers.end(), isStats));
    };

    // Where the eye buffers show it: no screen open.
    const std::size_t chainsOff = g_chains.size();
    r.setStats(true, lines);
    for (int i = 0; i < 3; ++i) rig.frame(0.2f, 0.1f);
    check(rig.layers.empty() && g_chains.size() == chainsOff, "no screen: the text stays in the eye buffers, nothing is made");
    Ink ref[2];
    std::vector<float> refImg[2];
    for (int e = 0; e < 2; ++e) {
        const Image img = eyeImg(e);
        refImg[e] = shot(e, &img, isStats);
        ref[e] = ink(refImg[e]);
    }
    save("stats_reference_left", refImg[0]);
    r.setStats(false, {});

    // Three bright screens over the whole view, the third in front of the text.
    const auto screens = [&](int n) {
        std::vector<uint8_t> y(640 * 360), uv(640 * 180, 128);
        for (int i = 0; i < 640 * 360; ++i) y[i] = static_cast<uint8_t>(((i % 640) / 40 + i / 640 / 40) % 2 ? 150 : 110);
        const Case at[3] = {{"", 0, 2.0f, 3.0f, 0, 0}, {"", 0, 1.0f, 2.6f, 0, 0}, {"", 0, 0.8f, 2.0f, 0, 0}};
        r.setMultiScreen(n > 1, 0);
        for (int s = 0; s < 3; ++s) {
            if (s < n) {
                r.updateVideoTexture(640, 360, y.data(), uv.data(), 1, false, s);
                placeScreen(r, s, at[s], s == 1 ? 1.0f : -0.3f);
            } else {
                r.setScreenPlacement(s, {});
                r.clearVideo(s);
            }
        }
    };
    screens(3);
    for (int i = 0; i < 3; ++i) rig.frame(0.0f, 0.0f);
    const std::size_t plain = rig.layers.size();
    const std::size_t chainsScreens = g_chains.size();
    check(plain == 3 && statsCount() == 0, "overlay off, three screens: three layers");
    int before = totalDraws();
    for (int i = 0; i < 10; ++i) rig.frame(0.001f * i, 0.0f);
    check(totalDraws() == before && g_chains.size() == chainsScreens, "overlay off: no image, nothing drawn");

    r.setStats(true, lines);
    rig.frame(0.0f, 0.0f);
    check(rig.layers.size() == plain + 2 && g_chains.size() == chainsScreens + 1, "overlay on: two more layers at once, one image");
    if (statsCount() != 2) return;
    rig.readBack();
    const CompositionLayer &la = rig.layers[plain], &lb = rig.layers[plain + 1];
    check(la.headLocked && lb.headLocked && la.eye == XR_EYE_VISIBILITY_LEFT && lb.eye == XR_EYE_VISIBILITY_RIGHT &&
              la.swapchain == lb.swapchain,
          "the topmost layers, head-locked, one per eye, the same image");
    std::printf("      image %dx%d texels shown\n", la.imageRect.extent.width, la.imageRect.extent.height);
    for (int e = 0; e < 2; ++e) {
        const char* const name = e == 0 ? "left" : "right";
        const Image img = eyeImg(e);
        check(ink(shot(e, &img, isStats)).sum > 0 && ink(shot(e, &img, [](const CompositionLayer&) { return false; })).sum == 0,
              std::string(name) + " eye: the text is no longer in the eye buffer");
        const auto layer = shot(e, nullptr, isStats);
        const Ink k = ink(layer);
        double dx = 0, dy = 0;
        shift(refImg[e], layer, dx, dy);
        std::printf("      %s eye: moved by %.3f, %.3f pixels; outline %d..%d x %d..%d (%d..%d x %d..%d), ink %.0f (%.0f)\n",
                    name, dx, dy, k.l, k.r, k.t, k.b, ref[e].l, ref[e].r, ref[e].t, ref[e].b, k.sum, ref[e].sum);
        check(ref[e].sum > 0 && std::fabs(dx) < 0.1 && std::fabs(dy) < 0.1 && std::abs(k.l - ref[e].l) <= 1 &&
                  std::abs(k.r - ref[e].r) <= 1 && std::abs(k.t - ref[e].t) <= 1 && std::abs(k.b - ref[e].b) <= 1,
              std::string(name) + " eye: in the same place and size as in the eye buffer");
        const Ink all = ink(shot(e, &img, [](const CompositionLayer&) { return true; }));
        check(all.sum > 0.75 * k.sum && std::abs(all.l - k.l) <= 2 && std::abs(all.r - k.r) <= 2, std::string(name) + " eye: readable over the screens");
        save(std::string("stats_three_screens_") + name, shot(e, &img, [](const CompositionLayer&) { return true; }));
        // Nearer than every other layer along the text (SteamVR's depth test between layers).
        const float d = std::fabs(dot3(V3{(e ? lb : la).pose.position.x, (e ? lb : la).pose.position.y, (e ? lb : la).pose.position.z} -
                                           V3{rig.views[e].pose.position.x, rig.views[e].pose.position.y, rig.views[e].pose.position.z},
                                       rot(rig.views[e].pose.orientation, {0, 0, -1})));
        check(d < 0.2f && d > 0.1f, std::string(name) + " eye: nearer than any other layer can be (0.2 m)");
    }

    before = totalDraws();
    for (int i = 0; i < 20; ++i) rig.frame(0.02f * i, 0.01f * i, {0.01f * i, 0.0f, 0.0f});
    check(totalDraws() == before && statsCount() == 2, "the same text while the head moves: not drawn again");
    lines[0] = "FPS 71.6   (14.0 ms)";
    r.setStats(true, lines);
    for (int i = 0; i < 5; ++i) rig.frame(0.0f, 0.0f);
    check(totalDraws() == before + 1, "a new text: drawn once");

    // The fallbacks: the text is in the eye buffers, no layer of it.
    const auto inEye = [&] {
        for (int i = 0; i < 2; ++i) rig.frame(0.0f, 0.0f);
        const Image img = eyeImg(0);
        return statsCount() == 0 && ink(shot(0, &img, isStats)).sum > 0.5 * ref[0].sum;
    };
    g_maxLayers = 5;  // the eye buffers, three screens: one left
    check(inEye(), "one layer free: drawn as before");
    rig.readBack();
    {
        const Image img = eyeImg(0);
        save("stats_no_layer_left", shot(0, &img, [](const CompositionLayer&) { return true; }));
    }
    g_maxLayers = 6;
    rig.frame(0.0f, 0.0f);
    check(statsCount() == 2 && rig.layers.size() + 1 == 6, "two layers free: on top, the limit just reached");
    g_maxLayers = 16;
    g_viewSpace = false;
    check(inEye(), "no head space: drawn as before");
    g_viewSpace = true;
    MusicAppTest::hub(r, true);
    before = totalDraws();
    check(inEye(), "the hub open: under it, as before");
    MusicAppTest::hub(r, false);
    for (int i = 0; i < 40; ++i) {
        rig.frame(0.0f, 0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(12));
    }
    check(statsCount() == 2, "the hub closed: over the screens again");
    screens(0);
    check(inEye(), "the screens closed: back in the eye buffers");
    screens(3);
    for (int i = 0; i < 3; ++i) rig.frame(0.0f, 0.0f);
    check(statsCount() == 2, "screens again: over them");
    r.setStats(false, {});
    rig.frame(0.0f, 0.0f);
    check(rig.layers.size() == plain && g_chains.size() == chainsScreens, "switched off: the image is released");
    g_refuseChains = true;
    r.setStats(true, lines);
    check(inEye(), "no swapchain: drawn as before");
    g_refuseChains = false;
    r.setStats(false, {});
    rig.frame(0.0f, 0.0f);

    // Everything at once: three 3D slideshows with their progress bars, the dock, the pinned music panel, a hand
    // with its laser on a screen.
    screens(0);
    r.setMultiScreen(true, 0);
    const Still s = makeStill(640, 360, 0);
    const Case at[3] = {{"", 0, 0.6f, 3.0f, 0, 0}, {"", 0, 0.6f, 3.0f, 0, 0}, {"", 0, 0.6f, 3.0f, 0, 0}};
    const auto slideshow = [&](int n3d, int bars) {
        for (int k = 0; k < 3; ++k) {
            r.setPictureSlot(k, true);
            r.updateWebFrame(k, s.rgba.data(), s.w, s.h);
            r.setPictureDepthConfig(k, k < n3d, Depth3DParams{});
            r.setScreenProgress(k, k < bars ? 0.4f : -1.0f);
            placeScreen(r, k, at[k], (k - 1) * 2.0f);
        }
    };
    slideshow(3, 3);
    VulkanRenderer::MiniPlayer mini;
    mini.active = true;
    mini.title = "Sample Title Number Five";
    r.setMiniPlayer(mini);
    r.setMusicView(VulkanRenderer::kMusicPanelViewSlot, musicView(1));
    VulkanRenderer::MusicPanel p;
    p.visible = p.open = p.pinned = true;
    p.tab = 1;
    r.setMusicPanel(p);
    r.setControlBar(true);
    r.setDrawModels(true);
    VulkanRenderer::ControllerVis hand, off;
    hand.active = true;
    hand.position[0] = 0.1f, hand.position[1] = -0.1f, hand.position[2] = -0.4f;
    const auto settle = [&] {
        for (int i = 0; i < 40; ++i) {
            r.setControllers(off, hand);
            rig.frame(0.0f, 0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
        }
    };
    settle();
    const int most = static_cast<int>(rig.layers.size()) + 1;
    r.setStats(true, lines);
    settle();
    const int counted = MusicAppTest::layersCounted(r);
    std::printf("      everything at once without the overlay: %d layers (counted as %d) of %u\n", most, counted, g_maxLayers);
    check(most <= counted && most <= static_cast<int>(g_maxLayers), "the count is never too low");
    std::printf("      ... with it: %zu layers\n", rig.layers.size() + 1);
    check(statsCount() == 0 && static_cast<int>(rig.layers.size()) + 1 == most, "no layer free there: the text stays under the screens");
    slideshow(3, 0);  // three 3D screens (videos or pictures) without bars
    settle();
    std::printf("      three 3D screens, dock, music panel, hand, laser, cursor and overlay: %zu layers\n", rig.layers.size() + 1);
    check(statsCount() == 2 && rig.layers.size() + 1 <= g_maxLayers, "three 3D screens and everything else: the overlay still fits");
    r.setStats(false, {});
}

// The dock layer's own image (its texels: what the compositor gets), sampled in panel metres.
struct DockShot {
    std::shared_ptr<Image> img;
    CompositionLayer cl{};
    float cx = 0.0f, cy = 0.0f;  // the layer's centre in panel metres
    void at(float x, float y, float out[4]) const {
        img->sample(cl.imageRect.offset.x + (0.5f + (x - cx) / cl.width) * cl.imageRect.extent.width,
                    cl.imageRect.offset.y + (0.5f - (y - cy) / cl.height) * cl.imageRect.extent.height, out);
    }
};

void dockPictures(Rig& rig, const std::string& dir) {
    namespace dl = dock;
    VulkanRenderer& r = rig.r;
    r.setMusicView(0, {});
    r.setPanelCurve(0.0f);
    r.setControlBar(true);
    struct State {
        const char* name;
        bool open, transport, row;
        int hover;
        float textScale;
    };
    const State states[] = {{"closed", false, true, false, -1, 1.2f},
                            {"closed_hover", false, true, false, dl::kStripArrow, 1.2f},
                            {"open", true, true, false, -1, 1.2f},
                            {"open_hover", true, true, false, dl::kStripArrow, 1.2f},
                            {"music_only_closed", false, false, false, -1, 1.2f},
                            {"music_only_open_big_text", true, false, false, dl::kStripArrow, 1.75f},
                            {"row_open", true, true, true, -1, 1.2f},
                            {"row_closed_hover", false, true, true, dl::kStripArrow, 1.2f}};
    std::map<std::string, DockShot> shots;
    for (const State& s : states) {
        MusicAppTest::textScale(r, s.textScale);
        VulkanRenderer::MiniPlayer mini;
        mini.active = true;
        mini.title = "Sample Title Number Five";
        mini.artist = "Example Artist";
        mini.elapsed = 108.0;
        mini.duration = 252.0;
        mini.showTransport = s.transport;
        mini.panelOpen = s.open;
        r.setMiniPlayer(mini);
        r.setMusicView(VulkanRenderer::kMusicPanelViewSlot, musicView(1));
        VulkanRenderer::MusicPanel p;
        p.visible = true;
        p.open = s.open;
        p.tab = 1;
        p.elapsed = 108.0;
        p.duration = 252.0;
        p.volume = 0.7f;
        r.setMusicPanel(p);
        MusicAppTest::screenRow(r, s.row);
        MusicAppTest::hover(r, s.hover);
        for (int i = 0; i < 60; ++i) {
            rig.frame(0.3f, -0.45f);
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
        }
        check(std::fabs(MusicAppTest::drawer(r) - (s.open ? 1.0f : 0.0f)) < 1e-3f, std::string(s.name) + ": the drawer is where it belongs");
        rig.readBack();
        // The whole view (dock and panel), 74 degrees across.
        const int w = 1600, h = 760;
        const float span = std::tan(37.0f * kPi / 180.0f);
        std::vector<uint8_t> px(static_cast<std::size_t>(w) * h * 3);
        const XrQuaternionf q = yawPitch(-0.24f, -0.50f);
        parallel(h, [&](int j) {
            for (int i = 0; i < w; ++i) {
                const float k = 2.0f * span / w;
                float c[3];
                rig.look(q, {}, {(i - w * 0.5f) * k, (h * 0.5f - j) * k, -1.0f}, c);
                for (int e = 0; e < 3; ++e) {
                    const float l = std::clamp(c[e], 0.0f, 1.0f);
                    px[(static_cast<std::size_t>(j) * w + i) * 3 + e] = static_cast<uint8_t>(
                        255.0f * (l <= 0.0031308f ? 12.92f * l : 1.055f * std::pow(l, 1 / 2.4f) - 0.055f) + 0.5f);
                }
            }
        });
        if (FILE* fp = std::fopen((dir + "/dock_" + s.name + ".ppm").c_str(), "wb")) {
            std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
            std::fwrite(px.data(), 1, px.size(), fp);
            std::fclose(fp);
        }
        // The dock's layer: the widest one.
        const CompositionLayer* best = nullptr;
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.width > 1.6f && cl.width < 1.8f && (!best || cl.width > best->width)) best = &cl;
        }
        if (!best) {
            check(false, std::string(s.name) + ": the dock has its layer");
            continue;
        }
        const auto it = rig.cache.find(reinterpret_cast<uint64_t>(best->swapchain));
        DockShot d;
        d.img = it->second.second;
        d.cl = *best;
        // (The window ends 3 cm under the dock's outline.)
        d.cy = dl::dockOutlineBottom(s.row, true) - 0.03f + 0.5f * best->height;
        shots[s.name] = d;
    }
    // The hub over the popped-out panel, then closed: the drawer waits for the hub's closing animation and slides
    // out beside the dock at full strength.
    {
        VulkanRenderer::MusicPanel p;
        p.visible = p.open = true;
        r.setMusicPanel(p);
        MusicAppTest::hover(r, -1);
        // Both run on the clock, and a busy PC draws only a few frames of them: so how long they take counts and
        // that a frame shows the drawer on its way (the best of a few tries), not how many frames there were.
        using Clock = std::chrono::steady_clock;
        const auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        int ghosts = 0, onTheWay = 0;
        bool beside = true, waits = true, solid = true, out = true;
        double waitMs = 1e9, slideMs = 1e9;
        for (int n = 0; n < 4 && (ghosts == 0 || onTheWay == 0); ++n) {
            MusicAppTest::hub(r, true);
            for (int i = 0; i < 25; ++i) {
                rig.frame(0.3f, -0.45f);
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
            }
            beside = beside && MusicAppTest::drawer(r) == 1.0f && r.musicPanelBesideHub();
            MusicAppTest::hub(r, false);
            const Clock::time_point closed = Clock::now();
            Clock::time_point lastIn = closed;
            for (int i = 0; i < 80 && (r.musicPanelBesideHub() || MusicAppTest::drawer(r) < 1.0f); ++i) {
                rig.frame(0.3f, -0.45f);
                const float e = MusicAppTest::drawer(r);
                if (e == 0.0f || r.musicPanelBesideHub()) lastIn = Clock::now();
                if (MusicAppTest::hubClosing(r)) {
                    ++ghosts;
                    waits = waits && r.musicPanelBesideHub();
                } else if (e > 0.0f && !r.musicPanelBesideHub()) {
                    onTheWay += e < 1.0f ? 1 : 0;
                    solid = solid && MusicAppTest::alpha(r) == 1.0f;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
            }
            out = out && MusicAppTest::drawer(r) == 1.0f;
            waitMs = std::min(waitMs, ms(closed, lastIn));
            slideMs = std::min(slideMs, ms(lastIn, Clock::now()));
        }
        std::printf("      (%d frames of the hub closing, the drawer after %.0f ms, out in %.0f ms, %d frames on its way)\n", ghosts, waitMs, slideMs, onTheWay);
        check(beside, "the hub open: the panel is beside it");
        check(ghosts > 0 && waits && waitMs > 60.0, "the hub closing: the panel goes with it");
        check(onTheWay > 0 && slideMs > 120.0 && solid && out, "then it slides out beside the dock (no fade)");
    }
    // Where the image changes between the button at rest and lit (closed -> open): inside the drawn pill, inside
    // its target, nowhere else on the strip.
    auto changed = [&](const char* a, const char* b, float x, float y) {
        float ca[4], cb[4];
        shots[a].at(x, y, ca);
        shots[b].at(x, y, cb);
        float d = 0.0f;
        for (int k = 0; k < 4; ++k) d = std::max(d, std::fabs(ca[k] - cb[k]));
        return d > 0.004f;
    };
    if (shots.count("closed") && shots.count("open")) {
        const float cy = dl::musicStripCentreY(false);
        float x0 = 9, x1 = -9, y0 = 9, y1 = -9;
        for (float y = cy - 0.049f; y <= cy + 0.049f; y += 0.001f) {
            for (float x = -0.79f; x <= 0.795f; x += 0.001f) {
                if (!changed("closed", "open", x, y)) continue;
                x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
            }
        }
        std::printf("      the button's pixels: x %.3f .. %.3f, y %+.3f .. %+.3f from the strip's centre\n", x0, x1, y0 - cy, y1 - cy);
        const float l = dl::kMusicStripPanelBtnX - dl::kMusicStripPanelBtnHw, rr = dl::kMusicStripPanelBtnX + dl::kMusicStripPanelBtnHw;
        check(std::fabs(x0 - l) < 0.003f && std::fabs(x1 - rr) < 0.003f && std::fabs(y0 - (cy - dl::kMusicStripPanelBtnHh)) < 0.003f &&
                  std::fabs(y1 - (cy + dl::kMusicStripPanelBtnHh)) < 0.003f,
              "the drawn pill is where the layout (and its target) says");
    }
}

// The hub's Music tab with a made-up library.
std::shared_ptr<const MusicSnapshot> madeUpLibrary(bool empty) {
    std::vector<MusicLibrary::Item> items;
    MusicLibrary::FolderCovers covers;
    const char* const kArtists[] = {"Mira Vale", "The Paper Lanterns", "Oskar Lindqvist Quartet", "Nova Harbour", "Juno & the Long Way Home", "Ektar"};
    const char* const kAlbums[] = {"Glass Rivers", "A Rather Long Album Title That Will Not Fit on Its Card", "Night Trains", "Tidal", "Low Sun", "Echo Park Diaries", "North"};
    auto add = [&](const std::string& folder, const std::string& title, const std::string& artist, const std::string& album,
                   const std::string& albumArtist, int track, int disc, int year, uint32_t root) {
        auto t = std::make_shared<MusicTrack>();
        t->path = folder + "/" + std::to_string(disc) + "-" + std::to_string(track) + ".flac";
        t->title = title;
        t->artist = artist;
        t->album = album;
        t->albumArtist = albumArtist;
        t->track = track;
        t->disc = disc;
        t->year = year;
        t->duration = 150.0 + 17.0 * track;
        items.push_back({t, root, 1});
    };
    if (!empty) {
        for (int a = 0; a < 6; ++a) {
            for (int b = 0; b < 1 + (a * 3 + 2) % 7; ++b) {
                const std::string album = kAlbums[(a + b) % 7];
                const std::string folder = "/music/" + std::to_string(a) + "/" + std::to_string(b);
                for (int t = 1; t <= 11; ++t) {
                    add(folder, t == 3 ? "A Song With an Unusually Long Name, Live at the Old Harbour Hall" : "Song Number " + std::to_string(t),
                        t == 5 ? std::string(kArtists[a]) + " feat. Mira Vale" : kArtists[a], album, kArtists[a], t > 6 ? t - 6 : t, t > 6 ? 2 : 1,
                        b % 4 == 3 ? 0 : 1994 + 3 * b, a == 5 ? 1u : 0u);
                }
                if (b % 3 != 2) covers[folder] = {"cover.jpg", static_cast<uint64_t>(a * 10 + b + 1)};
            }
        }
        for (int t = 1; t <= 9; ++t) add("/music/hits", "Hit " + std::to_string(t), kArtists[t % 5], "Summer Hits", "Various Artists", t, 1, 2011, 0);
        add("/music/loose", "field recording 03", "", "", "", 0, 1, 0, 0);
    }
    auto s = std::make_shared<MusicSnapshot>();
    s->loaded = true;
    s->library = MusicLibrary::build(std::move(items), covers);
    s->roots = {{"/music", MusicRootState::Ready, 1}, {"smb://nas/music", MusicRootState::Unavailable, 1}};
    for (const MusicAlbum& a : s->library->albums()) {
        const bool away = a.roots == std::vector<uint32_t>{1};
        s->albumStates.push_back({away ? MusicAvailability::None : MusicAvailability::All, away ? 1 : -1});
    }
    if (empty) return s;
    s->roots = {{"/home/x/Music", MusicRootState::Ready, 1250},
                {"smb://nas/Albums", MusicRootState::Unavailable, 5118},
                {"/run/media/card/Music", MusicRootState::Ready, 634},
                {"sftp://attic/tapes/Old Recordings and Other Things", MusicRootState::NeedsLogin, 112}};
    const auto played = [&](int album, const char* list) {
        MusicPlayedList p;
        p.album = album;
        p.source.kind = list ? MusicSource::Kind::Playlist : MusicSource::Kind::Album;
        if (list) p.source.playlist = list;
        s->playedLists.push_back(std::move(p));
    };
    played(4, nullptr);
    played(-1, "/p/Evening Walk.m3u8");
    played(1, nullptr);
    played(9, nullptr);
    played(-1, "/p/Songs for the Long Way Home.m3u8");
    played(12, nullptr);
    return s;
}

std::shared_ptr<const PlaylistTable> madeUpPlaylists(const MusicLibrary& lib) {
    auto t = std::make_shared<PlaylistTable>();
    t->loaded = true;
    const auto add = [&](const std::string& path, int songs, int step) -> PlaylistInfo& {
        PlaylistInfo p;
        p.path = path;
        p.id = playlistId(path);
        p.name = path.substr(path.rfind('/') + 1, path.rfind('.') - path.rfind('/') - 1);
        for (int i = 0; i < songs; ++i) {
            const MusicTrack& m = lib.track(static_cast<uint32_t>(i * step) % static_cast<uint32_t>(lib.size()));
            p.songs.push_back({m.path, m.title, m.duration, false});
        }
        t->lists.push_back(std::move(p));
        return t->lists.back();
    };
    PlaylistInfo& walk = add("/p/Evening Walk.m3u8", 24, 29);
    walk.songs[2] = {"/gone/a.flac", "Deleted Song", 201.0, true};
    walk.songs[4] = {"/elsewhere/b.flac", "Not in the library", 0.0, false};
    add("/p/Songs for the Long Way Home.m3u8", 112, 13);
    add("/q/Workout.m3u", 31, 1).linked = true;
    PlaylistInfo& gone = add("/q/Old Favourites.m3u", 0, 1);
    gone.linked = true;
    gone.available = false;
    PlaylistInfo& away = add("smb://nas/lists/Party.m3u8", 18, 17);
    away.linked = true;
    away.available = false;
    add("/p/Quiet.m3u8", 9, 31);
    add("/p/Empty.m3u8", 0, 1);
    return t;
}

// A layer's own image, over a dark room.
void writeLayer(const std::string& path, const Image& img) {
    std::vector<uint8_t> px(static_cast<std::size_t>(img.w) * img.h * 3);
    for (std::size_t i = 0; i < static_cast<std::size_t>(img.w) * img.h; ++i) {
        for (std::size_t c = 0; c < 3; ++c) {
            const float l = std::clamp(img.px[i * 4 + c] + 0.02f * (1.0f - img.px[i * 4 + 3]), 0.0f, 1.0f);
            px[i * 3 + c] = static_cast<uint8_t>(255.0f * (l <= 0.0031308f ? 12.92f * l : 1.055f * std::pow(l, 1 / 2.4f) - 0.055f) + 0.5f);
        }
    }
    if (FILE* fp = std::fopen(path.c_str(), "wb")) {
        std::fprintf(fp, "P6\n%d %d\n255\n", img.w, img.h);
        std::fwrite(px.data(), 1, px.size(), fp);
        std::fclose(fp);
    }
}

void libraryPictures(Rig& rig, const std::string& dir) {
    namespace ml = musiclib;
    musicLibrarySwitchForTest = true;  // (it is parked: app/music_library_switch.hpp)
    VulkanRenderer& r = rig.r;
    r.setMusicView(0, {});
    r.setPanelCurve(0.0f);
    r.setMusicTab(true);
    const auto full = madeUpLibrary(false), none = madeUpLibrary(true);
    const auto lists = madeUpPlaylists(*full->library);
    auto checked = std::make_shared<std::vector<MusicRootProgress>>();
    for (const MusicRoot& root : full->roots) {
        MusicRootProgress p;
        p.path = root.path;
        p.lastChecked = 1700000000;
        checked->push_back(p);
    }
    checked->back().firstScan = checked->back().scanning = false;
    (*checked)[2].scanning = true;
    (*checked)[2].toRead = 634;
    (*checked)[2].read = 420;
    const std::shared_ptr<const std::vector<MusicRootProgress>> progress = checked;
    const auto idOf = [&](const char* title) {
        const auto& albums = full->library->albums();
        for (uint32_t i = 0; i < albums.size(); ++i) {
            if (albums[i].title == title && full->albumState(i).available == MusicAvailability::All) return albums[i].id;
        }
        return uint64_t{0};
    };
    struct Shot {
        const char* name;
        std::shared_ptr<const MusicSnapshot> snap;
        std::function<void(ml::View&)> go;
        float textScale;
        bool music, scan;
    };
    const uint64_t artist = full->library->artists()[2].id;  // (one with several albums)
    const auto section = [](ml::Section to) { return [to](ml::View& v) { v.openSection(to); }; };
    const auto list = [](const char* path) { return [path](ml::View& v) { v.openPlaylist(playlistId(path)); }; };
    const auto awayAlbum = [&](ml::View& v) {
        for (uint32_t i = 0; i < full->library->albums().size(); ++i) {
            if (full->albumState(i).available == MusicAvailability::None) { v.openAlbum(full->library->albums()[i].id); return; }
        }
    };
    const auto nothing = [](ml::View&) {};
    const auto search = [](const char* text) { return [text](ml::View& v) { v.search(text); }; };
    const Shot shots[] = {
        {"albums_120", full, nothing, 1.2f, true, false},
        {"albums_085", full, nothing, 0.85f, false, true},
        {"albums_175", full, nothing, 1.75f, true, false},
        {"artists_120", full, [](ml::View& v) { v.openSection(ml::Section::Artists); }, 1.2f, true, false},
        {"artists_175", full, [](ml::View& v) { v.openSection(ml::Section::Artists); }, 1.75f, true, false},
        {"album_120", full, [&](ml::View& v) { v.openAlbum(idOf("Glass Rivers")); }, 1.2f, true, false},
        {"album_120_no_music", full, [&](ml::View& v) { v.openAlbum(idOf("Night Trains")); }, 1.2f, false, false},
        {"album_175", full, [&](ml::View& v) { v.openAlbum(idOf("Glass Rivers")); }, 1.75f, true, false},
        {"album_hits_120", full, [&](ml::View& v) { v.openAlbum(idOf("Summer Hits")); }, 1.2f, true, false},
        {"artist_120", full, [&](ml::View& v) { v.openArtist(artist); }, 1.2f, true, false},
        {"artist_175", full, [&](ml::View& v) { v.openArtist(artist); }, 1.75f, true, false},
        {"empty_120", none, nothing, 1.2f, false, false},
        {"empty_175", none, nothing, 1.75f, false, false},
        {"reading_120", none, nothing, 1.2f, false, true},
        {"playlists_120", full, section(ml::Section::Playlists), 1.2f, true, false},
        {"playlists_085", full, section(ml::Section::Playlists), 0.85f, true, false},
        {"playlists_175", full, section(ml::Section::Playlists), 1.75f, true, false},
        {"playlist_120", full, list("/p/Evening Walk.m3u8"), 1.2f, true, false},
        {"playlist_100", full, list("/p/Evening Walk.m3u8"), 1.0f, false, false},
        {"playlist_175", full, list("/p/Songs for the Long Way Home.m3u8"), 1.75f, true, false},
        {"playlist_away_120", full, list("smb://nas/lists/Party.m3u8"), 1.2f, false, false},
        {"recent_120", full, section(ml::Section::Recent), 1.2f, true, false},
        {"recent_085", full, section(ml::Section::Recent), 0.85f, true, false},
        {"recent_175", full, section(ml::Section::Recent), 1.75f, true, false},
        {"folders_120", full, section(ml::Section::Folders), 1.2f, true, false},
        {"folders_085", full, section(ml::Section::Folders), 0.85f, true, false},
        {"folders_175", full, section(ml::Section::Folders), 1.75f, true, false},
        {"album_away_120", full, awayAlbum, 1.2f, true, false},
        {"album_away_175", full, awayAlbum, 1.75f, true, false},
        {"no_playlists_120", none, section(ml::Section::Playlists), 1.2f, true, false},
        {"search_120", full, search("a"), 1.2f, true, false},
        {"search_085", full, search("glass"), 0.85f, false, false},
        {"search_175", full, search("a"), 1.75f, true, false},
        {"search_nothing_120", full, search("no such music"), 1.2f, false, false},
        {"letter_120", full, [](ml::View& v) { v.scrollTo(0.6f, 1.2f); }, 1.2f, true, false},
    };
    for (const Shot& s : shots) {
        MusicAppTest::textScale(r, s.textScale);
        ml::View view;
        MusicScanProgress scan;
        auto roots = progress;
        if (s.scan) {
            MusicRootProgress p;
            p.path = "/music";
            p.scanning = p.firstScan = true;
            p.found = p.toRead = 1250;
            p.read = 420;
            static_cast<MusicScanCounts&>(scan) = p;
            scan.scanning = true;
            roots = std::make_shared<const std::vector<MusicRootProgress>>(1, p);
        }
        view.update(s.snap, scan, roots, s.snap == full ? lists : std::make_shared<const PlaylistTable>(PlaylistTable{true, {}}));
        s.go(view);
        ml::FrameInput in;
        in.textScale = s.textScale;
        in.musicOpen = s.music;
        in.scrolling = std::strncmp(s.name, "letter", 6) == 0;
        in.now = 1700000000 + 3600;
        in.placeName = [](const std::string& p) {
            return std::string(p.rfind("smb://nas", 0) == 0 ? "Shelf Server" : p.rfind("/run/media", 0) == 0 ? "SD card" : "");
        };
        if (s.snap->library->size() > 0) {
            const int a = view.pageAlbum();
            if (a >= 0) in.playing = full->library->track(full->library->albums()[static_cast<std::size_t>(a)].tracks[3]).path;
        }
        const ml::Frame f = view.frame(in);
        for (const ml::Element& e : f.elements) {
            if (e.coverSlot >= 0 && !e.coverKey.empty()) r.updateLibraryCover(e.coverSlot, e.coverKey, coverPicture(256, e.coverSlot).data(), 256);
        }
        r.setBrowserHints({{"A", f.enterLabel}, {"B", f.backLabel}, {"Y", "Options"}, {"Bumpers", "Tab"}});
        r.setMusicLibrary(f);
        for (int i = 0; i < 40; ++i) {
            rig.frame(0.0f, 0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
        }
        rig.readBack();
        const int w = 1800, h = 1160;
        const float span = std::tan(35.0f * kPi / 180.0f);
        std::vector<uint8_t> px(static_cast<std::size_t>(w) * h * 3);
        parallel(h, [&](int j) {
            for (int i = 0; i < w; ++i) {
                const float k = 2.0f * span / w;
                float c[3];
                rig.look(yawPitch(0.0f, 0.0f), {}, {(i - w * 0.5f) * k, (h * 0.5f - j) * k, -1.0f}, c);
                for (int e = 0; e < 3; ++e) {
                    const float l = std::clamp(c[e], 0.0f, 1.0f);
                    px[(static_cast<std::size_t>(j) * w + i) * 3 + e] = static_cast<uint8_t>(
                        255.0f * (l <= 0.0031308f ? 12.92f * l : 1.055f * std::pow(l, 1 / 2.4f) - 0.055f) + 0.5f);
                }
            }
        });
        if (FILE* fp = std::fopen((dir + "/library_" + s.name + ".ppm").c_str(), "wb")) {
            std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
            std::fwrite(px.data(), 1, px.size(), fp);
            std::fclose(fp);
        }
        check(f.visible && !f.elements.empty() == (std::strcmp(s.name, "reading_120") != 0), std::string(s.name) + ": drawn");
    }
    r.setMusicLibrary({});
    r.setMusicTab(false);

    // The side panel's Library tab, as its own layer shows it.
    MusicAppTest::hub(r, false);
    r.setControlBar(true);
    struct Small {
        const char* name;
        std::function<void(ml::View&)> go;
        float textScale;
        int hover;
        const char* notice;
    };
    const Small small[] = {
        {"albums_120", section(ml::Section::Albums), 1.2f, ml::kHitItem + 2, ""},
        {"albums_085", section(ml::Section::Albums), 0.85f, ml::kHitItemPlay + 1, ""},
        {"albums_175", section(ml::Section::Albums), 1.75f, ml::kHitItem + 1, ""},
        {"artists_120", section(ml::Section::Artists), 1.2f, -1, ""},
        {"recent_120", section(ml::Section::Recent), 1.2f, ml::kHitSectionFirst + 1, ""},
        {"playlists_100", section(ml::Section::Playlists), 1.0f, -1, ""},
        {"album_120", [&](ml::View& v) { v.openAlbum(idOf("Glass Rivers")); }, 1.2f, ml::kHitItem + 1, "Added track to queue"},
        {"album_085", [&](ml::View& v) { v.openAlbum(idOf("Glass Rivers")); }, 0.85f, ml::kHitItemQueue + 2, ""},
        {"album_175", [&](ml::View& v) { v.openAlbum(idOf("Glass Rivers")); }, 1.75f, -1, ""},
        {"album_away_120", awayAlbum, 1.2f, -1, ""},
        {"artist_120", [&](ml::View& v) { v.openArtist(artist); }, 1.2f, -1, ""},
        {"playlist_120", list("/p/Evening Walk.m3u8"), 1.2f, -1, ""},
        {"tooltip_120", section(ml::Section::Albums), 1.2f, -2, ""},
    };
    for (const Small& s : small) {
        MusicAppTest::textScale(r, s.textScale);
        ml::View view(ml::View::Panel);
        view.update(full, {}, progress, lists);
        s.go(view);
        ml::FrameInput in;
        in.textScale = s.textScale;
        in.musicOpen = true;
        if (const int a = view.pageAlbum(); a >= 0) in.playing = full->library->track(full->library->albums()[static_cast<std::size_t>(a)].tracks[3]).path;
        const ml::Frame f = view.frame(in);
        for (const ml::Element& e : f.elements) {
            if (e.coverSlot >= 0 && !e.coverKey.empty()) r.updateLibraryCover(e.coverSlot, e.coverKey, coverPicture(256, e.coverSlot).data(), 256);
        }
        r.setMusicPanelLibrary(f);
        VulkanRenderer::MiniPlayer mini;
        mini.active = mini.panelOpen = true;
        mini.title = "Sample Title Number Five";
        r.setMiniPlayer(mini);
        r.setMusicView(VulkanRenderer::kMusicPanelViewSlot, musicView(1));
        VulkanRenderer::MusicPanel p;
        p.visible = p.open = p.pinned = true;
        p.tab = static_cast<int>(MusicPanelTab::Library);
        p.duration = 252.0;
        p.elapsed = 108.0;
        p.notice = s.notice;
        r.setMusicPanel(p);
        const int hover = s.hover == -2 ? kMusicHitPanelTabQueue : s.hover >= 0 ? kMusicHitLibraryBase + s.hover : -1;
        for (int i = 0; i < 40; ++i) {
            MusicAppTest::panelHover(r, hover);
            rig.frame(0.3f, -0.45f);
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
        }
        rig.readBack();
        const CompositionLayer* best = nullptr;  // the panel's layer: taller than wide
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.height > cl.width && cl.height > 0.8f && cl.height < 1.3f) best = &cl;
        }
        if (!best) {
            for (const CompositionLayer& cl : rig.layers) std::printf("      layer %.2f x %.2f\n", cl.width, cl.height);
        }
        check(best != nullptr, std::string("panel ") + s.name + ": it has its layer");
        if (best) writeLayer(dir + "/panel_" + s.name + ".ppm", *rig.cache.find(reinterpret_cast<uint64_t>(best->swapchain))->second.second);
    }
    r.setMusicPanel({});
}
// From one page of the hub to another: no closing animation in between (the old page would shrink away and the new
// one pop up: a flicker). Closing the hub from Files, Music or Settings plays it.
void hubPages(Rig& rig) {
    VulkanRenderer& r = rig.r;
    const char* const names[] = {"Files", "Music", "Settings", "Downloads"};
    const auto frames = [&](int n) {
        bool closing = false;
        for (int i = 0; i < n; ++i) {
            rig.frame(0.0f, 0.0f);
            closing = closing || MusicAppTest::hubClosing(r);
        }
        return closing;
    };
    for (int from = 0; from < 4; ++from) {
        for (int to = 0; to < 4; ++to) {
            if (from == to) continue;
            MusicAppTest::hubPage(r, from);
            frames(3);
            MusicAppTest::hubPage(r, to);
            check(!frames(2), std::string("the hub from ") + names[from] + " to " + names[to] + ": at once");
        }
    }
    for (int from = 0; from < 3; ++from) {
        MusicAppTest::hubPage(r, from);
        frames(3);
        MusicAppTest::hubPage(r, -1);
        check(frames(1), std::string("the hub closed from ") + names[from] + ": it fades out");
        for (int i = 0; i < 100 && frames(1); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// The bar under a running slideshow: seen in the corner of the eye, so thin and calm, but never flickering.
void slideshowBar(Rig& rig, const std::string& dir) {
    VulkanRenderer& r = rig.r;
    r.setControlBar(false);
    r.setPictureSlot(0, true);
    Still s = makeStill(1920, 1080, 0);
    // (The bar touches the picture: black where the measuring reaches into it.)
    for (std::size_t i = static_cast<std::size_t>(s.w) * static_cast<std::size_t>(s.h * 19 / 20) * 4; i + 3 < s.rgba.size(); i += 4) {
        s.rgba[i] = s.rgba[i + 1] = s.rgba[i + 2] = 0;
    }
    r.updateWebFrame(0, s.rgba.data(), s.w, s.h);
    r.setScreenProgress(0, 0.6f);
    const float pxPerTan = kDisplayPxPerDeg * 180.0f / kPi;
    struct Screen {
        const char* name;
        float h, dist, curvature;
        double most;  // the brightness a still bar may change by while the head moves, share of it
    };
    const Screen screens[] = {{"1.8 m at 3 m", 1.8f, 3.0f, 0.0f, 0.04}, {"1.8 m at 3 m, curved", 1.8f, 3.0f, 0.5f, 0.04}, {"2.7 m at 2 m", 2.7f, 2.0f, 0.0f, 0.03},
                              {"1.0 m at 3 m", 1.0f, 3.0f, 0.0f, 0.08}, {"0.6 m at 4 m", 0.6f, 4.0f, 0.0f, 0.25}};
    std::printf("%-22s %9s %9s %9s %9s %9s\n", "screen", "height px", "fill", "track", "flicker", "in scene");
    for (const Screen& c : screens) {
        placeScreen(r, 0, {"bar", 0, c.h / 1.8f, c.dist, 0.0f, c.curvature});
        const auto settle = [&] {
            for (int i = 0; i < 4; ++i) rig.frame(0, 0);
            rig.readBack();
        };
        r.setUiLayerEnabled(true);
        settle();
        bool there = false;
        CompositionLayer bar{};
        for (const CompositionLayer& cl : rig.layers) {
            if ((cl.cylinder ? cl.radius * cl.centralAngle / cl.aspectRatio : cl.height) < 0.1f) bar = cl, there = true;
        }
        check(there, std::string(c.name) + ": the bar has its layer");
        if (!there) continue;
        const float layerH = bar.cylinder ? bar.radius * bar.centralAngle / bar.aspectRatio : bar.height;
        // The bar's middle at a place of its width (-1..1), as the head sees it: x and y at one metre, and how far.
        const auto place = [&](float along) {
            const float ang = 0.5f * along * bar.centralAngle;
            const V3 local = bar.cylinder ? V3{bar.radius * std::sin(ang), 0.0f, -bar.radius * std::cos(ang)} : V3{0.5f * along * bar.width, 0.0f, 0.0f};
            const V3 w = rot(bar.pose.orientation, local) + V3{bar.pose.position.x, bar.pose.position.y, bar.pose.position.z};
            return V3{w.x / -w.z, w.y / -w.z, -w.z};
        };
        const auto lum = [&](float x, float y) {
            float rgb[3];
            rig.look(yawPitch(0, 0), {}, {x, y, -1.0f}, rgb);
            return 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
        };
        // The bar's light over its height, in display pixels at full white, without the background's; with a few
        // places next to each other averaged (the eye buffer's pixels are larger than the display's).
        const auto light = [&](float along) {
            double all = 0.0;
            for (int n = 0; n < 9; ++n) {
                const V3 m = place(along + 0.004f * n);
                const float reach = 0.5f * c.h * (0.028f / 0.9f) / m.z;  // (over the picture's black edge)
                const double dark = 0.5 * (lum(m.x, m.y - reach) + lum(m.x, m.y + reach));
                constexpr int kSteps = 400;
                for (int k = 0; k < kSteps; ++k) all += (lum(m.x, m.y + reach * (2.0f * (k + 0.5f) / kSteps - 1.0f)) - dark) * 2.0 * reach / kSteps * pxPerTan / 9.0;
            }
            return all;
        };
        const float heightPx = layerH * 0.4f / place(0.0f).z * pxPerTan;  // (kBarFill: the bar's share of its layer)
        const double fill = light(-0.5f), track = light(0.7f);
        // Its brightest line on the display (one bilinear sample per pixel, the eye's blur) in 16 steps of one pixel.
        const V3 at = place(-0.5f);
        const double dark = lum(at.x, at.y - 0.5f * c.h * (0.028f / 0.9f) / at.z);
        double mean = 0.0, sq = 0.0;
        for (int f = 0; f < 16; ++f) {
            double sum = 0.0, wsum = 0.0;
            for (int j = -6; j <= 6; ++j) {
                const float off = j + f / 16.0f, w = std::exp(-0.5f * off * off / 0.81f);
                sum += w * (lum(at.x, at.y + off / pxPerTan) - dark);
                wsum += w;
            }
            mean += sum / wsum / 16.0;
            sq += sum / wsum * (sum / wsum) / 16.0;
        }
        const double flicker = mean > 0.0 ? std::sqrt(std::max(0.0, sq - mean * mean)) / mean : 1.0;
        if (!dir.empty()) {
            const int w = 1400, h = 420;
            const float y0 = place(0.0f).y;
            std::vector<float> px(static_cast<std::size_t>(w) * h * 3);
            parallel(h, [&](int y) {
                for (int x = 0; x < w; ++x) {
                    float rgb[3];
                    rig.look(yawPitch(0, 0), {}, {(x + 0.5f - w * 0.5f) / pxPerTan, y0 + (h * 0.75f - y - 0.5f) / pxPerTan, -1.0f}, rgb);
                    for (int k = 0; k < 3; ++k) px[(static_cast<std::size_t>(y) * w + x) * 3 + k] = 255.0f * std::pow(std::clamp(rgb[k], 0.0f, 1.0f), 1.0f / 2.2f);
                }
            });
            writePicture(dir + "/bar_" + std::to_string(static_cast<int>(c.h * 10)) + "_at_" + std::to_string(static_cast<int>(c.dist)) + (c.curvature > 0.0f ? "_curved" : "") + ".ppm", px, w, h);
        }
        r.setUiLayerEnabled(false);
        settle();
        const double sceneFill = light(-0.5f), sceneTrack = light(0.7f);
        r.setUiLayerEnabled(true);
        std::printf("%-22s %9.2f %9.3f %9.3f %8.1f%% %5.2f %5.2f\n", c.name, heightPx, fill, track, 100.0 * flicker, sceneFill / fill, sceneTrack / track);
        check(heightPx > 1.0f && track > 0.0 && fill > 2.0 * track, std::string(c.name) + ": there, the elapsed part stands out");
        check(flicker < c.most, std::string(c.name) + ": it does not flicker");
        check(std::fabs(sceneFill / fill - 1.0) < 0.15 && std::fabs(sceneTrack / track - 1.0) < 0.15, std::string(c.name) + ": drawn into the scene it is the same bar");
    }
}

// What the eyes see, `spanDeg` to either side of a direction.
// (Returns the share of bright points: text, icons, covers.)
double writeView(Rig& rig, const std::string& path, float yaw, float pitch, float spanDeg, int w, int h) {
    const float span = std::tan(spanDeg * kPi / 180.0f);
    std::vector<uint8_t> px(static_cast<std::size_t>(w) * h * 3);
    const XrQuaternionf q = yawPitch(yaw, pitch);
    parallel(h, [&](int j) {
        for (int i = 0; i < w; ++i) {
            const float k = 2.0f * span / w;
            float c[3];
            rig.look(q, {}, {(i - w * 0.5f) * k, (h * 0.5f - j) * k, -1.0f}, c);
            for (int e = 0; e < 3; ++e) {
                const float l = std::clamp(c[e], 0.0f, 1.0f);
                px[(static_cast<std::size_t>(j) * w + i) * 3 + e] =
                    static_cast<uint8_t>(255.0f * (l <= 0.0031308f ? 12.92f * l : 1.055f * std::pow(l, 1 / 2.4f) - 0.055f) + 0.5f);
            }
        }
    });
    if (FILE* fp = path.empty() ? nullptr : std::fopen(path.c_str(), "wb")) {
        std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
        std::fwrite(px.data(), 1, px.size(), fp);
        std::fclose(fp);
    }
    std::size_t bright = 0;
    for (std::size_t i = 0; i < px.size(); i += 3) bright += px[i] + px[i + 1] + px[i + 2] > 3 * 110 ? 1 : 0;
    return static_cast<double>(bright) / (static_cast<double>(w) * h);
}

// The menu's surface, from the hub's own layer (its centre in panel metres is known): where a panel point is.
struct MenuSurface {
    CompositionLayer cl{};
    float cy = 0.0f;
    V3 at(float x, float y) const {
        const V3 p = cl.cylinder ? V3{cl.radius * std::sin(x / cl.radius), y - cy, -cl.radius * std::cos(x / cl.radius)}
                                 : V3{x, y - cy, 0.0f};
        return V3{cl.pose.position.x, cl.pose.position.y, cl.pose.position.z} + rot(cl.pose.orientation, p);
    }
};
// A corner of a layer in the world (sx, sy = -1 or 1).
V3 layerCorner(const CompositionLayer& cl, float sx, float sy) {
    V3 p{sx * 0.5f * cl.width, sy * 0.5f * cl.height, 0.0f};
    if (cl.cylinder) {
        const float a = sx * 0.5f * cl.centralAngle;
        p = {cl.radius * std::sin(a), sy * 0.5f * cl.radius * cl.centralAngle / cl.aspectRatio, -cl.radius * std::cos(a)};
    }
    return V3{cl.pose.position.x, cl.pose.position.y, cl.pose.position.z} + rot(cl.pose.orientation, p);
}

// The music side panel beside the hub.
void hubPanel(Rig& rig, const std::string& dir, bool inScene) {
    namespace dl = dock;
    namespace hs = hub_strip;
    using VR = VulkanRenderer;
    VR& r = rig.r;
    constexpr float kYaw = -0.30f;  // (towards the panel; the menu itself does not turn with the head here)
    r.setMusicView(0, {});
    r.setControlBar(true);
    // The Files page with made-up folders and files.
    std::vector<VR::BrowserItem> items;
    for (int i = 0; i < 9; ++i) {
        VR::BrowserItem it;
        it.isDir = i < 3;
        it.name = it.isDir ? "Sample Folder " + std::to_string(i + 1) : "Sample Song Number " + std::to_string(i + 1) + ".flac";
        it.path = "/made-up/" + it.name;
        it.detail = it.isDir ? "12 items" : "FLAC";
        items.push_back(it);
    }
    const auto files = [&](bool on) {
        r.setBrowserItems(on, "Files", items, 4, "9 items");
        r.setBrowserCrumbs({"Home", "Music"});
        r.setBrowserHints({{"A", "Play"}, {"B", "Back"}, {"Y", "Options"}, {"Bumpers", "Tab"}});
    };
    VR::MiniPlayer mini;
    VR::MusicPanel p;
    const auto cover = coverPicture(1000, 1);
    const auto music = [&](bool on, bool open) {
        mini = {};
        p = {};
        if (on) {
            mini.active = true;
            mini.title = "A Song With an Unusually Long Name, Live at the Old Harbour Hall";
            mini.artist = "Example Artist";
            mini.cover = "small";
            mini.panelOpen = p.open = open;
            mini.elapsed = p.elapsed = 108.0;
            mini.duration = p.duration = 252.0;
            p.tab = 1;
            p.volume = 0.7f;
            p.visible = false;  // (as with the UI hidden by hand: beside the hub that does not matter)
        }
        r.setMiniPlayer(mini);
        r.setMusicView(VR::kMusicPanelViewSlot, on ? musicView(1) : VR::MusicView{});
        r.setMusicPanel(p);
        if (!on) return;
        updateStripCover(r);
        r.updateMusicCover(VR::kMusicPanelViewSlot, "big", cover.data(), 1000, 1000, 1);
        for (int i = 0; i < 4; ++i) r.updateMusicRowCover("cover" + std::to_string(i), coverPicture(160, 2 + i).data(), 160, 160);
    };
    const auto layerOf = [&](XrSwapchain h) -> const CompositionLayer* {
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.swapchain == h && h != XR_NULL_HANDLE) return &cl;
        }
        return nullptr;
    };
    const auto panelLayer = [&] { return layerOf(MusicAppTest::panelChain(r)); };
    const auto step = [&](int n = 1) {
        for (int i = 0; i < n; ++i) {
            rig.frame(kYaw, 0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    };
    const auto settle = [&] {  // until nothing moves (animations run on the clock)
        for (int i = 0; i < 60; ++i) {
            step();
            if (i >= 25 && !MusicAppTest::hubClosing(r)) break;
        }
    };
    const auto view = [&](const std::string& name) {
        rig.readBack();
        writeView(rig, dir + "/hub_panel_" + name + ".ppm", -0.17f, 0.0f, 42.0f, 1900, 1100);
    };
    if (inScene) {  // no layers: everything in the eye buffers
        r.setPanelCurve(0.0f);
        files(true);
        music(true, false);
        settle();
        rig.readBack();
        const double without = writeView(rig, "", -0.60f, 0.0f, 12.0f, 400, 400);
        music(true, true);
        settle();
        rig.readBack();
        const double with = writeView(rig, "", -0.60f, 0.0f, 12.0f, 400, 400);
        view("in_scene");
        check(rig.layers.empty() && with > without + 0.01, "without layers the panel is drawn beside the hub too");
        return;
    }

    for (const float curve : {0.0f, 1.0f}) {
        const std::string tag = curve > 0.0f ? " (wrap)" : " (flat)";
        r.setPanelCurve(curve);
        MusicAppTest::textScale(r, 1.05f);
        files(false);
        music(false, true);
        settle();
        // The surface, and the panel's place on it beside the hub and beside the dock.
        files(true);
        music(true, true);
        settle();
        const CompositionLayer* ui = layerOf(MusicAppTest::uiChain(r));
        check(ui != nullptr && panelLayer() != nullptr && ui->cylinder == (curve > 0.0f), "the hub and the panel have their layers" + tag);
        if (!ui || !panelLayer()) continue;
        const MenuSurface surface{*ui, hs::hubOutline(true).cy};
        const float m = dl::kMusicPanelMargin;
        const auto isAt = [&](const dl::Rect& at) {  // its left edge and height are the place's, however far it is out
            const CompositionLayer* cl = panelLayer();
            if (!cl) return false;
            const V3 a = layerCorner(*cl, -1, -1) - surface.at(at.left() - m, at.bottom() - m);
            const V3 b = layerCorner(*cl, -1, 1) - surface.at(at.left() - m, at.top() + m);
            return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z) < 0.003f && std::sqrt(b.x * b.x + b.y * b.y + b.z * b.z) < 0.003f;
        };
        const auto atHub = [&] { return isAt(hs::panelRect()); };
        const auto atDock = [&] { return isAt(dl::musicPanelRect(false)); };
        const auto allOut = [&] { return MusicAppTest::drawer(r) == 1.0f && MusicAppTest::alpha(r) == 1.0f; };
        const auto draws = [&] { return chainOf(MusicAppTest::panelChain(r))->acquired; };
        check(atHub() && allOut(), "the panel is right of the hub, also with the UI hidden by hand" + tag);
        // Nothing changes: not redrawn. Every page of the hub: the same place, not redrawn either.
        int before = draws();
        step(10);
        check(draws() == before, "the hub open and nothing new: the panel is not redrawn" + tag);
        bool stays = true;
        for (int page : {1, 2, 3, 0}) {
            MusicAppTest::hubPage(r, page);
            for (int i = 0; i < 4; ++i) step(), stays = stays && atHub() && allOut();
        }
        check(stays && draws() == before, "it stays as it is on every page of the hub" + tag);

        // The laser: from the head to a point of the menu's surface.
        const auto aim = [&](float x, float y) {
            const V3 d = surface.at(x, y);
            VR::ControllerVis c;
            c.active = true;
            const XrQuaternionf q = yawPitch(std::atan2(-d.x, -d.z), std::atan2(d.y, std::hypot(d.x, d.z)));
            c.orientation[0] = q.x, c.orientation[1] = q.y, c.orientation[2] = q.z, c.orientation[3] = q.w;
            r.setControllers(VR::ControllerVis{}, c);
        };
        const auto lift = [&] { r.setControllers(VR::ControllerVis{}, VR::ControllerVis{}); };
        const auto onPanel = [&] { int slot = -1; const int id = r.musicHover(slot); return slot == VR::kMusicPanelViewSlot ? id : -1; };
        const auto onHub = [&] { return r.laserOnPanelTarget() || r.pointerButton() >= 0 || r.browserScrollbarHovered(); };
        struct Btn { int id; float x; };
        const Btn btns[] = {{hs::kStop, hs::kBtnX[0]}, {dl::kStripPrevious, hs::kBtnX[1]}, {dl::kStripPlayPause, hs::kBtnX[2]},
                            {dl::kStripNext, hs::kBtnX[3]}, {dl::kStripArrow, hs::kPanelBtnX}};
        const auto strip = [&] {
            bool ok = true;
            for (const Btn& b : btns) {
                for (const float dx : {-0.03f, 0.0f, 0.03f}) {
                    aim(b.x + dx, hs::kCy + dx);
                    ok = ok && r.pointerButton() == b.id && !r.musicPanelFocused();
                }
            }
            aim(0.5f * (hs::kBtnX[0] + hs::kBtnX[1]), hs::kCy);
            return ok && r.pointerButton() == -1;
        };
        check(strip(), "the laser finds each button of the strip, nothing between Stop and Previous" + tag);
        // The strip's seek bar: hit along its length, the place follows the laser also off the strip (a drag),
        // gone while the track's length is not known.
        {
            bool found = true, follows = true;
            for (const float at : {0.02f, 0.25f, 0.5f, 0.75f, 0.98f}) {
                const float x = hs::kTrackL + at * (hs::kTrackR - hs::kTrackL);
                for (const float dy : {-0.03f, 0.0f, 0.03f}) {
                    float f = -1.0f;
                    aim(x, hs::kCy + dy);
                    found = found && r.pointerButton() == VR::kMusicStripSeek && r.musicStripAtHub() &&
                            r.musicStripSeekFracAtPointer(f) && std::fabs(f - at) < 0.01f;
                }
                float f = -1.0f;
                aim(x, 0.1f);
                follows = follows && r.pointerButton() != VR::kMusicStripSeek && r.musicStripSeekFracAtPointer(f) && std::fabs(f - at) < 0.01f;
            }
            check(found, "the laser finds the strip's seek bar and the place on it" + tag);
            check(follows, "a drag that leaves the strip still follows the laser" + tag);
            aim(0.5f * (hs::kTextL + hs::kTextR), hs::kCy);
            check(r.pointerButton() == VR::kMusicStripArrow, "the cover and title act as the panel button, as on the dock" + tag);
            VR::MiniPlayer unknown = mini;
            unknown.duration = unknown.elapsed = 0.0;
            r.setMiniPlayer(unknown);
            aim(0.5f * (hs::kTrackL + hs::kTrackR), hs::kCy);
            check(r.pointerButton() == -1, "no seek bar while the track's length is not known" + tag);
            r.setMiniPlayer(mini);
        }
        const dl::Rect pr = hs::panelRect();
        const auto sweep = [&](bool out) {  // the panel, the gap, the hub's right edge
            bool ok = true;
            for (float y = pr.bottom() + 0.01f; y < pr.top(); y += 0.02f) {
                for (float x = pr.left() + 0.01f; x < pr.right(); x += 0.02f) {
                    aim(x, y);
                    ok = ok && r.musicPanelFocused() == out && !onHub();
                }
                aim(hs::kHubHalfW + 0.25f * dl::kMusicPanelGap, y);  // (the panel's half of the gap is the panel's)
                ok = ok && !r.musicPanelFocused() && !onHub();
                aim(hs::kHubHalfW - 0.005f, y);
                ok = ok && !r.musicPanelFocused();
            }
            return ok;
        };
        check(sweep(true), "the laser on the panel is on nothing of the hub, on the hub on nothing of the panel" + tag);
        const MusicPanelLayout& pl = r.musicPanelLayout();
        bool tabs = false;
        for (float x = -pl.hw; x < pl.hw; x += 0.01f) {
            aim(pr.cx + x, pr.top() - 0.5f * dl::kVrMinTargetH - 0.01f);
            tabs = tabs || onPanel() == kMusicHitPanelTabLyrics || onPanel() == kMusicHitPanelMaximize || onPanel() == kMusicHitPanelPin;
        }
        bool row = false;
        for (float y = pr.bottom(); y < pr.top(); y += 0.01f) aim(pr.cx, y), row = row || (onPanel() >= 0 && onPanel() < VR::kMusicList);
        check(tabs && row, "its header buttons and queue rows are found beside the hub" + tag);

        // A suppressed pointer (a grip squeeze) clears the music hover: the panel's input code reads it
        // before the combo gate clears the trigger, so a stale hover would click what the laser left.
        {
            aim(pr.cx, pr.cy);  // the laser on the panel: a hover to clear
            int slot = -2;
            const int idBefore = r.musicHover(slot);
            const bool wasOnPanel = slot == VR::kMusicPanelViewSlot && idBefore >= 0;
            r.setPointerSuppressed(true);
            r.setControllers(VR::ControllerVis{}, VR::ControllerVis{});
            const int idAfter = r.musicHover(slot);
            r.setPointerSuppressed(false);
            check(wasOnPanel && idAfter == VR::kMusicNone && slot == -1,
                  "a suppressed pointer clears the music hover" + tag);
            lift();
        }

        // A dialog, then the keyboard, over the hub: the panel stays put, dark, and takes no laser.
        for (const bool keyboard : {false, true}) {
            const std::string what = keyboard ? "the keyboard" : "a dialog";
            lift();
            step(3);
            before = draws();
            const auto set = [&](bool on) {
                if (keyboard) {
                    r.setKeyboardModal(on, "Save as new playlist", "Evening");
                } else {
                    VR::ActionMenuData d;
                    d.visible = on;
                    d.page = menupage::Main;
                    d.title = "Sample Song Number 5.flac";
                    d.options = {"Play", "Play Next", "Add to Queue", "Delete"};
                    d.selectedOption = 0;
                    r.setActionMenu(on ? d : VR::ActionMenuData{});
                }
            };
            bool put = true;
            set(true);
            for (int i = 0; i < 12; ++i) step(), put = put && atHub() && allOut();
            bool taken = false;
            for (float y = pr.bottom() + 0.01f; y < pr.top(); y += 0.05f) aim(pr.cx, y), taken = taken || r.musicPanelFocused();
            lift();
            const int opened = draws() - before;
            if (curve == 0.0f) view(keyboard ? "keyboard" : "dialog");
            set(false);
            for (int i = 0; i < 12; ++i) step(), put = put && atHub() && allOut();
            check(put && !taken, what + " opens and closes: the panel stays in place and is not clickable" + tag);
            check(opened == 1 && draws() - before == 2, what + ": the panel is drawn once darker and once back" + tag);
        }

        // The strip's button: the same drawer, the hub stays.
        music(true, false);
        int onWay = 0;
        bool place = true;
        for (int i = 0; i < 60 && MusicAppTest::drawer(r) > 0.0f; ++i) {
            step();
            onWay += MusicAppTest::drawer(r) > 0.0f && MusicAppTest::drawer(r) < 1.0f;
            place = place && (atHub() || MusicAppTest::drawer(r) < 0.01f);
        }
        check(onWay > 0 && place && MusicAppTest::drawer(r) == 0.0f && !panelLayer(), "the panel slides in beside the hub" + tag);
        check(sweep(false) && strip(), "pushed in it takes no laser, the strip's buttons still do" + tag);
        lift();
        music(true, true);
        onWay = 0;
        for (int i = 0; i < 60 && MusicAppTest::drawer(r) < 1.0f; ++i) step(), onWay += MusicAppTest::drawer(r) < 1.0f, place = place && atHub();
        check(onWay > 0 && place && allOut(), "and out again" + tag);

        // Music that ends, and music that starts while the hub is open.
        music(false, true);
        step();
        const bool gone = !panelLayer();
        step(3);
        music(true, true);
        onWay = 0;
        place = true;
        for (int i = 0; i < 60 && MusicAppTest::drawer(r) < 1.0f; ++i) {
            step();
            onWay += MusicAppTest::drawer(r) < 1.0f;
            place = place && (atHub() || MusicAppTest::drawer(r) < 0.01f);
        }
        check(gone && onWay > 0 && place && allOut(), "without music it is gone; music that starts in the hub slides it out" + tag);

        // The hub closes and opens: every frame with the panel has it at the one place or the other.
        r.setMusicPanel([&] { p.visible = true; return p; }());
        int ghosts = 0, dockFrames = 0;
        bool fades = true, right = true, solid = true, hubLaser = false;
        for (int n = 0; n < 4 && (ghosts == 0 || dockFrames == 0); ++n) {
            files(true);
            settle();
            files(false);
            float last = 2.0f;
            for (int i = 0; i < 80; ++i) {
                step();
                if (MusicAppTest::hubClosing(r) || r.musicPanelBesideHub()) {
                    ++ghosts;
                    right = right && (atHub() || (!panelLayer() && MusicAppTest::alpha(r) < 0.05f));
                    fades = fades && MusicAppTest::alpha(r) <= last && MusicAppTest::drawer(r) == 1.0f;
                    last = MusicAppTest::alpha(r);
                    aim(pr.cx, pr.cy);
                    hubLaser = hubLaser || (r.musicPanelFocused() && r.musicPanelBesideHub());
                    lift();
                } else if (panelLayer()) {
                    right = right && atDock();
                    dockFrames += MusicAppTest::drawer(r) < 1.0f;
                    solid = solid && MusicAppTest::alpha(r) == 1.0f;
                    if (MusicAppTest::drawer(r) == 1.0f) break;
                }
            }
        }
        check(ghosts > 0 && fades && !hubLaser, "the hub closing: the panel fades with it, in place, without the laser" + tag);
        check(right && dockFrames > 0 && solid && atDock() && allOut(), "then it slides out beside the dock; no frame elsewhere" + tag);
        files(true);
        aim(0.1f, 0.0f);
        const bool firstLaser = r.musicPanelFocused();
        lift();
        step();
        check(atHub() && allOut() && !firstLaser, "the hub opening: beside it, all out, from the first frame" + tag);
        files(false);
        step();
        files(true);
        step();
        check(atHub() && allOut(), "opened again while it closes: still beside it" + tag);
        // The hub closes together with a dialog over it (a file was opened from one): no flash of light.
        VR::ActionMenuData d;
        d.visible = true;
        d.title = "Sample";
        d.options = {"Play"};
        int dark = 0;
        bool lit = false;
        for (int n = 0; n < 4 && dark == 0; ++n) {
            files(true);
            r.setActionMenu(d);
            settle();
            files(false);
            r.setActionMenu({});
            for (int i = 0; i < 40; ++i) {
                step();
                if (!r.musicPanelBesideHub()) break;
                ++dark;
                lit = lit || !MusicAppTest::panelDark(r);
            }
        }
        step(30);
        check(dark > 0 && !lit && !MusicAppTest::panelDark(r) && atDock(), "closed together with a dialog it stays dark until it is gone" + tag);

        // A track without a cover (or whose picture is not there yet): the strip shows its note tile and the seek
        // bar on every page of the hub, whatever that page drew last.
        if (curve == 0.0f) {
            files(true);
            music(true, false);
            VR::MiniPlayer bare = mini;
            bare.cover = "not there yet";
            r.setMiniPlayer(bare);
            settle();
            const float cy = -hs::kHubHalfH - 0.5f * hs::kH;
            const char* const names[] = {"Files", "Music", "Settings", "Downloads"};
            for (int page = 0; page < 4; ++page) {
                MusicAppTest::hubPage(r, page);
                step(2);
                rig.readBack();
                const CompositionLayer* cl = layerOf(MusicAppTest::uiChain(r));
                if (!cl) { check(false, "the hub has its layer"); continue; }
                const Image& img = *rig.cache.at(reinterpret_cast<uint64_t>(cl->swapchain)).second;
                const auto at = [&](float x, float y, float c[4]) { sampleLayer(*cl, img, {}, surface.at(x, y), c); };
                float glass[4] = {};
                at(0.5f * (hs::kBtnX[0] + hs::kBtnX[1]), cy, glass);  // (nothing is drawn there)
                const auto drawn = [&](float x, float y) {
                    float c[4] = {};
                    at(x, y, c);
                    return std::fabs(c[0] - glass[0]) + std::fabs(c[1] - glass[1]) + std::fabs(c[2] - glass[2]);
                };
                float tile = 9.0f, note = 0.0f, bar = 9.0f;
                for (const float d : {-0.7f, 0.7f}) {
                    for (const float e : {-0.7f, 0.7f}) {
                        tile = std::min(tile, drawn(hs::kCoverX + d * hs::kCoverHalf, cy + e * hs::kCoverHalf));
                    }
                }
                for (float d = -0.015f; d <= 0.015f; d += 0.001f) note = std::max(note, drawn(hs::kCoverX + d, cy));
                for (float x = hs::kTrackL + 0.01f; x < hs::kTrackR - 0.005f; x += 0.01f) bar = std::min(bar, drawn(x, cy));
                std::printf("      no cover, %s: tile %.3f, note %.3f, seek bar %.3f\n", names[page], tile, note, bar);
                check(tile > 0.01f && note > 0.1f && bar > 0.01f,
                      std::string("without a cover the strip has its note tile and seek bar on ") + names[page]);
                if (page == 0) view("no_cover");
            }
            MusicAppTest::hubPage(r, 0);
            r.setMiniPlayer(mini);
        }

        // Pictures to look at.
        files(true);
        for (const float ts : {1.05f, 1.75f}) {
            const std::string n = (ts > 1.5f ? "175" : "105") + std::string(curve > 0.0f ? "_wrap" : "");
            MusicAppTest::textScale(r, ts);
            music(true, true);
            settle();
            view("open_" + n);
            music(true, false);
            settle();
            MusicAppTest::hover(r, VR::kMusicStripArrow);
            step();
            view("closed_" + n);
            MusicAppTest::hover(r, -1);
            VR::MiniPlayer waits = mini;  // (no length known: the reason has the seek bar's room)
            waits.duration = waits.elapsed = 0.0;
            waits.paused = true;
            waits.status = "Network error loading track (queue paused)";
            r.setMiniPlayer(waits);
            step();
            view("waits_" + n);
        }
        MusicAppTest::textScale(r, 1.05f);
        music(true, true);
        settle();
        MusicAppTest::hover(r, VR::kMusicStripSeek);
        step();
        view(std::string("seek_105") + (curve > 0.0f ? "_wrap" : ""));
        MusicAppTest::setDrawer(r, 0.5f);
        MusicAppTest::hover(r, hs::kStop);
        step();
        view(std::string("half_105") + (curve > 0.0f ? "_wrap" : ""));
        MusicAppTest::hover(r, -1);
        files(false);
        music(false, false);
        step(30);
    }
}

// Frosted: the side panel shows the blurred screen behind it, follows it, and rests when nothing changes. The
// strip's cover is the whole cover. The laser takes a new accent colour.
void frostedPanel(Rig& rig, const std::string& dir) {
    using VR = VulkanRenderer;
    VR& r = rig.r;
    r.setMusicView(0, {});
    const auto step = [&](int n, V3 head = {}) {
        for (int i = 0; i < n; ++i) {
            rig.frame(-0.45f, -0.25f, head);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    };
    const auto chain = [&] { return chainOf(MusicAppTest::panelChain(r)); };
    // The mean colour of the panel's image, and how much it changes across it (a blurred picture: some).
    const auto mean = [&](float out[3]) {
        rig.readBack();
        const auto it = rig.cache.find(reinterpret_cast<uint64_t>(MusicAppTest::panelChain(r)));
        for (int k = 0; k < 3; ++k) out[k] = 0.0f;
        if (it == rig.cache.end() || !it->second.second) return false;
        const Image& im = *it->second.second;
        int n = 0;
        for (int y = im.h / 4; y < im.h * 3 / 4; y += 7) {
            for (int x = im.w / 4; x < im.w * 3 / 4; x += 7) {
                float c[4];
                im.sample(static_cast<float>(x), static_cast<float>(y), c);
                for (int k = 0; k < 3; ++k) out[k] += c[k];
                ++n;
            }
        }
        for (int k = 0; k < 3; ++k) out[k] /= static_cast<float>(std::max(n, 1));
        return true;
    };
    const auto paint = [&](uint8_t red, uint8_t green, uint8_t blue) {
        std::vector<uint8_t> px(640 * 360 * 4);
        for (std::size_t i = 0; i < px.size(); i += 4) px[i] = red, px[i + 1] = green, px[i + 2] = blue, px[i + 3] = 255;
        r.updateWebFrame(0, px.data(), 640, 360);
    };
    for (const float curve : {0.0f, 1.0f}) {
        for (const bool hub : {false, true}) {
            const std::string tag = std::string(hub ? " beside the hub" : " beside the dock") + (curve > 0.0f ? " (wrap)" : " (flat)");
            r.setPanelCurve(curve);
            r.setPictureSlot(0, true);
            r.setControlBar(true);
            placeScreen(r, 0, {"frosted", 0, 3.4f, 3.0f, 0.0f, 0.0f});  // (wide enough to reach behind the panel)
            MusicAppTest::hub(r, hub);
            r.setMusicView(VR::kMusicPanelViewSlot, musicView(1));
            VR::MusicPanel p;
            p.visible = p.open = p.pinned = true;
            p.tab = 1;
            p.duration = 252.0;
            p.elapsed = 108.0;
            r.setMusicPanel(p);
            VR::MiniPlayer mini;  // (the panel shows only with music in it)
            mini.active = mini.panelOpen = true;
            mini.title = "Sample Title Number Five";
            mini.cover = "small";
            mini.elapsed = 108.0;
            mini.duration = 252.0;
            r.setMiniPlayer(mini);
            updateStripCover(r);
            float seen[3][2][3] = {};
            bool read = true;
            for (int style = 0; style < 3; ++style) {
                r.setPanelStyle(style);
                paint(235, 30, 30);
                step(40);
                read = read && mean(seen[style][0]);
                paint(30, 30, 235);
                step(3);
                read = read && mean(seen[style][1]);
            }
            const auto redder = [&](int style) { return (seen[style][0][0] - seen[style][0][2]) - (seen[style][1][0] - seen[style][1][2]); };
            check(read && redder(1) > 0.02f, "Frosted: the side panel shows the screen behind it and follows it" + tag);
            check(read && std::fabs(redder(0)) < 0.004f && std::fabs(redder(2)) < 0.004f,
                  "Solid and Glass: the screen is not in the panel's image" + tag);
            r.setPanelStyle(1);
            step(5);
            const int rest = chain()->acquired;
            check(rest > 0, "the side panel shows" + tag);
            step(10);
            check(chain()->acquired == rest, "Frosted, nothing new: the panel is not redrawn" + tag);
            paint(30, 235, 30);
            step(1);
            const int frame = chain()->acquired;
            step(1, {0.05f, 0.0f, 0.0f});
            check(frame == rest + 1 && chain()->acquired == frame + 1, "a new frame, a moved head: drawn once each" + tag);
            if (hub) {
                const auto photo = coverPicture(1024, 3);
                r.updateWebFrame(0, photo.data(), 1024, 1024);
                step(20);
                rig.readBack();
                writeView(rig, dir + "/frosted_hub" + (curve > 0.0f ? "_wrap" : "") + ".ppm", -0.17f, 0.0f, 42.0f, 1900, 1100);
            }
        }
    }
    MusicAppTest::hub(r, false);
    // The laser's image: drawn again in a new accent colour, once.
    VR::ControllerVis c;
    c.active = true;
    c.orientation[3] = 1.0f;
    r.setControllers(VR::ControllerVis{}, c);
    step(3);
    FakeSwapchain* beam = chainOf(MusicAppTest::beamChain(r));
    const int drawn = beam ? beam->acquired : -1;
    float was[3];
    MusicAppTest::accent(r, was, nullptr);
    const float red[3] = {1.0f, 0.2f, 0.2f};
    step(3);
    const bool same = beam && beam->acquired == drawn;
    MusicAppTest::accent(r, nullptr, red);
    step(4);
    check(drawn > 0 && same && beam->acquired == drawn + 1, "the laser is drawn again in a new accent colour, once");
    MusicAppTest::accent(r, nullptr, was);
    step(2);
    r.setControllers(VR::ControllerVis{}, VR::ControllerVis{});
    r.setMusicView(VR::kMusicPanelViewSlot, {});
    r.setMusicPanel({});
    r.setMiniPlayer({});
    r.setPictureSlot(0, false);
    r.setPanelStyle(1);
    r.setPanelCurve(0.0f);
    step(30);
}

// The music controls' headers: the side panel's tabs, the maximized player's, the hub's strip.
void headerPictures(Rig& rig, const std::string& dir) {
    VulkanRenderer& r = rig.r;
    r.setPanelCurve(0.0f);
    const auto settle = [&](int frames, float yaw, float pitch, int panelHover = -1) {
        for (int i = 0; i < frames; ++i) {
            if (panelHover >= 0) MusicAppTest::panelHover(r, panelHover);
            rig.frame(yaw, pitch);
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
        }
        rig.readBack();
    };
    const auto cover = coverPicture(1000, 1);
    VulkanRenderer::MiniPlayer mini;
    mini.active = mini.panelOpen = true;
    mini.title = "Sample Title Number Five";
    mini.artist = "Example Artist";
    mini.cover = "small";
    mini.elapsed = 108.0;
    mini.duration = 252.0;
    r.setMiniPlayer(mini);
    updateStripCover(r);
    // The side panel: every tab open, the Text Sizes, the styles, the laser on a tab.
    struct P {
        const char* name;
        int tab;
        float textScale;
        int style, hover;
    };
    const P panels[] = {{"now_120", 0, 1.2f, 1, -1},   {"queue_120", 1, 1.2f, 1, -1},
                        {"lyrics_120", 2, 1.2f, 1, -1}, {"queue_120_hover", 1, 1.2f, 1, kMusicHitPanelTabLyrics},
                        {"now_085", 0, 0.85f, 1, -1},   {"queue_085", 1, 0.85f, 1, -1},
                        {"now_175", 0, 1.75f, 1, -1},   {"queue_175", 1, 1.75f, 1, -1},
                        {"lyrics_175", 2, 1.75f, 1, -1}, {"lyrics_none_085", 2, 0.85f, 1, -1},
                        {"lyrics_none_120", 2, 1.2f, 1, -1}, {"lyrics_none_175", 2, 1.75f, 1, -1}, {"queue_120_solid", 1, 1.2f, 0, -1},
                        {"queue_120_row", 1, 1.2f, 1, 107}, {"queue_120_grip", 1, 1.2f, 1, musicQueueGripHit(107)},
                        {"queue_175_grip", 1, 1.75f, 1, musicQueueGripHit(106)}, {"queue_120_glass", 1, 1.2f, 2, -1}, {"library_120", 3, 1.2f, 1, -1},
                        {"library_175", 3, 1.75f, 1, -1}};
    r.setControlBar(true);
    for (const P& s : panels) {
        musicLibrarySwitchForTest = s.tab == static_cast<int>(MusicPanelTab::Library);  // (parked: four tabs only there)
        MusicAppTest::textScale(r, s.textScale);
        r.setPanelStyle(s.style);
        VulkanRenderer::MusicView view = musicView(std::min(s.tab, 2));
        if (s.hover >= 100 && s.tab == 1 && s.hover != kMusicHitPanelTabLyrics) {  // (a long queue: three digits)
            view.first = 100;
            view.count = 240;
            view.current = 104;
            view.nextIndex = 105;
            view.queueInfo = "Track 105 of 240  \xC2\xB7  22:40:16";
            for (std::size_t i = 0; i < view.rows.size(); ++i) {
                view.rows[i].title = "A Song With an Unusually Long Name, No. " + std::to_string(101 + i);
            }
        }
        if (std::strstr(s.name, "lyrics_none")) {  // (the Search online button, and where the setting is)
            view.lyricsAvailable = view.lyricsSynced = false;
            view.lyricRows.clear();
            view.lyricEmph.clear();
            view.lyricCount = 0;
            view.lyricsOnline = 1;
        }
        r.setMusicView(VulkanRenderer::kMusicPanelViewSlot, view);
        r.updateMusicCover(VulkanRenderer::kMusicPanelViewSlot, "big", cover.data(), 1000, 1000, 1);
        for (int i = 0; i < 4; ++i) r.updateMusicRowCover("cover" + std::to_string(i), coverPicture(160, 2 + i).data(), 160, 160);
        VulkanRenderer::MusicPanel p;
        p.visible = p.open = p.pinned = true;
        p.tab = s.tab;
        p.duration = 252.0;
        p.elapsed = 108.0;
        p.volume = 0.7f;
        r.setMusicPanel(p);
        settle(40, 0.3f, -0.45f, s.hover);
        const CompositionLayer* best = nullptr;  // the panel's layer: taller than wide
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.height > cl.width && cl.height > 0.8f && cl.height < 1.3f) best = &cl;
        }
        check(best != nullptr, std::string("panel ") + s.name + ": it has its layer");
        if (best) writeLayer(dir + "/panel_" + s.name + ".ppm", *rig.cache.find(reinterpret_cast<uint64_t>(best->swapchain))->second.second);
        if (std::strstr(s.name, "queue_120")) writeView(rig, dir + "/view_" + s.name + ".ppm", -0.48f, -0.36f, 16.0f, 704, 704);
    }
    musicLibrarySwitchForTest = kMusicLibraryBuiltIn;
    r.setPanelStyle(1);
    r.setMusicPanel({});
    // The hub with its Now Playing strip.
    struct H {
        const char* name;
        float textScale;
        int style, hover;
        bool paused;
        const char* title;
    };
    const char* const kLong = "A Song With an Unusually Long Name, Live at the Old Harbour Hall";
    const H hubs[] = {{"120", 1.2f, 1, -1, false, "Sample Title Number Five"},
                      {"120_hover", 1.2f, 1, VulkanRenderer::kMusicStripArrow, false, kLong},
                      {"120_paused", 1.2f, 1, -1, true, kLong},
                      {"085", 0.85f, 1, -1, false, kLong},
                      {"175", 1.75f, 1, -1, false, kLong},
                      {"120_solid", 1.2f, 0, -1, false, kLong},
                      {"120_glass", 1.2f, 2, -1, false, kLong}};
    MusicAppTest::hub(r, true);
    for (const H& s : hubs) {
        MusicAppTest::textScale(r, s.textScale);
        r.setPanelStyle(s.style);
        mini.title = s.title;
        mini.paused = s.paused;
        r.setMiniPlayer(mini);
        MusicAppTest::hover(r, s.hover);
        settle(40, 0.0f, -0.2f);
        writeView(rig, dir + "/hub_" + s.name + ".ppm", 0.0f, -0.23f, 27.0f, 1200, 420);
        if (std::strcmp(s.name, "120") == 0) writeView(rig, dir + "/hubfull_120.ppm", 0.0f, -0.03f, 32.0f, 1500, 1060);
    }
    MusicAppTest::hover(r, -1);
    MusicAppTest::hub(r, false);
    r.setPanelStyle(1);
    r.setMiniPlayer({});
    r.setControlBar(false);
    // The maximized player.
    struct S {
        const char* name;
        int tab;
        float scale, dist, textScale;
    };
    const S screens[] = {{"now", 0, 1.0f, 3.0f, 1.2f},   {"queue", 1, 1.0f, 3.0f, 1.2f},     {"lyrics", 2, 1.0f, 3.0f, 1.2f},
                         {"small_far", 1, 0.5f, 4.0f, 1.2f}, {"queue_175", 1, 1.0f, 3.0f, 1.75f}, {"queue_085", 1, 1.0f, 3.0f, 0.85f}};
    for (const S& s : screens) {
        MusicAppTest::textScale(r, s.textScale);
        setContent(r, 0, s.tab);
        auto mv = musicView(s.tab);
        mv.playlistName = "Evening Walk";
        r.setMusicView(0, mv);
        placeScreen(r, 0, Case{s.name, s.tab, s.scale, s.dist, 0.0f, 0.0f});
        settle(40, 0.0f, 0.0f);
        const float half = std::atan(1.65f * s.scale / s.dist) * 180.0f / kPi;
        writeView(rig, dir + "/screen_" + s.name + ".ppm", 0.0f, 0.0f, half, static_cast<int>(2 * half * kDisplayPxPerDeg),
                  static_cast<int>(1.16f * half * kDisplayPxPerDeg));
    }
    // A video starts while music is on screen 1: the player shows on its screen whichever one is selected, and
    // as a tile of "Play on which screen?" (it was a blank dark plane there).
    MusicAppTest::textScale(r, 1.2f);
    setContent(r, 1, 0);
    r.setMusicView(1, {});  // (screen 2: a dim video)
    setContent(r, 0, 1);
    placeScreen(r, 0, Case{"left", 1, 0.8f, 3.0f, 0.0f, 0.0f}, -1.4f);
    placeScreen(r, 1, Case{"right", 1, 0.8f, 3.0f, 0.0f, 0.0f}, 1.4f);
    double seen[2] = {};
    for (int sel = 0; sel < 2; ++sel) {
        r.setMultiScreen(true, sel);
        settle(20, 0.0f, 0.0f);
        seen[sel] = writeView(rig, dir + "/two_sel" + std::to_string(sel + 1) + ".ppm", 0.0f, 0.0f, 44.0f, 1500, 700);
    }
    check(seen[1] > 0.008 && std::fabs(seen[1] - seen[0]) < 0.15 * seen[0], "the music player shows on its screen while another one is selected");
    VulkanRenderer::ActionMenuData m;
    m.visible = true;
    m.page = menupage::ScreenPicker;
    m.title = "Play on which screen?";
    m.subtitle = "Sample Video.mkv";
    m.options = {"Replace", "Replace", "Add", "Cancel"};
    m.pickerReplace = {"Play on screen 1 (the music moves to the side panel)", "", ""};
    m.pickerReplaceBrief = {"Music moves to panel", "", ""};
    m.pickerWhere = {"", "", "(opens above screens 1 and 2)"};
    m.pickerWhereBrief = {"", "", "(on top)"};
    m.selectedOption = 0;
    VulkanRenderer::ScreenPlacement pls[VulkanRenderer::kMaxVideoSlots];
    for (int i = 0; i < 2; ++i) pls[i] = r.screenPlacement(i);
    pls[2] = pls[0];
    pls[2].center[0] = 0.0f;
    pls[2].center[1] = 1.6f;
    const float pivot[3] = {};
    MusicAppTest::hub(r, true);
    r.setMultiScreen(true, 1);
    r.setActionMenu(m);
    r.setArrangePreview(pls, pivot, 0.0f, 0.0f, -1, false);
    const auto cover0 = coverPicture(1000, 1);
    for (const bool spatial : {true, false}) {
        for (const float curve : {0.0f, 0.4f}) {
            r.setPickerSpatial(spatial);
            r.setPanelCurve(curve);
            r.setMusicView(0, musicView(1));
            r.updateMusicCover(0, "big", cover0.data(), 1000, 1000, 1);
            settle(30, 0.0f, 0.0f);
            const std::string name = std::string(spatial ? "picker_spatial" : "picker_row") + (curve > 0.0f ? "_curved" : "");
            const double with = writeView(rig, dir + "/" + name + ".ppm", 0.0f, 0.0f, 20.0f, 1200, 760);
            r.setMusicView(0, {});
            settle(30, 0.0f, 0.0f);
            const double without = writeView(rig, curve > 0.0f ? "" : dir + "/" + name + "_plain.ppm", 0.0f, 0.0f, 20.0f, 1200, 760);
            check(with > without + 0.004, name + ": the music's tile shows the player");
        }
    }
    r.setActionMenu({});
    MusicAppTest::hub(r, false);
}
// The Settings pages (ui/settings_menu.hpp, ui/settings_layout.hpp) as drawn, and what the laser hits on them.
void settingsPages(Rig& rig, const std::string& dir) {
    namespace fs = std::filesystem;
    namespace sl = settings_layout;
    using VR = VulkanRenderer;
    using Kind = SettingsMenu::Kind;
    VR& r = rig.r;
    const std::string home = dir + "/home", conf = home + "/.config/pixelvr/settings.conf";
    fs::remove_all(home);
    fs::create_directories(home + "/.config/pixelvr");
    setenv("HOME", home.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (home + "/.config").c_str(), 1);
    const auto plugin = [&](const std::string& id, const std::string& name) {
        fs::create_directories(PluginHost::pluginsDir() + "/" + id);
        std::ofstream(PluginHost::pluginsDir() + "/" + id + "/plugin.json")
            << R"({"id":"test.)" << id << R"(","name":")" << name << R"(","version":"1.0","api":1,"exec":["x"]})";
    };
    plugin("one", "Sample Plugin");
    plugin("two", "Sync with Sample Players and Sample Services");
    PluginHost host;
    host.rescan();
    for (PluginHost::Plugin& p : host.plugins()) p.enabled = true;
    host.plugins()[1].status = "2 apps connected (their address: 192.168.0.10:23554)";
    PluginRepo repo;  // (as if it is loading all the time: it never goes to the network)
    repo.busy_ = true;
    PluginRepo::Entry update;
    update.id = "test.two", update.name = "Sync with Sample Players and Sample Services", update.version = "1.1";
    repo.entries_ = {update};

    r.setPanelCurve(0.0f);
    r.setPanelStyle(1);
    r.setMiniPlayer({});
    r.setMusicPanel({});
    r.setControlBar(false);
    MusicAppTest::hub(r, false);
    MusicAppTest::hover(r, -1);
    const auto show = [&](const SettingsMenu& m) {  // (as the app does)
        std::vector<VR::SettingsRowVis> rows;
        for (const SettingsMenu::Row& w : m.rows()) {
            VR::SettingsRowVis v;
            v.label = w.label, v.value = w.value, v.kind = static_cast<int>(w.kind), v.steps = w.steps, v.stepIdx = w.stepIdx;
            v.enabled = w.enabled, v.options = w.options, v.group = w.group;
            if (w.picker) {
                v.kind = static_cast<int>(Kind::Action);
                v.steps = v.stepIdx = 0;
                v.options.clear();
            }
            if (!w.enabled) v.reason = w.reason;
            rows.push_back(v);
        }
        r.setUiAppearance(m.uiTextScale(), m.uiTextRgb(), m.uiAccentRgb(), m.uiDistance());
        r.setVaultUnlocked(VaultManager::instance().isUnlocked());
        r.setSettingsSection(m.section());
        r.setSettingsCompact(m.compactPage());
        r.setSettingsFocus(m.railPos(), m.railFocusPos(), m.pickerFocus());
        r.setColorPicker(m.colorPickerTarget(), m.pickerHue(), m.pickerSat(), m.pickerVal(), m.pickerAdjusted(), m.pickerGrab());
        r.setSettingsCrumbTargets(m.crumbTargets());
        r.setSettings(true, m.title(), rows, m.selected(), m.status());
    };
    const auto settle = [&](int n) {
        for (int i = 0; i < n; ++i) {
            rig.frame(0.0f, 0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    };
    MenuSurface surface;
    const auto direction = [&](float x, float y, float& yaw, float& pitch) {
        const V3 d = surface.at(x, y);
        yaw = std::atan2(-d.x, -d.z), pitch = std::atan2(d.y, std::hypot(d.x, d.z));
    };
    const auto aim = [&](float x, float y) {
        VR::ControllerVis c;
        c.active = true;
        float yaw, pitch;
        direction(x, y, yaw, pitch);
        const XrQuaternionf q = yawPitch(yaw, pitch);
        c.orientation[0] = q.x, c.orientation[1] = q.y, c.orientation[2] = q.z, c.orientation[3] = q.w;
        r.setLaserOwnsFocus(true);
        r.setControllers(VR::ControllerVis{}, c);
    };
    const auto lift = [&] {  // the buttons have the focus again
        r.setControllers(VR::ControllerVis{}, VR::ControllerVis{});
        r.setLaserOwnsFocus(false);
    };
    // The colour drawn at a panel point: the menu's own look() of the eye pictures and layers.
    const auto brightness = [&](float x, float y) {
        float yaw, pitch, sum = 0.0f;
        for (const float dy : {-0.002f, 0.0f, 0.002f}) {
            direction(x, y + dy, yaw, pitch);
            float c[3];
            rig.look(yawPitch(yaw, pitch), {}, {0.0f, 0.0f, -1.0f}, c);
            sum += c[0] + c[1] + c[2];
        }
        return sum;
    };
    const auto view = [&](const std::string& name) {
        rig.readBack();
        writeView(rig, dir + "/settings_" + name + ".ppm", 0.0f, 0.0f, 26.0f, 1800, 1160);
    };
    const char* const kSizes[] = {"90", "105", "120", "140"};
    VaultManager& vm = VaultManager::instance();
    for (const bool open : {false, true}) {
        if (open) vm.unlock();
        for (int size = 0; size < 4; ++size) {
            { std::ofstream(conf) << "ui_text_scale=" << size << "\nui_accent_rgb=F5475C\nmulti_screen=1\n"; }
            SettingsMenu m;
            m.setPluginHost(&host);
            m.setPluginRepo(&repo);
            m.setTextMeasure([&](int role, float ts, const std::string& s) { return r.settingsTextWidth(role, ts, s); });
            m.setPassthroughOffered(true, false);
#ifdef PIXELVR_ENABLE_DEPTH3D
            m.setDepth3dModelPresent(true, false);
#endif
            m.open();
            m.leaveRail();
            const std::string tag = std::string(open ? ", vault open, " : ", locked, ") + kSizes[size] + " %";
            const int sections = m.railSectionCount();
            hub_rail::Rail rail{true, size % 2 == 0 ? 5 : 2, sections};  // (also with a full rail)
            r.setMusicTab(true);
            r.setRailShortcuts(std::vector<VR::RailShortcut>(static_cast<std::size_t>(rail.shortcuts), {"Sample Page", false}));
            check(sections == (open ? 8 : 7), "the number of sections" + tag);
            bool rowsHit = true, stepsHit = true, pillsHit = true, drawn = true, railHit = true, updateSeen = false;
            for (int pos = 0; pos <= sections; ++pos) {
                if (pos < sections) {
                    m.openRailSection(pos);
                } else {  // the last one: the 2D to 3D page
#ifdef PIXELVR_ENABLE_DEPTH3D
                    m.setSection(SettingsMenu::kDepth3DSection);
#else
                    break;
#endif
                }
                const std::string name = pos < sections ? sl::kSectionNames[pos] : "2D to 3D";
                m.setSelected(1);
                lift();
                show(m);
                settle(pos == 0 ? 40 : 3);
                for (const CompositionLayer& cl : rig.layers) {
                    if (cl.swapchain == MusicAppTest::uiChain(r)) surface = MenuSurface{cl, hub_strip::hubOutline(false).cy};
                }
                std::string file;
                for (const char c : name) file += c == ' ' || c == '&' ? '_' : c;
                view(std::string(kSizes[size]) + (open ? "_open_" : "_") + file);
                std::vector<std::string> groups;
                for (const SettingsMenu::Row& row : m.rows()) groups.push_back(row.group);
                const sl::Page page = sl::layout(groups);
                if (page.empty()) {
                    check(false, name + " has its rows in groups" + tag);
                    continue;
                }
                const float left = sl::kWellCx - sl::kWellHalfW, right = sl::kWellCx + sl::kWellHalfW;
                for (std::size_t i = 0; i < m.rows().size(); ++i) {
                    const SettingsMenu::Row& row = m.rows()[i];
                    for (const float x : {sl::rowLeft(), sl::kCx, sl::rowRight()}) {
                        for (const float dy : {-0.8f, 0.0f, 0.8f}) {
                            aim(x, page.rowY[i] + dy * page.rowHalfH);
                            rowsHit = rowsHit && r.settingsHovered() == static_cast<int>(i);
                        }
                    }
                    if (row.picker || !row.enabled) continue;
                    if (row.kind == Kind::Choice) {
                        const float t0 = left + settings_picker::kSliderLeftX, w = right - settings_picker::kSliderRightPad - t0;
                        const auto at = [&](int s) { return t0 + w * (static_cast<float>(s) + 0.5f) / static_cast<float>(row.steps); };
                        for (int s = 0; s < row.steps; ++s) {
                            aim(at(s), page.rowY[i]);
                            stepsHit = stepsHit && r.settingsSegmentHovered() == s;
                        }
                        // (Blocks up to the value are lit; the thumb covers the last of them.)
                        if (i != 1 && row.stepIdx > 0 && row.stepIdx + 1 < row.steps) {
                            const bool ok = brightness(at(row.stepIdx - 1), page.rowY[i]) > 1.3f * brightness(at(row.stepIdx + 1), page.rowY[i]);
                            if (!ok) std::printf("      %s: the blocks are not where the laser finds them\n", row.label.c_str());
                            drawn = drawn && ok;
                        }
                    } else if (row.kind == Kind::Segmented) {
                        const int n = static_cast<int>(row.options.size());
                        for (int s = 0; s < n; ++s) {
                            aim(left + (right - left) * (static_cast<float>(s) + 0.5f) / static_cast<float>(n), page.rowY[i]);
                            pillsHit = pillsHit && r.settingsSegmentHovered() == s;
                        }
                        const auto edge = [&](int s) {  // inside the pill, left of its words
                            return left + (right - left) * static_cast<float>(s) / static_cast<float>(n) + 0.016f;
                        };
                        int other = row.stepIdx == 0 ? 1 : 0;  // the shortest of the others: its words leave that spot free
                        for (int s = 0; s < n; ++s) {
                            if (s != row.stepIdx && row.options[static_cast<std::size_t>(s)].size() < row.options[static_cast<std::size_t>(other)].size()) other = s;
                        }
                        if (i != 1) drawn = drawn && brightness(edge(row.stepIdx), page.rowY[i]) > 1.1f * brightness(edge(other), page.rowY[i]);
                    } else if (!row.options.empty() && row.options[0] == "update") {
                        const float x = sl::rowRight() - sl::kChevronRoom - sl::kUpdateHalfW;
                        aim(x, page.rowY[i]);
                        pillsHit = pillsHit && r.settingsSegmentHovered() == 0 && r.settingsHovered() == static_cast<int>(i);
                        aim(x - sl::kUpdateHalfW - 0.02f, page.rowY[i]);
                        pillsHit = pillsHit && r.settingsSegmentHovered() < 0 && r.settingsHovered() == static_cast<int>(i);
                        updateSeen = true;
                    } else if (row.kind == Kind::Toggle && i != 1) {
                        aim(sl::rowRight() - sl::kSwitchHalfW, page.rowY[i]);
                        rowsHit = rowsHit && r.settingsHovered() == static_cast<int>(i);
                    }
                }
                for (const sl::Group& g : page.groups) {
                    aim(sl::kCx, g.headingY);
                    rowsHit = rowsHit && r.settingsHovered() < 0;
                }
                for (int s = 0; s < sections; ++s) {
                    for (const float dy : {-0.9f, 0.0f, 0.9f}) {
                        aim(-0.70f, rail.settingsSubY(s) + dy * rail.settingsSubHalfH());
                        railHit = railHit && r.browserSidebarHovered() == (s < 6 ? 3 + s : VR::kSettingsRail7HoverId + s - 6);
                    }
                }
                aim(-0.70f, rail.subY(-0.480f));
                railHit = railHit && (r.browserSidebarHovered() == 9) == open;
                lift();
            }
            // Pictures only: the section list focused, a page switched off, and the pages below the sections.
            if (open && (size == 1 || size == 3)) {
                using A = SettingsMenu::Action;
                const std::string at = std::string(kSizes[size]) + "_sub_";
                const auto picture = [&](const char* name) {
                    show(m);
                    settle(3);
                    view(at + name);
                };
                std::vector<std::pair<std::string, std::string>> bound;
                for (int i = 0; i < 14; ++i) bound.emplace_back("Sample Action " + std::to_string(i + 1), i % 5 == 4 ? "Not bound" : "Right Bumper + A");
                m.setControlsInfo(bound);
                m.openRailSection(4);
                m.setSelected(0);
                m.navUpDown(-1);
                picture("rail");
                m.leaveRail();
                m.setPassthroughOffered(false, false);
                m.openRailSection(1);
                m.setSelected(5);
                picture("off");
                m.setPassthroughOffered(true, false);
                const std::pair<int, A> below[] = {{2, A::EnterLangList}, {3, A::EnterDownloadFolder}, {3, A::EnterListColsConfig},
                                                   {3, A::EnterRailShortcuts}, {4, A::OpenUiAccentColor}, {5, A::EnterButtons},
                                                   {6, A::OpenStore}, {6, A::OpenPlugin}, {6, A::OpenPluginUpdate}};
                const char* const names[] = {"languages", "download", "columns", "shortcuts", "color", "buttons", "store", "plugin", "update"};
                for (std::size_t k = 0; k < std::size(below); ++k) {
                    m.openRailSection(below[k].first);
                    if (below[k].second == A::OpenPlugin || below[k].second == A::OpenPluginUpdate) m.setSelected(1);
                    else m.selectRowWithAction(below[k].second);
                    m.activate();
                    if (below[k].second == A::OpenPluginUpdate) m.selectRowWithAction(A::OpenPluginUpdate), m.activate();
                    picture(names[k]);
                }
                for (int i = 0; i < 4; ++i) plugin("more" + std::to_string(i), "Another Sample " + std::to_string(i));
                host.rescan();
                m.openRailSection(6);
                picture("many");
                m.selectRowWithAction(A::EnterPlugins);
                m.activate();
                picture("all");
                for (int i = 0; i < 4; ++i) fs::remove_all(PluginHost::pluginsDir() + "/more" + std::to_string(i));
                host.rescan();
            }
            check(rowsHit, "the laser finds every row, and nothing on a heading" + tag);
            check(stepsHit, "the laser finds every step of every slider" + tag);
            check(pillsHit && updateSeen, "the laser finds every pill, and a plugin's Update button" + tag);
            check(drawn, "blocks and pills are drawn where the laser finds them" + tag);
            check(railHit, "the laser finds every section on the rail" + tag);
        }
    }
    r.setSettings(false, "", {}, 0, "");
}

}  // namespace

// ---- A video's left and right eye swapped (3D / VR Format menu) ----
// Its left view is red, the right one blue: which eye sees which, per screen.
namespace {
void eyeColours(VulkanRenderer& r, int slot, bool topBottom) {
    const int w = 1280, h = 720;
    std::vector<uint8_t> y(static_cast<std::size_t>(w) * h), uv(static_cast<std::size_t>(w) * h / 2);
    for (int j = 0; j < h; ++j) {
        for (int i = 0; i < w; ++i) y[static_cast<std::size_t>(j) * w + i] = (topBottom ? j < h / 2 : i < w / 2) ? 90 : 70;
    }
    for (int j = 0; j < h / 2; ++j) {
        for (int i = 0; i < w / 2; ++i) {
            const bool left = topBottom ? j < h / 4 : i < w / 4;
            uint8_t* p = &uv[(static_cast<std::size_t>(j) * (w / 2) + i) * 2];
            p[0] = left ? 90 : 220, p[1] = left ? 220 : 100;
        }
    }
    r.updateVideoTexture(w, h, y.data(), uv.data(), 1, false, slot);
}

void swappedEyes(Rig& rig, const std::string& dir) {
    VulkanRenderer& r = rig.r;
    using Stereo = VulkanRenderer::StereoMode;
    using Projection = VulkanRenderer::ProjectionMode;
    r.setControlBar(false);
    r.setMultiScreen(true, 0);
    // What the two eyes see along a direction: 'R' red, 'B' blue, '-' neither.
    Image eyes[2];
    const auto see = [&](float x, float y) {
        std::string out;
        for (int e = 0; e < 2; ++e) {
            float c[3];
            rig.eyeLook(e, &eyes[e], {x, y, -1.0f}, [](const CompositionLayer&) { return true; }, c);
            out += c[0] > 1.5f * c[2] && c[0] > 0.003f ? 'R' : (c[2] > 1.5f * c[0] && c[2] > 0.003f ? 'B' : '-');
        }
        return out;
    };
    const auto settle = [&] {
        for (int i = 0; i < 4; ++i) rig.frame(0, 0);
        rig.readBack();
        for (int e = 0; e < 2; ++e) eyes[e] = readImage(*chainOf(rig.eyes[e].handle), 0);
    };
    const auto expect = [&](const std::string& got, const char* want, const std::string& what) {
        check(got == want, "swapped eyes: " + what + " (" + got + ")");
    };
    const auto swap = [&](bool a, bool b) { r.setSwapEyes(0, a), r.setSwapEyes(1, b), settle(); };
    for (const Stereo st : {Stereo::SideBySide, Stereo::TopBottom}) {
        const std::string name = st == Stereo::SideBySide ? "side by side" : "top-bottom";
        for (int s = 0; s < 2; ++s) {
            r.setMusicView(s, {});
            eyeColours(r, s, st == Stereo::TopBottom);
            VulkanRenderer::ScreenPlacement p;
            p.active = true;
            p.center[0] = s == 0 ? -1.2f : 1.2f, p.center[2] = -3.0f;
            p.scale = 0.6f;
            p.stereo = st;
            r.setScreenPlacement(s, p);
        }
        r.setStereoMode(st);
        for (const bool layers : {true, false}) {
            r.setUiLayerEnabled(layers);
            const std::string how = name + (layers ? ", layers" : ", in the scene");
            swap(false, false);
            check(rig.layers.empty() != layers, "swapped eyes: " + how + ": drawn that way");
            expect(see(-0.4f, 0) + see(0.4f, 0), "RBRB", how + ": off");
            swap(false, true);
            expect(see(-0.4f, 0) + see(0.4f, 0), "RBBR", how + ": the second screen only");
            swap(true, false);
            expect(see(-0.4f, 0) + see(0.4f, 0), "BRRB", how + ": the first screen only");
            // The glow round a screen goes with its picture.
            r.setAmbilightIntensity(1.0f);
            settle();
            expect(see(-0.4f, 0.205f) + see(0.4f, 0.205f), "BRRB", how + ": the glow above them too");
            r.setAmbilightIntensity(0.0f);
        }
        r.setUiLayerEnabled(true);
        r.setStereoMode(Stereo::Mono);
        swap(false, false);
        const std::string plain = see(-0.5f, 0.05f);
        swap(true, false);
        check(plain == see(-0.5f, 0.05f) && plain[0] == plain[1], "swapped eyes: a 2D format shows the same with it (" + plain + ")");
        // 180 / 360: all around, the main screen alone.
        r.setScreenPlacement(1, {});
        r.setStereoMode(st);
        for (const Projection pr : {Projection::Equirect180, Projection::Equirect360}) {
            r.setProjectionMode(pr);
            const std::string how = std::string(pr == Projection::Equirect180 ? "180" : "360") + " " + name;
            swap(false, true);
            expect(see(0.1f, 0.1f), "RB", how + ": off (on for another screen)");
            swap(true, false);
            expect(see(0.1f, 0.1f), "BR", how + ": on");
        }
        r.setProjectionMode(Projection::Flat);
    }
    swap(false, false);
    r.setStereoMode(Stereo::Mono);
    r.clearVideo(1);
    r.setMultiScreen(false, 0);
    if (dir.empty()) return;

    // The menu itself, with and without its row.
    r.setScreenPlacement(0, {});
    r.clearVideo(0);
    VulkanRenderer::ActionMenuData m;
    m.visible = true;
    m.page = menupage::Format;
    m.title = "3D / VR Format";
    m.subtitle = "Sample Video.mkv";
    for (const float text : {0.9f, 1.0f, 1.6f}) {
        MusicAppTest::textScale(r, text);
        for (int row = 0; row < 3; ++row) {
            m.options = {"2D|Flat, standard video", "3D SBS|Side-by-side 3D", "3D TB|Top-bottom 3D (over-under)",
                         "3D FS|Frame-sequential 3D (FS3D)", "VR180|180° 2D (mono)", "VR180 3D|180° side-by-side 3D",
                         "VR360|360° 2D (mono)", "VR360 3D|360° top-bottom 3D", "VR360 SBS|360° side-by-side 3D"};
            if (row > 0) m.options.push_back(row == 1 ? "Swap Left and Right Eye: Off" : "Swap Left and Right Eye: On");
            m.options.push_back("Close");
            m.selectedOption = row == 0 ? 0 : 9;
            r.setActionMenu(m);
            for (int i = 0; i < 30; ++i) {
                rig.frame(0, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            rig.readBack();
            writeView(rig, dir + "/format_" + std::to_string(static_cast<int>(text * 100)) + "_" + std::to_string(row) + ".ppm", 0.0f, 0.0f,
                      20.0f, 1000, 1000);
        }
    }
    MusicAppTest::textScale(r, 1.0f);
    r.setActionMenu({});
}

// The existing immersive formats (360 / 180 equirectangular, mono / side-by-side / top-bottom,
// swap, Focus, zoom) rendered with a fixed synthetic frame: per case a hash of both eyes' whole
// images plus a fixed grid of sample pixels. A run before and after a change diffs pixel for
// pixel (the hashes), and the grid places a difference. Uses only long-stable entry points, so
// the same binary source builds against the old and the new renderer.
void goldenCapture(Rig& rig, const std::string& dir) {
    VulkanRenderer& r = rig.r;
    using Stereo = VulkanRenderer::StereoMode;
    using Projection = VulkanRenderer::ProjectionMode;
    r.setControlBar(false);
    r.setUiLayerEnabled(false);
    r.setDrawModels(false);
    r.setMultiScreen(true, 0);
    r.setMusicView(0, {});
    r.setMusicView(1, {});
    VulkanRenderer::ScreenPlacement p;
    p.active = true;
    p.center[2] = -3.0f;
    p.scale = 0.6f;
    r.setScreenPlacement(0, p);
    r.setScreenPlacement(1, {});

    // A fixed synthetic frame: smooth ramps (a mapping shift moves them) and a checker (the
    // footprint filter averages it), in luma and in chroma.
    const int w = 1024, h = 512;
    std::vector<uint8_t> y(static_cast<std::size_t>(w) * h), uv(static_cast<std::size_t>(w) * h / 2);
    for (int j = 0; j < h; ++j) {
        for (int i = 0; i < w; ++i) {
            const bool check = ((i / 8) + (j / 8)) % 2 == 0;
            const int v = (check ? 205 : 55) + (i * 40) / w - 20 + (j * 30) / h - 15;
            y[static_cast<std::size_t>(j) * w + i] = static_cast<uint8_t>(std::clamp(v, 0, 255));
        }
    }
    for (int j = 0; j < h / 2; ++j) {
        for (int i = 0; i < w / 2; ++i) {
            uint8_t* q = &uv[(static_cast<std::size_t>(j) * (w / 2) + i) * 2];
            const bool block = ((i / 16) + (j / 16)) % 2 == 0;
            q[0] = static_cast<uint8_t>(block ? 40 + (i * 180) / (w / 2) : 220 - (i * 180) / (w / 2));
            q[1] = static_cast<uint8_t>(block ? 200 - (j * 160) / (h / 2) : 60 + (j * 160) / (h / 2));
        }
    }
    r.updateVideoTexture(w, h, y.data(), uv.data(), 1, false, 0);

    std::string out;
    const auto hashImage = [](const Image& img) {
        uint64_t hsh = 1469598103934665603ull;
        for (const float f : img.px) {
            uint32_t b;
            std::memcpy(&b, &f, 4);
            hsh = (hsh ^ b) * 1099511628211ull;
        }
        return hsh;
    };
    int cases = 0;
    const auto runCase = [&](const std::string& name, Projection pr, Stereo st, bool swap, float focus, float zoom,
                             float yawDeg, float pitchDeg) {
        r.setProjectionMode(pr);
        r.setStereoMode(st);
        r.setSwapEyes(0, swap);
        r.setStereoFocusOffset(focus);
        r.setSphereZoom(zoom);
        const float yaw = yawDeg * kPi / 180.0f, pitch = pitchDeg * kPi / 180.0f;
        for (int i = 0; i < 3; ++i) rig.frame(yaw, pitch);
        rig.readBack();
        char line[64];
        for (int e = 0; e < 2; ++e) {
            const Image img = readImage(*chainOf(rig.eyes[e].handle), 0);
            std::string samples;
            for (int gy = 0; gy < 8; ++gy) {
                for (int gx = 0; gx < 8; ++gx) {
                    float c[4];
                    img.sample((gx + 0.5f) * img.w / 8.0f, (gy + 0.5f) * img.h / 8.0f, c);
                    char b[32];
                    for (int k = 0; k < 3; ++k) {
                        uint32_t bits;
                        std::memcpy(&bits, &c[k], 4);
                        std::snprintf(b, sizeof b, "%08x", bits);
                        samples += b;
                    }
                }
            }
            std::snprintf(line, sizeof line, "%s eye%d %016llx\n", name.c_str(), e,
                          static_cast<unsigned long long>(hashImage(img)));
            out += line;
            out += samples;
            out += '\n';
        }
        ++cases;
    };
    const float poses[][2] = {{0, 0}, {35, 15}, {-140, -60}, {179.5f, 0}, {0, 88}};
    const Projection prs[] = {Projection::Equirect360, Projection::Equirect180};
    const Stereo sts[] = {Stereo::Mono, Stereo::SideBySide, Stereo::TopBottom};
    const char* prName[] = {"360", "180"};
    const char* stName[] = {"mono", "sbs", "tb"};
    for (int pi = 0; pi < 2; ++pi) {
        for (int si = 0; si < 3; ++si) {
            for (int po = 0; po < 5; ++po) {
                runCase(std::string(prName[pi]) + "_" + stName[si] + "_p" + std::to_string(po), prs[pi], sts[si],
                        false, 0.0f, 1.0f, poses[po][0], poses[po][1]);
            }
        }
    }
    for (int pi = 0; pi < 2; ++pi) {
        for (const Stereo st : {Stereo::SideBySide, Stereo::TopBottom}) {
            const char* sn = st == Stereo::SideBySide ? "sbs" : "tb";
            for (int po = 0; po < 2; ++po) {
                runCase(std::string(prName[pi]) + "_" + sn + "_swap_p" + std::to_string(po), prs[pi], st, true, 0.0f,
                        1.0f, poses[po][0], poses[po][1]);
                runCase(std::string(prName[pi]) + "_" + sn + "_focus_p" + std::to_string(po), prs[pi], st, false, 0.35f,
                        1.0f, poses[po][0], poses[po][1]);
            }
        }
        for (int si = 0; si < 3; ++si) {
            runCase(std::string(prName[pi]) + "_" + stName[si] + "_zoom55_a", prs[pi], sts[si], false, 0.0f, 0.55f, 0, 0);
            runCase(std::string(prName[pi]) + "_" + stName[si] + "_zoom55_b", prs[pi], sts[si], false, 0.0f, 0.55f,
                    -140, -60);
            runCase(std::string(prName[pi]) + "_" + stName[si] + "_zoom30", prs[pi], sts[si], false, 0.0f, 0.3f, 0, 0);
        }
    }
    r.setProjectionMode(Projection::Flat);
    r.setStereoMode(Stereo::Mono);
    r.setSwapEyes(0, false);
    r.setStereoFocusOffset(0.0f);
    r.setSphereZoom(1.0f);

    std::filesystem::create_directories(dir);
    const std::string path = dir + "/golden.txt";
    std::ofstream f(path, std::ios::trunc);
    f << out;
    f.close();
    std::printf("golden: %d cases written to %s\n", cases, path.c_str());
}
}  // namespace

// ---- The wide-angle formats (docs/VR_FISHEYE.md): fisheye circles of 180 / 190 / 200 / 220
// degrees and equirectangular front spans, rendered with the real renderer and checked against
// the 360 equirectangular reference ----
namespace {

constexpr double kPiD = 3.14159265358979;

// The colour of a world direction, per source eye, as a limited-range luma byte (the chroma stays
// neutral). Smooth in lon / lat, so a bilinear tap or one mip step moves it by a byte or two, and
// clearly different between the eyes, so a half mixed up shows. The reference frame and the
// fisheye frame are both built from it: a direction shows the same colour in every correct
// mapping, so the two renders can be compared direction by direction.
float directionLuma(const double d[3], int eye) {
    const double lon = std::atan2(d[0], -d[2]);
    const double lat = std::asin(std::clamp(d[1], -1.0, 1.0));
    const double v = eye == 0
                         ? 0.5 + 0.30 * std::sin(3.0 * lon + 0.7) * std::cos(2.0 * lat) +
                               0.12 * std::sin(5.0 * lat + 1.3)
                         : 0.5 + 0.30 * std::sin(2.0 * lon - 1.1) * std::cos(3.0 * lat + 0.4) +
                               0.12 * std::sin(4.0 * lat - 0.8);
    return static_cast<float>(16.0 + 219.0 * std::clamp(v, 0.03, 0.97));
}

// One frame of a layout, every texel showing the colour of the direction its mapping gives it:
// the 360 equirectangular reference (fisheye false, hAngle 360 / vAngle 180) or the case's own
// mapping - the equidistant circle of `hAngleDeg` across the eye's width, black outside the
// circle (a tap that reads there shows as wrong), or the equirectangular span hAngleDeg x vAngleDeg.
void directionFrame(int w, int h, VulkanRenderer::StereoMode st, bool fisheye, double hAngleDeg,
                    double vAngleDeg, std::vector<uint8_t>& y, std::vector<uint8_t>& uv) {
    y.assign(static_cast<std::size_t>(w) * h, 16);
    uv.assign(static_cast<std::size_t>(w) * h / 2, 128);
    const double hAngle = hAngleDeg * kPiD / 180.0;
    const double vAngle = vAngleDeg * kPiD / 180.0;
    for (int j = 0; j < h; ++j) {
        for (int i = 0; i < w; ++i) {
            int eye = 0;
            double px = (i + 0.5) / w, py = (j + 0.5) / h;
            double eyeW = w, eyeH = h;
            if (st == VulkanRenderer::StereoMode::SideBySide) {
                eye = i < w / 2 ? 0 : 1;
                px = ((i % (w / 2)) + 0.5) / (w / 2);
                eyeW = w / 2.0;
            } else if (st == VulkanRenderer::StereoMode::TopBottom) {
                eye = j < h / 2 ? 0 : 1;
                py = ((j % (h / 2)) + 0.5) / (h / 2);
                eyeH = h / 2.0;
            }
            double d[3];
            if (fisheye) {
                if (std::hypot(px - 0.5, (py - 0.5) / (eyeW / eyeH)) > 0.5) continue;  // outside: black
                fisheyeDir(px, py, hAngle, eyeW / eyeH, d);
            } else {
                equirectDir(px, py, hAngle, vAngle, d);
            }
            y[static_cast<std::size_t>(j) * w + i] = static_cast<uint8_t>(directionLuma(d, eye) + 0.5f);
        }
    }
}

// One case: a frame shape, a mapping, and the viewpoint state around it.
struct FishCase {
    std::string name;
    int w = 1024, h = 1024;                                   // the whole frame
    VulkanRenderer::StereoMode st = VulkanRenderer::StereoMode::Mono;
    bool fisheye = true;                                      // false: an equirectangular front span
    int hAngle = 200, vAngle = 180;                           // degrees (fisheye: hAngle across the circle)
    bool swap = false;
    float focus = 0.0f, zoom = 1.0f, tilt = 0.0f, pan = 0.0f;
    int recenterYaw = -1;                                     // degrees; < 0: leave the recenter alone
    int basePoses = 9;                                        // how many of kFishPoses to run
};

// Head poses every case turns through: the view centres reach 0, 85, 90, 95, 135 and 180 degrees
// off the lens axis and +/-45 up, so the circle, its edge and the black outside are all seen from
// near the middle of the view (small footprints, no grazing blur). Cases add two poses around
// their own mapping's edge.
const float kFishPoses[][2] = {{0, 0}, {90, 0}, {180, 0}, {0, 45}, {60, 0}, {135, 0}, {0, -45}, {85, 0}, {95, 0}};
// Sample directions in one eye's view, in units of the view's span: the centre, the cross and two
// diagonals, all well inside the 55 degree half-FOV.
const float kFishGrid[][2] = {{0, 0}, {0.5f, 0}, {-0.5f, 0}, {0, 0.5f}, {0, -0.5f}, {0.35f, 0.35f}, {-0.35f, -0.35f}};

int linearToByte(float l) {
    const float c = std::clamp(l, 0.0f, 1.0f);
    const float s = c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return static_cast<int>(s * 255.0f + 0.5f);
}

void fisheyeFormats(Rig& rig, const std::string& dir) {
    VulkanRenderer& r = rig.r;
    using Stereo = VulkanRenderer::StereoMode;
    using Projection = VulkanRenderer::ProjectionMode;
    r.setControlBar(false);
    r.setUiLayerEnabled(false);
    r.setDrawModels(false);
    r.setMultiScreen(true, 0);
    r.setMusicView(0, {});
    r.setMusicView(1, {});
    VulkanRenderer::ScreenPlacement p;
    p.active = true;
    p.center[2] = -3.0f;
    p.scale = 0.6f;
    r.setScreenPlacement(0, p);
    r.setScreenPlacement(1, {});

    const auto resetState = [&] {
        const float origin[3] = {0, 0, 0}, ahead[3] = {0, 0, -1};
        r.recenterScreen(origin, ahead);
        r.setProjectionMode(Projection::Flat);
        r.setStereoMode(Stereo::Mono);
        r.setLensShape(LensShape{});
        r.setSwapEyes(0, false);
        r.setStereoFocusOffset(0.0f);
        r.setSphereZoom(1.0f);
        r.setSpherePitch(0.0f);
        r.setSphereYawOffset(0.0f);
    };
    // `reference` true: the 360 equirectangular reference (the lens is ignored there), else the
    // case's own mapping. Both renders of a case share every other part of the state.
    const auto applyState = [&](const FishCase& c, bool reference) {
        if (c.recenterYaw >= 0) {
            const float a = c.recenterYaw * kPi / 180.0f;
            const float origin[3] = {0, 0, 0}, ahead[3] = {std::sin(a), 0.0f, -std::cos(a)};
            r.recenterScreen(origin, ahead);  // (this also clears the pan offset, so it comes first)
        }
        r.setProjectionMode(reference ? Projection::Equirect360 : Projection::Equirect180);
        LensShape lens;
        if (!reference) {
            lens.fisheye = c.fisheye;
            lens.hAngle = c.hAngle;
            lens.vAngle = c.vAngle;
        }
        r.setLensShape(lens);
        r.setStereoMode(c.st);
        r.setSwapEyes(0, c.swap);
        r.setStereoFocusOffset(c.focus);
        r.setSphereZoom(c.zoom);
        r.setSpherePitch(c.tilt);
        r.setSphereYawOffset(c.pan);
    };
    const auto renderPose = [&](float yawDeg, float pitchDeg, Image eyes[2]) {
        const float yaw = yawDeg * kPi / 180.0f, pitch = pitchDeg * kPi / 180.0f;
        for (int i = 0; i < 2; ++i) rig.frame(yaw, pitch);
        r.waitIdle();
        for (int e = 0; e < 2; ++e) eyes[e] = readImage(*chainOf(rig.eyes[e].handle), 0);
    };
    // The pixel nearest a direction of the eye's own space (eyeLook's projection, at the zoom's
    // span), that pixel's own colour, and that pixel's own direction back. Reading one whole pixel
    // (not a bilinear mix of two) keeps the expectation exact even where the picture changes fast,
    // at the circle's edge; judging the pixel's own direction keeps it honest after the snap.
    const auto samplePixel = [](const Image& img, V3 dirEye, float spanEff, float out[3], V3& dirOut) {
        const float fx = (dirEye.x / -dirEye.z / spanEff * 0.5f + 0.5f) * img.w;
        const float fy = (0.5f - dirEye.y / -dirEye.z / spanEff * 0.5f) * img.h;
        const int i = std::clamp(static_cast<int>(fx), 0, img.w - 1);
        const int j = std::clamp(static_cast<int>(fy), 0, img.h - 1);
        float c[4] = {0, 0, 0, 0};
        img.sample(i + 0.5f, j + 0.5f, c);  // the texel centre: exactly this pixel
        for (int k = 0; k < 3; ++k) out[k] = c[k];
        const float u = (i + 0.5f) / img.w, v = (j + 0.5f) / img.h;
        dirOut = V3{(u - 0.5f) * 2.0f * spanEff, (0.5f - v) * 2.0f * spanEff, -1.0f};
    };
    // The world direction a sample shows: the head turn, then the viewpoint (recenter, tilt, pan)
    // folded the way the sphere push folds them.
    const auto worldDir = [&](float yawDeg, float pitchDeg, V3 dirEye) {
        float pitchTotal = 0.0f, yawTotal = 0.0f;
        MusicAppTest::sphereAdjust(r, pitchTotal, yawTotal);
        const XrQuaternionf qx{std::sin(0.5f * pitchTotal), 0.0f, 0.0f, std::cos(0.5f * pitchTotal)};
        const XrQuaternionf qy{0.0f, std::sin(0.5f * yawTotal), 0.0f, std::cos(0.5f * yawTotal)};
        const XrQuaternionf q = mulQ(mulQ(qx, qy), yawPitch(yawDeg * kPi / 180.0f, pitchDeg * kPi / 180.0f));
        const float n = std::sqrt(dot3(dirEye, dirEye));
        return rot(q, dirEye * (1.0f / n));
    };
    // The Focus shift's turn of the ray around the vertical axis, as both shaders apply it (for
    // the equirect path it is the same as sliding lon by s: a turn about the vertical axis).
    const auto focusTurn = [](V3 d, float s) {
        const float cs = std::cos(s), ss = std::sin(s);
        return V3{d.x * cs - d.z * ss, d.y, d.x * ss + d.z * cs};
    };

    const auto runCase = [&](const FishCase& c) {
        // The variant state first: the edge poses below are found against it.
        applyState(c, false);
        std::vector<std::pair<float, float>> poses;
        for (int i = 0; i < c.basePoses; ++i) poses.push_back({kFishPoses[i][0], kFishPoses[i][1]});
        // Two poses whose view centre lands `edge` degrees inside / outside the mapping's own edge,
        // whatever tilt, pan, recenter or Focus the case has: the head yaw is bisected against the
        // same world direction the samples are judged with (eye 0's Focus half included). For the
        // fisheye the edge coordinate is theta, for an equirect span the horizontal angle.
        const double half = 0.5 * c.hAngle;
        const double edge = c.fisheye ? 0.5 : 2.0;
        const float sEye0 = c.st == Stereo::Mono ? 0.0f : 0.5f * c.focus;
        const auto edgeCoord = [&](float yawDeg) {
            const V3 dW = worldDir(yawDeg, 0.0f, V3{0.0f, 0.0f, -1.0f});
            const V3 dF = focusTurn(dW, sEye0);
            if (c.fisheye) return std::atan2(std::hypot(dF.x, dF.y), -dF.z) * 180.0 / kPiD;
            return std::fabs(std::atan2(dF.x, -dF.z)) * 180.0 / kPiD;
        };
        const auto yawForEdge = [&](double target) {
            float lo = 0.0f, hi = 180.0f;
            for (int it = 0; it < 40; ++it) {
                const float mid = 0.5f * (lo + hi);
                if (edgeCoord(mid) < target) lo = mid; else hi = mid;
            }
            return 0.5f * (lo + hi);
        };
        poses.push_back({yawForEdge(half - edge), 0.0f});
        poses.push_back({yawForEdge(half + edge), 0.0f});
        const int nPoses = static_cast<int>(poses.size());
        const double eyeW = c.st == Stereo::SideBySide ? c.w / 2.0 : c.w;
        const double eyeH = c.st == Stereo::TopBottom ? c.h / 2.0 : c.h;
        const double eyeAspect = eyeW / eyeH;
        const double angleRad = c.hAngle * kPiD / 180.0;
        const double vAngleRad = c.vAngle * kPiD / 180.0;
        const float spanEff = std::tan(kEyeHalfFovDeg * kPi / 180.0f) * c.zoom;

        // The 360 reference with this case's state: what every direction should look like.
        std::vector<uint8_t> y, uv;
        std::vector<float> ref(static_cast<std::size_t>(nPoses) * 2 * 7 * 3);
        directionFrame(c.w, c.h, c.st, false, 360.0, 180.0, y, uv);  // the 360 reference
        r.updateVideoTexture(c.w, c.h, y.data(), uv.data(), 1, false, 0);
        applyState(c, true);
        for (int pi = 0; pi < nPoses; ++pi) {
            Image eyes[2];
            renderPose(poses[pi].first, poses[pi].second, eyes);
            for (int e = 0; e < 2; ++e) {
                for (int gi = 0; gi < 7; ++gi) {
                    const V3 dirEye{kFishGrid[gi][0] * spanEff, kFishGrid[gi][1] * spanEff, -1.0f};
                    float s[3];
                    V3 dirPix;
                    samplePixel(eyes[e], dirEye, spanEff, s, dirPix);
                    for (int k = 0; k < 3; ++k) ref[(static_cast<std::size_t>((pi * 2 + e) * 7 + gi) * 3) + k] = s[k];
                }
            }
        }

        // The case's own frame and mapping.
        directionFrame(c.w, c.h, c.st, c.fisheye, c.hAngle, c.vAngle, y, uv);
        r.updateVideoTexture(c.w, c.h, y.data(), uv.data(), 1, false, 0);
        applyState(c, false);
        int strictN = 0, strictBad = 0, strictWorst = 0;
        int edgeN = 0, edgeBad = 0, edgeWorst = 0;
        int outN = 0, outBad = 0, outWorst = 0;
        int crossN = 0, crossBad = 0, skipped = 0;
        bool layersChecked = false;
        for (int pi = 0; pi < nPoses; ++pi) {
            Image eyes[2];
            renderPose(poses[pi].first, poses[pi].second, eyes);
            if (!layersChecked) {
                layersChecked = true;
                check(rig.layers.empty(), c.name + ": no composition layer over the sphere");
            }
            for (int e = 0; e < 2; ++e) {
                // The Focus shift's signed half for this displayed eye (mono: none).
                const float sEye = c.st == Stereo::Mono ? 0.0f : (e == 0 ? 0.5f : -0.5f) * c.focus;
                for (int gi = 0; gi < 7; ++gi) {
                    const V3 dirEye{kFishGrid[gi][0] * spanEff, kFishGrid[gi][1] * spanEff, -1.0f};
                    float fish[3];
                    V3 dirPix;
                    samplePixel(eyes[e], dirEye, spanEff, fish, dirPix);
                    // Judge the direction of the pixel actually read, not the grid direction.
                    const V3 dWorld = worldDir(poses[pi].first, poses[pi].second, dirPix);
                    const V3 dF = focusTurn(dWorld, sEye);
                    const double dd[3] = {dF.x, dF.y, dF.z};
                    double p[2] = {0.0, 0.0}, theta = 0.0;
                    bool inside = false;
                    if (c.fisheye) {
                        inside = fisheyeP(dd, angleRad, eyeAspect, p, &theta);
                    } else {
                        inside = equirectP(dd, angleRad, vAngleRad, p);
                    }
                    const double latDeg = std::asin(std::clamp(dd[1], -1.0, 1.0)) * 180.0 / kPiD;
                    const double thetaDeg = theta * 180.0 / kPiD;
                    const double halfDeg = 0.5 * c.hAngle;
                    // The soft edge over the last degree inside the fisheye circle (the shader's).
                    const double soft = c.fisheye
                                            ? std::clamp((halfDeg - thetaDeg) / 1.0, 0.0, 1.0)
                                            : 1.0;
                    const float* refS = &ref[(static_cast<std::size_t>((pi * 2 + e) * 7 + gi) * 3)];
                    const float* refO = &ref[(static_cast<std::size_t>((pi * 2 + (1 - e)) * 7 + gi) * 3)];
                    int worst = 0;
                    const auto delta = [&](const float* want) {
                        int w = 0;
                        for (int k = 0; k < 3; ++k) w = std::max(w, std::abs(linearToByte(fish[k]) - linearToByte(want[k])));
                        return w;
                    };
                    const auto blackDelta = [&] {
                        int w = 0;
                        for (int k = 0; k < 3; ++k) w = std::max(w, linearToByte(fish[k]));
                        return w;
                    };
                    // Zones: well inside (compare with the reference), the edge band (the soft edge;
                    // within ~2 texels of the circle the shader pulls its taps inside, so only a
                    // loose bound is judged there), well outside (black). A pixel within a hair of
                    // the p boundary can fall on either side in float, so those are skipped.
                    const double m = 0.002;  // in picture units, over one pixel
                    int zone = 0;           // 1 = well inside, 2 = the edge band, 3 = well outside
                    if (c.fisheye) {
                        if (thetaDeg > halfDeg) {
                            worst = blackDelta();
                            ++outN;
                            outWorst = std::max(outWorst, worst);
                            if (worst > 3) ++outBad;
                            zone = 3;
                        } else if (thetaDeg < halfDeg - 1.0) {
                            const bool pOut = p[0] < -m || p[0] > 1.0 + m || p[1] < -m || p[1] > 1.0 + m;
                            const bool pEdge = !pOut && (p[0] < m || p[0] > 1.0 - m || p[1] < m || p[1] > 1.0 - m);
                            if (pOut) {
                                worst = blackDelta();
                                ++outN;
                                outWorst = std::max(outWorst, worst);
                                if (worst > 3) ++outBad;
                                zone = 3;
                            } else if (!pEdge) {
                                if (std::fabs(latDeg) > 65.0) {  // the reference blurs at its poles
                                    ++skipped;
                                } else {
                                    worst = delta(refS);
                                    ++strictN;
                                    strictWorst = std::max(strictWorst, worst);
                                    if (worst > 4) ++strictBad;
                                    zone = 1;
                                }
                            } else {
                                ++skipped;
                            }
                        } else {
                            // The last degree inside the circle: the reference darkened by the soft
                            // edge. Near the very edge the shader's tap clamp moves the read inward,
                            // so only a loose bound is judged there.
                            if (inside && std::fabs(latDeg) > 65.0) {
                                ++skipped;
                            } else {
                                float want[3] = {0.0f, 0.0f, 0.0f};
                                if (inside) {
                                    for (int k = 0; k < 3; ++k) want[k] = refS[k] * static_cast<float>(soft);
                                }
                                worst = delta(want);
                                ++edgeN;
                                edgeWorst = std::max(edgeWorst, worst);
                                const int tol = inside && soft < 0.35 ? 45 : 8;
                                if (worst > tol) ++edgeBad;
                                zone = 2;
                                if (worst > tol) {
                                    std::printf("      edge detail: pose %d grid %d eye %d theta %.2f soft %.2f want %d %d %d got %d %d %d\n",
                                                pi, gi, e, thetaDeg, soft, linearToByte(want[0]),
                                                linearToByte(want[1]), linearToByte(want[2]), linearToByte(fish[0]),
                                                linearToByte(fish[1]), linearToByte(fish[2]));
                                }
                            }
                        }
                    } else {
                        const bool pOut = p[0] < -m || p[0] > 1.0 + m || p[1] < -m || p[1] > 1.0 + m;
                        const bool pEdge = !pOut && (p[0] < m || p[0] > 1.0 - m || p[1] < m || p[1] > 1.0 - m);
                        if (pOut) {
                            worst = blackDelta();
                            ++outN;
                            outWorst = std::max(outWorst, worst);
                            if (worst > 3) ++outBad;
                            zone = 3;
                        } else if (pEdge) {
                            ++skipped;
                        } else if (std::fabs(latDeg) > 65.0) {
                            ++skipped;
                        } else {
                            worst = delta(refS);
                            ++strictN;
                            strictWorst = std::max(strictWorst, worst);
                            if (worst > 4) ++strictBad;
                            zone = 1;
                        }
                    }
                    // The other eye's picture must never show: where the two eyes' colours differ
                    // clearly, a full-brightness sample has to match its own eye's reference, not
                    // the other's. (In the edge band both are darkened towards black and can meet.)
                    if (zone == 1 && c.st != Stereo::Mono) {
                        int apart = 0;
                        for (int k = 0; k < 3; ++k) apart = std::max(apart, std::abs(linearToByte(refS[k]) - linearToByte(refO[k])));
                        if (apart > 20) {
                            ++crossN;
                            int near = 0;
                            for (int k = 0; k < 3; ++k) near = std::max(near, std::abs(linearToByte(fish[k]) - linearToByte(refO[k])));
                            if (near <= 10) ++crossBad;
                        }
                    }
                }
            }
        }
        char num[128];
        std::snprintf(num, sizeof num, "%d directions match the 360 reference (worst %d/255 bytes, %d over)", strictN,
                      strictWorst, strictBad);
        check(strictN >= 20 && strictBad == 0, c.name + ": " + num);
        if (c.fisheye) {
            std::snprintf(num, sizeof num, "the soft edge over the last degree (%d samples, worst %d/255, %d over)", edgeN,
                          edgeWorst, edgeBad);
            check(edgeN >= 1 && edgeBad == 0, c.name + ": " + num);
        }
        std::snprintf(num, sizeof num, "black outside (%d samples, worst %d/255, %d over)", outN, outWorst, outBad);
        check(outN >= 5 && outBad == 0, c.name + ": " + num);
        if (c.st != Stereo::Mono) {
            std::snprintf(num, sizeof num, "the left eye never shows the right eye's picture (%d distinguishing directions, %d wrong)",
                          crossN, crossBad);
            check(crossN >= 10 && crossBad == 0, c.name + ": " + num);
        }
        if (skipped > 0) {
            std::printf("      (%s: %d samples near a boundary or a pole skipped)\n", c.name.c_str(), skipped);
        }
        resetState();
    };

    // The base matrix: every layout at every angle, and the equirectangular spans the metadata
    // can give (wide, narrow, and narrower vertically too).
    const Stereo kStereos[3] = {Stereo::Mono, Stereo::SideBySide, Stereo::TopBottom};
    const char* kLayoutName[3] = {"mono", "sbs", "tb"};
    const int kLayoutW[3] = {1024, 2048, 1024};
    const int kLayoutH[3] = {1024, 1024, 2048};
    const int kAngles[4] = {180, 190, 200, 220};
    for (int li = 0; li < 3; ++li) {
        for (const int a : kAngles) {
            FishCase c;
            c.name = "fisheye " + std::to_string(a) + " " + kLayoutName[li];
            c.w = kLayoutW[li];
            c.h = kLayoutH[li];
            c.st = kStereos[li];
            c.hAngle = a;
            runCase(c);
        }
    }
    {
        const struct {
            const char* name;
            int h, v;
        } kSpans[] = {{"220x180", 220, 180}, {"200x140", 200, 140}, {"144x144", 144, 144}};
        for (const auto& s : kSpans) {
            FishCase c;
            c.name = std::string("equirect ") + s.name + " mono";
            c.fisheye = false;
            c.hAngle = s.h;
            c.vAngle = s.v;
            runCase(c);
        }
    }
    // The viewpoint controls around a fisheye: swap, Focus both ways, zoom in and out, tilt and
    // pan, a recenter, and eye pictures that are not square (the circle is round across the width,
    // so a wide picture cuts it top and bottom and a tall one leaves black bands).
    {
        const struct {
            const char* name;
            bool swap;
            float focus, zoom, tilt, pan;
            int recenter;
            int w, h;
            Stereo st;
            int angle;
        } kVariants[] = {
            {"fisheye 200 sbs swap", true, 0.0f, 1.0f, 0.0f, 0.0f, -1, 2048, 1024, Stereo::SideBySide, 200},
            {"fisheye 200 sbs focus+", false, 0.35f, 1.0f, 0.0f, 0.0f, -1, 2048, 1024, Stereo::SideBySide, 200},
            {"fisheye 200 sbs focus-", false, -0.35f, 1.0f, 0.0f, 0.0f, -1, 2048, 1024, Stereo::SideBySide, 200},
            {"fisheye 200 sbs zoom 0.55", false, 0.0f, 0.55f, 0.0f, 0.0f, -1, 2048, 1024, Stereo::SideBySide, 200},
            {"fisheye 200 sbs zoom 1.8", false, 0.0f, 1.8f, 0.0f, 0.0f, -1, 2048, 1024, Stereo::SideBySide, 200},
            {"fisheye 200 sbs tilt+pan", false, 0.0f, 1.0f, 0.3f, 0.5f, -1, 2048, 1024, Stereo::SideBySide, 200},
            {"fisheye 200 sbs recenter 30", false, 0.0f, 1.0f, 0.0f, 0.0f, 30, 2048, 1024, Stereo::SideBySide, 200},
            {"fisheye 200 mono wide", false, 0.0f, 1.0f, 0.0f, 0.0f, -1, 1024, 768, Stereo::Mono, 200},
            {"fisheye 200 mono tall", false, 0.0f, 1.0f, 0.0f, 0.0f, -1, 768, 1024, Stereo::Mono, 200},
        };
        for (const auto& v : kVariants) {
            FishCase c;
            c.name = v.name;
            c.w = v.w;
            c.h = v.h;
            c.st = v.st;
            c.hAngle = v.angle;
            c.swap = v.swap;
            c.focus = v.focus;
            c.zoom = v.zoom;
            c.tilt = v.tilt;
            c.pan = v.pan;
            c.recenterYaw = v.recenter;
            c.basePoses = 4;
            runCase(c);
        }
    }

    // The 3D / VR Format dialog with all twelve rows, at every Text Size: the renderer's own laser
    // hit-test says where the dialog and its rows are, and a render says the dialog is drawn.
    {
        resetState();
        r.setScreenPlacement(0, {});
        r.clearVideo(0);
        VulkanRenderer::ActionMenuData m;
        m.visible = true;
        m.page = menupage::Format;
        m.title = "3D / VR Format";
        m.subtitle = "Sample Video.mkv";
        m.options = {"2D|Flat, standard video", "3D SBS|Side-by-side 3D", "3D TB|Top-bottom 3D (over-under)",
                     "3D FS|Frame-sequential 3D (FS3D)", "VR180|180° 2D (mono)", "VR180 3D|180° side-by-side 3D",
                     "VR360|360° 2D (mono)", "VR360 3D|360° top-bottom 3D", "VR360 SBS|360° side-by-side 3D",
                     "Fisheye: 200°", "Swap Left and Right Eye: Off", "Close"};
        m.selectedOption = 9;
        r.setActionMenu(m);
        r.setLaserOn(1, true);
        float lastHalfH = -1.0f;
        for (const float text : {0.9f, 1.05f, 1.2f, 1.4f}) {
            MusicAppTest::textScale(r, text);
            // Aim the right hand's laser at a grid of panel points and read where it actually lands.
            int insideN = 0, rowN[12] = {};
            float maxAbsX = 0.0f, maxAbsY = 0.0f, minY = 0.0f, maxY = 0.0f;
            float rowSumY[12] = {};
            std::vector<std::pair<float, float>> rowHits;
            VulkanRenderer::ControllerVis off, aim;
            aim.active = true;
            for (float ay = -0.60f; ay <= 0.601f; ay += 0.01f) {
                for (float ax = -0.96f; ax <= 0.961f; ax += 0.02f) {
                    aim.position[0] = ax;
                    aim.position[1] = ay;
                    aim.position[2] = 0.0f;
                    r.setControllers(off, aim);
                    float hx = 0.0f, hyy = 0.0f;
                    if (!r.pointerOnPanel(hx, hyy)) continue;
                    const bool inside = r.actionMenuInside();
                    const int row = r.actionMenuBtnHovered();
                    if (inside) {
                        ++insideN;
                        maxAbsX = std::max(maxAbsX, std::fabs(hx));
                        maxAbsY = std::max(maxAbsY, std::fabs(hyy));
                        minY = std::min(minY, hyy);
                        maxY = std::max(maxY, hyy);
                    }
                    if (row >= 0 && row < 12) {
                        ++rowN[row];
                        rowSumY[row] += hyy;
                        rowHits.push_back({hx, hyy});
                    }
                }
            }
            r.setControllers(off, off);  // no hover in the renders below
            bool rowOutside = false;
            for (const auto& h : rowHits) {
                if (std::fabs(h.first) > maxAbsX + 0.03f || std::fabs(h.second) > maxAbsY + 0.03f) rowOutside = true;
            }
            char num[160];
            std::snprintf(num, sizeof num, "text %d%%: the dialog glass is %.2f m half-wide, %.2f m half-tall, centred (%d aims inside)",
                          static_cast<int>(text * 100.0f + 0.5f), maxAbsX, maxAbsY, insideN);
            const bool glassOk = insideN > 50 && std::fabs(maxAbsX - 0.44f) < 0.03f && maxAbsY > 0.46f && maxAbsY < 0.54f &&
                                 std::fabs(minY + maxY) < 0.03f;
            check(glassOk, num);
            // Twelve rows, in order top to bottom, every one inside the glass and the hub panel.
            bool rowsOk = true;
            float prevY = 1e9f;
            for (int i = 0; i < 12; ++i) {
                if (rowN[i] == 0) rowsOk = false;
                const float cy = rowN[i] > 0 ? rowSumY[i] / rowN[i] : 0.0f;
                if (cy >= prevY) rowsOk = false;
                prevY = cy;
            }
            std::snprintf(num, sizeof num, "text %d%%: all twelve rows hittable, in order, inside the glass%s",
                          static_cast<int>(text * 100.0f + 0.5f), rowOutside ? " (a row reaches outside!)" : "");
            check(rowsOk && !rowOutside && maxAbsY < 0.56f, num);
            if (lastHalfH >= 0.0f) {
                std::snprintf(num, sizeof num, "text %d%%: the row pitch is not scaled by Text Size (half-height %.3f vs %.3f)",
                              static_cast<int>(text * 100.0f + 0.5f), maxAbsY, lastHalfH);
                check(std::fabs(maxAbsY - lastHalfH) < 0.02f, num);
            }
            lastHalfH = maxAbsY;
            // Rendered: the dialog is really drawn at this Text Size, and a picture to look at.
            for (int i = 0; i < 2; ++i) rig.frame(0, 0);
            rig.readBack();
            const Image withMenu = rig.eye;
            r.setActionMenu({});
            for (int i = 0; i < 2; ++i) rig.frame(0, 0);
            rig.readBack();
            double diff = 0.0, maxDiff = 0.0;
            for (std::size_t i = 0; i < withMenu.px.size(); i += 4) {
                for (int k = 0; k < 3; ++k) {
                    const double d = std::fabs(withMenu.px[i + k] - rig.eye.px[i + k]);
                    diff += d;
                    maxDiff = std::max(maxDiff, d);
                }
            }
            diff /= static_cast<double>(withMenu.px.size() / 4) * 3.0;
            std::snprintf(num, sizeof num, "text %d%%: the dialog is drawn (mean change %.4f, worst pixel %.3f over the eye)",
                          static_cast<int>(text * 100.0f + 0.5f), diff, maxDiff);
            check(diff > 0.001 && maxDiff > 0.02, num);
            r.setActionMenu(m);
            for (int i = 0; i < 2; ++i) rig.frame(0, 0);
            rig.readBack();
            if (!dir.empty()) {
                std::filesystem::create_directories(dir);
                writeView(rig, dir + "/format_menu_" + std::to_string(static_cast<int>(text * 100.0f + 0.5f)) + ".ppm",
                          0.0f, 0.0f, 32.0f, 1000, 800);
            }
        }
        MusicAppTest::textScale(r, 1.0f);
        r.setActionMenu({});
        VulkanRenderer::ControllerVis off;
        r.setControllers(off, off);
        r.setLaserOn(1, false);
    }

    // Pictures to look at (not committed): the circle at two angles, a look at its edge, and a
    // wide equirectangular span.
    if (!dir.empty()) {
        std::filesystem::create_directories(dir);
        const struct {
            const char* file;
            int w, h;
            Stereo st;
            bool fisheye;
            int angle, vAngle;
            float yawDeg;
        } kShots[] = {
            {"fisheye_200_sbs_yaw0", 2048, 1024, Stereo::SideBySide, true, 200, 180, 0.0f},
            {"fisheye_200_sbs_yaw60", 2048, 1024, Stereo::SideBySide, true, 200, 180, 60.0f},
            {"fisheye_190_mono_yaw0", 1024, 1024, Stereo::Mono, true, 190, 180, 0.0f},
            {"fisheye_220_mono_yaw90", 1024, 1024, Stereo::Mono, true, 220, 180, 90.0f},
            {"equirect_220x180_mono_yaw0", 1024, 1024, Stereo::Mono, false, 220, 180, 0.0f},
        };
        for (const auto& s : kShots) {
            FishCase c;
            c.w = s.w;
            c.h = s.h;
            c.st = s.st;
            c.fisheye = s.fisheye;
            c.hAngle = s.angle;
            c.vAngle = s.vAngle;
            std::vector<uint8_t> y, uv;
            directionFrame(c.w, c.h, c.st, c.fisheye, c.hAngle, c.vAngle, y, uv);
            r.updateVideoTexture(c.w, c.h, y.data(), uv.data(), 1, false, 0);
            applyState(c, false);
            const float yaw = s.yawDeg * kPi / 180.0f;
            for (int i = 0; i < 2; ++i) rig.frame(yaw, 0.0f);
            rig.readBack();
            writeView(rig, dir + "/" + s.file + ".ppm", yaw, 0.0f, 55.0f, 1000, 1000);
            resetState();
        }
    }
    resetState();
}
}  // namespace

// ---- Looking around (the Passthrough Button) ----
// A made-up living room behind everything, linear light, by where the eye looks.
void roomAt(float tx, float ty, float out[3]) {
    const auto set = [&](float r, float g2, float b) { out[0] = r, out[1] = g2, out[2] = b; };
    set(0.42f + 0.05f * ty, 0.38f + 0.05f * ty, 0.32f + 0.04f * ty);  // the wall
    if (ty < -0.62f) set(0.20f, 0.12f, 0.07f);                        // the floor
    if (tx > 0.25f && tx < 0.95f && ty > 0.05f && ty < 0.75f) {        // a window
        const bool bar = std::fabs(tx - 0.60f) < 0.02f || std::fabs(ty - 0.40f) < 0.02f || tx < 0.29f || tx > 0.91f || ty < 0.09f || ty > 0.71f;
        bar ? set(0.75f, 0.75f, 0.72f) : set(0.55f, 0.75f, 0.95f);
    }
    if (tx > -0.95f && tx < 0.05f && ty > -0.70f && ty < -0.38f) set(0.10f, 0.16f, 0.24f);  // a sofa
    if (tx > 0.35f && tx < 0.95f && ty > -0.52f && ty < -0.45f) set(0.24f, 0.13f, 0.06f);   // a table
    if (tx > 0.55f && tx < 0.63f && ty > -0.45f && ty < -0.30f) set(0.75f, 0.10f, 0.08f);   // a mug on it
}

void lookAroundPictures(Rig& rig, const std::string& dir) {
    namespace pt = passthrough;
    VulkanRenderer& r = rig.r;
    r.setControlBar(false);
    r.setAmbilightIntensity(0.5f);
    const float midnight[3] = {0.020f, 0.020f, 0.050f};
    const float span = std::tan(kEyeHalfFovDeg * kPi / 180.0f);
    const auto state = [&](float look, float scene, const float clear[4]) {
        r.setLookAround(look, scene);
        r.setRoomColor(clear);
    };
    const auto eyeNow = [&](int e) {
        r.waitIdle();
        return readImage(*chainOf(rig.eyes[e].handle), 0);
    };
    const auto save = [&](const std::string& name, const Image& eye) {
        constexpr int w = 1080, h = 1080;
        std::vector<float> px(static_cast<std::size_t>(w) * h * 3);
        parallel(h, [&](int j) {
            for (int i = 0; i < w; ++i) {
                float c[4], room[3];
                const float x = (i + 0.5f) / w, y = (j + 0.5f) / h;
                eye.sample(x * eye.w, y * eye.h, c);
                roomAt((x * 2 - 1) * span, (1 - y * 2) * span, room);
                for (int k = 0; k < 3; ++k) {
                    px[(static_cast<std::size_t>(j) * w + i) * 3 + k] =
                        255.0f * std::pow(std::clamp(c[k] + (1.0f - c[3]) * room[k], 0.0f, 1.0f), 1.0f / 2.2f);
                }
            }
        });
        writePicture(dir + "/" + name + ".ppm", px, w, h);
    };
    // The largest and the mean difference (linear) from `scene` x the untouched scene over the clear colour.
    const auto against = [&](const Image& got, const Image& full, float scene, const float clear[4], double& worst) {
        double sum = 0;
        worst = 0;
        for (std::size_t i = 0; i < got.px.size(); i += 4) {
            const float a = full.px[i + 3];
            for (int k = 0; k < 4; ++k) {
                const double d = std::fabs(got.px[i + k] - pt::sceneOver(full.px[i + k], a, scene, clear[k]));
                sum += d;
                worst = std::max(worst, d);
            }
        }
        return sum / static_cast<double>(got.px.size());
    };

    std::vector<uint8_t> y(1280 * 720), uv(1280 * 360, 128);
    const auto video = [&](int bars) {  // `bars`: black rows at the top and at the bottom
        for (int j = 0; j < 720; ++j) {
            for (int i = 0; i < 1280; ++i) {
                const bool c = (i / 80 + j / 80) % 2 != 0;
                y[j * 1280 + i] = j < bars || j >= 720 - bars ? 16 : static_cast<uint8_t>(c ? 190 : 90 + 60 * i / 1280);
                uv[j / 2 * 1280 + (i & ~1)] = static_cast<uint8_t>(i < 640 ? 100 : 150);
                uv[j / 2 * 1280 + (i | 1)] = static_cast<uint8_t>(j < 360 ? 160 : 110);
                if (j < bars || j >= 720 - bars) uv[j / 2 * 1280 + (i & ~1)] = uv[j / 2 * 1280 + (i | 1)] = 128;
            }
        }
        r.updateVideoTexture(1280, 720, y.data(), uv.data(), 1, false, 0);
    };
    const Still picture = makeStill(1920, 1080, 0);
    struct Kind {
        const char* name;
        bool flat;
        std::function<void()> on, off;
    };
    const auto flatAt = [&](float curvature) { placeScreen(r, 0, Case{"", 0, 1.0f, 2.4f, 0.0f, curvature}); };
    std::vector<Kind> kinds = {
        {"flat", true, [&] { video(0); flatAt(0.0f); r.setScreenSubtitle(0, "A line of made-up subtitle"); }, [] {}},
        {"curved_msaa", true, [&] { r.setPowerSavingRender(false); flatAt(0.8f); }, [&] { r.setPowerSavingRender(true); }},
        {"letterboxed", true, [&] { video(90); flatAt(0.0f); r.setLetterbox(0, 0.125f); },
         [&] { r.setLetterbox(0, 0.0f); r.setScreenSubtitle(0, ""); }},
        {"180", false, [&] { video(0); r.setProjectionMode(VulkanRenderer::ProjectionMode::Equirect180);
                             r.setScreenSubtitle(0, "A line of made-up subtitle"); },
         [&] { r.setProjectionMode(VulkanRenderer::ProjectionMode::Flat); r.setScreenSubtitle(0, ""); }},
        {"sbs", true, [&] { video(0); flatAt(0.0f); r.setStereoMode(VulkanRenderer::StereoMode::SideBySide); },
         [&] { r.setStereoMode(VulkanRenderer::StereoMode::Mono); }},
        {"three_screens", true, [&] {
             video(0);
             for (int s = 1; s < 3; ++s) r.updateVideoTexture(1280, 720, y.data(), uv.data(), 1, false, s);
             const float at[] = {0.0f, -1.7f, 1.7f};
             for (int s = 0; s < 3; ++s) placeScreen(r, s, Case{"", 0, 0.5f, 2.4f, s == 0 ? 0.0f : (s == 1 ? 0.5f : -0.5f), 0.0f}, at[s]);
             r.setMultiScreen(true, 0);
         },
         [&] {
             r.setMultiScreen(false, 0);
             for (int s = 1; s < 3; ++s) r.clearVideo(s), r.setScreenPlacement(s, {});
         }},
        {"music", true, [&] { setContent(r, 0, 1); flatAt(0.0f); }, [&] { r.setMusicView(0, {}); }},
        {"picture", true, [&] { r.setPictureSlot(0, true); r.updateWebFrame(0, picture.rgba.data(), picture.w, picture.h);
                                flatAt(0.0f); r.setScreenProgress(0, 0.4f); },
         [&] { r.setScreenProgress(0, -1.0f); r.setPictureSlot(0, false); }},
    };
#ifdef PIXELVR_ENABLE_DEPTH3D
    Depth3DParams depth;
    depth.strength = 1.0f;
    kinds.push_back({"picture_3d", true,
                     [&] {
                         r.setPictureSlot(0, true);
                         r.updateWebFrame(0, picture.rgba.data(), picture.w, picture.h);
                         flatAt(0.0f);
                         r.setPictureDepthConfig(0, true, depth);
                         r.updatePictureDepth(0, picture.dw, picture.dh, picture.depth.data(), true);
                         for (int i = 0; i < 12; ++i) r.advancePictureDepth(0, 0.05f), rig.frame(0, 0);
                         check(r.pictureDepthShown(0), "picture_3d: the picture is in 3D");
                     },
                     [&] { r.setPictureDepthConfig(0, false, depth); r.setPictureSlot(0, false); }});
#endif
    for (const Kind& k : kinds) {
        const std::string n = std::string(k.name) + ": ";
        k.on();
        // As it always was: the Room colour, layers.
        pt::Blend blend;
        pt::Input in;
        in.offered = true;
        in.content = k.flat ? pt::Content::Flat : pt::Content::Sphere180;
        for (int c = 0; c < 3; ++c) in.room[c] = midnight[c];
        pt::Output o = blend.update(in, 0.0f);
        state(o.look, o.scene, o.clear);
        for (int i = 0; i < 3; ++i) rig.frame(0, 0);
        rig.readBack();
        const std::size_t layers = rig.layers.size();
        bool solid = true;
        for (std::size_t i = 3; i < rig.eye.px.size(); i += 4) solid = solid && rig.eye.px[i] == 1.0f;
        check(solid && (layers > 0) == k.flat, n + "before: the eye picture is solid" + (k.flat ? ", the screen in its layer" : ""));
        // What the wearer sees, for the step into the eye picture.
        constexpr int g = 160;
        const auto seen = [&] {
            std::vector<float> s(static_cast<std::size_t>(g) * g * 3);
            const XrQuaternionf q = yawPitch(0, 0);
            parallel(g, [&](int j) {
                for (int i = 0; i < g; ++i) {
                    float sum[3] = {0, 0, 0}, c[3];
                    for (int s2 = 0; s2 < 16; ++s2) {
                        const float tx = ((i + (s2 % 4 + 0.5f) / 4) / g * 2 - 1) * 0.72f, ty = (1 - (j + (s2 / 4 + 0.5f) / 4) / g * 2) * 0.55f;
                        rig.look(q, {}, {tx, ty, -1.0f}, c);
                        for (int e = 0; e < 3; ++e) sum[e] += c[e] / 16;
                    }
                    for (int e = 0; e < 3; ++e) s[(static_cast<std::size_t>(j) * g + i) * 3 + e] = 255.0f * std::pow(std::max(sum[e], 0.0f), 1 / 2.2f);
                }
            });
            return s;
        };
        const std::vector<float> before = seen();

        // The scene alone, untouched, on nothing: what everything below is measured against.
        const float nothing[4] = {0, 0, 0, 0};
        state(1e-4f, 1.0f, nothing);
        rig.frame(0, 0);
        const Image full = eyeNow(0), fullRight = eyeNow(1);
        // The first step in: the Room colour behind it again.
        const float room[4] = {midnight[0], midnight[1], midnight[2], 1.0f};
        state(1e-4f, 1.0f, room);
        rig.frame(0, 0);
        rig.readBack();
        const std::vector<float> first = seen();
        std::printf("      %s: first frame in the eye picture against the layers: mean difference %.2f of 255\n", k.name, meanDiff(before, first));
        writePicture(dir + "/" + k.name + "_step_before.ppm", before, g, g);
        writePicture(dir + "/" + k.name + "_step_after.ppm", first, g, g);
        check(rig.layers.empty() && meanDiff(before, first) < 4.0, n + "the first frame looks the same, without any layer");

        // On the way and there, with the settings as they come and as extreme as they get.
        struct At { int screens, dim; float dt; const char* name; };
        for (const At& at : {At{20, 0, 1.0f, "on"}, At{20, 0, 0.125f, "half"}, At{0, 0, 1.0f, "hidden"}, At{50, 40, 1.0f, "50_dimmed"}}) {
            pt::Blend b;
            in.look = true;
            in.screensPercent = at.screens;
            in.lookDimPercent = at.dim;
            o = b.update(in, at.dt);
            state(o.look, o.scene, o.clear);
            rig.frame(0, 0);
            const Image left = eyeNow(0), right = eyeNow(1);
            double worst = 0, worstR = 0;
            const double mean = std::max(against(left, full, o.scene, o.clear, worst), against(right, fullRight, o.scene, o.clear, worstR));
            bool premult = true;
            float aMin = 1, aMax = 0;
            for (std::size_t i = 0; i < left.px.size(); i += 4) {
                for (int c = 0; c < 3; ++c) premult = premult && left.px[i + c] <= left.px[i + 3] + 0.012f;
                aMin = std::min(aMin, left.px[i + 3]), aMax = std::max(aMax, left.px[i + 3]);
            }
            std::printf("      %s %s: alpha %.3f .. %.3f (scene %.2f, behind %.2f), off by %.4f, at most %.4f\n", k.name, at.name, aMin, aMax,
                        o.scene, o.clear[3], mean, std::max(worst, worstR));
            const float top = o.scene + (1 - o.scene) * o.clear[3];
            check(mean < 0.004 && std::max(worst, worstR) < 0.03 && premult && aMax < top + 0.01f && aMin > o.clear[3] - 0.01f && rig.layers.empty(),
                  n + at.name + ": all of it at one opacity in both eyes, nothing solid, nothing in a layer");
            if (at.dt < 1.0f || at.dim > 0 || at.screens == 20) save(std::string("lookaround_") + k.name + "_" + at.name, left);
            if (at.screens == 20 && at.dt == 1.0f) {
                r.showLookHint("Y: Back to the video");
                rig.frame(0, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                rig.frame(0, 0);
                const Image hint = eyeNow(0);
                save(std::string("lookaround_") + k.name + "_hint", hint);
                double changed = 0;
                float strongest = 0;
                for (std::size_t i = 3; i < hint.px.size(); i += 4) {
                    changed += std::fabs(hint.px[i] - left.px[i]) > 0.1f;
                    strongest = std::max(strongest, hint.px[i]);
                }
                changed = 100.0 * changed * 4 / static_cast<double>(hint.px.size());
                std::printf("      the hint covers %.2f %% of the eye picture\n", changed);
                check(strongest > 0.95f && changed > 0.05 && changed < 2.0, n + "the hint is there, readable and small");
                r.showLookHint({});  // (it would stay for seconds, over what is measured next)
            }
        }
        // Back: the same picture as before, from its layers, in the very next frame.
        in.look = false;
        pt::Blend b;
        o = b.update(in, 1.0f);
        state(o.look, o.scene, o.clear);
        rig.frame(0, 0);
        rig.readBack();
        check(rig.layers.size() == layers && meanDiff(before, seen()) < 0.3, n + "back: exactly as before from the first frame on");
        k.off();
    }
}


// (Coverage builds: std::_Exit skips gcov's .gcda write, so dump it first. PIXELVR_COVERAGE_BUILD is
// set by the coverage build command in tools/pool/README.md; without it there is no reference and
// nothing changes.)
#ifdef PIXELVR_COVERAGE_BUILD
extern "C" void __gcov_dump();
#endif
static void quitNow(int rc) {
#ifdef PIXELVR_COVERAGE_BUILD
    __gcov_dump();
#endif
    std::_Exit(rc);
}

// The Downloads list and its questions, drawn by the real renderer: a folder row closed and open
// (its files in every state, a long name, a path inside the folder), at 90 and 140 % text, the Stop
// question with finished files, the Close Player questions, the pending-close note, and the rail's
// power button (quiet, hovered, and with the stick's focus ring). The rows are built as app.cpp's
// Downloads block builds them, with the model's own text (ui/downloads_model.hpp).
void downloadsPages(Rig& rig, const std::string& dir) {
    namespace fs = std::filesystem;
    using VR = VulkanRenderer;
    VR& r = rig.r;
    const std::string home = dir + "/home";
    fs::remove_all(home);
    fs::create_directories(home + "/.config/pixelvr");
    setenv("HOME", home.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (home + "/.config").c_str(), 1);

    r.setPanelCurve(0.0f);
    r.setPanelStyle(1);
    r.setMiniPlayer({});
    r.setMusicPanel({});
    r.setControlBar(false);
    MusicAppTest::hover(r, -1);
    const auto settle = [&](int n) {
        for (int i = 0; i < n; ++i) {
            rig.frame(0.0f, 0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    };
    const auto view = [&](const std::string& name, float yaw, float pitch, float span, int w, int h) {
        rig.readBack();
        writeView(rig, dir + "/dl_" + name + ".ppm", yaw, pitch, span, w, h);
    };
    const auto viewFull = [&](const std::string& name) { view(name, 0.0f, 0.0f, 26.0f, 1800, 1160); };

    // A folder job mid-run, its files in every state, and a finished single file.
    Browser::DownloadJob folder;
    folder.name = "Holiday Videos";
    folder.localPath = home + "/Downloads/Holiday Videos";
    folder.uri = "smb://server/share/Holiday Videos";
    folder.state = 0;  // downloading
    folder.isDir = true;
    const struct {
        const char* rel;
        long long mb;
        int state;
        int pct;  // live bytes, in % of the size (an active row)
    } kFiles[] = {
        {"beach morning.mp4", 180, Browser::kFileDone, 100},
        {"beach evening.mp4", 240, Browser::kFileActive, 45},
        {"dinner with a very long name indeed.mp4", 320, Browser::kFileWaiting, 0},
        {"day two/sunrise.mp4", 150, Browser::kFilePaused, 30},
        {"day two/sunset.mp4", 150, Browser::kFileStopped, 0},
        {"old clip.mp4", 90, Browser::kFileFailed, 0},
    };
    long long liveBytes = 0;
    for (const auto& kf : kFiles) {
        Browser::DownloadFile f;
        f.rel = kf.rel;
        const std::size_t slash = f.rel.find_last_of('/');
        f.name = slash == std::string::npos ? f.rel : f.rel.substr(slash + 1);
        f.size = kf.mb * 1048576;
        f.state = kf.state;
        f.bytes = f.size * kf.pct / 100;
        if (f.state != Browser::kFileStopped) folder.total += f.size;
        if (f.state == Browser::kFileDone) folder.bytes += f.size;
        if (f.state == Browser::kFileActive) liveBytes = f.bytes;
        folder.files.push_back(f);
    }
    folder.bytes += liveBytes;
    Browser::DownloadJob single;
    single.name = "Fireworks.mp4";
    single.localPath = home + "/Downloads/Fireworks.mp4";
    single.uri = "smb://server/share/Fireworks.mp4";
    single.state = 1;  // done
    single.total = single.bytes = 48 * 1048576;
    const std::vector<Browser::DownloadJob> jobs = {folder, single};

    // The rows as app.cpp builds them (a size as the rows show it, the model's state text).
    const auto sizeText = [](long long bytes) {
        char b[32];
        if (bytes >= 1048576) std::snprintf(b, sizeof(b), "%.1f MB", bytes / 1048576.0);
        else if (bytes >= 1024) std::snprintf(b, sizeof(b), "%.0f KB", bytes / 1024.0);
        else std::snprintf(b, sizeof(b), "%lld B", bytes);
        return std::string(b);
    };
    const auto buildItems = [&](const std::vector<Browser::DownloadJob>& js, bool expanded) {
        std::vector<VR::DownloadItem> out;
        std::vector<std::string> rows;
        for (std::size_t i = 0; i < js.size(); ++i) {
            const Browser::DownloadJob& j = js[i];
            VR::DownloadItem di;
            di.label = j.name;
            di.state = j.state;
            di.canRetry = dlmodel::jobRetryable(j);  // (as app.cpp sets it: the Retry button follows)
            di.job = static_cast<int>(i);
            di.jobState = j.state;
            di.progress = j.total > 0 ? static_cast<float>(static_cast<double>(j.bytes) / static_cast<double>(j.total))
                                      : (j.state == 1 ? 1.0f : 0.0f);
            char det[192];
            if (j.state == 0) {
                const int pct = j.total > 0 ? static_cast<int>(j.bytes * 100 / j.total) : 0;
                std::snprintf(det, sizeof(det), "Downloading \xB7 %.1f / %.1f MB (%d%%) \xB7 12.3 MB/s",
                              j.bytes / 1048576.0, j.total / 1048576.0, pct);
                di.expandable = j.isDir && !j.files.empty();
                di.expanded = di.expandable && expanded;
            } else {
                std::snprintf(det, sizeof(det), "Completed \xB7 %s \xB7 Stored in ~/Downloads", sizeText(j.total).c_str());
            }
            di.detail = det;
            out.push_back(di);
            rows.push_back(j.name + "  " + det);
            if (!di.expanded) continue;
            for (std::size_t f = 0; f < j.files.size(); ++f) {
                const Browser::DownloadFile& ff = j.files[f];
                VR::DownloadItem fi;
                fi.label = dlmodel::fileDisplayName(ff);
                fi.state = j.state;
                fi.jobState = j.state;
                fi.job = static_cast<int>(i);
                fi.file = static_cast<int>(f);
                fi.fileState = ff.state;
                fi.progress = dlmodel::fileProgress(ff);
                fi.fileButtons = (j.state == 0);
                std::string d = sizeText(ff.size);
                const std::string st = dlmodel::fileStateText(ff, ff.bytes);
                if (!st.empty()) d += " \xB7 " + st;
                fi.detail = d;
                out.push_back(std::move(fi));
                rows.push_back(fi.label + "  " + d);
            }
        }
        return std::pair<std::vector<VR::DownloadItem>, std::vector<std::string>>(std::move(out), std::move(rows));
    };
    // The status line as Browser::downloadText builds it (the name, the bytes, the speed, the ETA).
    const auto statusText = [&]() {
        char b[160];
        const int pct = folder.total > 0 ? static_cast<int>(folder.bytes * 100 / folder.total) : 0;
        const double mb = folder.bytes / 1048576.0, mt = folder.total / 1048576.0;
        const int secs = folder.total > folder.bytes ? static_cast<int>((folder.total - folder.bytes) / (12.3 * 1048576.0)) : 0;
        std::snprintf(b, sizeof(b), "Holiday Videos  %d%%  %.0f/%.0f MB  12.3 MB/s  ETA %d:%02d", pct, mb, mt, secs / 60, secs % 60);
        return std::string(b);
    };
    const auto showList = [&](const std::vector<Browser::DownloadJob>& js, bool expanded, bool active, bool closePending = false) {
        auto [items, rows] = buildItems(js, expanded);
        std::vector<std::string> buttons;
        if (active) {
            buttons.push_back("Pause All");
            buttons.push_back("Stop Active");
        }
        buttons.push_back("Clear Completed");
        if (closePending) buttons.push_back("Cancel Close");
        r.setActiveDownloadCount(active ? 1 : 0);
        r.setDownloadsBadge(active, false, false);
        r.setDownloads(true, "Downloads", rows,
                       active ? statusText()
                              : "D-pad: Select  |  Right: Open  |  A: Play / Pause  |  Y: Options  |  B: Back",
                       buttons, items);
    };
    const auto showDialog = [&](int page, const std::string& title, const std::string& text,
                                std::vector<std::string> options, int focused) {
        VR::ActionMenuData d;
        d.visible = true;
        d.page = page;
        d.title = title;
        d.subtitle = text;
        d.options = std::move(options);
        d.selectedOption = focused;
        d.footer = "B: Cancel";
        r.setActionMenu(d);
    };

    MusicAppTest::hubPage(r, 3);  // the Downloads page
    settle(4);
    // 1. The list closed: the folder stays one row with its arrow.
    MusicAppTest::textScale(r, 1.05f);
    showList(jobs, false, true);
    settle(6);
    viewFull("closed");
    // 2. Open: the files under it, indented, each with name, size, progress and state.
    showList(jobs, true, true);
    settle(6);
    viewFull("open");
    // 3./4. The same list at 90 and 140 % text.
    MusicAppTest::textScale(r, 0.90f);
    settle(6);
    viewFull("open_90");
    MusicAppTest::textScale(r, 1.40f);
    settle(6);
    viewFull("open_140");
    MusicAppTest::textScale(r, 1.05f);
    // 5. Stop on a folder that has finished files: Keep Files / Delete Files / Cancel (focused).
    showDialog(menupage::Choice, "Stop Download?",
               "Keep the finished files of \"Holiday Videos\", or delete them?",
               {"Keep Files", "Delete Files", "Cancel"}, 2);
    settle(6);
    viewFull("stop_question");
    // 5b. The same question with a long folder name, cut to fit (dlmodel::fitName, as the app builds
    //     it) so the sentence about the files stays visible, at 140 % text.
    showDialog(menupage::Choice, "Stop Download?",
               "Keep the finished files of \"" + dlmodel::fitName("A very long holiday folder name indeed") +
                   "\", or delete them? Kept files are stored in the vault.",
               {"Keep Files", "Delete Files", "Cancel"}, 2);
    MusicAppTest::textScale(r, 1.40f);
    settle(6);
    viewFull("stop_question_long_140");
    MusicAppTest::textScale(r, 1.05f);
    // 6. Close Player while downloads run: Close Now / Finish Downloads, Then Close / Cancel.
    showDialog(menupage::Choice, "Close Player?", "Downloads are still running. Finished files stay.",
               {"Close Now", "Finish Downloads, Then Close", "Cancel"}, 2);
    settle(6);
    viewFull("close_question");
    // 7. Close Player with nothing running: the plain question (Cancel focused).
    showList({single}, false, false);  // (nothing running: the finished jobs only)
    showDialog(menupage::Confirm, "Close Player?", "Close the player now?", {"Close Player", "Cancel"}, 1);
    settle(6);
    viewFull("close_plain");
    // 8. A close pending: the note under the PIXEL VR name (as app.cpp words it) and the power
    //    button in the accent colour, at 90, 105 and 140 % text.
    r.setActionMenu(VR::ActionMenuData{});
    r.setClosePending(true);
    r.setCloseNote("Closes after downloads");
    showList(jobs, true, true, true);
    settle(6);
    viewFull("close_pending");
    MusicAppTest::textScale(r, 0.90f);
    settle(6);
    viewFull("close_pending_90");
    MusicAppTest::textScale(r, 1.40f);
    settle(6);
    viewFull("close_pending_140");
    MusicAppTest::textScale(r, 1.05f);
    // 8b. The same note on the Files page: a pending close shows on every hub page. Plus a close-up
    //     of the rail's top, where the note sits (between the name and the first tab).
    MusicAppTest::hubPage(r, 0);
    settle(6);
    viewFull("close_pending_files");
    {
        MenuSurface surface;
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.swapchain == MusicAppTest::uiChain(r)) surface = MenuSurface{cl, hub_strip::hubOutline(false).cy};
        }
        const V3 d = surface.at(-0.695f, 0.4155f);  // (the note's line)
        const float yaw = std::atan2(-d.x, -d.z), pitch = std::atan2(d.y, std::hypot(d.x, d.z));
        view("close_pending_rail", yaw, pitch, 10.0f, 1200, 500);
    }
    MusicAppTest::hubPage(r, 3);
    r.setClosePending(false);
    r.setCloseNote("");
    // 9. The rail's power button: quiet, under the laser, and with the stick's focus ring.
    MusicAppTest::hubPage(r, 0);
    r.setDownloads(false, "Downloads", {}, "", {}, {});
    settle(6);
    // The view onto the rail's top row, from the hub's own layer (a cylinder: panel metres are not
    // angles, so the direction comes from the surface point, as the laser aim does).
    MenuSurface surface;
    for (const CompositionLayer& cl : rig.layers) {
        if (cl.swapchain == MusicAppTest::uiChain(r)) surface = MenuSurface{cl, hub_strip::hubOutline(false).cy};
    }
    const float powerX = -0.553f, headerY = 0.461f;  // (hub::kPowerButton, the rail's top row)
    const auto lookAt = [&](float x, float y, float& yaw, float& pitch) {
        const V3 d = surface.at(x, y);
        yaw = std::atan2(-d.x, -d.z), pitch = std::atan2(d.y, std::hypot(d.x, d.z));
    };
    float railYaw = 0.0f, railPitch = 0.0f;
    lookAt(-0.66f, headerY, railYaw, railPitch);  // (between the PIXEL VR name and the button)
    view("rail_quiet", railYaw, railPitch, 16.0f, 1200, 400);
    // (Aim the laser at the button: the hit test then lights its own glow.)
    {
        float yaw = 0.0f, pitch = 0.0f;
        lookAt(powerX, headerY, yaw, pitch);
        VR::ControllerVis c;
        c.active = true;
        const XrQuaternionf q = yawPitch(yaw, pitch);
        c.orientation[0] = q.x, c.orientation[1] = q.y, c.orientation[2] = q.z, c.orientation[3] = q.w;
        r.setLaserOwnsFocus(true);
        r.setControllers(VR::ControllerVis{}, c);
        settle(6);
        view("rail_hover", railYaw, railPitch, 16.0f, 1200, 400);
        r.setControllers(VR::ControllerVis{}, VR::ControllerVis{});
        r.setLaserOwnsFocus(false);
    }
    r.setHubNavFocus(VR::kNavRail, hub_rail::kPowerId);
    settle(6);
    view("rail_focus", railYaw, railPitch, 16.0f, 1200, 400);
    r.setHubNavFocus(VR::kNavContent, -1);

    // 10. The laser's hit-test on the list as it is drawn: each row under the ray, the folder's
    //     expand arrow (a file row has none), a stopped job's Retry button (only when the job can be
    //     retried), the footer buttons (which stay put while the pending-close note shows — the note
    //     has a free line under the PIXEL VR name, where a press hits nothing), and the scroll that
    //     brings the last row up.
    {
        MusicAppTest::hubPage(r, 3);
        MusicAppTest::textScale(r, 1.05f);
        showList(jobs, true, true);
        settle(4);
        MenuSurface surface;
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.swapchain == MusicAppTest::uiChain(r)) surface = MenuSurface{cl, hub_strip::hubOutline(false).cy};
        }
        const auto aim = [&](float x, float y) {
            VR::ControllerVis c;
            c.active = true;
            const V3 d = surface.at(x, y);
            const float yaw = std::atan2(-d.x, -d.z), pitch = std::atan2(d.y, std::hypot(d.x, d.z));
            const XrQuaternionf q = yawPitch(yaw, pitch);
            c.orientation[0] = q.x, c.orientation[1] = q.y, c.orientation[2] = q.z, c.orientation[3] = q.w;
            r.setLaserOwnsFocus(true);
            r.setControllers(VR::ControllerVis{}, c);
        };
        const auto lift = [&] {  // (the buttons have the focus again)
            r.setControllers(VR::ControllerVis{}, VR::ControllerVis{});
            r.setLaserOwnsFocus(false);
        };
        std::vector<MusicAppTest::DlRow> rows;
        MusicAppTest::downloadRows(r, rows);
        // (The folder and its six files fit; the finished single file is below the fold.)
        check(rows.size() == 7 && rows[0].row == 0 && rows[6].row == 6, "downloads: the rows shown are the rows drawn");
        bool rowHit = rows.size() == 7;
        for (const MusicAppTest::DlRow& rw : rows) {
            aim(rw.cx, rw.cy);
            rowHit = rowHit && r.downloadsHovered() == rw.row;
        }
        check(rowHit, "downloads: the laser hits each row it is aimed at");
        // The folder's expand arrow; a file row has none.
        aim(-0.36f, rows[0].cy);
        const bool arrowHit = r.downloadsArrowHovered() == 0 && r.downloadsHovered() == 0;
        aim(-0.36f, rows[1].cy);
        const bool noFileArrow = r.downloadsArrowHovered() == -1 && r.downloadsHovered() == 1;
        check(arrowHit && noFileArrow, "downloads: the expand arrow hits on the folder row, not on a file row");
        lift();
        // A stopped job's Retry button: hit (as drawn) only when the job can be retried — not one
        // whose files were stored in the vault.
        {
            std::vector<Browser::DownloadJob> stopped(2, single);
            stopped[0].name = "Stopped plain.mp4";
            stopped[0].state = 3;
            stopped[1].name = "Stopped vault.mp4";
            stopped[1].state = 3;
            stopped[1].intoVault = true;
            stopped[1].vaultStored = true;
            showList(stopped, false, false);
            settle(4);
            MusicAppTest::downloadRows(r, rows);
            bool retryHits = rows.size() == 2;
            aim(0.665f, rows[0].cy);  // (the left job button's column)
            retryHits = retryHits && r.downloadsJobButtonHovered() == 0;
            aim(0.665f, rows[1].cy);
            retryHits = retryHits && r.downloadsJobButtonHovered() == -1;
            lift();
            check(retryHits, "downloads: a stopped job's Retry hits only when the job can be retried");
            showList(jobs, true, true);
            settle(4);
            MusicAppTest::downloadRows(r, rows);
        }
        // The footer buttons.
        float footerY = 0.0f;
        std::vector<float> cx, halfW;
        MusicAppTest::downloadsFooter(r, footerY, cx, halfW);
        bool btnHit = cx.size() == 3;
        for (std::size_t i = 0; i < cx.size(); ++i) {
            aim(cx[i], footerY);
            btnHit = btnHit && r.downloadsButtonHovered() == static_cast<int>(i);
        }
        check(btnHit, "downloads: the laser hits each footer button");
        lift();
        // The scroll that brings the last row up, and back.
        check(MusicAppTest::downloadMaxFirst(r) == 1, "downloads: one scroll brings the last row up");
        r.scrollDownloads(1);
        MusicAppTest::downloadRows(r, rows);
        const bool scrolled = rows.size() == 7 && rows[0].row == 1 && rows[6].row == 7;
        r.scrollDownloads(-1);
        MusicAppTest::downloadRows(r, rows);
        check(scrolled && !rows.empty() && rows[0].row == 0, "downloads: the list scrolls to the last row and back");
        // The pending-close note has a free line under the PIXEL VR name: the footer buttons stay put
        // (and keep hitting), and a press in the note's band hits no control.
        r.setClosePending(true);
        r.setCloseNote("Closes after downloads");
        showList(jobs, true, true, true);
        settle(4);
        MusicAppTest::downloadsFooter(r, footerY, cx, halfW);
        const bool staysPut = std::fabs(footerY - -0.44f) < 0.001f && !cx.empty();
        aim(cx[0], footerY);
        const bool stillHits = r.downloadsButtonHovered() == 0;
        aim(-0.695f, 0.4155f);  // (the note's line, between the name and the first tab)
        const bool bandMisses = r.browserSidebarHovered() == -1 && r.downloadsHovered() == -1 &&
                                r.downloadsButtonHovered() == -1;
        lift();
        check(staysPut && stillHits && bandMisses,
              "downloads: the pending-close note has a free line of its own, the footer stays put");
        r.setClosePending(false);
        r.setCloseNote("");
        // 11. A long folder: its scrollbar is grabbed and pulled with the laser, and the list scrolls
        //     under a laser that rests on a row (as App::updateDownloadsNav does both).
        aim(0.880f, 0.0f);
        const bool shortBar = r.downloadsScrollbarHovered();  // (7 of 8 rows shown: there is a bar)
        Browser::DownloadJob big = folder;
        for (int i = 0; i < 200; ++i) {
            Browser::DownloadFile f;
            f.rel = f.name = "clip " + std::to_string(i) + ".mp4";
            f.size = 50 * 1048576;
            big.files.push_back(f);
        }
        showList({single}, false, false);
        aim(0.880f, 0.0f);
        const bool noBar = !r.downloadsScrollbarHovered();
        showList({big, single}, true, true);
        settle(4);
        const int maxFirst = r.downloadMaxFirst();
        aim(0.880f, 0.0f);
        const bool bar = r.downloadsScrollbarHovered() && r.downloadsHovered() == -1 && r.downloadsListPointed();
        check(shortBar && noBar && bar && maxFirst > 190, "downloads: the laser hits the scrollbar when there is something to scroll");
        // Grabbed on the thumb (at the top), pulled down: the thumb stays under the laser.
        const float topY = 0.300f;  // (within the thumb while the list is at its start)
        aim(0.880f, topY);
        float at = 0.0f;
        const bool onThumb = r.downloadsScrollbarOnThumb() && r.downloadsScrollbarPointer(at);
        const float grab = r.downloadsScrollPos() - at;
        r.setDownloadsScrollDragged(true);
        r.scrollDownloadsTo(at + grab);
        const bool still = r.downloadsScrollPos() == 0.0f;
        bool follows = true;
        float before = 0.0f;
        for (float y = topY; y > -0.30f; y -= 0.05f) {
            aim(0.880f, y);
            if (r.downloadsScrollbarPointer(at)) r.scrollDownloadsTo(at + grab);
            follows = follows && r.downloadsScrollbarOnThumb() && r.downloadsScrollPos() >= before;
            before = r.downloadsScrollPos();
        }
        // (Off the bar to the side and past its end: the drag goes on.)
        aim(0.40f, -0.42f);
        const bool past = r.downloadsScrollbarPointer(at);
        r.scrollDownloadsTo(at + grab);
        const bool end = r.downloadsScrollPos() == 1.0f;
        settle(6);
        viewFull("long_dragged_to_the_end");
        aim(0.40f, 0.48f);
        if (r.downloadsScrollbarPointer(at)) r.scrollDownloadsTo(at + grab);
        const bool back = r.downloadsScrollPos() == 0.0f;
        r.setDownloadsScrollDragged(false);
        check(onThumb && still && follows && past && end && back, "downloads: the scrollbar follows the laser to both ends");
        // The list under a resting laser: after each scroll the focus is the row now under it, and
        // giving that row the focus moves nothing.
        r.setDownloadsFocus(0);
        aim(0.10f, 0.0f);
        bool moves = true;
        int firstRow = 0, lastRow = 0;
        for (int k = 1; k <= 150; ++k) {
            const int under = r.downloadsHovered();
            if (under >= 0) r.setDownloadsFocus(under);
            r.scrollDownloads(1);
            aim(0.10f, 0.0f);
            moves = moves && r.downloadsVisibleRows(firstRow, lastRow) && firstRow == k && lastRow > firstRow;
        }
        check(moves, "downloads: the list scrolls on under a laser that rests on a row");
        settle(6);
        viewFull("long_scrolled");
        r.scrollDownloadsTo(0.0f);
        lift();
    }
}

int main(int argc, char** argv) {
    // (browser_host.cpp re-runs /proc/self/exe with "--pvr-browser" to be the browser helper; a test
    // binary is not one: exit at once instead of running the suite again with that as the scratch dir.)
    if (argc > 1 && std::string(argv[1]) == "--pvr-browser") return 0;
    std::string swapDir, goldenDir, fishDir, outDir, dockDir, pictureDir, statsDir, libraryDir, barDir, headerDir, lookDir, hubDir, settingsDir, downloadsDir;
    Still given;
    bool checks = false, inScene = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) outDir = argv[++i];
        else if (std::strcmp(argv[i], "--swap") == 0 && i + 1 < argc) swapDir = argv[++i];
        else if (std::strcmp(argv[i], "--golden") == 0 && i + 1 < argc) goldenDir = argv[++i];
        else if (std::strcmp(argv[i], "--fisheye") == 0 && i + 1 < argc) fishDir = argv[++i];
        else if (std::strcmp(argv[i], "--dock") == 0 && i + 1 < argc) dockDir = argv[++i];
        else if (std::strcmp(argv[i], "--stats") == 0 && i + 1 < argc) statsDir = argv[++i];
        else if (std::strcmp(argv[i], "--library") == 0 && i + 1 < argc) libraryDir = argv[++i];
        else if (std::strcmp(argv[i], "--bar") == 0 && i + 1 < argc) barDir = argv[++i];
        else if (std::strcmp(argv[i], "--headers") == 0 && i + 1 < argc) headerDir = argv[++i];
        else if (std::strcmp(argv[i], "--hub") == 0 && i + 1 < argc) hubDir = argv[++i];
        else if (std::strcmp(argv[i], "--settings") == 0 && i + 1 < argc) settingsDir = argv[++i];
        else if (std::strcmp(argv[i], "--downloads") == 0 && i + 1 < argc) downloadsDir = argv[++i];
        else if (std::strcmp(argv[i], "--lookaround") == 0 && i + 1 < argc) lookDir = argv[++i];
        else if (std::strcmp(argv[i], "--pictures") == 0 && i + 1 < argc) {
            pictureDir = argv[++i];
            if (i + 4 < argc) {
                FILE* fp = std::fopen(argv[i + 1], "rb");
                std::vector<uint8_t> rgb;
                if (fp && std::fscanf(fp, "P6 %d %d 255", &given.w, &given.h) == 2 && std::fgetc(fp) != EOF) {
                    rgb.resize(static_cast<std::size_t>(given.w) * given.h * 3);
                    if (std::fread(rgb.data(), 1, rgb.size(), fp) != rgb.size()) given.w = 0;
                }
                if (fp) std::fclose(fp);
                given.rgba.assign(rgb.size() / 3 * 4, 255);
                for (std::size_t k = 0; k < rgb.size() / 3; ++k) std::copy_n(&rgb[k * 3], 3, &given.rgba[k * 4]);
                given.dw = std::atoi(argv[i + 3]), given.dh = std::atoi(argv[i + 4]);
                given.depth.resize(static_cast<std::size_t>(given.dw) * given.dh);
                if (FILE* dp = std::fopen(argv[i + 2], "rb")) {
                    if (std::fread(given.depth.data(), 2, given.depth.size(), dp) != given.depth.size()) given.w = 0;
                    std::fclose(dp);
                } else given.w = 0;
                i += 4;
            }
        }
        else if (std::strcmp(argv[i], "--check") == 0) checks = true;
        else if (std::strcmp(argv[i], "--in-scene") == 0) inScene = true;
    }
    static Rig rig;
    if (!rig.init()) {
        std::printf("SKIP  no usable Vulkan device\n");
        return 77;
    }
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g.phys, &props);
    std::printf("device: %s\n", props.deviceName);
    VulkanRenderer& r = rig.r;
    const float origin[3] = {0, 0, 0}, ahead[3] = {0, 0, -1};
    r.recenterScreen(origin, ahead);
    r.setAmbilightIntensity(0.0f);
    r.setDrawModels(false);
    if (inScene) r.setUiLayerEnabled(false);

    if (!pictureDir.empty()) {
        pictures3d(rig, pictureDir, given.w > 0 ? &given : nullptr);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!swapDir.empty()) {
        swappedEyes(rig, swapDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!goldenDir.empty()) {
        goldenCapture(rig, goldenDir);
        rig.r.waitIdle();
        quitNow(0);
    }
    if (!fishDir.empty()) {
        fisheyeFormats(rig, fishDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!statsDir.empty()) {
        statsOverlay(rig, statsDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!libraryDir.empty()) {
        libraryPictures(rig, libraryDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!hubDir.empty()) {
        hubPanel(rig, hubDir, inScene);
        if (!inScene) frostedPanel(rig, hubDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!settingsDir.empty()) {
        settingsPages(rig, settingsDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!downloadsDir.empty()) {
        downloadsPages(rig, downloadsDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!barDir.empty()) {
        slideshowBar(rig, barDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!headerDir.empty()) {
        headerPictures(rig, headerDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!lookDir.empty()) {
        lookAroundPictures(rig, lookDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (!dockDir.empty()) {
        dockPictures(rig, dockDir);
        std::printf("%d checks, %d failed\n", g_checks, g_failures);
        std::fflush(stdout);
        rig.r.waitIdle();
        quitNow(g_failures ? 1 : 0);
    }
    if (checks) {
        hubPages(rig);
        slideshowBar(rig, "");
        r.setScreenProgress(0, -1.0f);
        r.setPictureSlot(0, false);
        r.releasePictureTexture(0);
        functionalChecks(rig);
        swappedEyes(rig, "");
    }
    const Case cases[] = {
        {"queue_3.2m_at_2m", 1, 1.0f, 2.0f, 0.0f, 0.0f},      {"queue_3.2m_at_3m", 1, 1.0f, 3.0f, 0.0f, 0.0f},
        {"queue_3.2m_at_5m", 1, 1.0f, 5.0f, 0.0f, 0.0f},      {"queue_1.9m_at_3m", 1, 0.6f, 3.0f, 0.0f, 0.0f},
        {"queue_1.9m_at_5m", 1, 0.6f, 5.0f, 0.0f, 0.0f},      {"queue_3.2m_at_3m_turned", 1, 1.0f, 3.0f, 0.6f, 0.0f},
        {"queue_3.2m_at_3m_curved", 1, 1.0f, 3.0f, 0.0f, 0.5f}, {"now_3.2m_at_3m", 0, 1.0f, 3.0f, 0.0f, 0.0f},
        {"now_1.9m_at_5m", 0, 0.6f, 5.0f, 0.0f, 0.0f},        {"lyrics_3.2m_at_3m", 2, 1.0f, 3.0f, 0.0f, 0.0f},
        {"queue_3.2m_at_4m_tilted", 1, 1.0f, 4.0f, 0.35f, 0.5f, false, 0.2f},
        {"dock", 1, 1.0f, 3.0f, 0.0f, 0.0f, true},
    };
    std::printf("%-26s %9s %7s %8s %9s %8s %6s\n", "case", "shimmer", "p99", ">8 (%)", "ideal", "detail", "draws");
    for (const Case& c : cases) {
        const Result m = measure(rig, c, outDir);
        std::printf("%-26s %9.2f %7.1f %8.2f %9.2f %8.2f %6d\n", c.name, m.mean, m.p99, m.bad, m.ideal, m.detail, m.draws);
        std::fflush(stdout);
        if (checks && !c.dock) check(m.draws == 0, std::string(c.name) + ": no image drawn while only the head moves");
    }
    // GPU time per frame (both eyes, the layers), the player at rest and with a new image every frame.
    r.setControlBar(false);
    setContent(r, 0, 1);
    placeScreen(r, 0, cases[1]);
    for (int i = 0; i < 40; ++i) {
        rig.frame(0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (int moving = 0; moving < 2; ++moving) {
        (void)r.takeGpuTimes();
        auto mv = musicView(1);
        for (int i = 0; i < 90; ++i) {
            if (moving) mv.nowTimes = "1:" + std::to_string(10 + i % 50) + " / 4:12";
            r.setMusicView(0, mv);
            rig.frame(0, 0);
        }
        const auto t = r.takeGpuTimes();
        std::printf("GPU ms per frame, %s: eyes %.2f, UI layers %.2f, screen copies %.2f, total %.2f\n",
                    moving ? "a new image every frame" : "at rest", t.eye, t.ui, t.video, t.total);
    }
    if (checks) std::printf("%d checks, %d failed\n", g_checks, g_failures);
    std::fflush(stdout);
    rig.r.waitIdle();
    quitNow(g_failures ? 1 : 0);  // (no teardown: the stand-in's swapchains have no runtime behind them)
}
