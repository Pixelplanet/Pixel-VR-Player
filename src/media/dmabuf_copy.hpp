// Copies a decoded dma-buf picture into memory of our own on the GPU (docs/FRAME_STEP.md "The stock"), so a
// kept picture does not hold one of the hardware decoder's few capture buffers. The copy is a dma-buf with the
// same layout: the renderer takes it like the decoder's own.
//
// Its own Vulkan device (transfer only, low priority where the driver offers it), so it needs neither the
// renderer's queue nor its thread. For one thread (the decode thread). Copies outlive the copier.
#pragma once

#include "media/media_engine.hpp"

#include <memory>

namespace pixelvr {

class DmabufCopier {
public:
    DmabufCopier();
    ~DmabufCopier();
    DmabufCopier(const DmabufCopier&) = delete;
    DmabufCopier& operator=(const DmabufCopier&) = delete;

    // Copies `in` into `out`; waits for the GPU. `out.fd` belongs to `out.keepAlive` (duplicate it to pass it on,
    // never close it). False: nothing was made and no later call will succeed; why() says it.
    bool copy(const DrmVideoFrame& in, DrmVideoFrame& out);
    // Frees the memory of copies that are not used any more; those still in use go when they are let go of. (While
    // copies are made it is kept for the next ones.)
    void trim();
    // The memory of all copies there are now, in the whole program.
    static int64_t allocatedBytes();
    const char* why() const;
    // Tests: also a software Vulkan device (mesa's lavapipe).
    void allowSoftwareDevice(bool on);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pixelvr
