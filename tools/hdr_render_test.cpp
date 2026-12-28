// HDR to SDR, rendered (headless, no OpenXR runtime, no headset): the real VulkanRenderer takes
// generated frames and every picture the compositor would get is read back and compared with the
// conversion computed on the CPU (src/media/hdr_tone.cpp, the same formulas tone_map.glsl uses).
// The software path uploads NV12 (updateVideoTexture); the hardware path is fed through the P010
// test hook (updateVideoP010Test), which stands in for the dma-buf import a headset does.
// Needs any Vulkan device (mesa's lavapipe will do). Development tool, never released.
//
//   hdr_render_test <scratch dir>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

// (The stand-in below fills in private members of XrContext.)
#define private public
#include "xr/xr_context.hpp"
#undef private
#include "gfx/vulkan_renderer.hpp"
#include "media/hdr_tone.hpp"

using namespace pixelvr;
namespace fs = std::filesystem;

namespace {
int g_checks = 0, g_failures = 0, g_skipped = 0;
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
    int shown = -1;  // last released image
};
std::map<uint64_t, Chain> g_chains;
uint64_t g_nextHandle = 1;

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
    return true;
}

void destroyChain(XrSwapchain h) {
    Chain* c = chainOf(h);
    if (!c) return;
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

// ---- The stand-in XrContext: Vulkan straight from the loader, swapchains of plain images ----
namespace pixelvr {
XrContext::~XrContext() = default;
bool XrContext::vulkanGraphicsRequirements(XrGraphicsRequirementsVulkan2KHR&) { return true; }
bool XrContext::createVulkanInstance(const VkInstanceCreateInfo& ci, VkInstance& out, VkResult& r) {
    // PIXELVR_TEST_VALIDATION=1 adds the Khronos validation layer when it is installed, so the
    // descriptor / layout mistakes the picture checks cannot see (a set bound to a layout built
    // on a destroyed set layout, a draw reading a set never written) fail loudly instead of
    // drawing garbage that happens to look right on lavapipe.
    if (std::getenv("PIXELVR_TEST_VALIDATION")) {
        uint32_t n = 0;
        vkEnumerateInstanceLayerProperties(&n, nullptr);
        std::vector<VkLayerProperties> props(n);
        vkEnumerateInstanceLayerProperties(&n, props.data());
        std::vector<const char*> layers;
        for (const VkLayerProperties& p : props) {
            if (std::strcmp(p.layerName, "VK_LAYER_KHRONOS_validation") == 0) layers.push_back(p.layerName);
        }
        if (!layers.empty()) {
            VkInstanceCreateInfo ci2 = ci;
            ci2.enabledLayerCount = static_cast<uint32_t>(layers.size());
            ci2.ppEnabledLayerNames = layers.data();
            r = vkCreateInstance(&ci2, nullptr, &out);
            return r == VK_SUCCESS;
        }
    }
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
    if (!c) return false;
    index = c->next;
    c->next = (c->next + 1) % static_cast<uint32_t>(c->images.size());
    return true;
}
uint32_t XrContext::maxLayerCount() { return 16; }
bool XrContext::locateEyesInHead(XrPosef[2]) { return false; }
void XrContext::releaseLayerImage(const ViewSwapchain& sc) {
    if (Chain* c = chainOf(sc.handle)) {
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

struct Rig {
    XrContext xr;
    VulkanRenderer r;
    std::vector<ViewSwapchain> eyes;
    std::vector<CompositionLayer> layers;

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
            e.pose = {{0, 0, 0, 1}, {0, 0, 0}};
            e.fov = {-0.96f, 0.96f, 0.96f, -0.96f};
        }
        for (int s = 0; s < 2; ++s) {
            r.advancePictureDepth(s, 0.014f);
            r.advanceVideoDepth(s, 0.014f);
        }
        layers.clear();
        r.renderLayersBefore(xr, v, 2, layers);
        for (uint32_t i = 0; i < 2; ++i) r.renderView(i, 0, v[i], eyes[i]);
        r.renderLayersAfter(xr, v, 2, layers);
        xr.layerFrameEnded();
    }
};

// A generated NV12 frame: luma and interleaved chroma bytes, one colour or vertical bars.
struct Frame {
    int w = 0, h = 0;
    std::vector<uint8_t> y, uv;
    int colorspace = 9;  // BT.2020
    bool fullRange = false;
    HdrInfo hdr;
};

// The shader's YCbCr decode (resolve_hdr_nv12.frag / quad.frag), mirrored on the CPU so the
// expected picture is computed from the very bytes uploaded, rounding and all.
void decodeNv12(const Frame& f, int x, int yPos, float rgb[3]) {
    float kr = 0.2126f, kb = 0.0722f;
    if (f.colorspace == 5 || f.colorspace == 6) {
        kr = 0.299f;
        kb = 0.114f;
    } else if (f.colorspace == 9) {
        kr = 0.2627f;
        kb = 0.0593f;
    }
    const float kg = 1.0f - kr - kb;
    const float cscale = f.fullRange ? 1.0f : 255.0f / 224.0f;
    const float conv[4] = {2.0f * (1.0f - kr) * cscale, -2.0f * kb * (1.0f - kb) / kg * cscale,
                           -2.0f * kr * (1.0f - kr) / kg * cscale, 2.0f * (1.0f - kb) * cscale};
    const float yv = f.y[static_cast<std::size_t>(yPos) * f.w + x] / 255.0f;
    const std::size_t ci = (static_cast<std::size_t>(yPos / 2) * (f.w / 2) + x / 2) * 2;
    const float cu = f.uv[ci] / 255.0f - 128.0f / 255.0f;
    const float cv = f.uv[ci + 1] / 255.0f - 128.0f / 255.0f;
    const float yy = f.fullRange ? yv : (yv - 16.0f / 255.0f) * (255.0f / 219.0f);
    rgb[0] = std::clamp(yy + conv[0] * cv, 0.0f, 1.0f);
    rgb[1] = std::clamp(yy + conv[1] * cu + conv[2] * cv, 0.0f, 1.0f);
    rgb[2] = std::clamp(yy + conv[3] * cu, 0.0f, 1.0f);
}

// What the screen should show for one pixel of the frame: the decode above, then the
// conversion through the curves (as tone_map.glsl runs it), as an sRGB byte 0..255.
void expectedByte(const Frame& f, int x, int yPos, float gain, float rgbOut[3]) {
    float rgb[3];
    decodeNv12(f, x, yPos, rgb);
    if (f.hdr.active()) {
        const float* curves = hdrCurvesCached(f.hdr, gain);
        hdrToSdrCurves(rgb, curves, f.hdr);
    }
    for (int k = 0; k < 3; ++k) rgbOut[k] = rgb[k] * 255.0f;
}

// The same for a P010 word triple: the YCbCr sampler conversion's decode (the matrix and range
// in 10 bits), then the curves. Mirrored on the CPU so the expected picture is computed from
// the very words uploaded.
void expectedP010(int y10, int u10, int v10, int colorspace, bool fullRange, const HdrInfo& hdr, float gain,
                  float rgbOut[3]) {
    float kr = 0.2126f, kb = 0.0722f;
    if (colorspace == 5 || colorspace == 6) {
        kr = 0.299f;
        kb = 0.114f;
    } else if (colorspace == 9) {
        kr = 0.2627f;
        kb = 0.0593f;
    }
    const float kg = 1.0f - kr - kb;
    float y, u, v;
    if (fullRange) {
        y = y10 / 1023.0f;
        u = (u10 / 1023.0f - 0.5f) * 2.0f;
        v = (v10 / 1023.0f - 0.5f) * 2.0f;
    } else {
        y = (y10 - 64) / 876.0f;
        u = (u10 - 512) / 896.0f;
        v = (v10 - 512) / 896.0f;
    }
    float rgb[3] = {std::clamp(y + 2.0f * (1.0f - kr) * v, 0.0f, 1.0f),
                    std::clamp(y - 2.0f * kb * (1.0f - kb) / kg * u - 2.0f * kr * (1.0f - kr) / kg * v, 0.0f, 1.0f),
                    std::clamp(y + 2.0f * (1.0f - kb) * u, 0.0f, 1.0f)};
    if (hdr.active()) {
        const float* curves = hdrCurvesCached(hdr, gain);
        hdrToSdrCurves(rgb, curves, hdr);
    }
    for (int k = 0; k < 3; ++k) rgbOut[k] = rgb[k] * 255.0f;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: hdr_render_test <scratch dir>\n");
        return 2;
    }
    const std::string dir = argv[1];
    std::error_code ec;
    fs::create_directories(dir, ec);
    setenv("PIXELVR_P010_TEST", "1", 1);  // the P010 hook's YCbCr conversion, before createDevice
    static Rig rig;
    if (!rig.init()) {
        std::printf("SKIP  no usable Vulkan device\n");
        return 77;
    }
    VulkanRenderer& r = rig.r;
    const float origin[3] = {0, 0, 0}, ahead[3] = {0, 0, -1};
    r.recenterScreen(origin, ahead);
    r.setDrawModels(false);
    r.setControlBar(false);
    constexpr int kSlot = 0;
    VulkanRenderer::ScreenPlacement place;
    for (int k = 0; k < 2; ++k) {
        place = VulkanRenderer::ScreenPlacement{};
        place.active = k == kSlot;
        r.setScreenPlacement(k, place);
        r.setPictureSlot(k, false);
    }

    // One upload + two rendered frames, then the screen's layer read back. Returns the layer
    // image and the rect the picture was drawn into.
    struct Shot {
        Pixels img;
        XrRect2Di rect{};
        bool ok = false;
    };
    const auto shoot = [&](const Frame& f, float gain) {
        r.setHdrConversion(true, gain);
        r.updateVideoTexture(f.w, f.h, f.y.data(), f.uv.data(), f.colorspace, f.fullRange, kSlot, f.hdr);
        Shot s;
        for (int i = 0; i < 3; ++i) rig.frame();
        r.waitIdle();
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.screenSlot != kSlot) continue;
            const Chain* c = chainOf(cl.swapchain);
            if (!c || c->shown < 0) continue;
            s.img = readImage(*c, c->shown);
            s.rect = cl.imageRect;
            s.ok = true;
        }
        return s;
    };
    // The mean and the worst deviation from the expected bytes over a patch inside the rect.
    const auto patchDiff = [&](const Shot& s, const Frame& f, float gain, int cx, int cy, int half,
                               double& meanOut, double& worstOut) {
        double sum = 0.0, worst = 0.0;
        long long n = 0;
        for (int y = cy - half; y <= cy + half; ++y) {
            for (int x = cx - half; x <= cx + half; ++x) {
                if (x < s.rect.offset.x || x >= s.rect.offset.x + s.rect.extent.width || y < s.rect.offset.y ||
                    y >= s.rect.offset.y + s.rect.extent.height) {
                    continue;
                }
                // The frame pixel this layer texel shows (the picture fills the rect).
                const int fx = std::min(f.w - 1, static_cast<int>(static_cast<long long>(x - s.rect.offset.x) * f.w /
                                                                  s.rect.extent.width));
                const int fy = std::min(f.h - 1, static_cast<int>(static_cast<long long>(y - s.rect.offset.y) * f.h /
                                                                  s.rect.extent.height));
                float want[3];
                expectedByte(f, fx, fy, gain, want);
                const uint8_t* q = &s.img.px[(static_cast<std::size_t>(y) * s.img.w + x) * 4];
                for (int k = 0; k < 3; ++k) {
                    const double d = std::fabs(static_cast<double>(q[k]) - want[k]);
                    sum += d;
                    worst = std::max(worst, d);
                }
                ++n;
            }
        }
        meanOut = n ? sum / (n * 3) : 1e9;
        worstOut = worst;
    };

    // --- A PQ grey at 203 cd/m2 (8-bit limited luma 143): converted to about code 229, not the
    // pale 148 an SDR interpretation gives -------------------------------------------------------------------------
    {
        Frame f;
        f.w = 320;
        f.h = 180;
        f.y.assign(static_cast<std::size_t>(f.w) * f.h, 143);
        f.uv.assign(static_cast<std::size_t>(f.w) * (f.h / 2), 128);
        f.hdr = HdrInfo{HdrInfo::Transfer::Pq, true, 1000};
        const Shot on = shoot(f, 1.0f);
        double mean = 0, worst = 0;
        patchDiff(on, f, 1.0f, on.rect.offset.x + on.rect.extent.width / 2,
                  on.rect.offset.y + on.rect.extent.height / 2, 8, mean, worst);
        float want[3];
        expectedByte(f, f.w / 2, f.h / 2, 1.0f, want);
        check(on.ok && mean < 1.5 && worst <= 3.0,
              "software path, PQ grey 203 cd/m2 converted: the layer shows " + std::to_string(want[0]) +
                  " (mean error " + std::to_string(mean) + ", worst " + std::to_string(worst) + ")");
        check(on.ok && want[0] > 200.0f && want[0] < 245.0f,
              "the converted grey is a bright SDR white (" + std::to_string(want[0]) + "), not the pale " +
                  std::to_string(143.0f * 255.0f / 219.0f - 16.0f * 255.0f / 219.0f));

        // The same frame with the setting off: the SDR interpretation, and clearly other pixels.
        r.setHdrConversion(false, 1.0f);
        r.updateVideoTexture(f.w, f.h, f.y.data(), f.uv.data(), f.colorspace, f.fullRange, kSlot, f.hdr);
        Shot off;
        for (int i = 0; i < 3; ++i) rig.frame();
        r.waitIdle();
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.screenSlot != kSlot) continue;
            const Chain* c = chainOf(cl.swapchain);
            if (c && c->shown >= 0) {
                off.img = readImage(*c, c->shown);
                off.rect = cl.imageRect;
                off.ok = true;
            }
        }
        const uint8_t* q = &off.img.px[(static_cast<std::size_t>(off.rect.offset.y + off.rect.extent.height / 2) *
                                           off.img.w +
                                       off.rect.offset.x + off.rect.extent.width / 2) *
                                          4];
        check(off.ok && std::abs(static_cast<int>(q[0]) - 148) <= 4 && std::abs(static_cast<int>(q[0]) -
                                                                                 static_cast<int>(want[0])) > 40,
              "the same frame with Fix HDR Colors off stays pale (" + std::to_string(q[0]) + " vs " +
                  std::to_string(want[0]) + " converted)");

        // A frame without HDR tags is never converted: the setting changes not one byte.
        Frame sdr = f;
        sdr.hdr = HdrInfo{};
        const Shot a = shoot(sdr, 1.0f);
        r.setHdrConversion(false, 1.0f);
        r.updateVideoTexture(sdr.w, sdr.h, sdr.y.data(), sdr.uv.data(), sdr.colorspace, sdr.fullRange, kSlot, sdr.hdr);
        Shot b;
        for (int i = 0; i < 3; ++i) rig.frame();
        r.waitIdle();
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.screenSlot != kSlot) continue;
            const Chain* c = chainOf(cl.swapchain);
            if (c && c->shown >= 0) {
                b.img = readImage(*c, c->shown);
                b.rect = cl.imageRect;
                b.ok = true;
            }
        }
        bool same = a.ok && b.ok && a.img.px.size() == b.img.px.size() && a.rect.extent.width == b.rect.extent.width &&
                    a.rect.extent.height == b.rect.extent.height;
        long long diff = 0;
        if (same) {
            for (int y = a.rect.offset.y; y < a.rect.offset.y + a.rect.extent.height && same; ++y) {
                for (int x = a.rect.offset.x; x < a.rect.offset.x + a.rect.extent.width; ++x) {
                    const std::size_t ia = (static_cast<std::size_t>(y) * a.img.w + x) * 4;
                    const std::size_t ib = (static_cast<std::size_t>(y) * b.img.w + x) * 4;
                    for (int k = 0; k < 4; ++k) {
                        if (a.img.px[ia + k] != b.img.px[ib + k]) {
                            ++diff;
                            same = false;
                            break;
                        }
                    }
                    if (!same) break;
                }
            }
        }
        check(same && diff == 0, "an SDR frame keeps its pixels bit for bit with the setting on and off");
        r.setHdrConversion(true, 1.0f);
    }

    // --- An HLG grey (signal 0.5, 8-bit limited luma 126): the HLG system gamma runs ------------------------
    {
        Frame f;
        f.w = 320;
        f.h = 180;
        f.y.assign(static_cast<std::size_t>(f.w) * f.h, 126);
        f.uv.assign(static_cast<std::size_t>(f.w) * (f.h / 2), 128);
        f.hdr = HdrInfo{HdrInfo::Transfer::Hlg, true, 1000};
        const Shot s = shoot(f, 1.0f);
        double mean = 0, worst = 0;
        patchDiff(s, f, 1.0f, s.rect.offset.x + s.rect.extent.width / 2,
                  s.rect.offset.y + s.rect.extent.height / 2, 8, mean, worst);
        float want[3];
        expectedByte(f, f.w / 2, f.h / 2, 1.0f, want);
        check(s.ok && mean < 1.5 && worst <= 3.0 && want[0] > 120.0f && want[0] < 160.0f,
              "software path, HLG grey 0.5 converted: the layer shows " + std::to_string(want[0]) +
                  " (mean error " + std::to_string(mean) + ", worst " + std::to_string(worst) + ")");
    }

    // --- Colour bars: the BT.2020 -> BT.709 matrix and the soft gamut limit, against the CPU ----------------
    {
        Frame f;
        f.w = 320;
        f.h = 180;
        f.y.resize(static_cast<std::size_t>(f.w) * f.h);
        f.uv.resize(static_cast<std::size_t>(f.w) * (f.h / 2));
        f.hdr = HdrInfo{HdrInfo::Transfer::Pq, true, 1000};
        // Four bars of PQ signal R'G'B', encoded to BT.2020 limited YUV (non-constant luminance,
        // the matrix the shaders use).
        const float bars[4][3] = {{0.58f, 0.58f, 0.58f}, {0.58f, 0.30f, 0.30f}, {0.30f, 0.58f, 0.30f},
                                  {0.30f, 0.30f, 0.58f}};
        constexpr float kr = 0.2627f, kb = 0.0593f, kg = 1.0f - kr - kb;
        for (int bar = 0; bar < 4; ++bar) {
            const float R = bars[bar][0], G = bars[bar][1], B = bars[bar][2];
            const float Y = kr * R + kg * G + kb * B;
            const float U = (B - Y) / (2.0f * (1.0f - kb));
            const float V = (R - Y) / (2.0f * (1.0f - kr));
            const int y8 = std::clamp(static_cast<int>(std::lround(16.0f + 219.0f * Y)), 16, 235);
            const int u8 = std::clamp(static_cast<int>(std::lround(128.0f + 224.0f * U)), 16, 240);
            const int v8 = std::clamp(static_cast<int>(std::lround(128.0f + 224.0f * V)), 16, 240);
            for (int y = 0; y < f.h; ++y) {
                for (int x = bar * (f.w / 4); x < (bar + 1) * (f.w / 4); ++x) {
                    f.y[static_cast<std::size_t>(y) * f.w + x] = static_cast<uint8_t>(y8);
                }
            }
            for (int row = 0; row < f.h / 2; ++row) {
                for (int c = bar * (f.w / 8); c < (bar + 1) * (f.w / 8); ++c) {
                    f.uv[(static_cast<std::size_t>(row) * (f.w / 2) + c) * 2] = static_cast<uint8_t>(u8);
                    f.uv[(static_cast<std::size_t>(row) * (f.w / 2) + c) * 2 + 1] = static_cast<uint8_t>(v8);
                }
            }
        }
        const Shot s = shoot(f, 1.0f);
        // Each bar's middle against its own expected colour (away from the edges: bilinear
        // filtering and the subsampled chroma blend the two bars there, in the CPU reference too).
        bool barsOk = s.ok;
        double worstMean = 0.0, worstAll = 0.0;
        std::string detail;
        for (int bar = 0; bar < 4 && barsOk; ++bar) {
            const int cx = s.rect.offset.x + static_cast<int>((bar + 0.5) * s.rect.extent.width / 4.0);
            const int cy = s.rect.offset.y + s.rect.extent.height / 2;
            double mean = 0, worst = 0;
            patchDiff(s, f, 1.0f, cx, cy, 6, mean, worst);
            worstMean = std::max(worstMean, mean);
            worstAll = std::max(worstAll, worst);
            const int fx = std::min(f.w - 1, static_cast<int>((bar + 0.5) * f.w / 4.0));
            float want[3];
            expectedByte(f, fx, f.h / 2, 1.0f, want);
            const uint8_t* q = &s.img.px[(static_cast<std::size_t>(cy) * s.img.w + cx) * 4];
            for (int k = 0; k < 3; ++k) {
                if (std::fabs(static_cast<double>(q[k]) - want[k]) > 4.0) barsOk = false;
            }
            detail += " bar" + std::to_string(bar) + " " + std::to_string(q[0]) + "," + std::to_string(q[1]) + "," +
                      std::to_string(q[2]) + " want " + std::to_string(static_cast<int>(want[0])) + "," +
                      std::to_string(static_cast<int>(want[1])) + "," + std::to_string(static_cast<int>(want[2]));
        }
        check(barsOk && worstMean < 1.5 && worstAll <= 4.0,
              "software path, PQ colour bars: matrix and gamut limit match the CPU (worst bar mean error " +
                  std::to_string(worstMean) + ", worst " + std::to_string(worstAll) + ")");
        check(barsOk, "each bar matches its own converted colour (" + detail + ")");
    }

    // --- The brightness setting scales the conversion ------------------------------------------------------------
    {
        Frame f;
        f.w = 320;
        f.h = 180;
        f.y.assign(static_cast<std::size_t>(f.w) * f.h, 143);
        f.uv.assign(static_cast<std::size_t>(f.w) * (f.h / 2), 128);
        f.hdr = HdrInfo{HdrInfo::Transfer::Pq, true, 1000};
        float seen[3] = {0, 0, 0};
        float want[3] = {0, 0, 0};
        bool ok = true;
        for (int i = 0; i < 3; ++i) {
            const float gain = i == 0 ? 0.75f : (i == 1 ? 1.0f : 1.5f);
            const Shot s = shoot(f, gain);
            double mean = 0, worst = 0;
            patchDiff(s, f, gain, s.rect.offset.x + s.rect.extent.width / 2,
                      s.rect.offset.y + s.rect.extent.height / 2, 8, mean, worst);
            float w[3];
            expectedByte(f, f.w / 2, f.h / 2, gain, w);
            const uint8_t* q = &s.img.px[(static_cast<std::size_t>(s.rect.offset.y + s.rect.extent.height / 2) *
                                             s.img.w +
                                         s.rect.offset.x + s.rect.extent.width / 2) *
                                            4];
            seen[i] = q[0];
            want[i] = w[0];
            if (!s.ok || mean >= 1.5 || worst > 3.0) ok = false;
        }
        check(ok, "HDR Brightness Darker / Normal / Brighter each match the CPU (seen " +
                      std::to_string(seen[0]) + " / " + std::to_string(seen[1]) + " / " + std::to_string(seen[2]) +
                      ", want " + std::to_string(want[0]) + " / " + std::to_string(want[1]) + " / " +
                      std::to_string(want[2]) + ")");
        check(seen[0] < seen[1] && seen[1] < seen[2], "Darker is darker than Normal, Normal than Brighter");
    }

    // --- The hardware path, through the P010 test hook (the dma-buf import's stand-in) ---------------
    // P010 words: the 10 bits in the high bits of each uint16.
    const auto p010 = [](int code10) { return static_cast<uint16_t>(code10 << 6); };
    const auto shootP010 = [&](int w, int h, const std::vector<uint16_t>& y16, const std::vector<uint16_t>& uv16,
                               int colorspace, bool fullRange, const HdrInfo& hdr, float gain, Shot& s) {
        r.setHdrConversion(true, gain);
        if (!r.updateVideoP010Test(w, h, y16.data(), uv16.data(), colorspace, fullRange, kSlot, hdr)) return false;
        for (int i = 0; i < 3; ++i) rig.frame();
        r.waitIdle();
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.screenSlot != kSlot) continue;
            const Chain* c = chainOf(cl.swapchain);
            if (!c || c->shown < 0) continue;
            s.img = readImage(*c, c->shown);
            s.rect = cl.imageRect;
            s.ok = true;
        }
        return s.ok;
    };
    const auto centerOf = [](const Shot& s) {
        return &s.img.px[(static_cast<std::size_t>(s.rect.offset.y + s.rect.extent.height / 2) * s.img.w +
                          s.rect.offset.x + s.rect.extent.width / 2) *
                             4];
    };
    {
        constexpr int W = 320, H = 180;
        // PQ grey 203 cd/m2: 10-bit limited luma 573 (64 + 876 * 0.580689), neutral chroma 512.
        std::vector<uint16_t> y16(static_cast<std::size_t>(W) * H, p010(573));
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2), p010(512));
        const HdrInfo hdr{HdrInfo::Transfer::Pq, true, 1000};
        Shot s;
        if (!shootP010(W, H, y16, uv16, 9, false, hdr, 1.0f, s)) {
            std::printf("SKIP  no P010 sampling on this device (the hardware path is not tested here)\n");
            ++g_skipped;
        } else {
            float want[3];
            expectedP010(573, 512, 512, 9, false, hdr, 1.0f, want);
            const uint8_t* q = centerOf(s);
            check(std::fabs(static_cast<double>(q[0]) - want[0]) <= 3.0 && want[0] > 200.0f,
                  "hardware path (P010 hook), PQ grey 203 cd/m2 resolved through the YCbCr sampler: " +
                      std::to_string(q[0]) + " want " + std::to_string(want[0]));

            // The setting off: the SDR interpretation of the same frame, clearly other pixels.
            r.setHdrConversion(false, 1.0f);
            Shot off;
            const bool okOff = r.updateVideoP010Test(W, H, y16.data(), uv16.data(), 9, false, kSlot, hdr);
            for (int i = 0; i < 3 && okOff; ++i) rig.frame();
            r.waitIdle();
            for (const CompositionLayer& cl : rig.layers) {
                if (cl.screenSlot != kSlot) continue;
                const Chain* c = chainOf(cl.swapchain);
                if (c && c->shown >= 0) {
                    off.img = readImage(*c, c->shown);
                    off.rect = cl.imageRect;
                    off.ok = true;
                }
            }
            const uint8_t* q2 = off.ok ? centerOf(off) : q;
            check(okOff && off.ok && std::fabs(static_cast<double>(q2[0]) - 148.0) <= 4.0 &&
                      std::fabs(static_cast<double>(q2[0]) - q[0]) > 40.0,
                  "hardware path, the same frame with Fix HDR Colors off stays pale (" + std::to_string(q2[0]) +
                      " vs " + std::to_string(q[0]) + " converted)");

            // A P010 frame without HDR tags: not one byte changes with the setting.
            const HdrInfo noHdr{};
            Shot a, b;
            const bool okA = shootP010(W, H, y16, uv16, 9, false, noHdr, 1.0f, a);
            r.setHdrConversion(false, 1.0f);
            const bool okB = r.updateVideoP010Test(W, H, y16.data(), uv16.data(), 9, false, kSlot, noHdr);
            for (int i = 0; i < 3 && okB; ++i) rig.frame();
            r.waitIdle();
            for (const CompositionLayer& cl : rig.layers) {
                if (cl.screenSlot != kSlot) continue;
                const Chain* c = chainOf(cl.swapchain);
                if (c && c->shown >= 0) {
                    b.img = readImage(*c, c->shown);
                    b.rect = cl.imageRect;
                    b.ok = true;
                }
            }
            bool same = okA && okB && a.ok && b.ok && a.img.px.size() == b.img.px.size();
            if (same) {
                for (int y = a.rect.offset.y; y < a.rect.offset.y + a.rect.extent.height && same; ++y) {
                    for (int x = a.rect.offset.x; x < a.rect.offset.x + a.rect.extent.width; ++x) {
                        const std::size_t ia = (static_cast<std::size_t>(y) * a.img.w + x) * 4;
                        const std::size_t ib = (static_cast<std::size_t>(y) * b.img.w + x) * 4;
                        for (int k = 0; k < 4; ++k) {
                            if (a.img.px[ia + k] != b.img.px[ib + k]) {
                                same = false;
                                break;
                            }
                        }
                        if (!same) break;
                    }
                }
            }
            check(same, "hardware path, a P010 frame without HDR tags keeps its pixels bit for bit");
            r.setHdrConversion(true, 1.0f);
        }
    }

    // --- Hardware path, colour bars: the sampler's matrix and the gamut limit against the CPU --------
    {
        constexpr int W = 320, H = 180;
        std::vector<uint16_t> y16(static_cast<std::size_t>(W) * H);
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2));
        const HdrInfo hdr{HdrInfo::Transfer::Pq, true, 1000};
        const float bars[4][3] = {{0.58f, 0.58f, 0.58f}, {0.58f, 0.30f, 0.30f}, {0.30f, 0.58f, 0.30f},
                                  {0.30f, 0.30f, 0.58f}};
        constexpr float kr = 0.2627f, kb = 0.0593f, kg = 1.0f - kr - kb;
        int words[4][3];
        for (int bar = 0; bar < 4; ++bar) {
            const float R = bars[bar][0], G = bars[bar][1], B = bars[bar][2];
            const float Y = kr * R + kg * G + kb * B;
            const float U = (B - Y) / (2.0f * (1.0f - kb));
            const float V = (R - Y) / (2.0f * (1.0f - kr));
            words[bar][0] = std::clamp(static_cast<int>(std::lround(64.0f + 876.0f * Y)), 64, 940);
            words[bar][1] = std::clamp(static_cast<int>(std::lround(512.0f + 896.0f * U)), 64, 960);
            words[bar][2] = std::clamp(static_cast<int>(std::lround(512.0f + 896.0f * V)), 64, 960);
            for (int y = 0; y < H; ++y)
                for (int x = bar * (W / 4); x < (bar + 1) * (W / 4); ++x)
                    y16[static_cast<std::size_t>(y) * W + x] = p010(words[bar][0]);
            for (int row = 0; row < H / 2; ++row)
                for (int c = bar * (W / 8); c < (bar + 1) * (W / 8); ++c) {
                    uv16[(static_cast<std::size_t>(row) * (W / 2) + c) * 2] = p010(words[bar][1]);
                    uv16[(static_cast<std::size_t>(row) * (W / 2) + c) * 2 + 1] = p010(words[bar][2]);
                }
        }
        Shot s;
        if (!shootP010(W, H, y16, uv16, 9, false, hdr, 1.0f, s)) {
            std::printf("SKIP  no P010 sampling on this device\n");
            ++g_skipped;
        } else {
            bool barsOk = true;
            std::string detail;
            for (int bar = 0; bar < 4; ++bar) {
                const int cx = s.rect.offset.x + static_cast<int>((bar + 0.5) * s.rect.extent.width / 4.0);
                const int cy = s.rect.offset.y + s.rect.extent.height / 2;
                float want[3];
                expectedP010(words[bar][0], words[bar][1], words[bar][2], 9, false, hdr, 1.0f, want);
                const uint8_t* q = &s.img.px[(static_cast<std::size_t>(cy) * s.img.w + cx) * 4];
                for (int k = 0; k < 3; ++k) {
                    if (std::fabs(static_cast<double>(q[k]) - want[k]) > 4.0) barsOk = false;
                }
                detail += " bar" + std::to_string(bar) + " " + std::to_string(q[0]) + "," + std::to_string(q[1]) +
                          "," + std::to_string(q[2]) + " want " + std::to_string(static_cast<int>(want[0])) + "," +
                          std::to_string(static_cast<int>(want[1])) + "," + std::to_string(static_cast<int>(want[2]));
            }
            check(barsOk, "hardware path, PQ colour bars match the CPU (" + detail + ")");
        }
    }

    // --- Hardware path, the brightness setting: every converted frame rebuilds the curves ------
    // (setHdrConversion only marks them dirty; before, nothing on this path read the mark, so
    // Darker / Brighter did nothing for a hardware-decoded film.)
    {
        constexpr int W = 320, H = 180;
        std::vector<uint16_t> y16(static_cast<std::size_t>(W) * H, p010(573));
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2), p010(512));
        const HdrInfo hdr{HdrInfo::Transfer::Pq, true, 1000};
        float seen[3] = {0, 0, 0}, want[3] = {0, 0, 0};
        bool ok = true, ran = false;
        for (int i = 0; i < 3 && ok; ++i) {
            const float gain = i == 0 ? 0.75f : (i == 1 ? 1.0f : 1.5f);
            Shot s;
            if (!shootP010(W, H, y16, uv16, 9, false, hdr, gain, s)) {
                if (!ran) {
                    std::printf("SKIP  no P010 sampling on this device\n");
                    ++g_skipped;
                }
                ok = false;
                break;
            }
            ran = true;
            float w[3];
            expectedP010(573, 512, 512, 9, false, hdr, gain, w);
            const uint8_t* q = centerOf(s);
            seen[i] = q[0];
            want[i] = w[0];
            if (std::fabs(static_cast<double>(q[0]) - w[0]) > 4.0) ok = false;
        }
        if (ran) {
            check(ok, "hardware path, HDR Brightness Darker / Normal / Brighter each match the CPU (seen " +
                          std::to_string(seen[0]) + " / " + std::to_string(seen[1]) + " / " + std::to_string(seen[2]) +
                          ", want " + std::to_string(want[0]) + " / " + std::to_string(want[1]) + " / " +
                          std::to_string(want[2]) + ")");
            check(ok && seen[0] < seen[1] && seen[1] < seen[2],
                  "hardware path, Darker is darker than Normal, Normal than Brighter (seen " +
                      std::to_string(seen[0]) + " / " + std::to_string(seen[1]) + " / " + std::to_string(seen[2]) + ")");
        }
    }

    // --- Hardware -> software -> hardware on one screen: the curves outlive the detour ---------
    // (destroyVideoResources used to free them while the HDR pipelines built on their set layout
    // and immutable sampler lived on; the next hardware frame bound a new curve set to the stale
    // layout — a validation-layer crash, and unknown behaviour on a real driver.)
    {
        constexpr int W = 320, H = 180;
        std::vector<uint16_t> y16(static_cast<std::size_t>(W) * H, p010(573));
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2), p010(512));
        const HdrInfo hdr{HdrInfo::Transfer::Pq, true, 1000};
        Shot a, b;
        if (!shootP010(W, H, y16, uv16, 9, false, hdr, 1.0f, a)) {
            std::printf("SKIP  no P010 sampling on this device\n");
            ++g_skipped;
        } else {
            const VkImage curvesBefore = r.hdrCurveImageForTest(kSlot);
            const VkDescriptorSetLayout layoutBefore = r.hdrCurveSetLayoutForTest(kSlot);
            // A software SDR picture on the same screen (a music card, a software-decoded clip),
            // at another size, so the slot's video resources are recreated.
            Frame sw;
            sw.w = 160;
            sw.h = 90;
            sw.y.assign(static_cast<std::size_t>(sw.w) * sw.h, 100);
            sw.uv.assign(static_cast<std::size_t>(sw.w) * (sw.h / 2), 128);
            sw.hdr = HdrInfo{};
            r.updateVideoTexture(sw.w, sw.h, sw.y.data(), sw.uv.data(), sw.colorspace, sw.fullRange, kSlot, sw.hdr);
            for (int i = 0; i < 3; ++i) rig.frame();
            check(curvesBefore != VK_NULL_HANDLE && r.hdrCurveImageForTest(kSlot) == curvesBefore &&
                      r.hdrCurveSetLayoutForTest(kSlot) == layoutBefore,
                  "the HDR curves survive a software detour on the same screen (image and set layout unchanged)");
            // Back to the hardware frame, the same format and tags as before the detour.
            const bool okB = shootP010(W, H, y16, uv16, 9, false, hdr, 1.0f, b);
            float want[3];
            expectedP010(573, 512, 512, 9, false, hdr, 1.0f, want);
            const uint8_t* q = okB ? centerOf(b) : nullptr;
            check(okB && q && std::fabs(static_cast<double>(q[0]) - want[0]) <= 4.0,
                  "hardware -> software -> hardware on one screen keeps the conversion (" +
                      (q ? std::to_string(q[0]) : std::string("no picture")) + " want " + std::to_string(want[0]) +
                      ")");
        }
    }

    // --- A paused frame, then the screen grows: the held frame is re-resolved at full size -----
    // (createResolveTarget clears resolveHolds; this path must set it again — otherwise the
    // screen is drawn from a descriptor set a hardware-only slot never wrote — and it must run
    // only for a hardware frame, whose imported image is what it re-resolves from.)
    {
        constexpr int W = 2048, H = 1024;
        const HdrInfo hdr{HdrInfo::Transfer::Pq, true, 1000};
        const VulkanRenderer::ScreenPlacement saved = r.screenPlacement(kSlot);
        VulkanRenderer::ScreenPlacement place = saved;
        place.scale = 0.5f;
        r.setScreenPlacement(kSlot, place);
        for (int i = 0; i < 2; ++i) rig.frame();  // the layer's wantW settles at the small size
        // A 1-pixel checkerboard of PQ black and PQ 203 cd/m2 grey: at half resolve every output
        // pixel averages a 2x2 block (flat mid grey); re-resolved at full size it is sharp again.
        std::vector<uint16_t> y16(static_cast<std::size_t>(W) * H);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) y16[static_cast<std::size_t>(y) * W + x] = p010((x & 1) ? 573 : 64);
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2), p010(512));
        r.setHdrConversion(true, 1.0f);
        if (!r.updateVideoP010Test(W, H, y16.data(), uv16.data(), 9, false, kSlot, hdr)) {
            std::printf("SKIP  no P010 sampling on this device\n");
            ++g_skipped;
        } else {
            for (int i = 0; i < 3; ++i) rig.frame();
            r.waitIdle();
            const auto contrast = [&]() {
                // max - min of the red channel over a patch at the layer rect's centre; -1: no layer
                for (const CompositionLayer& cl : rig.layers) {
                    if (cl.screenSlot != kSlot) continue;
                    const Chain* c = chainOf(cl.swapchain);
                    if (!c || c->shown < 0) continue;
                    const Pixels img = readImage(*c, c->shown);
                    const int cx = cl.imageRect.offset.x + cl.imageRect.extent.width / 2;
                    const int cy = cl.imageRect.offset.y + cl.imageRect.extent.height / 2;
                    int lo = 255, hi = 0;
                    for (int y = cy - 8; y <= cy + 8; ++y) {
                        for (int x = cx - 8; x <= cx + 8; ++x) {
                            const int v = img.px[(static_cast<std::size_t>(y) * img.w + x) * 4];
                            lo = std::min(lo, v);
                            hi = std::max(hi, v);
                        }
                    }
                    return hi - lo;
                }
                return -1;
            };
            const int before = contrast();
            place.scale = 3.0f;
            r.setScreenPlacement(kSlot, place);
            for (int i = 0; i < 3; ++i) rig.frame();  // no new frame: the held one is re-resolved
            r.waitIdle();
            const int after = contrast();
            check(before >= 0 && after > 20 && after > before * 3,
                  "a paused HDR frame is re-resolved at full size when the screen grows (patch contrast " +
                      std::to_string(before) + " at half size -> " + std::to_string(after) + " at full size)");

            // SDR too: the same growth with a tag-less frame must keep its (pale) picture.
            place.scale = 0.5f;
            r.setScreenPlacement(kSlot, place);
            for (int i = 0; i < 2; ++i) rig.frame();
            std::vector<uint16_t> ySdr(static_cast<std::size_t>(W) * H, p010(573));
            const HdrInfo noHdr{};
            if (!r.updateVideoP010Test(W, H, ySdr.data(), uv16.data(), 9, false, kSlot, noHdr)) {
                check(false, "SDR pause-and-enlarge: the P010 hook failed");
            } else {
                for (int i = 0; i < 3; ++i) rig.frame();
                place.scale = 3.0f;
                r.setScreenPlacement(kSlot, place);
                for (int i = 0; i < 3; ++i) rig.frame();
                r.waitIdle();
                int seen = -1;
                for (const CompositionLayer& cl : rig.layers) {
                    if (cl.screenSlot != kSlot) continue;
                    const Chain* c = chainOf(cl.swapchain);
                    if (!c || c->shown < 0) continue;
                    const Pixels img = readImage(*c, c->shown);
                    const int cx = cl.imageRect.offset.x + cl.imageRect.extent.width / 2;
                    const int cy = cl.imageRect.offset.y + cl.imageRect.extent.height / 2;
                    seen = img.px[(static_cast<std::size_t>(cy) * img.w + cx) * 4];
                }
                check(seen >= 0 && std::fabs(seen - 148.0) <= 6.0,
                      "a paused SDR frame keeps its picture when the screen grows (" + std::to_string(seen) +
                          ", want the pale 148)");
            }
        }
        r.setScreenPlacement(kSlot, saved);
    }

    // --- The direct 180/360 sphere: drawn straight from the frame, converted in the shader -----------
    {
        constexpr int W = 320, H = 180;
        std::vector<uint16_t> y16(static_cast<std::size_t>(W) * H, p010(573));
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2), p010(512));
        const HdrInfo hdr{HdrInfo::Transfer::Pq, true, 1000};
        r.setProjectionMode(VulkanRenderer::ProjectionMode::Equirect360);
        r.setHdrConversion(true, 1.0f);
        if (!r.updateVideoP010Test(W, H, y16.data(), uv16.data(), 9, false, kSlot, hdr)) {
            std::printf("SKIP  no P010 sampling on this device\n");
            ++g_skipped;
        } else {
            for (int i = 0; i < 3; ++i) rig.frame();
            r.waitIdle();
            const Chain* c = chainOf(rig.eyes[0].handle);
            const Pixels eye = readImage(*c, 0);
            float want[3];
            expectedP010(573, 512, 512, 9, false, hdr, 1.0f, want);
            // The middle of the view looks at the middle of the frame; a uniform frame is one
            // colour everywhere on the sphere.
            double mean = 0.0, worst = 0.0;
            long long n = 0;
            for (int y = 320 - 8; y <= 320 + 8; ++y) {
                for (int x = 320 - 8; x <= 320 + 8; ++x) {
                    const uint8_t* q = &eye.px[(static_cast<std::size_t>(y) * eye.w + x) * 4];
                    for (int k = 0; k < 3; ++k) {
                        const double d = std::fabs(static_cast<double>(q[k]) - want[k]);
                        mean += d;
                        worst = std::max(worst, d);
                    }
                    ++n;
                }
            }
            mean /= static_cast<double>(n * 3);
            const uint8_t* qc = &eye.px[(static_cast<std::size_t>(320) * eye.w + 320) * 4];
            // (Lavapipe's sampler conversion sits about two codes below the ideal decode mirrored
            // above; the tolerance allows for that, not for a missing conversion, which is ~80 off.)
            check(mean < 2.5 && worst <= 4.0 && want[0] > 200.0f,
                  "direct 360 sphere, PQ grey converted in the shader: center " + std::to_string(qc[0]) + ", mean error " +
                      std::to_string(mean) + ", worst " + std::to_string(worst) + " (want " + std::to_string(want[0]) + ")");

            // The setting off: the SDR direct pipeline, pale again.
            r.setHdrConversion(false, 1.0f);
            r.updateVideoP010Test(W, H, y16.data(), uv16.data(), 9, false, kSlot, hdr);
            for (int i = 0; i < 3; ++i) rig.frame();
            r.waitIdle();
            const Pixels eye2 = readImage(*c, 0);
            const uint8_t* q = &eye2.px[(static_cast<std::size_t>(320) * eye2.w + 320) * 4];
            check(std::fabs(static_cast<double>(q[0]) - 148.0) <= 4.0,
                  "direct 360 sphere with Fix HDR Colors off stays pale (" + std::to_string(q[0]) + ")");
            r.setHdrConversion(true, 1.0f);

            // HLG on the direct path: the shader's HLG flag must run (a uniform frame makes the
            // tap average exact, so the centre pixel is the conversion of the one signal).
            {
                const HdrInfo hlgHdr{HdrInfo::Transfer::Hlg, true, 1000};
                std::vector<uint16_t> yH(static_cast<std::size_t>(W) * H, p010(502));  // HLG signal 0.5
                if (r.updateVideoP010Test(W, H, yH.data(), uv16.data(), 9, false, kSlot, hlgHdr)) {
                    for (int i = 0; i < 3; ++i) rig.frame();
                    r.waitIdle();
                    const Pixels eyeH = readImage(*c, 0);
                    float wantH[3];
                    expectedP010(502, 512, 512, 9, false, hlgHdr, 1.0f, wantH);
                    const uint8_t* qh = &eyeH.px[(static_cast<std::size_t>(320) * eyeH.w + 320) * 4];
                    check(std::fabs(static_cast<double>(qh[0]) - wantH[0]) <= 4.0 && wantH[0] > 100.0f && wantH[0] < 170.0f,
                          "direct 360 sphere, HLG grey converted in the shader (" + std::to_string(qh[0]) +
                              " want " + std::to_string(wantH[0]) + ")");
                } else {
                    check(false, "direct 360 sphere, the HLG frame uploaded");
                }
            }
            // A saturated colour on the direct path: the BT.2020 flag must run the 2020 -> 709
            // matrix (PQ red 203 cd/m2, R' 0.5807, in BT.2020 limited: Y 198, U 439, V 772).
            {
                const HdrInfo pqHdr{HdrInfo::Transfer::Pq, true, 1000};
                std::vector<uint16_t> yR(static_cast<std::size_t>(W) * H, p010(198));
                std::vector<uint16_t> uvR(static_cast<std::size_t>(W) * (H / 2));
                for (std::size_t i = 0; i + 1 < uvR.size(); i += 2) {
                    uvR[i] = p010(439);
                    uvR[i + 1] = p010(772);
                }
                if (r.updateVideoP010Test(W, H, yR.data(), uvR.data(), 9, false, kSlot, pqHdr)) {
                    for (int i = 0; i < 3; ++i) rig.frame();
                    r.waitIdle();
                    const Pixels eyeR = readImage(*c, 0);
                    float wantR[3];
                    expectedP010(198, 439, 772, 9, false, pqHdr, 1.0f, wantR);
                    const uint8_t* qr = &eyeR.px[(static_cast<std::size_t>(320) * eyeR.w + 320) * 4];
                    check(std::fabs(static_cast<double>(qr[0]) - wantR[0]) <= 5.0 &&
                              std::fabs(static_cast<double>(qr[1]) - wantR[1]) <= 5.0 &&
                              std::fabs(static_cast<double>(qr[2]) - wantR[2]) <= 5.0 && wantR[0] > 200.0f,
                          "direct 360 sphere, PQ red through the BT.2020 matrix (" + std::to_string(qr[0]) + "," +
                              std::to_string(qr[1]) + "," + std::to_string(qr[2]) + " want " +
                              std::to_string(wantR[0]) + "," + std::to_string(wantR[1]) + "," + std::to_string(wantR[2]) +
                              ")");
                } else {
                    check(false, "direct 360 sphere, the PQ red frame uploaded");
                }
            }
        }
        r.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
    }

    // --- Reading helpers for the held-picture cases below ----------------------------------------
    // The red channel at the centre of the screen's layer image (the last one released), or -1.
    const auto layerCenterRed = [&]() -> int {
        for (const CompositionLayer& cl : rig.layers) {
            if (cl.screenSlot != kSlot) continue;
            const Chain* c = chainOf(cl.swapchain);
            if (!c || c->shown < 0) continue;
            const Pixels img = readImage(*c, c->shown);
            const int cx = cl.imageRect.offset.x + cl.imageRect.extent.width / 2;
            const int cy = cl.imageRect.offset.y + cl.imageRect.extent.height / 2;
            return img.px[(static_cast<std::size_t>(cy) * img.w + cx) * 4];
        }
        return -1;
    };
    // The red channel at the centre of the left eye's image, or -1.
    const auto eyeCenterRed = [&]() -> int {
        const Chain* c = chainOf(rig.eyes[0].handle);
        if (!c) return -1;
        const Pixels img = readImage(*c, 0);
        return img.px[(static_cast<std::size_t>(320) * img.w + 320) * 4];
    };
    const auto renderQuiet = [&]() {
        for (int i = 0; i < 3; ++i) rig.frame();
        r.waitIdle();
    };

    // --- A held hardware frame takes a setting change with no new frame (flat) --------------------
    // (setHdrConversion re-resolves the held frame in the call itself; without that the paused
    // picture kept the old conversion until its next frame, which may never come. Every case
    // below renders without handing in a new frame.)
    {
        constexpr int W = 320, H = 180;
        std::vector<uint16_t> y16(static_cast<std::size_t>(W) * H, p010(573));
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2), p010(512));
        const HdrInfo hdr{HdrInfo::Transfer::Pq, true, 1000};
        r.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
        r.setHdrConversion(true, 1.0f);
        if (!r.updateVideoP010Test(W, H, y16.data(), uv16.data(), 9, false, kSlot, hdr)) {
            std::printf("SKIP  no P010 sampling on this device\n");
            ++g_skipped;
        } else {
            renderQuiet();
            float want[3];
            expectedP010(573, 512, 512, 9, false, hdr, 1.0f, want);
            const int base = layerCenterRed();
            check(base >= 0 && std::fabs(base - want[0]) <= 4.0,
                  "held flat frame, baseline shows the conversion (" + std::to_string(base) + " want " +
                      std::to_string(want[0]) + ")");
            bool okGain = true;
            std::string seen;
            for (float gain : {0.75f, 1.5f}) {
                r.setHdrConversion(true, gain);
                renderQuiet();  // no new frame
                float w[3];
                expectedP010(573, 512, 512, 9, false, hdr, gain, w);
                const int got = layerCenterRed();
                seen += " " + std::to_string(got) + " (want " + std::to_string(w[0]) + ")";
                if (got < 0 || std::fabs(got - w[0]) > 4.0) okGain = false;
            }
            check(okGain, "held flat frame follows HDR Brightness with no new frame (seen" + seen + ")");
            r.setHdrConversion(false, 1.0f);
            renderQuiet();  // no new frame
            const int off = layerCenterRed();
            check(off >= 0 && std::fabs(off - 148.0) <= 6.0 && std::fabs(off - want[0]) > 40.0,
                  "held flat frame follows Fix HDR Colors off with no new frame (" + std::to_string(off) +
                      " want the pale 148)");
            r.setHdrConversion(true, 1.0f);
            renderQuiet();  // no new frame
            const int back = layerCenterRed();
            check(back >= 0 && std::fabs(back - want[0]) <= 4.0,
                  "held flat frame follows the setting back on with no new frame (" + std::to_string(back) +
                      " want " + std::to_string(want[0]) + ")");
        }
    }

    // --- A held direct (180/360) frame takes a setting change with no new frame -------------------
    {
        constexpr int W = 320, H = 180;
        std::vector<uint16_t> y16(static_cast<std::size_t>(W) * H, p010(573));
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2), p010(512));
        const HdrInfo hdr{HdrInfo::Transfer::Pq, true, 1000};
        r.setProjectionMode(VulkanRenderer::ProjectionMode::Equirect360);
        r.setHdrConversion(true, 1.0f);
        if (!r.updateVideoP010Test(W, H, y16.data(), uv16.data(), 9, false, kSlot, hdr)) {
            std::printf("SKIP  no P010 sampling on this device\n");
            ++g_skipped;
        } else {
            renderQuiet();
            float want[3];
            expectedP010(573, 512, 512, 9, false, hdr, 1.0f, want);
            const int base = eyeCenterRed();
            check(base >= 0 && std::fabs(base - want[0]) <= 5.0,
                  "held direct frame, baseline shows the conversion (" + std::to_string(base) + " want " +
                      std::to_string(want[0]) + ")");
            r.setHdrConversion(true, 0.75f);
            renderQuiet();  // no new frame
            float w[3];
            expectedP010(573, 512, 512, 9, false, hdr, 0.75f, w);
            const int dark = eyeCenterRed();
            check(dark >= 0 && std::fabs(dark - w[0]) <= 5.0 && dark < base,
                  "held direct frame follows HDR Brightness with no new frame (" + std::to_string(dark) +
                      " want " + std::to_string(w[0]) + ")");
            r.setHdrConversion(false, 1.0f);
            renderQuiet();  // no new frame
            const int off = eyeCenterRed();
            check(off >= 0 && std::fabs(off - 148.0) <= 6.0,
                  "held direct frame follows Fix HDR Colors off with no new frame (" + std::to_string(off) +
                      " want the pale 148)");
            r.setHdrConversion(true, 1.0f);
            renderQuiet();  // no new frame
            const int back = eyeCenterRed();
            check(back >= 0 && std::fabs(back - want[0]) <= 5.0,
                  "held direct frame follows the setting back on with no new frame (" + std::to_string(back) +
                      " want " + std::to_string(want[0]) + ")");
            r.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
        }
    }

    // --- Flat -> 360 -> flat with no new frame: the held direct frame is resolved for the screen --
    // (Before, the flat screen bound the slot's NV12 descriptor set, which the hardware path never
    // wrote - a validation error and a crash on some drivers. renderLayersBefore now resolves the
    // held frame first, as releaseVideoFrame does for a seek.)
    {
        constexpr int W = 320, H = 180;
        // Two different greys, so the picture after the switch back identifies its frame:
        // A (flat) converts to about 229, B (360, held) to about 51.
        std::vector<uint16_t> yA(static_cast<std::size_t>(W) * H, p010(573));
        std::vector<uint16_t> yB(static_cast<std::size_t>(W) * H, p010(300));
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2), p010(512));
        const HdrInfo hdr{HdrInfo::Transfer::Pq, true, 1000};
        r.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
        r.setHdrConversion(true, 1.0f);
        if (!r.updateVideoP010Test(W, H, yA.data(), uv16.data(), 9, false, kSlot, hdr)) {
            std::printf("SKIP  no P010 sampling on this device\n");
            ++g_skipped;
        } else {
            renderQuiet();
            float wantA[3], wantB[3];
            expectedP010(573, 512, 512, 9, false, hdr, 1.0f, wantA);
            expectedP010(300, 512, 512, 9, false, hdr, 1.0f, wantB);
            const int flatA = layerCenterRed();
            check(flatA >= 0 && std::fabs(flatA - wantA[0]) <= 4.0,
                  "flat before the switch shows frame A (" + std::to_string(flatA) + " want " +
                      std::to_string(wantA[0]) + ")");

            r.setProjectionMode(VulkanRenderer::ProjectionMode::Equirect360);
            if (!r.updateVideoP010Test(W, H, yB.data(), uv16.data(), 9, false, kSlot, hdr)) {
                check(false, "the 360 frame B uploaded");
            } else {
                renderQuiet();
                const int sphereB = eyeCenterRed();
                check(sphereB >= 0 && std::fabs(sphereB - wantB[0]) <= 5.0,
                      "360 shows frame B straight from the decoder (" + std::to_string(sphereB) + " want " +
                          std::to_string(wantB[0]) + ")");

                // Back to flat with NO new frame: the held frame B must reach the flat screen.
                r.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
                renderQuiet();  // no new frame
                const int flatB = layerCenterRed();
                check(flatB >= 0 && std::fabs(flatB - wantB[0]) <= 4.0 &&
                          std::fabs(flatB - wantA[0]) > 40.0,
                      "flat after 360 with no new frame shows the held frame B (" + std::to_string(flatB) +
                          " want " + std::to_string(wantB[0]) + ", not A's " + std::to_string(wantA[0]) + ")");

                // A setting change on that held picture, still with no new frame.
                r.setHdrConversion(true, 0.75f);
                renderQuiet();  // no new frame
                float wantB75[3];
                expectedP010(300, 512, 512, 9, false, hdr, 0.75f, wantB75);
                const int flatB75 = layerCenterRed();
                check(flatB75 >= 0 && std::fabs(flatB75 - wantB75[0]) <= 4.0,
                      "the held picture after the switch back follows HDR Brightness with no new frame (" +
                          std::to_string(flatB75) + " want " + std::to_string(wantB75[0]) + ")");
                r.setHdrConversion(false, 1.0f);
                renderQuiet();  // no new frame
                const int flatBOff = layerCenterRed();
                check(flatBOff >= 0 && std::fabs(flatBOff - 68.7) <= 6.0,
                      "the held picture after the switch back follows Fix HDR Colors off (" +
                          std::to_string(flatBOff) + " want the pale 69)");
                r.setHdrConversion(true, 1.0f);
                renderQuiet();
            }
        }
    }

    // --- The same switch back over a format change: no resolve target exists yet ------------------
    // (A film opened directly in 180/360 has never had a resolve target; a mid-stream format change
    // rebuilds the YCbCr pipelines and drops it. The switch back must create it and resolve.)
    {
        constexpr int W = 320, H = 180;
        std::vector<uint16_t> yA(static_cast<std::size_t>(W) * H, p010(573));
        std::vector<uint16_t> yB(static_cast<std::size_t>(W) * H, p010(300));
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2), p010(512));
        const HdrInfo hdr{HdrInfo::Transfer::Pq, true, 1000};
        r.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
        r.setHdrConversion(true, 1.0f);
        if (!r.updateVideoP010Test(W, H, yA.data(), uv16.data(), 9, false, kSlot, hdr)) {
            std::printf("SKIP  no P010 sampling on this device\n");
            ++g_skipped;
        } else {
            renderQuiet();
            // 360, and a frame whose colorspace rebuilds the pipelines (BT.601 for BT.2020): the
            // rebuild drops the resolve target, so the held direct frame has none.
            r.setProjectionMode(VulkanRenderer::ProjectionMode::Equirect360);
            if (!r.updateVideoP010Test(W, H, yB.data(), uv16.data(), 5, false, kSlot, hdr)) {
                check(false, "the 360 frame B (other colorspace) uploaded");
            } else {
                renderQuiet();
                float wantB[3];
                expectedP010(300, 512, 512, 5, false, hdr, 1.0f, wantB);
                const int sphereB = eyeCenterRed();
                check(sphereB >= 0 && std::fabs(sphereB - wantB[0]) <= 5.0,
                      "360 after a format change shows frame B (" + std::to_string(sphereB) + " want " +
                          std::to_string(wantB[0]) + ")");
                r.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
                renderQuiet();  // no new frame
                const int flatB = layerCenterRed();
                check(flatB >= 0 && std::fabs(flatB - wantB[0]) <= 4.0,
                      "flat after 360 with no resolve target yet shows the held frame B (" +
                          std::to_string(flatB) + " want " + std::to_string(wantB[0]) + ")");
            }
        }
    }

    // --- The same switch back with an SDR frame (no HDR tags): the bind was never HDR-specific ---
    {
        constexpr int W = 320, H = 180;
        std::vector<uint16_t> yA(static_cast<std::size_t>(W) * H, p010(573));
        std::vector<uint16_t> yB(static_cast<std::size_t>(W) * H, p010(300));
        std::vector<uint16_t> uv16(static_cast<std::size_t>(W) * (H / 2), p010(512));
        const HdrInfo noHdr{};  // no tags: SDR, whatever the setting
        r.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
        r.setHdrConversion(true, 1.0f);
        if (!r.updateVideoP010Test(W, H, yA.data(), uv16.data(), 9, false, kSlot, noHdr)) {
            std::printf("SKIP  no P010 sampling on this device\n");
            ++g_skipped;
        } else {
            renderQuiet();
            r.setProjectionMode(VulkanRenderer::ProjectionMode::Equirect360);
            if (!r.updateVideoP010Test(W, H, yB.data(), uv16.data(), 9, false, kSlot, noHdr)) {
                check(false, "the SDR 360 frame uploaded");
            } else {
                renderQuiet();
                r.setProjectionMode(VulkanRenderer::ProjectionMode::Flat);
                renderQuiet();  // no new frame
                // SDR: the pale decode of luma 300, (300 - 64) / 876 * 255 = 68.7, setting or not.
                const int flatB = layerCenterRed();
                check(flatB >= 0 && std::fabs(flatB - 68.7) <= 6.0,
                      "flat after 360 with no new frame shows the held SDR frame (" +
                          std::to_string(flatB) + " want the pale 69)");
            }
        }
    }

    std::printf("%d checks, %d failed", g_checks, g_failures);
    if (g_skipped > 0) std::printf(", %d skipped", g_skipped);
    std::printf("\n");
    std::fflush(stdout);
    r.waitIdle();
    std::_Exit(g_failures ? 1 : 0);  // (no teardown: the stand-in's swapchains have no runtime behind them)
}
