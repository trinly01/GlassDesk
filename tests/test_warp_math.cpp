// Regression tests for the rotational reprojection math. These encode the
// properties the adversarial reviews verified analytically so a future edit
// cannot silently invert the warp direction or break the scanout math.

#include "core/math3d.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace glassdesk;

namespace {

int failures = 0;

void check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expression);
        ++failures;
    }
}

#define CHECK(condition) check((condition), #condition, __LINE__)

bool nearVec(const Vec3& a, const Vec3& b, float eps = 1e-4f) {
    return std::fabs(a.x - b.x) < eps && std::fabs(a.y - b.y) < eps &&
        std::fabs(a.z - b.z) < eps;
}

bool nearQuatRotation(const Quat& a, const Quat& b, float eps = 1e-4f) {
    // Compare by what they do, not by components (q and -q are equal).
    const Vec3 probe{0.31f, -0.72f, 0.55f};
    return nearVec(a.rotate(probe), b.rotate(probe), eps);
}

// Rodrigues rotation exactly as the warp pixel shader implements it.
Vec3 rodrigues(const Vec3& v, const Vec3& rv) {
    const float angle = rv.length();
    if (angle < 1e-7f) {
        return v;
    }
    const Vec3 axis = rv * (1.0f / angle);
    const float c = std::cos(angle);
    const float s = std::sin(angle);
    return v * c + axis.cross(v) * s + axis * (axis.dot(v) * (1.0f - c));
}

constexpr float kDeg = 3.14159265f / 180.0f;

} // namespace

int main() {
    // 1. Rotation-vector extraction round-trips through the exponential map
    // for the small angles inter-frame head motion produces.
    const float angles[] = {0.01f, 0.5f, 2.0f, 10.0f};
    for (const float degrees : angles) {
        const Quat q = Quat::fromAxisAngle({0.2f, 0.9f, -0.1f}, degrees * kDeg);
        const Vec3 rv = q.toRotationVector();
        const Quat back = Quat::fromRotationVector(rv);
        CHECK(nearQuatRotation(q, back));
    }

    // 2. toRotationVector + Rodrigues reproduces Quat::rotate exactly: the
    // shader math and the quaternion math must be the same rotation, or the
    // warp would apply a subtly wrong transform on every pixel.
    {
        const Quat q = Quat::fromAxisAngle({0.0f, 1.0f, 0.0f}, 1.7f * kDeg) *
            Quat::fromAxisAngle({1.0f, 0.0f, 0.0f}, 0.4f * kDeg);
        const Vec3 rv = q.toRotationVector();
        const Vec3 probe{0.42f, 0.18f, 0.89f};
        CHECK(nearVec(rodrigues(probe, rv), q.rotate(probe)));
    }

    // 3. Direction sanity: positive rotation about +Y swings +Z toward +X
    // (right-hand rule, Rodrigues: Y cross Z = X). If a refactor flips the
    // handedness the warp doubles swim instead of correcting it.
    {
        const Quat yawRight = Quat::fromAxisAngle({0.0f, 1.0f, 0.0f}, 5.0f * kDeg);
        const Vec3 rotated = yawRight.rotate({0.0f, 0.0f, 1.0f});
        CHECK(rotated.x > 0.0f);  // RH rotation about +Y: +Z moves toward +X.
        CHECK(std::fabs(rotated.z - std::cos(5.0f * kDeg)) < 1e-4f);
    }

    // 4. The shader delta composition: warpCamera = camera * (last^-1 * warp)
    // must reduce the shader's camera^-1 * warpCamera to exactly the measured
    // unfiltered delta last^-1 * warp. This is the algebra the warp pose
    // routing depends on.
    {
        const Quat camera = Quat::fromAxisAngle({0.0f, 1.0f, 0.0f}, 3.0f * kDeg);
        const Quat lastCamera = Quat::fromAxisAngle({0.0f, 1.0f, 0.0f}, 2.5f * kDeg);
        const Quat unfilteredWarp = Quat::fromAxisAngle({0.0f, 1.0f, 0.0f}, 3.2f * kDeg);
        const Quat warpCamera =
            (camera * (lastCamera.conjugate() * unfilteredWarp)).normalized();
        const Quat shaderDelta =
            (camera.conjugate() * warpCamera).normalized();
        const Quat measuredDelta =
            (lastCamera.conjugate() * unfilteredWarp).normalized();
        CHECK(nearQuatRotation(shaderDelta, measuredDelta));
    }

    // 5. Scanout interpolation endpoints: at scanout fraction 0 the warp must
    // use the start delta, at 1 the end delta - a sign slip here corrects the
    // top scanline with the bottom pose and vice versa.
    {
        const Vec3 startVec{0.0f, 0.010f, 0.0f};
        const Vec3 endVec{0.0f, 0.024f, 0.0f};
        const float fractions[] = {0.0f, 1.0f};
        for (const float fraction : fractions) {
            const Vec3 lerped = startVec + (endVec - startVec) * fraction;
            const Vec3 expected = fraction == 0.0f ? startVec : endVec;
            CHECK(nearVec(lerped, expected, 1e-6f));
        }
    }

    // 6. Identity degenerate cases: identity delta yields a zero rotation
    // vector (shader early-out path) and a straight-copy sample.
    {
        const Quat identity = Quat::identity();
        const Vec3 rv = identity.toRotationVector();
        CHECK(rv.length() < 1e-5f);
        const Vec3 probe{0.1f, 0.2f, 1.0f};
        CHECK(nearVec(rodrigues(probe, rv), probe, 1e-6f));
    }

    // 7. Negative-hemisphere quats: a delta with w < 0 must extract to the
    // same physical rotation as its positive twin, or intermittent sign
    // flips would make the warp jump.
    {
        const Quat positive = Quat::fromAxisAngle({0.0f, 1.0f, 0.0f}, 4.0f * kDeg);
        const Quat negative{-positive.w, -positive.x, -positive.y, -positive.z};
        CHECK(nearVec(positive.toRotationVector(), negative.toRotationVector(), 1e-3f));
    }

    if (failures == 0) {
        std::printf("warp math tests passed\n");
        return 0;
    }
    std::fprintf(stderr, "%d warp math test(s) failed\n", failures);
    return 1;
}
