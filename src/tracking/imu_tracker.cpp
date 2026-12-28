#include "tracking/imu_tracker.h"

#include "core/protocol.h"
#include "hid/xreal_device.h"
#include "tracking/madgwick.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include <windows.h>

namespace glassdesk {
namespace {

constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
// Residual output below this magnitude while the glasses are still is treated
// as bias error and slowly corrected. ~0.7 degrees/second.
constexpr float kStillnessGyroRadPerSec = 0.012f;
// Time constant in seconds for adaptive bias convergence while still.
constexpr float kBiasLearnSeconds = 4.0f;

int64_t qpcNow() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

} // namespace

ImuTracker::~ImuTracker() {
    stop();
}

bool ImuTracker::start(std::string& errorMessage) {
    if (running_.load(std::memory_order_acquire)) {
        errorMessage = "tracker already running";
        return false;
    }
    stopRequested_.store(false, std::memory_order_release);
    lastError_.clear();
    thread_ = std::thread(&ImuTracker::threadMain, this);

    // Wait briefly for the thread to either start streaming or fail.
    for (int attempt = 0; attempt < 100; ++attempt) {
        if (running_.load(std::memory_order_acquire)) {
            return true;
        }
        if (!lastError_.empty()) {
            break;
        }
        if (!thread_.joinable()) {
            break;
        }
        Sleep(20);
    }

    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    errorMessage = lastError_.empty() ? "tracker failed to start" : lastError_;
    return false;
}

void ImuTracker::stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
}

TrackerStats ImuTracker::stats() const {
    TrackerStats result;
    result.sensorPackets = statSensor_.load(std::memory_order_relaxed);
    result.otherPackets = statOther_.load(std::memory_order_relaxed);
    result.readTimeouts = statTimeouts_.load(std::memory_order_relaxed);
    result.parseFailures = statParseFailures_.load(std::memory_order_relaxed);
    result.deviceTimestampGaps = statDeviceGaps_.load(std::memory_order_relaxed);
    result.calibrationLoaded = calibrationLoaded_.load(std::memory_order_relaxed);
    result.streamStopAcknowledged = stopAcked_.load(std::memory_order_relaxed);
    result.lastError = lastError_;
    return result;
}

void ImuTracker::threadMain() {
    try {
        const std::vector<HidDeviceInfo> devices = enumerateHidDevices();
        const XrealHidTopology topology = findXrealAir2Pro(devices);
        if (!topology.imu) {
            lastError_ = "XREAL Air 2 Pro IMU interface not found";
            return;
        }

        XrealImuChannel channel(*topology.imu);

        // Initial stop is best-effort: the device may not be streaming at all.
        try {
            const uint8_t stopPayload = 0x00;
            channel.runCommand(
                kImuCommandStreamControl,
                std::span<const uint8_t>(&stopPayload, 1),
                300);
        } catch (...) {
            // A timeout here simply means there was nothing to acknowledge.
        }

        // Factory calibration: seeds gyro bias correction. Adaptive refinement
        // handles thermal drift on top of this baseline.
        Vec3 biasCorrection{};
        try {
            const std::vector<uint8_t> blob = channel.readCalibrationBlob(500);
            float gyroBias[3] = {};
            if (scanCalibrationVector(blob, "gyro_bias", gyroBias)) {
                // Convert the reference-driver bias signs into correction space:
                // output = base - correction, where base is the remapped raw value.
                biasCorrection = {gyroBias[0], -gyroBias[1], -gyroBias[2]};
                calibrationLoaded_.store(true, std::memory_order_relaxed);
            }
        } catch (...) {
            // Calibration is beneficial but not required; continue without it.
        }

        {
            const uint8_t startPayload = 0x01;
            channel.runCommand(
                kImuCommandStreamControl,
                std::span<const uint8_t>(&startPayload, 1),
                500);
        }

        running_.store(true, std::memory_order_release);

        MadgwickFilter fusion(0.5f);
        uint64_t previousDeviceNs = 0;
        bool havePrevious = false;
        std::vector<uint8_t> report;

        while (!stopRequested_.load(std::memory_order_acquire)) {
            if (!channel.readReport(report, 250)) {
                statTimeouts_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            const int64_t hostTicks = qpcNow();

            ImuSensorSample sample;
            if (!parseImuSensorReport(report, sample)) {
                // Command acknowledgements and other traffic are expected.
                statOther_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            statSensor_.fetch_add(1, std::memory_order_relaxed);

            // Device timestamps are nanoseconds; validated mean delta was
            // ~1,000,002 raw units per ~1 ms sample interval.
            float dt = 0.001f;
            if (havePrevious) {
                if (sample.timestampRaw > previousDeviceNs) {
                    const uint64_t delta = sample.timestampRaw - previousDeviceNs;
                    dt = static_cast<float>(delta) * 1e-9f;
                    if (delta < 500000 || delta > 2500000) {
                        statDeviceGaps_.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    dt = 0.001f;
                }
            }
            dt = std::clamp(dt, 0.0001f, 0.01f);
            previousDeviceNs = sample.timestampRaw;
            havePrevious = true;

            // Axis remapping verified against ar-drivers-rs nreal_air.rs:
            // out.x = -rawX, out.y = +rawZ, out.z = +rawY (bias merged below).
            Vec3 gyroBase{
                -sample.gyroScaled[0] * kDegToRad,
                sample.gyroScaled[2] * kDegToRad,
                sample.gyroScaled[1] * kDegToRad};
            const Vec3 gyro = gyroBase - biasCorrection;

            // Adaptive bias: while output is nearly zero the glasses are still,
            // so any residual mean is bias error. Converges slowly and only
            // during stillness, so it cannot fight real motion.
            if (gyro.length() < kStillnessGyroRadPerSec) {
                const float alpha = std::clamp(dt / kBiasLearnSeconds, 0.0f, 0.01f);
                biasCorrection = biasCorrection + gyro * alpha;
            }

            Vec3 accel{
                -sample.accelScaled[0] * 9.81f,
                sample.accelScaled[2] * 9.81f,
                sample.accelScaled[1] * 9.81f};

            if (accel.length() > 1e-3f) {
                fusion.update(gyro, accel, dt);
            } else {
                fusion.integrateOnly(gyro, dt);
            }

            OrientationSample out;
            out.qpcTicks = hostTicks;
            const float accelLenForDiag = accel.length();
            if (accelLenForDiag > 1e-6f) {
                out.accelNorm = accel * (1.0f / accelLenForDiag);
            }
            out.deviceNs = sample.timestampRaw;
            out.orientation = fusion.orientation();
            out.gyroRadPerSec = gyro;
            buffer_.push(out);
        }

        // Reliable stop: the acknowledgement drain is time-bounded and sensor
        // packets do not consume the command budget inside runCommand.
        try {
            const uint8_t stopPayload = 0x00;
            channel.runCommand(
                kImuCommandStreamControl,
                std::span<const uint8_t>(&stopPayload, 1),
                600);
            stopAcked_.store(true, std::memory_order_relaxed);
        } catch (...) {
            stopAcked_.store(false, std::memory_order_relaxed);
        }
    } catch (const std::exception& error) {
        lastError_ = error.what();
    } catch (...) {
        lastError_ = "unknown tracker failure";
    }
    running_.store(false, std::memory_order_release);
}

bool scanCalibrationVector(
    const std::vector<uint8_t>& blob,
    const char* key,
    float out[3]) {
    const std::string text(reinterpret_cast<const char*>(blob.data()), blob.size());
    const std::string needle = std::string("\"") + key + "\"";
    const size_t keyPos = text.find(needle);
    if (keyPos == std::string::npos) {
        return false;
    }
    const size_t open = text.find('[', keyPos + needle.size());
    if (open == std::string::npos || open - keyPos > 64) {
        return false;
    }

    size_t cursor = open + 1;
    for (int component = 0; component < 3; ++component) {
        while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t')) {
            ++cursor;
        }
        char* end = nullptr;
        const float value = std::strtof(text.c_str() + cursor, &end);
        if (end == text.c_str() + cursor) {
            return false;
        }
        out[component] = value;
        cursor = static_cast<size_t>(end - text.c_str());
        if (component < 2) {
            const size_t comma = text.find(',', cursor);
            if (comma == std::string::npos || comma - cursor > 32) {
                return false;
            }
            cursor = comma + 1;
        }
    }
    return true;
}

} // namespace glassdesk
