// Letting go of the composition layers' swapchains (retired_swapchains.hpp). In a file of its own: slide_change_test
// runs it with a stand-in for the runtime.
#include "xr/xr_context.hpp"

#include <algorithm>

namespace pixelvr {

void XrContext::destroyLayerSwapchain(ViewSwapchain& sc) {
    if (sc.handle != XR_NULL_HANDLE) retiredSwapchains_.retire(sc.handle);  // (destroyed in layerFrameEnded)
    sc = ViewSwapchain{};
}

void XrContext::layerFrameEnded() {
    retiredSwapchains_.frameEnded([this](XrSwapchain sc) {
        xrDestroySwapchain(sc);
        layerSwapchains_.erase(std::remove(layerSwapchains_.begin(), layerSwapchains_.end(), sc), layerSwapchains_.end());
    });
}

}  // namespace pixelvr
