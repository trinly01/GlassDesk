#pragma once

#include <cmath>
#include <cstdint>

namespace glassdesk {

// Minimal 3D math for the compositor. No external dependency.
// Quaternion convention: w + xi + yj + zk, representing the rotation of a frame.
// Matrices are row-major float[16]; HLSL shaders declare row_major explicitly.

struct Vec3 {
    float x = 0, y = 0, z = 0;

    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
    float dot(const Vec3& o) const { return x * o.x + y * o.y + z * o.z; }
    Vec3 cross(const Vec3& o) const {
        return {y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x};
    }
    float length() const { return std::sqrt(dot(*this)); }
    Vec3 normalized() const {
        const float len = length();
        return len > 1e-8f ? (*this) * (1.0f / len) : Vec3{};
    }
};

struct Quat {
    float w = 1, x = 0, y = 0, z = 0;

    static Quat identity() { return {}; }

    static Quat fromAxisAngle(const Vec3& axis, float radians) {
        const Vec3 n = axis.normalized();
        const float half = radians * 0.5f;
        const float s = std::sin(half);
        return {std::cos(half), n.x * s, n.y * s, n.z * s};
    }

    Quat operator*(const Quat& o) const {
        return {
            w * o.w - x * o.x - y * o.y - z * o.z,
            w * o.x + x * o.w + y * o.z - z * o.y,
            w * o.y - x * o.z + y * o.w + z * o.x,
            w * o.z + x * o.y - y * o.x + z * o.w};
    }

    Quat conjugate() const { return {w, -x, -y, -z}; }

    float norm() const { return std::sqrt(w * w + x * x + y * y + z * z); }

    Quat normalized() const {
        const float n = norm();
        if (n < 1e-8f) return identity();
        const float inv = 1.0f / n;
        return {w * inv, x * inv, y * inv, z * inv};
    }

    Vec3 rotate(const Vec3& v) const {
        // q * v * q^-1 using the optimized expansion.
        const Vec3 qv{x, y, z};
        const Vec3 t = qv.cross(v) * 2.0f;
        return v + t * w + qv.cross(t);
    }

    // Logarithm: rotation vector (axis * angle in radians), shortest path.
    Vec3 toRotationVector() const {
        Quat q = *this;
        if (q.w < 0) {
            q = {-q.w, -q.x, -q.y, -q.z};
        }
        const float xyzLen = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
        if (xyzLen < 1e-8f) {
            return {2.0f * q.x, 2.0f * q.y, 2.0f * q.z};
        }
        const float half = std::atan2(xyzLen, q.w);
        const float scale = 2.0f * half / xyzLen;
        return {q.x * scale, q.y * scale, q.z * scale};
    }

    // Exponential map: rotation vector -> quaternion.
    static Quat fromRotationVector(const Vec3& v) {
        const float len = v.length();
        if (len < 1e-8f) {
            return {1.0f, 0.5f * v.x, 0.5f * v.y, 0.5f * v.z};
        }
        const float half = 0.5f * len;
        const float s = std::sin(half) / len;
        return {std::cos(half), v.x * s, v.y * s, v.z * s};
    }

    // Integrate angular velocity (rad/s, body frame) over dt seconds.
    Quat integrateGyro(const Vec3& gyroRadPerSec, float dt) const {
        const Quat omega{0, gyroRadPerSec.x, gyroRadPerSec.y, gyroRadPerSec.z};
        const Quat dq = (*this) * omega;
        return Quat{
            w + 0.5f * dq.w * dt,
            x + 0.5f * dq.x * dt,
            y + 0.5f * dq.y * dt,
            z + 0.5f * dq.z * dt}
            .normalized();
    }
};

struct Mat4 {
    float m[16] = {};

    static Mat4 identity() {
        Mat4 r;
        r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
        return r;
    }

    // Row-major perspective projection, left-handed clip convention (z in [0,1]).
    static Mat4 perspectiveFovLH(float fovYRadians, float aspect, float zNear, float zFar) {
        const float f = 1.0f / std::tan(fovYRadians * 0.5f);
        Mat4 r;
        r.m[0] = f / aspect;
        r.m[5] = f;
        r.m[10] = zFar / (zFar - zNear);
        r.m[11] = 1.0f;
        r.m[14] = -zNear * zFar / (zFar - zNear);
        return r;
    }

    // Row-vector rotation matrix: v' = v * M rotates v by q. This is the
    // transpose of the column-vector convention, so the off-diagonal signs
    // are mirrored compared to most textbook listings.
    static Mat4 fromQuaternion(const Quat& qin) {
        const Quat q = qin.normalized();
        Mat4 r = identity();
        r.m[0] = 1 - 2 * (q.y * q.y + q.z * q.z);
        r.m[1] = 2 * (q.x * q.y + q.w * q.z);
        r.m[2] = 2 * (q.x * q.z - q.w * q.y);
        r.m[4] = 2 * (q.x * q.y - q.w * q.z);
        r.m[5] = 1 - 2 * (q.x * q.x + q.z * q.z);
        r.m[6] = 2 * (q.y * q.z + q.w * q.x);
        r.m[8] = 2 * (q.x * q.z + q.w * q.y);
        r.m[9] = 2 * (q.y * q.z - q.w * q.x);
        r.m[10] = 1 - 2 * (q.x * q.x + q.y * q.y);
        return r;
    }

    // Row-major, row-vector convention: v' = v * M, so the translation lives
    // in the bottom row (indices 12-14), not the last column.
    static Mat4 translation(const Vec3& t) {
        Mat4 r = identity();
        r.m[12] = t.x;
        r.m[13] = t.y;
        r.m[14] = t.z;
        return r;
    }

    Mat4 operator*(const Mat4& o) const {
        Mat4 r;
        for (int row = 0; row < 4; ++row) {
            for (int col = 0; col < 4; ++col) {
                float sum = 0;
                for (int k = 0; k < 4; ++k) {
                    sum += m[row * 4 + k] * o.m[k * 4 + col];
                }
                r.m[row * 4 + col] = sum;
            }
        }
        return r;
    }
};

} // namespace glassdesk
