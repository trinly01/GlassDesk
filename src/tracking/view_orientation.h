#pragma once

#include "core/math3d.h"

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

// Reference pose for recentering: the full current orientation, roll included.
//
// Copying roll lets constant sensor errors cancel out of the relative view:
// accelerometer bias and any misalignment between the IMU and the display
// panels are fixed sensor-frame rotations, so they are present in both the
// reference and every later pose and subtract away. Forcing gravity level
// here instead would bake any such error permanently into the horizon with
// no way for the wearer to correct it; copying the glasses' own angle means
// recentering with the head held naturally level gives a level horizon.
inline Quat recenterReference(const Quat& render) {
    return render;
}

} // namespace glassdesk
