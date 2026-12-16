#pragma once

#include <cstdint>
#include <vector>

namespace pixelvr {

struct Depth3DTemporalState {
    std::vector<float> prevDepth;
    std::vector<float> prevLuma;
    float smoothLow = 0.0f;
    float smoothHigh = 1.0f;
    bool hasRange = false;

    bool beginJob(uint64_t jobEpoch, uint64_t currentEpoch) {
        // A dequeued stale job leaves history tagged with the epoch that produced it.
        // The first accepted job in a new epoch clears it before postprocessing.
        if (jobEpoch != currentEpoch) return false;
        if (jobEpoch != epoch_) {
            prevDepth.clear();
            prevLuma.clear();
            smoothLow = 0.0f;
            smoothHigh = 1.0f;
            hasRange = false;
            epoch_ = jobEpoch;
        }
        return true;
    }

private:
    uint64_t epoch_ = 0;
};

} // namespace pixelvr
