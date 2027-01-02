#include "tracking/imu_tracker.h"

#include "core/protocol.h"
#include "hid/xreal_device.h"
#include "tracking/gyro_bias.h"
#include "tracking/madgwick.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <span>
#include <stdexcept>

#include <windows.h>
#include <avrt.h>

namespace glassdesk {
namespace {

constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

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
    thread_ = std::thread(&ImuTracker::threadMain, this);
    // Every startup command has its own timeout, so this wait is bounded.
    state_.wait(State::Starting);
    if (isRunning()) {
        return true;
    }
    thread_.join();
    errorMessage = lastError_;
    return false;
}

void ImuTracker::stop() {
    stopRequested_.store(true, std::memory_order_relaxed);
    if (thread_.joinable()) {
        thread_.join();
    }
}

TrackerStats ImuTracker::stats() const {
    return {
        sensorPackets_.load(std::memory_order_relaxed),
        readTimeouts_.load(std::memory_order_relaxed),
        deviceTimestampGaps_.load(std::memory_order_relaxed),
        calibrationLoaded_.load(std::memory_order_relaxed),
        stopAcknowledged_.load(std::memory_order_relaxed)};
}

void ImuTracker::threadMain() {
    HANDLE mmcssTask = nullptr;
    try {
        const std::vector<HidDeviceInfo> devices = enumerateHidDevices();
        const XrealHidTopology topology = findXrealAir2Pro(devices);
        if (!topology.imu) {
            throw std::runtime_error("XREAL Air 2 Pro IMU interface not found");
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
        // handles thermal drift on top of this baseline. The accelerometer bias
        // matters just as much: a small uncorrected offset tilts the measured
        // gravity vector, and the level of every panel with it.
        Vec3 biasCorrection{};
        Vec3 accelBiasCorrection{};
        try {
            const std::vector<uint8_t> blob = channel.readCalibrationBlob(500);
            float gyroBias[3] = {};
            if (scanCalibrationVector(blob, "gyro_bias", gyroBias)) {
                // Convert the reference-driver bias signs into correction space:
                // output = base - correction, where base is the remapped raw value.
                biasCorrection = {gyroBias[0], -gyroBias[1], -gyroBias[2]};
                calibrationLoaded_.store(true, std::memory_order_relaxed);
                printf(
                    "calibration: gyro bias %.4f %.4f %.4f (driver units)\n",
                    static_cast<double>(gyroBias[0]),
                    static_cast<double>(gyroBias[1]),
                    static_cast<double>(gyroBias[2]));
            }
            float accelBias[3] = {};
            if (scanCalibrationVector(blob, "accel_bias", accelBias)) {
                accelBiasCorrection = {accelBias[0], -accelBias[1], -accelBias[2]};
                printf(
                    "calibration: accel bias %.4f %.4f %.4f m/s^2\n",
                    static_cast<double>(accelBias[0]),
                    static_cast<double>(accelBias[1]),
                    static_cast<double>(accelBias[2]));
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

        state_.store(State::Running, std::memory_order_release);
        state_.notify_all();

        // Stale samples feed directly into head-pose error, and each one takes
        // microseconds to process. MMCSS "Pro Audio" gives the dynamic
        // scheduler boost this thread needs without the fixed-priority
        // inversion TIME_CRITICAL risks: at priority 15 the thread can starve
        // the very kernel and USB threads that deliver its reports, which
        // increases the jitter it exists to prevent.
        DWORD mmcssTaskIndex = 0;
        mmcssTask = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssTaskIndex);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        MadgwickFilter fusion(0.5f);
        GyroBiasEstimator biasEstimator(biasCorrection);
        uint64_t previousDeviceNs = 0;
        bool havePrevious = false;

        while (!stopRequested_.load(std::memory_order_acquire)) {
            std::span<const uint8_t> report = channel.readReport(250);
            if (report.empty()) {
                readTimeouts_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            // Integrate this report and any backlog queued behind it in one
            // burst, publishing only the final state. The HID driver hands
            // out queued reports oldest-first, so after a scheduling stall
            // the intermediate poses are already stale when read; stamping
            // and publishing them as fresh would defeat both the render
            // loop's freshness gate and its prediction horizon. Integration
            // itself must still consume every report - orientation is
            // cumulative. Once the queue is drained the newest report is at
            // most one sample interval old, so the burst-end timestamp is
            // honest for it.
            OrientationSample out;
            bool haveSample = false;
            int drained = 0;
            for (;;) {
            ImuSensorSample sample;
            if (!parseImuSensorReport(report, sample)) {
                // Command acknowledgements and other traffic are expected.
            } else {
            sensorPackets_.fetch_add(1, std::memory_order_relaxed);

            // Device timestamps are nanoseconds; validated mean delta was
            // ~1,000,002 raw units per ~1 ms sample interval.
            float dt = 0.001f;
            if (havePrevious) {
                if (sample.timestampRaw > previousDeviceNs) {
                    const uint64_t delta = sample.timestampRaw - previousDeviceNs;
                    dt = static_cast<float>(delta) * 1e-9f;
                    if (delta < 500000 || delta > 2500000) {
                        deviceTimestampGaps_.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    // Reordered or duplicated device timestamp: the true
                    // elapsed time is unknowable, so integrate the minimum
                    // step rather than fabricating a millisecond of
                    // rotation, and count the anomaly.
                    deviceTimestampGaps_.fetch_add(1, std::memory_order_relaxed);
                    dt = 0.0001f;
                }
            }
            // Bound the total so a pathological timestamp cannot integrate
            // unbounded rotation; sub-stepping below preserves whatever
            // remains instead of clamping real elapsed time away.
            dt = std::clamp(dt, 0.0001f, 0.1f);
            previousDeviceNs = sample.timestampRaw;
            havePrevious = true;

            // Axis remapping verified against ar-drivers-rs nreal_air.rs:
            // out.x = -rawX, out.y = +rawZ, out.z = +rawY (bias merged below).
            Vec3 gyroBase{
                -sample.gyroScaled[0] * kDegToRad,
                sample.gyroScaled[2] * kDegToRad,
                sample.gyroScaled[1] * kDegToRad};
            const Vec3 gyro = biasEstimator.correct(gyroBase, dt);

            Vec3 accel{
                -sample.accelScaled[0] * 9.81f - accelBiasCorrection.x,
                sample.accelScaled[2] * 9.81f - accelBiasCorrection.y,
                sample.accelScaled[1] * 9.81f - accelBiasCorrection.z};

            // First-order quaternion propagation is only accurate for small
            // steps, so long intervals integrate in ~20 ms chunks. This
            // preserves the full elapsed rotation that a hard clamp would
            // silently discard, and each chunk re-evaluates the gravity
            // feedback against the evolving orientation - strictly more
            // accurate than one large step.
            float fusionDt = dt;
            while (fusionDt > 1e-6f) {
                const float step = std::min(fusionDt, 0.02f);
                fusion.update(gyro, accel, step);
                fusionDt -= step;
            }

            // Exponential velocity estimate for prediction, time constant
            // 5 ms: noise variance shrinks several-fold while velocity
            // changes lag by far less than the prediction horizon tolerates.
            // This signal also drives stillness detection in the render loop.
            const float alpha = 1.0f - std::exp(-dt / 0.005f);
            const Vec3 prevSmooth = gyroSmooth_;
            gyroSmooth_ = gyroSmooth_ + (gyro - gyroSmooth_) * alpha;

            // Angular acceleration for the second-order prediction term.
            // Differentiating the already-smoothed velocity and low-passing
            // over ~30 ms keeps the estimate clean at 1 kHz sample rate.
            if (gyroSmoothValid_ && dt > 1e-6f) {
                const Vec3 accelRaw = (gyroSmooth_ - prevSmooth) * (1.0f / dt);
                const float accelAlpha = 1.0f - std::exp(-dt / 0.03f);
                gyroAccel_ = gyroAccel_ + (accelRaw - gyroAccel_) * accelAlpha;
            } else {
                gyroAccel_ = Vec3{};
                gyroSmoothValid_ = true;
            }

            out.accelNorm = accel.normalized();
            out.deviceNs = sample.timestampRaw;
            out.orientation = fusion.orientation();
            out.gyroRadPerSec = gyro;
            out.gyroSmoothRadPerSec = gyroSmooth_;
            out.gyroAccelRadPerSec2 = gyroAccel_;
            haveSample = true;
            }

            // Non-blocking drain step: an empty read costs a cancelled
            // overlapped operation, a couple of microseconds against the
            // millisecond sample budget. When it returns data there is a
            // real backlog and the loop integrates it before publishing.
            // The burst cap is checked BEFORE dequeuing more, never after:
            // a report already read out of the FIFO but left unintegrated
            // would be lost rotation, which orientation cannot recover.
            // The remainder of an over-long backlog is picked up by the
            // next blocking read as usual.
            if (++drained >= 64) {
                break;
            }
            const std::span<const uint8_t> more = channel.readReport(0);
            if (more.empty()) {
                break;
            }
            report = more;
            }
            if (haveSample) {
                out.qpcTicks = qpcNow();
                buffer_.push(out);
            }
        }

        // Reliable stop: the acknowledgement drain is time-bounded and sensor
        // packets do not consume the command budget inside runCommand.
        try {
            const uint8_t stopPayload = 0x00;
            channel.runCommand(
                kImuCommandStreamControl,
                std::span<const uint8_t>(&stopPayload, 1),
                600);
            stopAcknowledged_.store(true, std::memory_order_relaxed);
        } catch (...) {
            // Reported through stats().
        }
    } catch (const std::exception& error) {
        lastError_ = error.what();
    } catch (...) {
        lastError_ = "unknown tracker failure";
    }
    if (mmcssTask != nullptr) {
        AvRevertMmThreadCharacteristics(mmcssTask);
    }
    state_.store(State::Stopped, std::memory_order_release);
    state_.notify_all();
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
