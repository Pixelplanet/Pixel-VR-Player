// Slide changes of the slideshow, looked at frame by frame (headless, no OpenXR runtime, no headset): the real
// VulkanRenderer and the real MediaEngine (software decode, as every slideshow clip) go from picture to clip,
// clip to picture and clip to clip of other sizes, flat and in 3D, and every image the compositor would get is
// read back. The slides hold no green, so whatever is green, or belongs to neither slide, was never drawn:
// all device memory starts out poisoned (it is not black by chance as on a fresh boot). The compositor shows a
// frame a little after it was submitted, so no swapchain may go while one of the last frames still used it.
// A picture screen keeps ONE layer swapchain across slide changes (a capacity image the slide draws into as a
// sub-rect): once it is warm, a slide change makes no new swapchain and never idles the device, and the pixels
// outside the submitted rect are defined (cleared) too. Needs any Vulkan device (mesa's lavapipe will do) and
// the ffmpeg CLI. Development tool, never released.
//
//   slide_change_test <scratch dir> [--rounds <n>] [--keep]

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>

// (The stand-in below fills in private members of XrContext.)
#define private public
#include "xr/xr_context.hpp"
#undef private
#include "app/clip_engine.hpp"
#include "gfx/vulkan_renderer.hpp"
#include "media/frame_step.hpp"
#include "media/media_engine.hpp"

using namespace pixelvr;
namespace fs = std::filesystem;

namespace {
int g_checks = 0, g_failures = 0;
void check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) ++g_failures;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
}

struct Device {
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
} g;

struct Chain {
    int w = 0, h = 0;
    std::vector<VkImage> images;
    std::vector<VkDeviceMemory> mem;
    uint32_t next = 0;
    int shown = -1;    // last released image
    int releases = 0;
    long long submitted = -1;  // the last frame that used it
};
long long g_frame = 0;         // frames submitted so far
int g_tooEarly = 0, g_destroyed = 0;
bool g_noImage = false;  // the runtime has no image to give (xrAcquireSwapchainImage fails)
int g_made = 0;   // layer swapchains created (makeChain)
int g_waits = 0;  // vkDeviceWaitIdle calls (the renderer's; the test's own waits are not counted)
long long g_outsideTexels = 0;  // texels the outside-the-rect scan looked at
constexpr int kCompositorBehind = 3;  // frames it may still show after a newer one was submitted
std::map<uint64_t, Chain> g_chains;
uint64_t g_nextHandle = 1;
int g_poisoned = 0;

uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(g.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return 0;
}

Chain* chainOf(XrSwapchain h) {
    const auto it = g_chains.find(reinterpret_cast<uint64_t>(h));
    return it == g_chains.end() ? nullptr : &it->second;
}

bool makeChain(int64_t format, uint32_t w, uint32_t h, int count, ViewSwapchain& out) {
    Chain c;
    c.w = static_cast<int>(w);
    c.h = static_cast<int>(h);
    out = ViewSwapchain{};
    for (int i = 0; i < count; ++i) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = static_cast<VkFormat>(format);
        ii.extent = {w, h, 1};
        ii.mipLevels = ii.arrayLayers = 1;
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
        XrSwapchainImageVulkan2KHR xi{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR};
        xi.image = img;
        out.images.push_back(xi);
    }
    const uint64_t handle = g_nextHandle++;
    out.handle = reinterpret_cast<XrSwapchain>(handle);
    out.width = c.w;
    out.height = c.h;
    out.format = format;
    g_chains[handle] = std::move(c);
    ++g_made;
    return true;
}

void destroyChain(XrSwapchain h) {
    Chain* c = chainOf(h);
    if (!c) return;
    ++g_destroyed;
    if (c->submitted >= 0 && g_frame - c->submitted <= kCompositorBehind) ++g_tooEarly;
    for (VkImage i : c->images) vkDestroyImage(g.dev, i, nullptr);
    for (VkDeviceMemory m : c->mem) vkFreeMemory(g.dev, m, nullptr);
    g_chains.erase(reinterpret_cast<uint64_t>(h));
}
}  // namespace

// (XrContext lets go of the replaced ones itself, src/xr/layer_swapchains.cpp: only the runtime is a stand-in.)
extern "C" XRAPI_ATTR XrResult XRAPI_CALL xrDestroySwapchain(XrSwapchain h) {
    destroyChain(h);
    return XR_SUCCESS;
}

// Every allocation of the program (the renderer's too: this definition comes before the loader's) starts as
// 00 ff 00 ff ...: a green opaque pixel in RGBA, nothing sensible in a luma or chroma plane.
extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(VkDevice dev, const VkMemoryAllocateInfo* info,
                                                           const VkAllocationCallbacks* cb, VkDeviceMemory* out) {
    static const auto real = reinterpret_cast<PFN_vkAllocateMemory>(dlsym(RTLD_NEXT, "vkAllocateMemory"));
    const VkResult r = real(dev, info, cb, out);
    void* p = nullptr;
    // (A software device has one kind of memory, mappable; elsewhere what cannot be mapped stays as it is.)
    if (r == VK_SUCCESS && info->pNext == nullptr && vkMapMemory(dev, *out, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS) {
        auto* b = static_cast<uint8_t*>(p);
        for (VkDeviceSize i = 0; i < info->allocationSize; ++i) b[i] = (i & 1) ? 255 : 0;
        vkUnmapMemory(dev, *out);
        ++g_poisoned;
    }
    return r;
}

// A slide change must never idle the whole device (it would stall every screen and the UI with it):
// count every call. The test's own waits - it idles before reading pixels back - bypass the count.
extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkDeviceWaitIdle(VkDevice dev) {
    static const auto real = reinterpret_cast<PFN_vkDeviceWaitIdle>(dlsym(RTLD_NEXT, "vkDeviceWaitIdle"));
    ++g_waits;
    return real(dev);
}

void realDeviceWaitIdle() {
    static const auto real = reinterpret_cast<PFN_vkDeviceWaitIdle>(dlsym(RTLD_NEXT, "vkDeviceWaitIdle"));
    real(g.dev);
}

// ---- The stand-in XrContext: Vulkan straight from the loader, swapchains of plain images ----
namespace pixelvr {
XrContext::~XrContext() = default;
bool XrContext::vulkanGraphicsRequirements(XrGraphicsRequirementsVulkan2KHR&) { return true; }
bool XrContext::createVulkanInstance(const VkInstanceCreateInfo& ci, VkInstance& out, VkResult& r) {
    r = vkCreateInstance(&ci, nullptr, &out);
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
    return makeChain(format, w, h, 3, out);
}
bool XrContext::acquireLayerImage(const ViewSwapchain& sc, uint32_t& index) {
    Chain* c = chainOf(sc.handle);
    if (!c || g_noImage) return false;
    index = c->next;
    c->next = (c->next + 1) % static_cast<uint32_t>(c->images.size());
    return true;
}
uint32_t XrContext::maxLayerCount() { return 16; }
bool XrContext::locateEyesInHead(XrPosef[2]) { return false; }
void XrContext::releaseLayerImage(const ViewSwapchain& sc) {
    if (Chain* c = chainOf(sc.handle)) {
        c->shown = static_cast<int>((c->next + c->images.size() - 1) % c->images.size());
        ++c->releases;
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
struct Pixels {
    int w = 0, h = 0;
    std::vector<uint8_t> px;  // rgba, sRGB bytes
};
Pixels readImage(const Chain& c, int index) {
    Pixels out;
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
    std::memcpy(out.px.data(), p, out.px.size());
    vkUnmapMemory(g.dev, mem);
    return out;
}

bool isGreen(int r, int gr, int b) { return gr > r + 12 && gr > b + 12; }

struct Slide {
    std::string name;
    int w = 0, h = 0;
    uint8_t rgb[3] = {0, 0, 0};  // a picture's colour
    std::string clip;            // the .webm; empty: a picture
    bool noise = false;          // (its brightness moves from pixel to pixel: only its hue is known)
};

struct Rig {
    XrContext xr;
    VulkanRenderer r;
    std::vector<ViewSwapchain> eyes;
    std::vector<CompositionLayer> layers;
    float headX = 0.0f, headZ = 0.0f;
    std::function<void()> midFrame;  // runs after the depth advances, before the render (a map arriving, as in App)

    bool init() {
        r.prebuildFonts();
        if (!r.createDevice(xr)) return false;
        const uint32_t family = r.graphicsBinding().queueFamilyIndex;
        vkGetDeviceQueue(g.dev, family, 0, &g.queue);
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = family;
        vkCreateCommandPool(g.dev, &pi, nullptr, &g.pool);
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        vkAllocateCommandBuffers(g.dev, &ai, &g.cmd);
        const int64_t format = r.chooseColorFormat({VK_FORMAT_R8G8B8A8_SRGB});
        eyes.resize(2);
        for (ViewSwapchain& e : eyes) {
            if (!makeChain(format, 640, 640, 1, e)) return false;
        }
        xr.swapchains_ = eyes;
        xr.cylinderLayerEnabled_ = true;
        return r.createRenderResources(eyes) && r.createLayerResources(xr, format);
    }
    void frame() {
        XrView v[2];
        for (XrView& e : v) {
            e = XrView{XR_TYPE_VIEW};
            e.pose = {{0, 0, 0, 1}, {headX, 0, headZ}};
            e.fov = {-0.96f, 0.96f, 0.96f, -0.96f};
        }
        for (int s = 0; s < 2; ++s) {
            r.advancePictureDepth(s, 0.014f);
            r.advanceVideoDepth(s, 0.014f);
        }
        if (midFrame) midFrame();
        layers.clear();
        r.renderLayersBefore(xr, v, 2, layers);
        for (uint32_t i = 0; i < 2; ++i) r.renderView(i, 0, v[i], eyes[i]);
        r.renderLayersAfter(xr, v, 2, layers);
        ++g_frame;
        for (const CompositionLayer& cl : layers) {
            if (Chain* c = chainOf(cl.swapchain)) c->submitted = g_frame;
        }
        xr.layerFrameEnded();
    }
};

// One slide change after the other, as App's picture screen does it (src/app/app_picture.cpp).
struct Show {
    Rig& rig;
    bool deep;                      // 2D to 3D on
    bool room;                      // the real room shows (Y) over every other change, and goes in the middle of it
    int slot;                       // the screen
    std::vector<uint16_t> depth;
    std::shared_ptr<MediaEngine> engine;  // the clip on show
    VideoFrame frame;
    const Slide* before = nullptr;
    int frames = 0, bad = 0, planes = 0, changes = 0;
    long long madeSum = 0, waitsSum = 0;  // swapchains made / device waits over the measured changes
    int measured = 0;
    bool looking = false;
    int said = 0;

    void note(const std::string& s) {
        ++bad;
        if (++said <= 12) std::printf("      %s\n", s.c_str());
    }

    // Every image the compositor gets this frame, and both eye buffers (the glow round the screen).
    void render(const Slide& now, const char* when) {
        VulkanRenderer& r = rig.r;
        rig.frame();
        realDeviceWaitIdle();  // (the test's own wait: not counted as the renderer's)
        ++frames;
        const auto look = [&](const Pixels& p, XrRect2Di rect, const std::string& what, bool screen,
                              bool checkOutside = false) {
            int x0 = p.w, y0 = p.h, x1 = -1, y1 = -1;
            long long n = 0;
            int lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0}, at[3] = {0, 0, 0};
            for (int y = rect.offset.y; y < rect.offset.y + rect.extent.height; ++y) {
                for (int x = rect.offset.x; x < rect.offset.x + rect.extent.width; ++x) {
                    const uint8_t* q = &p.px[(static_cast<std::size_t>(y) * p.w + x) * 4];
                    if (isGreen(q[0], q[1], q[2])) {
                        if (n++ == 0) for (int k = 0; k < 3; ++k) at[k] = q[k];
                        x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
                    }
                    if (x > rect.offset.x + 1 && x < rect.offset.x + rect.extent.width - 2 && y > rect.offset.y + 1 &&
                        y < rect.offset.y + rect.extent.height - 2) {
                        for (int k = 0; k < 3; ++k) lo[k] = std::min<int>(lo[k], q[k]), hi[k] = std::max<int>(hi[k], q[k]);
                    }
                }
            }
            if (n > 0) {
                note((before ? before->name : "nothing") + " -> " + now.name + ", " + when + ", " + what + " " +
                     std::to_string(p.w) + "x" + std::to_string(p.h) + ": " + std::to_string(n) + " green pixels in x " +
                     std::to_string(x0) + ".." + std::to_string(x1) + ", y " + std::to_string(y0) + ".." + std::to_string(y1) +
                     ", first " + std::to_string(at[0]) + "," + std::to_string(at[1]) + "," + std::to_string(at[2]));
            }
            // (Plain slides: the whole screen is one colour in every frame, so it is one slide, all of it.)
            if (screen && !now.noise && (!before || !before->noise) &&
                (hi[0] - lo[0] > 8 || hi[1] - lo[1] > 8 || hi[2] - lo[2] > 8)) {
                note((before ? before->name : "nothing") + " -> " + now.name + ", " + when + ", " + what +
                     ": not one colour, r " + std::to_string(lo[0]) + ".." + std::to_string(hi[0]) + " g " +
                     std::to_string(lo[1]) + ".." + std::to_string(hi[1]) + " b " + std::to_string(lo[2]) + ".." +
                     std::to_string(hi[2]));
            }
            // Outside the submitted rect the image must be defined too: a picture screen's capacity image
            // is larger than the slide's rect, and whatever lies outside it (also where a larger slide was
            // in the same image before) was never drawn unless every copy clears the whole image.
            if (checkOutside) {
                long long out = 0;
                int ox0 = p.w, oy0 = p.h, ox1 = -1, oy1 = -1;
                g_outsideTexels += static_cast<long long>(p.w) * p.h - static_cast<long long>(rect.extent.width) * rect.extent.height;
                for (int y = 0; y < p.h; ++y) {
                    for (int x = 0; x < p.w; ++x) {
                        if (x >= rect.offset.x && x < rect.offset.x + static_cast<int>(rect.extent.width) &&
                            y >= rect.offset.y && y < rect.offset.y + static_cast<int>(rect.extent.height)) {
                            continue;
                        }
                        const uint8_t* q = &p.px[(static_cast<std::size_t>(y) * p.w + x) * 4];
                        if (isGreen(q[0], q[1], q[2])) {
                            if (out++ == 0) { ox0 = x; ox1 = x; oy0 = y; oy1 = y; }
                            ox0 = std::min(ox0, x); ox1 = std::max(ox1, x);
                            oy0 = std::min(oy0, y); oy1 = std::max(oy1, y);
                        }
                    }
                }
                if (out > 0) {
                    note((before ? before->name : "nothing") + " -> " + now.name + ", " + when + ", " + what +
                         " " + std::to_string(p.w) + "x" + std::to_string(p.h) + ": " + std::to_string(out) +
                         " green pixels OUTSIDE the submitted rect, in x " + std::to_string(ox0) + ".." +
                         std::to_string(ox1) + ", y " + std::to_string(oy0) + ".." + std::to_string(oy1));
                }
            }
        };
        if (rig.layers.empty() != looking) note(std::string(when) + (looking ? ": a layer over the room" : ": no screen at all"));
        for (const CompositionLayer& cl : rig.layers) {
            const Chain* c = chainOf(cl.swapchain);
            if (!c || c->shown < 0) {
                note(now.name + ", " + when + ": a layer without an image");
                continue;
            }
            look(readImage(*c, c->shown), cl.imageRect, "layer", true, cl.screenSlot >= 0);
        }
        for (int e = 0; e < 2; ++e) look(readImage(*chainOf(rig.eyes[e].handle), 0), {{0, 0}, {640, 640}}, "eye buffer", false);
    }

    // The decoded frame itself: one hue from corner to corner.
    void lookAtPlanes(const Slide& now) {
        ++planes;
        const std::size_t want = static_cast<std::size_t>(frame.width) * (frame.height / 2);
        if (frame.width != now.w || frame.height != now.h || frame.uv.size() != want ||
            frame.y.size() != static_cast<std::size_t>(frame.width) * frame.height) {
            note(now.name + ": a frame of another size");
            return;
        }
        if (nv12CornerEmpty(frame)) note(now.name + ": the decoded frame's corner is empty");
        for (int k = 0; k < 2; ++k) {
            int lo = 255, hi = 0;
            for (int row = 0; row < frame.height / 2; ++row) {
                for (int x = k; x < (frame.width & ~1); x += 2) {
                    const int v = frame.uv[static_cast<std::size_t>(row) * frame.width + x];
                    lo = std::min(lo, v), hi = std::max(hi, v);
                }
            }
            if (hi - lo > 24) note(now.name + ": the decoded frame's chroma runs from " + std::to_string(lo) + " to " + std::to_string(hi));
        }
    }

    bool take(const Slide& now) {
        if (!engine->latestFrame(frame)) return false;
        lookAtPlanes(now);
        rig.r.updateVideoTexture(frame.width, frame.height, frame.y.data(), frame.uv.data(), frame.colorspace,
                                 frame.fullRange, slot);
        return true;
    }

    void show(const Slide& now) {
        VulkanRenderer& r = rig.r;
        // (The room: the old slide fades, the new one comes while only the eye pictures show it, then its layer is back.)
        const bool looks = room && changes++ % 2 == 0;
        if (looks) {
            looking = true;
            r.setLookAround(0.5f, 0.6f);
            render(*(before ? before : &now), "the room comes");
            r.setLookAround(1.0f, 0.2f);
        }
        const auto back = [&] {
            if (looks) r.setLookAround(0.0f, 1.0f), looking = false;
        };
        if (engine) {  // stopPictureClip(slot, keepLastFrame)
            r.releaseVideoFrame(slot, true);
            clipEngineReaper().retire([e = engine] { e->close(); });
            engine.reset();
        }
        render(now, "waiting");
        if (now.clip.empty()) {
            std::vector<uint8_t> px(static_cast<std::size_t>(now.w) * now.h * 4, 255);
            for (std::size_t i = 0; i < px.size(); i += 4) std::copy_n(now.rgb, 3, &px[i]);
            r.updateWebFrame(slot, px.data(), now.w, now.h);
            r.clearVideo(slot);
            r.noteSlide(slot);
            render(now, "frame 1");
            if (deep) r.updatePictureDepth(slot, 256, 144, depth.data(), false);
            render(now, "frame 2");
            back();
            render(now, "frame 3");
        } else {
            engine = std::make_shared<MediaEngine>();
            engine->setSoftwareDecodeUpTo(kClipSoftwareDecodePixels);
            engine->setMuted(true);
            if (!engine->open(now.clip)) {
                note(now.name + ": does not open");
                engine.reset();
                return;
            }
            engine->setPaused(false);
            r.setPixelAspect(slot, engine->pixelAspect());
            render(now, "opened");
            const auto t0 = std::chrono::steady_clock::now();
            const auto waited = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
            bool got = false;
            while (!(got = take(now)) && waited() < 10.0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            if (!got) {
                note(now.name + ": no frame");
                return;
            }
            r.releasePictureTexture(slot);
            r.noteSlide(slot);
            r.clearVideoDepth(slot);
            render(now, "frame 1");
            if (deep) r.updateVideoDepth(slot, kDepth3DWidth, kDepth3DHeight, depth.data(), true);
            render(now, "3D comes");
            back();
            for (int i = 0; i < 2; ++i) {
                const double until = waited() + 0.5;
                while (!(got = take(now)) && waited() < until) std::this_thread::sleep_for(std::chrono::milliseconds(2));
                render(now, i == 0 ? "frame 2" : "frame 3");
            }
        }
        if (r.slideNoted(slot)) note(now.name + ": the log line about its layer is missing");
        before = &now;
    }

    // A slide change once the capacity image is warm: it must not make a new layer swapchain and must
    // not idle the device (replaced textures and images go by fence / frame count, not by a wait).
    void showMeasured(const Slide& now) {
        const int madeBefore = g_made, waitsBefore = g_waits;
        show(now);
        madeSum += g_made - madeBefore;
        waitsSum += g_waits - waitsBefore;
        ++measured;
    }
};
}  // namespace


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

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: slide_change_test <scratch dir> [--rounds <n>] [--keep]\n");
        return 2;
    }
    const std::string dir = argv[1];
    int rounds = 1;
    bool keep = false;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--rounds") == 0 && i + 1 < argc) rounds = std::max(1, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--keep") == 0) keep = true;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (std::system("ffmpeg -version >/dev/null 2>&1") != 0) {
        std::printf("SKIP  no ffmpeg CLI\n");
        return 77;
    }
    static Rig rig;
    if (!rig.init()) {
        std::printf("SKIP  no usable Vulkan device\n");
        return 77;
    }
    // Reds, blues, violets: with every plane at zero, or half of a frame missing, the result is green.
    std::vector<Slide> clips = {
        {"clip 1280x720", 1280, 720, {200, 40, 40}, "vp9"},     {"clip 480x853", 480, 853, {60, 60, 210}, "vp9"},
        {"clip 1080x1920", 1080, 1920, {180, 40, 170}, "vp9"},  {"clip 270x480", 270, 480, {210, 60, 60}, "vp8"},
        {"clip 1920x1080", 1920, 1080, {50, 50, 190}, "vp8"},   {"clip 701x933", 701, 933, {190, 50, 150}, "vp9"},
        {"clip 854x916", 854, 916, {190, 50, 60}, "vp9", true}, {"clip 853x480", 853, 480, {70, 60, 200}, "vp8"},
        {"clip 434x720", 434, 720, {170, 50, 170}, "vp9", true}, {"clip 1080x1274", 1080, 1274, {60, 50, 190}, "vp9", true},
        {"clip 640x360", 640, 360, {200, 50, 60}, "vp8", true},
    };
    for (Slide& c : clips) {
        const std::string codec = c.clip;
        c.clip = dir + "/" + std::to_string(c.w) + "x" + std::to_string(c.h) + ".webm";
        char cmd[640];
        std::snprintf(cmd, sizeof(cmd),
                      "ffmpeg -nostdin -y -v error -f lavfi -i 'color=c=0x%02x%02x%02x:size=%dx%d:rate=25,format=yuv420p%s' -t 0.8 "
                      "-c:v %s -b:v 3M -deadline realtime -cpu-used 8 '%s'",
                      c.rgb[0], c.rgb[1], c.rgb[2], c.w, c.h, c.noise ? ",noise=c0s=50:c0f=t+u" : "",
                      codec == "vp9" ? "libvpx-vp9 -tile-columns 2" : "libvpx", c.clip.c_str());
        if (std::system(cmd) != 0) check(false, c.name + ": could not be made");
    }
    const std::vector<Slide> stills = {
        {"picture 1600x900", 1600, 900, {40, 60, 200}}, {"picture 701x1001", 701, 1001, {210, 40, 60}},
        {"picture 1000x1000", 1000, 1000, {150, 60, 190}}, {"picture 320x200", 320, 200, {200, 60, 60}},
    };
    // Picture to clip, clip to clip, clip to picture, in an order that meets every size after every kind.
    std::vector<const Slide*> order;
    for (std::size_t i = 0; i < clips.size(); ++i) {
        order.push_back(&clips[i]);
        if (i % 2 == 1) order.push_back(&stills[(i / 2) % stills.size()]);
        order.push_back(&clips[(i * 4 + 3) % clips.size()]);
    }
    order.push_back(&stills[1]);
    order.push_back(&stills[2]);
    order.push_back(&clips[0]);

    VulkanRenderer& r = rig.r;
    const float origin[3] = {0, 0, 0}, ahead[3] = {0, 0, -1};
    r.recenterScreen(origin, ahead);
    r.setDrawModels(false);
    r.setControlBar(false);
    VulkanRenderer::ScreenPlacement place;
    const std::vector<uint8_t> card(64 * 36 * 4, 255);  // (App's placeholder card, here white)
    for (const int kind : {0, 1, 2, 3}) {
        const bool deep = kind % 2 == 1, room = kind >= 2;
        const int slot = deep ? 1 : 0;  // (screen 1, then screen 2)
        for (int k = 0; k < 2; ++k) {
            place.active = k == slot;
            r.setScreenPlacement(k, place);
            r.setPictureSlot(k, k == slot);
        }
        Show s{rig, deep, room, slot, std::vector<uint16_t>(static_cast<std::size_t>(kDepth3DWidth) * kDepth3DHeight)};
        r.setDepth3dAvailable(room);  // (also with the room for a switch to 3D, as with the depth model there)
        for (std::size_t i = 0; i < s.depth.size(); ++i) s.depth[i] = static_cast<uint16_t>((i % kDepth3DWidth) * 120);
        Depth3DParams p;
        r.setVideoDepthConfig(slot, deep, p);
        r.setPictureDepthConfig(slot, deep, p);
        r.updateWebFrame(slot, card.data(), 64, 36);
        rig.frame();
        for (int round = 0; round <= rounds; ++round) {  // round 0 warms the capacity image up
            for (const Slide* c : order) {
                if (round == 0) s.show(*c);
                else s.showMeasured(*c);
            }
        }
        check(s.madeSum == 0 && s.waitsSum == 0,
              std::string(deep ? "in 3D" : "flat") + (room ? ", with the real room on and off: " : ": ") +
                  std::to_string(s.measured) + " slide changes once the capacity was warm: no new layer swapchain (" +
                  std::to_string(s.madeSum) + "), no device-wide wait (" + std::to_string(s.waitsSum) + ")");
        if (s.engine) s.engine->close();
        s.engine.reset();
        r.clearVideo(slot);
        r.releasePictureTexture(slot);
        check(s.bad == 0, std::string(deep ? "in 3D" : "flat") + (room ? ", with the real room on and off: " : ": ") + std::to_string(order.size() * (rounds + 1)) +
                              " slide changes, " + std::to_string(s.frames) + " frames, " + std::to_string(s.planes) +
                              " decoded frames: nothing green, nothing of neither slide (" + std::to_string(s.bad) + " bad)");
    }
    // The slideshow's bar on a small screen, where its thickness follows the distance: the head sways a little, the bar's
    // image stays; a step back makes it thicker once or twice, not in every frame.
    {
        for (int k = 0; k < 2; ++k) {
            place.active = k == 1;
            place.scale = 0.5f;
            place.center[2] = -4.0f;
            r.setScreenPlacement(k, place);
            r.setPictureSlot(k, k == 1);
        }
        r.setPictureDepthConfig(1, false, Depth3DParams{});
        r.setVideoDepthConfig(1, false, Depth3DParams{});
        std::vector<uint8_t> px(1600 * 900 * 4, 200);
        r.updateWebFrame(1, px.data(), 1600, 900);
        r.setScreenProgress(1, 0.4f);
        const auto drawn = [&] {  // how often the bar's own image (8 rows of it used) was drawn
            int n = -1;
            for (const CompositionLayer& cl : rig.layers) {
                const Chain* c = chainOf(cl.swapchain);
                if (c != nullptr && c->w == 4096 && c->h == 16) n = c->releases;
            }
            return n;
        };
        for (int i = 0; i < 4; ++i) rig.frame();
        const int before = drawn();
        for (int i = 0; i < 60; ++i) {
            rig.headX = 0.01f * std::sin(static_cast<float>(i) * 0.4f);
            rig.headZ = 0.02f * std::sin(static_cast<float>(i) * 0.3f);
            rig.frame();
        }
        const int swayed = drawn();
        for (int i = 0; i < 60; ++i) {
            rig.headZ = 0.02f * static_cast<float>(i);
            rig.frame();
        }
        const int walked = drawn();
        check(before >= 1 && swayed == before && walked > swayed && walked <= swayed + 5,
              "the slideshow's bar is not drawn again while the head sways (" + std::to_string(swayed - before) + "), and " +
                  std::to_string(walked - swayed) + " times over a step back");
        rig.headX = rig.headZ = 0.0f;
        r.setScreenProgress(1, -1.0f);
        r.releasePictureTexture(1);
    }
    // --- A video screen's 2D-to-3D layout while the depth map is on its way -------------------------
    // (Review findings on the depth-pending state.) A screen with 2D-to-3D on keeps ONE side-by-side
    // layer from before the first depth map to after it - no flat frame in between, no new swapchain;
    // a side-by-side file opened on a screen that had 3D is drawn once across the image (each eye gets
    // its own view), not doubled into both halves; and the screen number and title pill are drawn per
    // eye while the map is pending, so the two halves of the image carry the same UI.
    {
        const int slot = 1;
        for (int k = 0; k < 2; ++k) {
            place = VulkanRenderer::ScreenPlacement{};
            place.active = k == slot;
            r.setScreenPlacement(k, place);
            r.setPictureSlot(k, false);
        }
        r.setMultiScreen(true, slot);
        r.setScreenControls(true, slot + 1, false, false, true);  // screen numbers on
        Depth3DParams p;
        r.setVideoDepthConfig(slot, true, p);  // 2D-to-3D on, as the ownership update leaves it
        std::vector<uint16_t> depth(static_cast<std::size_t>(kDepth3DWidth) * kDepth3DHeight);
        for (std::size_t i = 0; i < depth.size(); ++i) depth[i] = static_cast<uint16_t>((i % kDepth3DWidth) * 120);
        // NV12 frames: one colour (red), and a side-by-side one (left view red, right view blue).
        const int kYRed = 81, kURed = 90, kVRed = 240, kYBlue = 41, kUBlue = 240, kVBlue = 110;
        auto solidFrame = [&](int w, int h, bool sbs, VideoFrame& f) {
            f.width = w;
            f.height = h;
            f.colorspace = 1;  // BT.709, limited range
            f.fullRange = false;
            f.y.resize(static_cast<std::size_t>(w) * h);
            f.uv.resize(static_cast<std::size_t>(w) * (h / 2));
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const bool left = !sbs || x < w / 2;
                    f.y[static_cast<std::size_t>(y) * w + x] = static_cast<uint8_t>(left ? kYRed : kYBlue);
                }
            for (int row = 0; row < h / 2; ++row)
                for (int c = 0; c < w / 2; ++c) {
                    const bool left = !sbs || c < w / 4;  // (chroma column c covers luma x = 2c, 2c+1)
                    f.uv[(static_cast<std::size_t>(row) * (w / 2) + c) * 2] = static_cast<uint8_t>(left ? kURed : kUBlue);
                    f.uv[(static_cast<std::size_t>(row) * (w / 2) + c) * 2 + 1] =
                        static_cast<uint8_t>(left ? kVRed : kVBlue);
                }
        };
        VideoFrame mono, sbs;
        solidFrame(320, 180, false, mono);
        solidFrame(640, 360, true, sbs);
        const auto upload = [&](const VideoFrame& f) {
            r.updateVideoTexture(f.width, f.height, f.y.data(), f.uv.data(), f.colorspace, f.fullRange, slot);
        };
        // The screen's layer this frame: its composition layer and the chain behind it.
        const auto screenLayer = [&]() -> const CompositionLayer* {
            for (const CompositionLayer& cl : rig.layers)
                if (cl.screenSlot == slot) return &cl;
            return nullptr;
        };
        // The part of the image the content was drawn into (the two eyes' rects leave the same rim out on both sides).
        const auto drawnPart = [&](Pixels img) {
            int l = img.w, t = img.h, rgt = 0, b = 0;
            for (const CompositionLayer& cl : rig.layers) {
                if (cl.screenSlot != slot) continue;
                l = std::min(l, cl.imageRect.offset.x), t = std::min(t, cl.imageRect.offset.y);
                rgt = std::max(rgt, cl.imageRect.offset.x + cl.imageRect.extent.width);
                b = std::max(b, cl.imageRect.offset.y + cl.imageRect.extent.height);
            }
            Pixels part;
            part.w = std::min(rgt + l, img.w), part.h = std::min(b + t, img.h);
            for (int y = 0; y < part.h; ++y) {
                const auto row = img.px.begin() + static_cast<std::ptrdiff_t>(y) * img.w * 4;
                part.px.insert(part.px.end(), row, row + static_cast<std::ptrdiff_t>(part.w) * 4);
            }
            return part;
        };
        const auto classify = [](const uint8_t* q) {  // 0 = red, 1 = blue, -1 = neither
            if (q[0] > q[2] + 40 && q[0] > q[1] + 40) return 0;
            if (q[2] > q[0] + 40 && q[2] > q[1] + 40) return 1;
            return -1;
        };
        upload(mono);
        rig.frame();  // no depth map yet: side by side, both eyes flat
        const CompositionLayer* cl0 = screenLayer();
        check(cl0 != nullptr, "a video screen with 2D-to-3D on shows its layer before the first depth map");
        if (cl0 != nullptr) {
            const XrSwapchain handle = cl0->swapchain;
            const Chain* first = chainOf(handle);
            const int w0 = first ? first->w : 0;
            const int made0 = g_made;
            // The first depth map arrives between the advance and the render, as in App (the worker
            // delivers it while the frame is under way): the layout must not flip flat for that frame.
            rig.midFrame = [&] { r.updateVideoDepth(slot, kDepth3DWidth, kDepth3DHeight, depth.data(), true); };
            rig.frame();
            rig.midFrame = nullptr;
            const CompositionLayer* cl1 = screenLayer();
            rig.frame();  // the fade-in advances: the depth is active now
            const CompositionLayer* cl2 = screenLayer();
            const Chain* c1 = cl1 ? chainOf(cl1->swapchain) : nullptr;
            const Chain* c2 = cl2 ? chainOf(cl2->swapchain) : nullptr;
            check(cl1 != nullptr && cl2 != nullptr && cl1->swapchain == handle && cl2->swapchain == handle && c1 && c2 &&
                      c1->w == w0 && c2->w == w0 && g_made == made0,
                  "the first depth map and the fade-in keep the same side-by-side layer (" + std::to_string(w0) +
                      " px wide throughout, " + std::to_string(g_made - made0) + " new swapchains, no flat frame between)");
            // A side-by-side file opened on this screen (which had 3D): loadMedia sets the placement's
            // stereo and clears the depth state, and leaves `enabled` set - the screen is not eligible
            // for 3D now, so the frame is drawn once, each eye getting its own view.
            place = r.screenPlacement(slot);
            place.stereo = VulkanRenderer::StereoMode::SideBySide;
            r.setScreenPlacement(slot, place);
            r.clearVideoDepth(slot);
            upload(sbs);
            rig.frame();
            const CompositionLayer* clS = screenLayer();
            const Chain* cS = clS ? chainOf(clS->swapchain) : nullptr;
            int pattern[4] = {-1, -1, -1, -1};
            if (cS != nullptr && cS->shown >= 0) {
                const Pixels img = drawnPart(readImage(*cS, cS->shown));
                for (int i = 0; i < 4; ++i) {
                    const int x = static_cast<int>((2 * i + 1) * (img.w / 8.0));
                    pattern[i] = classify(&img.px[(static_cast<std::size_t>(img.h / 2) * img.w + x) * 4]);
                }
            }
            check(pattern[0] == 0 && pattern[1] == 0 && pattern[2] == 1 && pattern[3] == 1,
                  "a side-by-side file on a screen that had 2D-to-3D is drawn once (left view in the left half, "
                  "right view in the right: " +
                      std::to_string(pattern[0]) + std::to_string(pattern[1]) + std::to_string(pattern[2]) +
                      std::to_string(pattern[3]) + ", 0 = red, 1 = blue), not doubled into both eyes");
            // Back to a mono file with the map still away: the screen number and the title pill are
            // drawn per eye, so the two halves of the image carry the same UI (drawn once over the
            // whole image, they would sit on the seam between the eyes).
            place = r.screenPlacement(slot);
            place.stereo = VulkanRenderer::StereoMode::Mono;
            r.setScreenPlacement(slot, place);
            r.clearVideoDepth(slot);
            r.setScreenTitle(slot, "Depth map on its way", 60.0f);
            upload(mono);
            rig.frame();
            const CompositionLayer* clU = screenLayer();
            const Chain* cU = clU ? chainOf(clU->swapchain) : nullptr;
            double meanDiff = 1e9, bigFrac = 1.0;
            long long uiPixels = 0;
            if (cU != nullptr && cU->shown >= 0) {
                const Pixels img = drawnPart(readImage(*cU, cU->shown));
                const int w = img.w, h = img.h, half = w / 2;
                const uint8_t* plain = &img.px[(static_cast<std::size_t>(h / 2) * w + half / 8) * 4];
                double sum = 0;
                long long n = 0, big = 0;
                for (int y = 4; y < h - 4; ++y) {
                    for (int x = 4; x < half - 4; ++x) {
                        const uint8_t* a = &img.px[(static_cast<std::size_t>(y) * w + x) * 4];
                        const uint8_t* b = &img.px[(static_cast<std::size_t>(y) * w + (x + half)) * 4];
                        for (int k = 0; k < 3; ++k) {
                            const int d = std::abs(static_cast<int>(a[k]) - static_cast<int>(b[k]));
                            sum += d;
                            if (d > 24) ++big;
                        }
                        ++n;
                        for (int k = 0; k < 3; ++k)
                            if (std::abs(static_cast<int>(a[k]) - static_cast<int>(plain[k])) > 30) {
                                ++uiPixels;  // the disc, its digit, the pill: not the plain picture
                                break;
                            }
                    }
                }
                meanDiff = sum / (n * 3);
                bigFrac = static_cast<double>(big) / (n * 3);
            }
            check(uiPixels > 50, "the screen number and title pill are drawn into the layer while the depth map is pending (" +
                                     std::to_string(uiPixels) + " UI pixels over the plain picture)");
            check(meanDiff < 4.0 && bigFrac < 0.01,
                  "both eyes' halves carry the same UI while the depth map is pending (mean half-to-half difference " +
                      std::to_string(meanDiff) + ", " + std::to_string(bigFrac * 100) + "% of samples off by more than 24)");
            r.setScreenTitle(slot, "", 0.0f);
        }
        r.setScreenControls(false, 0, false, false, false);
        r.setMultiScreen(false, 0);
        r.setVideoDepthConfig(slot, false, Depth3DParams{});
        r.clearVideoDepth(slot);
        r.clearVideo(slot);
        for (int k = 0; k < 2; ++k) {
            place = VulkanRenderer::ScreenPlacement{};
            place.active = false;
            r.setScreenPlacement(k, place);
        }
    }
    // --- 2D-to-3D switched on and off quickly, on one screen, on two in turn and on a slideshow's picture ---
    // The owner saw the green flash there as well (2026-12-24): every switch made a new layer swapchain. The content
    // is red in its left half and blue in its right, so every layer the compositor gets must be too: flat the one
    // layer, in 3D each eye's. Playing (a new frame every other one) and paused.
    {
        r.setDepth3dAvailable(true);
        r.setMultiScreen(true, 0);
        for (int k = 0; k < 2; ++k) {
            place = VulkanRenderer::ScreenPlacement{};
            place.active = true;
            place.center[0] = k == 0 ? -1.2f : 1.2f;
            r.setScreenPlacement(k, place);
            r.setPictureSlot(k, false);
            r.setVideoDepthConfig(k, false, Depth3DParams{});
        }
        const std::vector<uint16_t> depth(static_cast<std::size_t>(kDepth3DWidth) * kDepth3DHeight, 30000);
        const auto twoColours = [](int w, int h) {
            VideoFrame f;
            f.width = w, f.height = h, f.colorspace = 1, f.fullRange = false;
            f.y.resize(static_cast<std::size_t>(w) * h);
            f.uv.resize(static_cast<std::size_t>(w) * (h / 2));
            for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) f.y[static_cast<std::size_t>(y) * w + x] = x < w / 2 ? 81 : 41;
            for (int y = 0; y < h / 2; ++y) {
                for (int x = 0; x < w; x += 2) {
                    f.uv[static_cast<std::size_t>(y) * w + x] = x < w / 2 ? 90 : 240;
                    f.uv[static_cast<std::size_t>(y) * w + x + 1] = x < w / 2 ? 240 : 110;
                }
            }
            return f;
        };
        const VideoFrame films[2] = {twoColours(1280, 536), twoColours(1280, 720)};
        const auto upload = [&](int k) {
            const VideoFrame& f = films[k];
            r.updateVideoTexture(f.width, f.height, f.y.data(), f.uv.data(), f.colorspace, f.fullRange, k);
        };
        int bad = 0, flat = 0, deep = 0;
        std::string firstBad;
        // Every layer of the screens this frame, and the image outside of it (drawn or cleared, never what was there).
        const auto look = [&](const std::string& when) {
            rig.frame();
            realDeviceWaitIdle();
            int seen[2] = {0, 0};
            const auto say = [&](const std::string& what) {
                if (bad++ == 0) firstBad = when + ": " + what;
            };
            for (const CompositionLayer& cl : rig.layers) {
                if (cl.screenSlot < 0 || cl.screenSlot > 1) continue;
                ++seen[cl.screenSlot];
                const Chain* c = chainOf(cl.swapchain);
                if (!c || c->shown < 0) { say("a layer without an image"); continue; }
                const Pixels p = readImage(*c, c->shown);
                const XrRect2Di q = cl.imageRect;
                if (q.offset.x < 0 || q.offset.y < 0 || q.offset.x + q.extent.width > p.w || q.offset.y + q.extent.height > p.h) {
                    say("a rect outside the image");
                    continue;
                }
                const auto at = [&](double fx, double fy) {
                    return &p.px[(static_cast<std::size_t>(q.offset.y + fy * (q.extent.height - 1)) * p.w +
                                  static_cast<std::size_t>(q.offset.x + fx * (q.extent.width - 1))) * 4];
                };
                for (const double fy : {0.05, 0.5, 0.95}) {
                    for (const double fx : {0.05, 0.25, 0.42}) {
                        const uint8_t* a = at(fx, fy);
                        const uint8_t* b = at(1.0 - fx, fy);
                        if (!(a[0] > a[2] + 60 && b[2] > b[0] + 60)) say("another layout than the one submitted (screen " + std::to_string(cl.screenSlot + 1) + ")");
                    }
                }
                long long green = 0;
                for (std::size_t i = 0; i < p.px.size(); i += 4) green += isGreen(p.px[i], p.px[i + 1], p.px[i + 2]);
                if (green > 0) say(std::to_string(green) + " green pixels");
            }
            for (int k = 0; k < 2; ++k) {
                if (seen[k] == 0 || seen[k] > 2) say("screen " + std::to_string(k + 1) + " has " + std::to_string(seen[k]) + " layers");
                (seen[k] == 2 ? deep : flat) += seen[k] > 0;
            }
        };
        const auto set3d = [&](int k, bool on) { r.setVideoDepthConfig(k, on, Depth3DParams{}); };
        upload(0), upload(1);
        for (int i = 0; i < 4; ++i) look("opened");
        int made = g_made, waits = g_waits;
        for (const bool playing : {true, false}) {
            for (int i = 0; i < 12; ++i) {  // one screen: held for 1, 2, .. frames, with and without the map there in time
                const bool on = i % 2 == 0;
                set3d(0, on);
                for (int f = 0; f <= i % 5 + (on ? 0 : 1); ++f) {
                    if (playing && f % 2 == 0) upload(0), upload(1);
                    if (on && f == 1) r.updateVideoDepth(0, kDepth3DWidth, kDepth3DHeight, depth.data(), true);
                    look(std::string(playing ? "playing" : "paused") + ", switch " + std::to_string(i + 1) + ", frame " + std::to_string(f + 1));
                }
            }
            for (int i = 0; i < 6; ++i) {  // from one screen to the other
                set3d(i % 2, true), set3d(1 - i % 2, false);
                for (int f = 0; f < 3; ++f) {
                    if (playing) upload(f % 2);
                    if (f == 1) r.updateVideoDepth(i % 2, kDepth3DWidth, kDepth3DHeight, depth.data(), true);
                    look("3D to the other screen, frame " + std::to_string(f + 1));
                }
            }
            set3d(0, false), set3d(1, false);
            for (int f = 0; f < 30; ++f) look("off again");
        }
        check(g_made == made && g_waits == waits, "2D-to-3D switched on two video screens: no new layer swapchain (" +
                                                      std::to_string(g_made - made) + "), no device-wide wait (" + std::to_string(g_waits - waits) + ")");
        check(bad == 0 && flat > 20 && deep > 20, "every frame of it is whole, in the layout it was submitted with (" + std::to_string(flat) + " flat, " +
                                                      std::to_string(deep) + " in 3D, " + std::to_string(bad) + " bad" + (bad ? "; " + firstBad : "") + ")");
        // No image to be had in the very frame of the switch: the last one stays, in ITS layout.
        bad = 0, made = g_made;
        for (int i = 0; i < 4; ++i) {
            g_noImage = true;
            set3d(0, i % 2 == 0);
            look("no image to draw into");
            g_noImage = false;
            for (int f = 0; f < 25; ++f) look("and then one");
        }
        check(bad == 0 && g_made == made, "a switch while the runtime has no image keeps the old picture whole (" + std::to_string(bad) + " bad" +
                                              (bad ? "; " + firstBad : "") + ")");
        // The viewer near the border between two sizes: the switch keeps the size per eye.
        bad = 0;
        made = g_made;
        for (int i = 0; i < 40; ++i) {
            rig.headZ = -0.012f * static_cast<float>(i);
            look("walking");
            const int before = g_made;
            set3d(0, true), look("3D near a border");
            set3d(0, false);
            for (int f = 0; f < 2; ++f) look("flat near a border");
            made += g_made - before == 0 ? 0 : 1000;
        }
        check(bad == 0 && made < 1000, "nor does a switch make one anywhere on a walk towards the screens (" + std::to_string(bad) + " bad)");
        rig.headZ = 0.0f;
        // A screen made far smaller gives its memory back.
        for (const float scale : {1.0f, 0.12f}) {
            place = r.screenPlacement(0);
            place.scale = scale;
            r.setScreenPlacement(0, place);
            for (int i = 0; i < 3; ++i) look("another size");
        }
        check(bad == 0, "a screen made far smaller is whole as well (" + std::to_string(bad) + " bad" + (bad ? "; " + firstBad : "") + ")");
        // On a small screen too the flat picture is as wide after the switch as it was before.
        {
            place = r.screenPlacement(0);
            place.scale = 0.45f;
            r.setScreenPlacement(0, place);
            const auto width = [&] {
                for (const CompositionLayer& cl : rig.layers) if (cl.screenSlot == 0) return static_cast<int>(cl.imageRect.extent.width);
                return 0;
            };
            for (int i = 0; i < 3; ++i) look("a small screen");
            const int before = width();
            made = g_made;
            set3d(0, true);
            for (int i = 0; i < 3; ++i) look("a small screen in 3D");
            set3d(0, false);
            for (int i = 0; i < 30; ++i) look("a small screen, flat again");
            check(before >= 1024 && width() == before && g_made == made && bad == 0,
                  "a small screen is as sharp after 3D as before it (" + std::to_string(before) + " -> " + std::to_string(width()) + " px wide)");
        }
        for (int k = 0; k < 2; ++k) r.clearVideoDepth(k), r.clearVideo(k);
        // A slideshow's picture, its own switch.
        for (int k = 0; k < 2; ++k) {
            place = VulkanRenderer::ScreenPlacement{};
            place.active = k == 1;
            r.setScreenPlacement(k, place);
            r.setPictureSlot(k, k == 1);
        }
        r.setMultiScreen(false, 0);
        r.setPictureDepthConfig(1, false, Depth3DParams{});
        std::vector<uint8_t> px(1600 * 900 * 4, 255);
        for (std::size_t i = 0; i < px.size(); i += 4) px[i] = 200, px[i + 1] = 40, px[i + 2] = 60;
        r.updateWebFrame(1, px.data(), 1600, 900);
        for (int i = 0; i < 3; ++i) rig.frame();
        made = g_made, waits = g_waits, bad = 0;
        for (int i = 0; i < 12; ++i) {
            r.setPictureDepthConfig(1, i % 2 == 0, Depth3DParams{});
            for (int f = 0; f < 3; ++f) {
                if (i == 2 && f == 1) r.updatePictureDepth(1, kDepth3DWidth, kDepth3DHeight, depth.data(), false);
                rig.frame();
                realDeviceWaitIdle();
                int layers = 0;
                for (const CompositionLayer& cl : rig.layers) {
                    if (cl.screenSlot != 1) continue;
                    ++layers;
                    const Chain* c = chainOf(cl.swapchain);
                    const Pixels p = readImage(*c, c->shown);
                    for (std::size_t q = 0; q < p.px.size(); q += 4) bad += isGreen(p.px[q], p.px[q + 1], p.px[q + 2]);
                }
                bad += layers == 0;
            }
        }
        check(g_made == made && g_waits == waits && bad == 0, "nor does the switch of a slideshow's picture (" + std::to_string(g_made - made) +
                                                                  " new, " + std::to_string(g_waits - waits) + " waits, " + std::to_string(bad) + " bad)");
        r.setPictureDepthConfig(1, false, Depth3DParams{});
        r.releasePictureTexture(1);
        r.setDepth3dAvailable(false);
    }
    for (int i = 0; i < RetiredSwapchains<XrSwapchain>::kKeepFrames; ++i) rig.frame();
    check(g_destroyed > 0 && rig.xr.retiredSwapchains_.size() == 0,
          "every replaced screen image was let go in the end (" + std::to_string(g_destroyed) + " replaced, " +
              std::to_string(rig.xr.retiredSwapchains_.size()) + " still held)");
    check(g_tooEarly == 0, "none while the compositor could still show it (" + std::to_string(g_tooEarly) + " too early)");
    VideoFrame half;
    half.width = 64, half.height = 64;
    half.y.assign(64 * 64, 90);
    half.uv.assign(64 * 32, 128);
    const bool grey = nv12CornerEmpty(half);
    std::fill(half.uv.end() - 64 * 8, half.uv.end(), static_cast<uint8_t>(0));
    check(!grey && nv12CornerEmpty(half), "the log's check: a frame without colour at its end is found, a grey one is fine");
    check(g_poisoned > 0, "the memory was poisoned (" + std::to_string(g_poisoned) + " allocations)");
    check(g_outsideTexels > 0, "the scan looked outside the submitted rect (" + std::to_string(g_outsideTexels) + " texels)");
    clipEngineReaper().drain();
    if (!keep) for (const Slide& c : clips) fs::remove(c.clip, ec);
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    std::fflush(stdout);
    realDeviceWaitIdle();
    quitNow(g_failures ? 1 : 0);  // (no teardown: the stand-in's swapchains have no runtime behind them)
}
