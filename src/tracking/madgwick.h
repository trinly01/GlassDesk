#pragma once

#include "core/math3d.h"

#include <cmath>

namespace glassdesk {

// AHRS orientation filter ported from the modern x-io Technologies Fusion
// library (FusionAhrs.c, IMU-only path without magnetometer), NWU convention.
//
// Why this formulation: the inclination feedback is the geometric cross
// product between measured gravity and predicted gravity directions, which is
// a bounded proportional correction. The original 2010 Madgwick normalized
// gradient descent can enter a constant-rate rotation when its step direction
// is inconsistent, which we observed empirically on the Air 2 Pro (~6 deg/s
// continuous rotation with a stationary device). This formulation cannot do
// that: feedback vanishes as the prediction aligns with measured gravity.
//
// Also includes acceleration rejection: while the device linearly accelerates
// (normal head movement), the accelerometer does not purely measure gravity,
// so large residuals are ignored instead of corrupting pitch/roll.
class MadgwickFilter {
public:
    // gain: proportional feedback strength, 0.5 matches the Fusion default.
    explicit MadgwickFilter(float gain = 0.5f) : gain_(gain) {}

    // gyroRadPerSec: calibrated body-frame angular velocity in radians/second.
    // accel: accelerometer in any consistent unit (normalized internally).
    // dt: seconds since previous sample.
    void update(const Vec3& gyroRadPerSec, const Vec3& accel, float dt) {
        const float qw = orientation_.w;
        const float qx = orientation_.x;
        const float qy = orientation_.y;
        const float qz = orientation_.z;

        // Predicted gravity direction in the sensor frame: third column of the
        // transposed rotation matrix scaled by 0.5 (NWU convention, verbatim
        // from FusionAhrs.c HalfGravity).
        const Vec3 halfGravity{
            qx * qz - qw * qy,
            qy * qz + qw * qx,
            qw * qw - 0.5f + qz * qz};

        Vec3 halfFeedback{0, 0, 0};
        const float accelLen = accel.length();
        if (accelLen > 1e-6f) {
            const Vec3 accelNorm = accel * (1.0f / accelLen);
            const Vec3 cross = accelNorm.cross(halfGravity);
            const float dot = accelNorm.dot(halfGravity);
            Vec3 residual{};
            if (dot > 0.0f) {
                residual = cross;
            } else if (cross.length() > 1e-6f) {
                residual = cross.normalized();
            }

            // Acceleration rejection: ignore correction when the residual is
            // implausibly large for gravity-only measurement, except during
            // startup when fast initial convergence matters more.
            const float residualNormSq = residual.dot(residual);
            const bool reject =
                !startingUp_ && residualNormSq > kAccelerationRejectionThreshold;
            if (!reject) {
                halfFeedback = residual;
            }
        }

        // halfAngularRate = halfGyro + gain * halfFeedback (FusionAhrs.c).
        const Vec3 halfAngularRate{
            gyroRadPerSec.x * 0.5f - gain_ * halfFeedback.x,
            gyroRadPerSec.y * 0.5f - gain_ * halfFeedback.y,
            gyroRadPerSec.z * 0.5f - gain_ * halfFeedback.z};

        // quaternion += q (x) [0, halfAngularRate] * dt  (vector product form).
        // Uses the pre-update quaternion components on the right-hand side.
        const float hx = halfAngularRate.x * dt;
        const float hy = halfAngularRate.y * dt;
        const float hz = halfAngularRate.z * dt;
        Quat q;
        q.w = qw + (-qx * hx - qy * hy - qz * hz);
        q.x = qx + (qw * hx + qy * hz - qz * hy);
        q.y = qy + (qw * hy - qx * hz + qz * hx);
        q.z = qz + (qw * hz + qx * hy - qy * hx);

        orientation_ = q.normalized();

        // Startup window: ~2 seconds of unconditional correction so the filter
        // converges to gravity quickly even from a bad initial orientation.
        startupElapsed_ += dt;
        if (startupElapsed_ > 2.0f) {
            startingUp_ = false;
        }
    }

    // Gyro-only integration used when accelerometer data is invalid.
    void integrateOnly(const Vec3& gyroRadPerSec, float dt) {
        orientation_ = orientation_.integrateGyro(gyroRadPerSec, dt);
    }

    Quat orientation() const { return orientation_; }
    void setOrientation(const Quat& q) { orientation_ = q.normalized(); }
    void setBeta(float beta) { gain_ = beta; }

private:
    // x-io uses a configurable acceleration rejection threshold; 0.5 half-vector
    // units squared is a generous bound that still rejects motion acceleration.
    static constexpr float kAccelerationRejectionThreshold = 0.25f;

    float gain_;
    bool startingUp_ = true;
    float startupElapsed_ = 0.0f;
    Quat orientation_ = Quat::identity();
};

} // namespace glassdesk
