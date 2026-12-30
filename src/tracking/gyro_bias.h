#pragma once

#include "core/math3d.h"

#include <algorithm>

namespace glassdesk {

// Tracks residual gyro bias from one-second windows of steady readings.
//
// The window statistic is the per-axis median, which is what makes correction
// possible at all: vibration ring-down and head tremor are oscillatory, so
// they move the mean but barely move the median, while bias shifts every
// sample alike. The earlier mean-and-peak-spread design never engaged on real
// data because a single vibration spike failed the spread test for the whole
// window.
//
// A small median means the head is genuinely still (real rotation adds to
// every sample alike), so the residual is trusted and learned fast. A large
// median is ambiguous — unconverged bias or real rotation — so it is learned
// slowly: constant rotation never survives long enough to be absorbed, while
// bias does.
class GyroBiasEstimator {
public:
    explicit GyroBiasEstimator(const Vec3& initial = {}) : bias_(initial) {}

    // Returns the bias-corrected angular velocity.
    Vec3 correct(const Vec3& gyro, float dt) {
        if (count_ < kMaxWindowSamples) {
            xs_[count_] = gyro.x;
            ys_[count_] = gyro.y;
            zs_[count_] = gyro.z;
            ++count_;
        }
        elapsed_ += dt;

        if (elapsed_ >= kWindowSeconds || count_ == kMaxWindowSamples) {
            if (count_ >= kMinWindowSamples) {
                learnWindow();
            }
            count_ = 0;
            elapsed_ = 0.0f;
        }
        return gyro - bias_;
    }

    Vec3 bias() const { return bias_; }

private:
    static constexpr float kDeg = 3.14159265f / 180.0f;
    static constexpr float kWindowSeconds = 1.0f;
    // IMU rate is 1 kHz; the buffer must absorb jitter in either direction.
    static constexpr int kMaxWindowSamples = 1600;
    static constexpr int kMinWindowSamples = 100;
    // Below this residual magnitude the head is still for practical purposes:
    // sustained intentional rotation under 0.15 deg/s is imperceptible.
    static constexpr float kStillResidual = 0.15f * kDeg;
    // Residuals above 1 deg/s are almost always real rotation — cautious tier.
    static constexpr float kRotateResidual = 1.0f * kDeg;
    static constexpr float kMaxResidual = 3.0f * kDeg;
    static constexpr float kStillWeight = 0.5f;
    // Bootstrap: factory calibration leaves small residuals that must converge
    // in tens of seconds, not minutes. Any rotation absorbed here is unlearned
    // quickly by the still tier once the motion stops.
    static constexpr float kBootstrapWeight = 0.1f;
    static constexpr float kMovingWeight = 0.02f;

    static float median(float* values, int count) {
        float* mid = values + count / 2;
        std::nth_element(values, mid, values + count);
        return *mid;
    }

    void learnWindow() {
        float xcopy[kMaxWindowSamples], ycopy[kMaxWindowSamples], zcopy[kMaxWindowSamples];
        std::copy(xs_, xs_ + count_, xcopy);
        std::copy(ys_, ys_ + count_, ycopy);
        std::copy(zs_, zs_ + count_, zcopy);
        const Vec3 med{
            median(xcopy, count_),
            median(ycopy, count_),
            median(zcopy, count_)};
        const Vec3 residual = med - bias_;
        const float magnitude = residual.length();
        if (magnitude >= kMaxResidual) {
            return;
        }
        const float weight = magnitude < kStillResidual ? kStillWeight
            : magnitude < kRotateResidual              ? kBootstrapWeight
                                                       : kMovingWeight;
        bias_ = bias_ + residual * weight;
    }

    Vec3 bias_;
    float xs_[kMaxWindowSamples] = {};
    float ys_[kMaxWindowSamples] = {};
    float zs_[kMaxWindowSamples] = {};
    int count_ = 0;
    float elapsed_ = 0.0f;
};

} // namespace glassdesk
