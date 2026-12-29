#pragma once

#include "core/math3d.h"

#include <algorithm>
#include <cmath>

namespace glassdesk {

// Converts a fused orientation to the renderer's left-handed frame
// (x right, y up, z forward).
//
// The sensor frame is x right, y up, z backward and the fusion earth frame is
// z up. The first step makes the earth frame y up. Mirroring z then flips
// handedness, which negates the x and y components of the quaternion.
inline Quat renderFromFusion(const Quat& fused) {
    constexpr float kHalfSqrt2 = 0.70710678f;
    const Quat q = Quat{kHalfSqrt2, -kHalfSqrt2, 0, 0} * fused;
    return Quat{q.w, -q.x, -q.y, q.z}.normalized();
}

// Reference pose for recentering: the heading and pitch of the current view.
// Roll is left out so panels stay level with gravity even if the head was
// tilted when recentering.
inline Quat recenterReference(const Quat& render) {
    const Vec3 forward = render.rotate({0, 0, 1});
    const float yaw = std::atan2(forward.x, forward.z);
    const float pitch = -std::asin(std::clamp(forward.y, -1.0f, 1.0f));
    return Quat::fromAxisAngle({0, 1, 0}, yaw) * Quat::fromAxisAngle({1, 0, 0}, pitch);
}

} // namespace glassdesk
