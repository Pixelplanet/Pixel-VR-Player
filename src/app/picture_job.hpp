#pragma once
// A picture decode (or an in-place turn of a decoded picture) running on its own thread. The frame thread
// never waits for it: it asks done() each frame and takes the result. A job that is no longer wanted is
// cancelled (its flag is read between steps) and simply dropped: the thread finishes on its own and frees
// what it holds (a network read cannot always be interrupted, so it is never joined).

#include "media/picture_decoder.hpp"

#include <atomic>
#include <memory>
#include <string>

namespace pixelvr {

struct PictureJob {
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    // Valid once done(): the decoded picture (decode job) or the turned one (turn job).
    bool ok = false;
    DecodedPicture result;
    std::string path;      // what was asked for (decode job)
    int quarterTurns = 0;  // the user's turns the picture was decoded with / turned by
    bool isTurn = false;

    bool finished() const { return done.load(std::memory_order_acquire); }
};

// Loads and decodes `path` (local, vault or network) with `opts` (opts.cancel is set to the job's flag).
std::shared_ptr<PictureJob> startPictureDecode(const std::string& path, PictureDecodeOptions opts);
// Turns an already decoded picture by quarter turns clockwise (moves the picture into the job; the result
// carries it back).
std::shared_ptr<PictureJob> startPictureTurn(std::shared_ptr<DecodedPicture> pic, int quarterTurnsCw);

}  // namespace pixelvr
