#include "app/picture_job.hpp"

#include <atomic>
#include <memory>
#include <thread>
#include <utility>

namespace pixelvr {

std::shared_ptr<PictureJob> startPictureDecode(const std::string& path, PictureDecodeOptions opts) {
    auto job = std::make_shared<PictureJob>();
    job->path = path;
    opts.cancel = &job->cancel;
    std::thread([job, path, opts] {
        job->ok = decodePicture(path, opts, job->result);
        job->done.store(true, std::memory_order_release);
    }).detach();
    return job;
}

std::shared_ptr<PictureJob> startPictureTurn(std::shared_ptr<DecodedPicture> pic, int quarterTurnsCw) {
    auto job = std::make_shared<PictureJob>();
    job->isTurn = true;
    std::thread([job, pic = std::move(pic), quarterTurnsCw]() mutable {
        // Turned in place, unless the 2D-to-3D worker still reads these pixels.
        if (pic.use_count() > 1) pic = std::make_shared<DecodedPicture>(*pic);
        std::atomic_thread_fence(std::memory_order_acquire);
        rotateDecodedQuarterTurnsCw(*pic, quarterTurnsCw);
        job->result = std::move(*pic);
        job->ok = !job->result.frames.empty();
        job->done.store(true, std::memory_order_release);
    }).detach();
    return job;
}

}  // namespace pixelvr
