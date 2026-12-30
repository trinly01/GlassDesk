#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace glassdesk {

// Works out from presentation statistics when each frame reached the display,
// then schedules the next head-pose sample as late as is safe before the
// vertical blank. A missed frame widens the margin by a millisecond and steady
// presentation slowly restores it, so a busy system settles at the smallest
// margin that works. All times are QueryPerformanceCounter ticks.
class FramePacer {
public:
    void configure(int64_t ticksPerSecond, uint32_t refreshHz, int64_t marginTicks) {
        *this = {};
        period_ = ticksPerSecond / (refreshHz > 1 ? refreshHz : 60);
        margin_ = minMargin_ = marginTicks;
        step_ = ticksPerSecond / 1000;
        latency_ = period_;
    }

    // The frame `presentId` was rendered from a pose sampled at `latchTime`.
    void onPresent(uint32_t presentId, int64_t latchTime) {
        latches_[presentId % latches_.size()] = {presentId, latchTime};
    }

    // syncTime/syncRefresh: the latest vertical blank and its counter.
    // presentId/presentRefresh: the last displayed frame and its blank.
    void onStatistics(
        int64_t syncTime, uint32_t syncRefresh, uint32_t presentId, uint32_t presentRefresh) {
        syncTime_ = syncTime;
        if (presentId == presentId_) {
            return;
        }
        presentId_ = presentId;

        const Latch& latch = latches_[presentId % latches_.size()];
        if (latch.presentId != presentId || latch.time == 0) {
            return;
        }
        const int64_t shown =
            syncTime - static_cast<int32_t>(syncRefresh - presentRefresh) * period_;
        const int64_t lateness = shown - latch.time;
        latency_ += (lateness - latency_) / 8;

        // A frame displayed more than one blank interval after its pose was
        // sampled missed its intended blank. This per-frame measure stays
        // correct when presents are sparse, e.g. while idle frames skip
        // rendering entirely; counting blank-arithmetic across presents would
        // report hundreds of phantom misses there. The first few frames after
        // configuration are exempt: without blank timing information their
        // poses are sampled at arbitrary phases and would only inflate the
        // margin, which then takes seconds of steady rendering to decay.
        ++framesSeen_;
        if (lateness > period_) {
            // Warmup covers shader compilation and the first capture copies:
            // those frames are slow for reasons that say nothing about steady
            // state, and a margin inflated there takes seconds to decay.
            if (framesSeen_ > 40) {
                ++missed_;
                margin_ = std::min(margin_ + step_, period_);
            }
        } else {
            margin_ = std::max(margin_ - step_ / 256, minMargin_);
        }
    }

    // When to sample the pose for the next frame. Never in the past.
    int64_t latchTime(int64_t now) const {
        if (syncTime_ == 0) {
            return now;
        }
        const int64_t sincePrevious = (now - syncTime_) % period_;
        const int64_t target = now - sincePrevious + period_ - margin_;
        return target > now ? target : now;
    }

    // Smoothed time from sampling the pose to the frame reaching the display.
    int64_t latency() const { return latency_; }
    int64_t margin() const { return margin_; }
    uint32_t missedFrames() const { return missed_; }

private:
    struct Latch {
        uint32_t presentId = 0;
        int64_t time = 0;
    };

    std::array<Latch, 16> latches_{};
    int64_t period_ = 0;
    int64_t minMargin_ = 0;
    int64_t margin_ = 0;
    int64_t step_ = 0;
    int64_t latency_ = 0;
    int64_t syncTime_ = 0;
    uint32_t presentId_ = 0;
    uint32_t framesSeen_ = 0;
    uint32_t missed_ = 0;
};

} // namespace glassdesk
