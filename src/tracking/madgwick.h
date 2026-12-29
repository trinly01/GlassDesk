#pragma once

#include "core/math3d.h"

#include <cmath>

namespace glassdesk {

// AHRS orientation filter using the inclination feedback of the x-io
// Technologies Fusion library (IMU-only path, z-up earth frame).
//
// orientation() rotates sensor-frame vectors into the earth frame. The
// accelerometer measures specific force, so it points UP at rest.
class MadgwickFilter {
public:
    // gain: proportional feedback strength, 0.5 matches the Fusion default.
    explicit MadgwickFilter(float gain = 0.5f) : gain_(gain) {}

    // gyroRadPerSec: calibrated body-frame angular velocity in radians/second.
    // accel: specific force in m/s^2.
    // dt: seconds since previous sample.
    void update(const Vec3& gyroRadPerSec, const Vec3& accel, float dt) {
        const float accelLen = accel.length();
        // While the head accelerates, the accelerometer does not measure
        // gravity alone. Gating on magnitude rather than on disagreement with
        // the estimate guarantees a wrong estimate can always recover.
        const bool gravityOnly = std::fabs(accelLen - kGravity) < kGravity * kGravityTolerance;
        if (!gravityOnly) {
            integrateOnly(gyroRadPerSec, dt);
            return;
        }

        const Vec3 up = accel * (1.0f / accelLen);
        if (!seeded_) {
            // Start aligned with gravity instead of slewing there for seconds.
            orientation_ = Quat{1.0f + up.z, up.y, -up.x, 0.0f};
            orientation_ = orientation_.norm() > 1e-3f ? orientation_.normalized() : Quat{0, 1, 0, 0};
            seeded_ = true;
        }

        const Vec3 predictedUp = orientation_.conjugate().rotate({0, 0, 1});
        Vec3 feedback = up.cross(predictedUp);
        if (up.dot(predictedUp) < 0.0f && feedback.length() > 1e-6f) {
            feedback = feedback.normalized();
        }
        integrateOnly(gyroRadPerSec + feedback * gain_, dt);
    }

    void integrateOnly(const Vec3& gyroRadPerSec, float dt) {
        orientation_ = orientation_.integrateGyro(gyroRadPerSec, dt);
    }

    Quat orientation() const { return orientation_; }

private:
    static constexpr float kGravity = 9.81f;
    static constexpr float kGravityTolerance = 0.1f;

    float gain_;
    bool seeded_ = false;
    Quat orientation_ = Quat::identity();
};

} // namespace glassdesk
