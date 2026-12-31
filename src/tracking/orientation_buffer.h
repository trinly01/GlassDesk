#pragma once

#include "core/math3d.h"

#include <array>
#include <atomic>
#include <cstdint>

namespace glassdesk {

struct OrientationSample {
    int64_t qpcTicks = 0;      // host QueryPerformanceCounter timestamp
    uint64_t deviceNs = 0;     // XREAL device timestamp, nanoseconds
    Quat orientation;          // fused orientation in the fusion earth frame
    Vec3 gyroRadPerSec{};      // calibrated body-frame angular velocity
    // Short-window smoothed velocity for prediction. Extrapolating the raw
    // velocity multiplies sensor noise by the prediction horizon straight
    // into the render pose; smoothing costs a few ms of velocity lag, far
    // below what constant-velocity prediction already tolerates.
    Vec3 gyroSmoothRadPerSec{};
    // Angular acceleration estimated from the smoothed gyro, for the
    // second-order term of pose prediction.
    Vec3 gyroAccelRadPerSec2{};
    Vec3 accelNorm{};            // normalized measured gravity/acceleration direction
};

// Lock-free single-producer/single-consumer hand-off of the newest sample.
// The ring keeps the writer about 250 ms away from the slot being read.
class OrientationBuffer {
public:
    void push(const OrientationSample& sample) {
        const uint64_t index = published_.load(std::memory_order_relaxed);
        slots_[index % slots_.size()] = sample;
        published_.store(index + 1, std::memory_order_release);
    }

    // Returns the newest sample, or false when empty.
    bool latest(OrientationSample& out) const {
        for (int attempt = 0; attempt < 2; ++attempt) {
            const uint64_t published = published_.load(std::memory_order_acquire);
            if (published == 0) {
                return false;
            }
            out = slots_[(published - 1) % slots_.size()];
            // The copy above is not atomic, but it is provably untorn when
            // the writer has not advanced a full ring past it: overwriting
            // the slot being read takes 256 further pushes, a quarter of a
            // second at stream rate. A reader descheduled that long retries
            // once against the newest slot instead of trusting the tear.
            const uint64_t after = published_.load(std::memory_order_acquire);
            if (after - published < slots_.size()) {
                return true;
            }
        }
        return false;
    }

private:
    std::array<OrientationSample, 256> slots_{};
    std::atomic<uint64_t> published_{0};
};

} // namespace glassdesk
