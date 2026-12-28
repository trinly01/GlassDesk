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
    uint64_t otherPackets = 0;
    uint64_t readTimeouts = 0;
    uint64_t parseFailures = 0;
    uint64_t deviceTimestampGaps = 0;
    bool calibrationLoaded = false;
    bool streamStopAcknowledged = false;
    std::string lastError;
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
    // Returns false and fills errorMessage on failure.
    bool start(std::string& errorMessage);

    // Signals shutdown. The thread itself performs the stop-stream handshake
    // with a time-bounded acknowledgement drain before closing the device.
    void stop();

    bool isRunning() const { return running_.load(std::memory_order_acquire); }

    const OrientationBuffer& buffer() const { return buffer_; }

    TrackerStats stats() const;

private:
    void threadMain();

    OrientationBuffer buffer_;
    std::thread thread_;
    std::atomic_bool stopRequested_{false};
    std::atomic_bool running_{false};
    mutable std::atomic<uint64_t> statSensor_{0};
    mutable std::atomic<uint64_t> statOther_{0};
    mutable std::atomic<uint64_t> statTimeouts_{0};
    mutable std::atomic<uint64_t> statParseFailures_{0};
    mutable std::atomic<uint64_t> statDeviceGaps_{0};
    std::atomic_bool calibrationLoaded_{false};
    std::atomic_bool stopAcked_{false};
    std::string lastError_;
};

// Extracts a 3-float vector following a JSON key such as "gyro_bias" from the
// calibration blob. This is a targeted scanner for the machine-generated XREAL
// calibration format, not a general JSON parser. Returns false when absent.
bool scanCalibrationVector(
    const std::vector<uint8_t>& blob,
    const char* key,
    float out[3]);

} // namespace glassdesk
