#pragma once

#include "core/math3d.h"
#include "tracking/orientation_buffer.h"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace glassdesk {

struct TrackerStats {
    uint64_t sensorPackets = 0;
    uint64_t readTimeouts = 0;
    uint64_t deviceTimestampGaps = 0;
    bool calibrationLoaded = false;
    bool streamStopAcknowledged = false;
};

// Owns the dedicated IMU thread. The render thread never performs HID I/O;
// it only reads published orientation samples. The device stream is always
// stopped when the tracker stops, including on destruction.
class ImuTracker {
public:
    ImuTracker() = default;
    ~ImuTracker();
    ImuTracker(const ImuTracker&) = delete;
    ImuTracker& operator=(const ImuTracker&) = delete;

    // Enumerates the glasses, opens the IMU interface, performs the
    // stop/calibrate/start sequence, and spawns the read thread.
    // Returns false and fills errorMessage on failure. Call at most once.
    bool start(std::string& errorMessage);

    // Signals shutdown. The thread itself performs the stop-stream handshake
    // with a time-bounded acknowledgement drain before closing the device.
    void stop();

    // Re-arms the tracker after its thread died (device loss, USB reset on
    // resume). Joins the finished thread if needed and clears the stop flag
    // so a following start() behaves like the first one. The stale sample
    // buffer is intentionally kept: its timestamps are old enough that the
    // render loop's freshness checks reject it until fresh data flows.
    void resetForRestart() {
        if (thread_.joinable()) {
            thread_.join();
        }
        // The smoothed velocity and acceleration estimates belong to the
        // dead stream: carrying them into the restart would feed prediction
        // a stale velocity for its first tens of milliseconds.
        gyroSmooth_ = Vec3{};
        gyroAccel_ = Vec3{};
        gyroSmoothValid_ = false;
        stopRequested_.store(false, std::memory_order_release);
        lastError_.clear();
        state_.store(State::Starting, std::memory_order_release);
    }

    // Becomes false if the glasses are unplugged while tracking.
    bool isRunning() const { return state_.load(std::memory_order_acquire) == State::Running; }

    const OrientationBuffer& buffer() const { return buffer_; }

    TrackerStats stats() const;

private:
    enum class State { Starting, Running, Stopped };

    void threadMain();

    OrientationBuffer buffer_;
    Vec3 gyroSmooth_{};
    Vec3 gyroAccel_{};
    bool gyroSmoothValid_ = false;
    std::thread thread_;
    std::atomic<State> state_{State::Starting};
    std::atomic_bool stopRequested_{false};
    std::atomic<uint64_t> sensorPackets_{0};
    std::atomic<uint64_t> readTimeouts_{0};
    std::atomic<uint64_t> deviceTimestampGaps_{0};
    std::atomic_bool calibrationLoaded_{false};
    std::atomic_bool stopAcknowledged_{false};
    std::string lastError_;  // written before state_ becomes Stopped
};

// Extracts a 3-float vector following a JSON key such as "gyro_bias" from the
// calibration blob. This is a targeted scanner for the machine-generated XREAL
// calibration format, not a general JSON parser. Returns false when absent.
bool scanCalibrationVector(
    const std::vector<uint8_t>& blob,
    const char* key,
    float out[3]);

} // namespace glassdesk
