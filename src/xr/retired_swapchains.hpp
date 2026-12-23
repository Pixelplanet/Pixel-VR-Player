#pragma once
// Swapchains the app has replaced or dropped, destroyed only a few frames later. The compositor is another
// process and still shows the last submitted frame while the app draws the next one: a screen's image that is
// destroyed in the very frame that makes its successor (a slide of another shape, 2D to 3D switching in) may
// give its memory away while it is on show.
// One owner, one thread (the frame thread), no OpenXR call of its own.

#include <algorithm>
#include <cstddef>
#include <vector>

namespace pixelvr {

template <class Handle>
class RetiredSwapchains {
public:
    // Submitted frames without the swapchain before it goes (~90 ms at 90 Hz; the compositor is 1 to 3 behind).
    static constexpr int kKeepFrames = 8;

    void retire(Handle h) { list_.push_back({h, 0}); }

    // After every frame the runtime accepted: destroy(handle) for those that are due.
    template <class Destroy>
    void frameEnded(Destroy&& destroy) {
        for (Entry& e : list_) {
            if (++e.frames >= kKeepFrames) destroy(e.handle);
        }
        list_.erase(std::remove_if(list_.begin(), list_.end(), [](const Entry& e) { return e.frames >= kKeepFrames; }),
                    list_.end());
    }

    std::size_t size() const { return list_.size(); }

private:
    struct Entry {
        Handle handle;
        int frames;
    };
    std::vector<Entry> list_;
};

} // namespace pixelvr
