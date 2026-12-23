#include "media/dmabuf_copy.hpp"

#include "util/logging.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <vulkan/vulkan.h>

namespace pixelvr {
namespace {

constexpr auto kDmaBuf = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
constexpr uint64_t kCopyTimeoutNs = 1'000'000'000;  // (an 8K picture takes a few milliseconds)

// The Vulkan side. Shared by the copier and every copy: a copy still on the screen keeps the device.
struct Device {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool foreign = false;
    bool dedicated = false;  // the driver wants a memory object of its own per exported buffer
    bool stuck = false;      // a copy never finished: its objects are left alone
    PFN_vkGetMemoryFdKHR getFd = nullptr;
    PFN_vkGetMemoryFdPropertiesKHR getFdProps = nullptr;

    ~Device() {
        if (device != VK_NULL_HANDLE && !stuck) {
            vkDeviceWaitIdle(device);
            if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
            if (pool != VK_NULL_HANDLE) vkDestroyCommandPool(device, pool, nullptr);
            vkDestroyDevice(device, nullptr);
        }
        if (instance != VK_NULL_HANDLE && !stuck) vkDestroyInstance(instance, nullptr);
    }
};

std::atomic<int64_t> gAllocated{0};

// One block of our own memory and its dma-buf handle.
struct Block {
    std::shared_ptr<Device> dev;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    int fd = -1;
    VkDeviceSize size = 0;

    ~Block() {
        if (fd >= 0) ::close(fd);
        if (dev->stuck) return;
        if (buffer != VK_NULL_HANDLE) vkDestroyBuffer(dev->device, buffer, nullptr);
        if (memory != VK_NULL_HANDLE) {
            vkFreeMemory(dev->device, memory, nullptr);
            gAllocated.fetch_sub(static_cast<int64_t>(size));
        }
    }
};

// Blocks no copy uses any more (copies are let go of on any thread).
struct FreeList {
    std::mutex mutex;
    std::vector<std::unique_ptr<Block>> blocks;
    bool keep = true;  // false between trim() and the next copy, and once the copier is gone
};

uint32_t lowestBit(uint32_t bits) {
    for (uint32_t i = 0; i < 32; ++i) {
        if (bits & (1u << i)) return i;
    }
    return 32;
}

}  // namespace

struct DmabufCopier::Impl {
    std::shared_ptr<Device> dev;
    std::shared_ptr<FreeList> spare = std::make_shared<FreeList>();
    const char* why = nullptr;
    bool softwareToo = false;

    bool fail(const char* text) {
        if (why == nullptr) {
            why = text;
            PIXELVR_LOG_WARN("Picture copies on the GPU: %s; frame steps keep only a few pictures", text);
        }
        return false;
    }

    bool open() {
        if (dev) return true;
        auto d = std::make_shared<Device>();
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "Pixel VR Player";
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        if (vkCreateInstance(&ici, nullptr, &d->instance) != VK_SUCCESS) return fail("no Vulkan instance");
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(d->instance, &n, nullptr);
        std::vector<VkPhysicalDevice> devices(n);
        vkEnumeratePhysicalDevices(d->instance, &n, devices.data());
        bool priority = false;
        for (VkPhysicalDevice p : devices) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(p, &props);
            if (props.apiVersion < VK_API_VERSION_1_1) continue;
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && !softwareToo) continue;
            uint32_t count = 0;
            vkEnumerateDeviceExtensionProperties(p, nullptr, &count, nullptr);
            std::vector<VkExtensionProperties> exts(count);
            vkEnumerateDeviceExtensionProperties(p, nullptr, &count, exts.data());
            const auto has = [&](const char* name) {
                return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, name) == 0; });
            };
            if (!has(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) || !has(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) continue;
            VkPhysicalDeviceExternalBufferInfo info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
            info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            info.handleType = kDmaBuf;
            VkExternalBufferProperties out{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
            vkGetPhysicalDeviceExternalBufferProperties(p, &info, &out);
            const auto features = out.externalMemoryProperties.externalMemoryFeatures;
            if ((features & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) == 0 ||
                (features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) == 0) continue;
            uint32_t families = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(p, &families, nullptr);
            std::vector<VkQueueFamilyProperties> qf(families);
            vkGetPhysicalDeviceQueueFamilyProperties(p, &families, qf.data());
            uint32_t family = families;
            for (uint32_t i = 0; i < families && family == families; ++i) {
                // (Graphics and compute queues can always copy.)
                if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) != 0) family = i;
            }
            if (family == families) continue;
            d->physical = p;
            d->family = family;
            d->foreign = has(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
            d->dedicated = (features & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;
            priority = has(VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME);
            break;
        }
        if (d->physical == VK_NULL_HANDLE) return fail("no device that can share memory");
        for (int attempt = priority ? 0 : 1; attempt < 2 && d->device == VK_NULL_HANDLE; ++attempt) {
            std::vector<const char*> names{VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME};
            if (d->foreign) names.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
            const float one = 1.0f;
            VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            qci.queueFamilyIndex = d->family;
            qci.queueCount = 1;
            qci.pQueuePriorities = &one;
            // Behind the headset's own rendering, where the driver can order the two.
            VkDeviceQueueGlobalPriorityCreateInfoEXT low{VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_EXT};
            low.globalPriority = VK_QUEUE_GLOBAL_PRIORITY_LOW_EXT;
            if (attempt == 0) {
                names.push_back(VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME);
                qci.pNext = &low;
            }
            VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            dci.queueCreateInfoCount = 1;
            dci.pQueueCreateInfos = &qci;
            dci.enabledExtensionCount = static_cast<uint32_t>(names.size());
            dci.ppEnabledExtensionNames = names.data();
            if (vkCreateDevice(d->physical, &dci, nullptr, &d->device) != VK_SUCCESS) d->device = VK_NULL_HANDLE;
        }
        if (d->device == VK_NULL_HANDLE) return fail("no Vulkan device");
        vkGetDeviceQueue(d->device, d->family, 0, &d->queue);
        d->getFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(d->device, "vkGetMemoryFdKHR"));
        d->getFdProps = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(d->device, "vkGetMemoryFdPropertiesKHR"));
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = d->family;
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (d->getFd == nullptr || d->getFdProps == nullptr ||
            vkCreateCommandPool(d->device, &pci, nullptr, &d->pool) != VK_SUCCESS ||
            vkCreateFence(d->device, &fci, nullptr, &d->fence) != VK_SUCCESS) return fail("the Vulkan device lacks a function");
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = d->pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(d->device, &cai, &d->cmd) != VK_SUCCESS) return fail("no command buffer");
        dev = std::move(d);
        return true;
    }

    VkBuffer makeBuffer(VkDeviceSize size, VkBufferUsageFlags usage) const {
        VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        ext.handleTypes = kDmaBuf;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.pNext = &ext;
        bci.size = size;
        bci.usage = usage;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer b = VK_NULL_HANDLE;
        return vkCreateBuffer(dev->device, &bci, nullptr, &b) == VK_SUCCESS ? b : VK_NULL_HANDLE;
    }

    std::unique_ptr<Block> takeBlock(VkDeviceSize size) {
        {
            std::lock_guard<std::mutex> lock(spare->mutex);
            spare->keep = true;
            while (!spare->blocks.empty()) {
                std::unique_ptr<Block> b = std::move(spare->blocks.back());
                spare->blocks.pop_back();
                if (b->size == size) return b;
            }
        }
        auto b = std::make_unique<Block>();
        b->dev = dev;
        b->size = size;
        b->buffer = makeBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        if (b->buffer == VK_NULL_HANDLE) return nullptr;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(dev->device, b->buffer, &req);
        VkPhysicalDeviceMemoryProperties mem{};
        vkGetPhysicalDeviceMemoryProperties(dev->physical, &mem);
        uint32_t type = lowestBit(req.memoryTypeBits);
        for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
            if ((req.memoryTypeBits & (1u << i)) != 0 && (mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
                type = i;
                break;
            }
        }
        VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exp.handleTypes = kDmaBuf;
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.buffer = b->buffer;
        if (dev->dedicated) exp.pNext = &ded;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &exp;
        mai.allocationSize = std::max(req.size, size);
        mai.memoryTypeIndex = type;
        if (type >= 32 || vkAllocateMemory(dev->device, &mai, nullptr, &b->memory) != VK_SUCCESS) {
            b->memory = VK_NULL_HANDLE;
            return nullptr;
        }
        gAllocated.fetch_add(static_cast<int64_t>(size));
        if (vkBindBufferMemory(dev->device, b->buffer, b->memory, 0) != VK_SUCCESS) return nullptr;
        VkMemoryGetFdInfoKHR get{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        get.memory = b->memory;
        get.handleType = kDmaBuf;
        if (dev->getFd(dev->device, &get, &b->fd) != VK_SUCCESS) {
            b->fd = -1;
            return nullptr;
        }
        return b;
    }

    // The decoder's buffer as a copy source. The memory object owns its own handle of it.
    bool importSource(const DrmVideoFrame& in, VkDeviceSize size, VkBuffer& buffer, VkDeviceMemory& memory) const {
        buffer = makeBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        if (buffer == VK_NULL_HANDLE) return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(dev->device, buffer, &req);
        VkMemoryFdPropertiesKHR props{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        if (dev->getFdProps(dev->device, kDmaBuf, in.fd, &props) != VK_SUCCESS) return false;
        const uint32_t type = lowestBit(req.memoryTypeBits & props.memoryTypeBits);
        if (type >= 32) return false;
        const int fd = ::fcntl(in.fd, F_DUPFD_CLOEXEC, 0);
        if (fd < 0) return false;
        VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
        imp.handleType = kDmaBuf;
        imp.fd = fd;
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.buffer = buffer;
        if (dev->dedicated) imp.pNext = &ded;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &imp;
        mai.allocationSize = size;
        mai.memoryTypeIndex = type;
        if (vkAllocateMemory(dev->device, &mai, nullptr, &memory) != VK_SUCCESS) {
            memory = VK_NULL_HANDLE;
            ::close(fd);
            return false;
        }
        return vkBindBufferMemory(dev->device, buffer, memory, 0) == VK_SUCCESS;
    }

    bool run(VkBuffer from, VkBuffer to, VkDeviceSize size) const {
        const uint32_t outside = dev->foreign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkResetCommandBuffer(dev->cmd, 0) != VK_SUCCESS || vkBeginCommandBuffer(dev->cmd, &begin) != VK_SUCCESS) return false;
        // Take the picture over from the decoder, and hand the copy on to whoever reads it next (the renderer's
        // device): both are other users of the memory, so the caches are cleaned on the way in and out. (The
        // outside's access flags count for nothing in an ownership transfer; given for drivers that look.)
        VkBufferMemoryBarrier in{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        in.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        in.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        in.srcQueueFamilyIndex = outside;
        in.dstQueueFamilyIndex = dev->family;
        in.buffer = from;
        in.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(dev->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &in, 0, nullptr);
        VkBufferCopy all{0, 0, size};
        vkCmdCopyBuffer(dev->cmd, from, to, 1, &all);
        VkBufferMemoryBarrier out{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        out.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        out.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        out.srcQueueFamilyIndex = dev->family;
        out.dstQueueFamilyIndex = outside;
        out.buffer = to;
        out.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(dev->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 1, &out, 0, nullptr);
        if (vkEndCommandBuffer(dev->cmd) != VK_SUCCESS) return false;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &dev->cmd;
        if (vkQueueSubmit(dev->queue, 1, &submit, dev->fence) != VK_SUCCESS) return false;
        if (vkWaitForFences(dev->device, 1, &dev->fence, VK_TRUE, kCopyTimeoutNs) != VK_SUCCESS) {
            dev->stuck = true;  // (the GPU may still be at it: nothing of it is freed)
            return false;
        }
        return vkResetFences(dev->device, 1, &dev->fence) == VK_SUCCESS;
    }
};

DmabufCopier::DmabufCopier() : impl_(std::make_unique<Impl>()) {}
DmabufCopier::~DmabufCopier() {
    std::lock_guard<std::mutex> lock(impl_->spare->mutex);
    impl_->spare->keep = false;
    impl_->spare->blocks.clear();
}

void DmabufCopier::allowSoftwareDevice(bool on) { impl_->softwareToo = on; }
const char* DmabufCopier::why() const { return impl_->why != nullptr ? impl_->why : ""; }

int64_t DmabufCopier::allocatedBytes() { return gAllocated.load(); }

void DmabufCopier::trim() {
    std::lock_guard<std::mutex> lock(impl_->spare->mutex);
    impl_->spare->keep = false;
    impl_->spare->blocks.clear();
}

bool DmabufCopier::copy(const DrmVideoFrame& in, DrmVideoFrame& out) {
    if (impl_->why != nullptr) return false;
    if (in.fd < 0 || in.size <= 0) return false;
    if (!impl_->open()) return false;
    const auto size = static_cast<VkDeviceSize>(in.size) & ~VkDeviceSize{3};
    std::unique_ptr<Block> block = impl_->takeBlock(static_cast<VkDeviceSize>(in.size));
    if (!block) return impl_->fail("no memory for a copy");
    VkBuffer from = VK_NULL_HANDLE;
    VkDeviceMemory fromMemory = VK_NULL_HANDLE;
    const bool imported = impl_->importSource(in, static_cast<VkDeviceSize>(in.size), from, fromMemory);
    const bool copied = imported && impl_->run(from, block->buffer, size);
    if (!impl_->dev->stuck) {
        if (from != VK_NULL_HANDLE) vkDestroyBuffer(impl_->dev->device, from, nullptr);
        if (fromMemory != VK_NULL_HANDLE) vkFreeMemory(impl_->dev->device, fromMemory, nullptr);
    }
    if (!copied) return impl_->fail(imported ? "a copy failed" : "the decoder's picture could not be read");
    out = in;
    out.fd = block->fd;
    out.ownMemory = true;
    out.keepAlive = std::shared_ptr<void>(block.release(), [spare = impl_->spare](void* p) {
        std::unique_ptr<Block> b(static_cast<Block*>(p));
        std::lock_guard<std::mutex> lock(spare->mutex);
        if (spare->keep) spare->blocks.push_back(std::move(b));
    });
    return true;
}

}  // namespace pixelvr
