#pragma once

#include "core/math3d.h"

#include <algorithm>

namespace glassdesk {

// Tracks residual gyro bias from one-second windows of steady readings.
//
// A plain low-rate threshold would learn slow head turns as bias and cancel
// them. The spread within a window separates the cases: about 0.6 deg/s
// peak-to-peak on a desk, and above 1.3 deg/s when worn, even sitting still.
class GyroBiasEstimator {
public:
    explicit GyroBiasEstimator(const Vec3& initial = {}) : bias_(initial) {}

    // Returns the bias-corrected angular velocity.
    Vec3 correct(const Vec3& gyro, float dt) {
        if (elapsed_ == 0.0f) {
            min_ = max_ = gyro;
        }
        min_ = {std::min(min_.x, gyro.x), std::min(min_.y, gyro.y), std::min(min_.z, gyro.z)};
        max_ = {std::max(max_.x, gyro.x), std::max(max_.y, gyro.y), std::max(max_.z, gyro.z)};
        sum_ = sum_ + gyro * dt;
        elapsed_ += dt;

        if (elapsed_ >= kWindowSeconds) {
            const Vec3 spread = max_ - min_;
            const float peak = std::max({spread.x, spread.y, spread.z});
            const Vec3 residual = sum_ * (1.0f / elapsed_) - bias_;
            if (residual.length() < kMaxResidual && peak < kWornSpread) {
                bias_ = bias_ + residual * (peak < kRestSpread ? kRestWeight : kWornWeight);
            }
            sum_ = {};
            elapsed_ = 0.0f;
        }
        return gyro - bias_;
    }

    Vec3 bias() const { return bias_; }

private:
    static constexpr float kDeg = 3.14159265f / 180.0f;
    static constexpr float kWindowSeconds = 1.0f;
    static constexpr float kRestSpread = 1.0f * kDeg;
    static constexpr float kWornSpread = 4.0f * kDeg;
    static constexpr float kMaxResidual = 2.0f * kDeg;
    static constexpr float kRestWeight = 0.5f;
    static constexpr float kWornWeight = 0.03f;

    Vec3 bias_;
    Vec3 min_{}, max_{}, sum_{};
    float elapsed_ = 0.0f;
};

} // namespace glassdesk
