#include "app/picture_job.hpp"

#include <thread>

namespace pixelvr {

std::shared_ptr<PictureJob> startPictureDecode(const std::string& path, PictureDecodeOptions opts) {
    auto job = std::make_shared<PictureJob>();
    job->path = path;
    job->quarterTurns = opts.extraQuarterTurnsCw;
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
    job->quarterTurns = quarterTurnsCw;
    std::thread([job, pic, quarterTurnsCw] {
        rotateDecodedQuarterTurnsCw(*pic, quarterTurnsCw);
        job->result = std::move(*pic);
        job->ok = !job->result.frames.empty();
        job->done.store(true, std::memory_order_release);
    }).detach();
    return job;
}

}  // namespace pixelvr
