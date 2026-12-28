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
    Vec3 accelNorm{};            // normalized measured gravity/acceleration direction
    uint64_t sequence = 0;
};

// Lock-free single-producer/single-consumer ring of orientation samples.
// The IMU thread writes; the render thread reads the newest sample or
// interpolates/extrapolates near a target time. Capacity covers roughly
// half a second at ~1 kHz.
class OrientationBuffer {
public:
    static constexpr size_t kCapacity = 1024;

    void push(const OrientationSample& sample) {
        const uint64_t index = writeIndex_.fetch_add(1, std::memory_order_relaxed);
        slots_[index % kCapacity] = sample;
        slots_[index % kCapacity].sequence = index;
        // Release ordering makes the slot contents visible before the index.
        publishedIndex_.store(index + 1, std::memory_order_release);
    }

    // Returns the newest sample, or false when empty.
    bool latest(OrientationSample& out) const {
        const uint64_t published = publishedIndex_.load(std::memory_order_acquire);
        if (published == 0) {
            return false;
        }
        out = slots_[(published - 1) % kCapacity];
        return true;
    }

    // Finds the sample closest to, but not after, the target QPC time.
    // Falls back to the newest sample when the target is newer than everything.
    bool sampleAtOrBefore(int64_t targetQpc, OrientationSample& out) const {
        const uint64_t published = publishedIndex_.load(std::memory_order_acquire);
        if (published == 0) {
            return false;
        }

        OrientationSample newest = slots_[(published - 1) % kCapacity];
        if (targetQpc >= newest.qpcTicks) {
            out = newest;
            return true;
        }

        // Scan backward a limited window; samples arrive at ~1 kHz so the
        // newest 64 entries cover ~64 ms, far beyond a frame interval.
        const uint64_t scanCount = published < 64 ? published : 64;
        for (uint64_t i = 1; i < scanCount; ++i) {
            const OrientationSample& candidate = slots_[(published - 1 - i) % kCapacity];
            if (candidate.qpcTicks <= targetQpc) {
                out = candidate;
                return true;
            }
        }
        out = slots_[(published - scanCount) % kCapacity];
        return true;
    }

    uint64_t publishedCount() const {
        return publishedIndex_.load(std::memory_order_acquire);
    }

private:
    std::array<OrientationSample, kCapacity> slots_{};
    std::atomic<uint64_t> writeIndex_{0};
    std::atomic<uint64_t> publishedIndex_{0};
};

} // namespace glassdesk
