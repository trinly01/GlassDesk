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
    // The moving tier is the only path that can absorb sustained rotation
    // (a vehicle curve reads as a small constant residual for minutes), so
    // it learns slowly: corruption accumulates at a fifth of the old rate
    // while legitimate slow bias drift still converges between still
    // periods.
    static constexpr float kMovingWeight = 0.008f;
    // Peak-to-peak excursion per axis above which a window is dynamic, not
    // still-ish: its median is contaminated by asymmetric motion and must
    // teach the estimator nothing. Range is used instead of variance
    // because it is robust to the vibration spikes that defeated the
    // earlier spread test; 0.75 rad/s (~43 deg/s p-p) sits far above hand
    // vibration yet below deliberate head motion.
    static constexpr float kDynamicRange = 0.75f;

    static float median(float* values, int count) {
        float* mid = values + count / 2;
        std::nth_element(values, mid, values + count);
        return *mid;
    }

    void learnWindow() {
        // Dynamic-window gate: reject windows with real motion excursion
        // before the median is even computed. This is the variance-gate
        // role from the IMU-calibration literature, expressed as range so
        // single-sample vibration spikes cannot fail it.
        float lo[3] = {xs_[0], ys_[0], zs_[0]};
        float hi[3] = {xs_[0], ys_[0], zs_[0]};
        for (int i = 1; i < count_; ++i) {
            lo[0] = std::min(lo[0], xs_[i]);
            hi[0] = std::max(hi[0], xs_[i]);
            lo[1] = std::min(lo[1], ys_[i]);
            hi[1] = std::max(hi[1], ys_[i]);
            lo[2] = std::min(lo[2], zs_[i]);
            hi[2] = std::max(hi[2], zs_[i]);
        }
        if (hi[0] - lo[0] > kDynamicRange || hi[1] - lo[1] > kDynamicRange ||
            hi[2] - lo[2] > kDynamicRange) {
            return;
        }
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
