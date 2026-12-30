#include "render/frame_pacer.h"
#include "tracking/gyro_bias.h"
#include "tracking/madgwick.h"
#include "tracking/view_orientation.h"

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

constexpr float kDeg = 3.14159265f / 180.0f;
constexpr float kDt = 0.001f;

// Sensor frame: x right, y up, z backward.
Vec3 accelFor(const Quat& pose) {
    return pose.conjugate().rotate({0, 9.81f, 0});
}

float tiltErrorDeg(const MadgwickFilter& filter, const Vec3& accel) {
    const Vec3 up = filter.orientation().conjugate().rotate({0, 0, 1});
    return std::acos(std::fmin(1.0f, up.dot(accel.normalized()))) / kDeg;
}

void turn(MadgwickFilter& filter, Quat& pose, const Vec3& axis, float degrees) {
    const Vec3 rate = axis * (degrees * kDeg);
    for (int i = 0; i < 1000; ++i) {
        pose = pose.integrateGyro(rate, kDt);
        filter.update(rate, accelFor(pose), kDt);
    }
}

Quat view(const MadgwickFilter& filter, const Quat& reference) {
    return reference.conjugate() * renderFromFusion(filter.orientation());
}

bool near(const Quat& a, const Quat& b) {
    const Quat d = a.conjugate() * b;
    return 2.0f * std::acos(std::fmin(1.0f, std::fabs(d.w))) < 0.5f * kDeg;
}

void testGravitySeedAndDriftCorrection() {
    const Vec3 accel{0, 9.81f, 0};
    MadgwickFilter filter;
    filter.update({}, accel, kDt);
    CHECK(tiltErrorDeg(filter, accel) < 0.1f);
    // A 0.3 deg/s tilt bias would reach 18 degrees in a minute uncorrected.
    for (int i = 0; i < 60000; ++i) {
        filter.update({0.3f * kDeg, 0, 0.3f * kDeg}, accel, kDt);
    }
    CHECK(tiltErrorDeg(filter, accel) < 1.5f);
}

void testRecoversFromWrongTilt() {
    MadgwickFilter filter;
    filter.update({}, {0, -9.81f, 0.5f}, kDt);
    const Vec3 accel{0, 9.81f, 0};
    for (int i = 0; i < 20000; ++i) {
        filter.update({}, accel, kDt);
    }
    CHECK(tiltErrorDeg(filter, accel) < 1.0f);
}

void testViewAxes() {
    struct Case { Vec3 sensorAxis; Vec3 viewAxis; };
    // Turn right, look down, tilt right: sensor axis, then left-handed view axis.
    const Case cases[] = {
        {{0, -1, 0}, {0, 1, 0}},
        {{-1, 0, 0}, {1, 0, 0}},
        {{0, 0, -1}, {0, 0, -1}},
    };
    for (const Case& c : cases) {
        MadgwickFilter filter;
        Quat pose;
        filter.update({}, accelFor(pose), kDt);
        const Quat reference = recenterReference(renderFromFusion(filter.orientation()));
        CHECK(near(view(filter, reference), Quat::identity()));
        turn(filter, pose, c.sensorAxis, 30.0f);
        CHECK(near(view(filter, reference), Quat::fromAxisAngle(c.viewAxis, 30.0f * kDeg)));
        turn(filter, pose, c.sensorAxis, -30.0f);
        CHECK(near(view(filter, reference), Quat::identity()));
    }
}

void testRecenterAdoptsFullPose() {
    MadgwickFilter filter;
    Quat pose;
    filter.update({}, accelFor(pose), kDt);
    turn(filter, pose, {0, -1, 0}, 50.0f);
    turn(filter, pose, {-1, 0, 0}, 20.0f);
    turn(filter, pose, {0, 0, -1}, 10.0f);
    const Quat reference = recenterReference(renderFromFusion(filter.orientation()));
    // Roll is part of the reference, so the view is exactly centered even
    // when recentering with a tilted head.
    CHECK(near(view(filter, reference), Quat::identity()));
}

void testBiasLearning() {
    const Vec3 bias{0.3f * kDeg, -0.4f * kDeg, 0.2f * kDeg};
    GyroBiasEstimator rest;
    // Bootstrap convergence from a wrong initial estimate is exponential in
    // the mid tier, so give it twenty windows before judging.
    for (int i = 0; i < 20000; ++i) {
        // Continuous zero-mean noise: the median over a window is the bias,
        // which is what separates it from vibration and tremor.
        rest.correct(bias + Vec3{0.2f * kDeg * std::sin(i * 0.7f), 0, 0}, kDt);
    }
    CHECK((rest.bias() - bias).length() < 0.02f * kDeg);

    // A real turn followed by stillness: some absorption during the turn is
    // unavoidable, but the still tier must unlearn it within seconds.
    GyroBiasEstimator worn;
    for (int i = 0; i < 3000; ++i) {
        worn.correct({0, 0.5f * kDeg + 1.0f * kDeg * std::sin(i * 0.03f), 0}, kDt);
    }
    for (int i = 0; i < 10000; ++i) {
        worn.correct({0, 1.0f * kDeg * std::sin(i * 0.03f), 0}, kDt);
    }
    CHECK(worn.bias().length() < 0.15f * kDeg);
}

void testFramePacer() {
    // One tick per microsecond, 100 Hz display, 3 ms margin.
    FramePacer pacer;
    pacer.configure(1'000'000, 100, 3000);
    CHECK(pacer.latchTime(1234) == 1234);  // no statistics yet

    uint32_t refresh = 1;
    uint32_t id = 1;
    const auto showFrame = [&](uint32_t refreshes) {
        const int64_t blank = 10'000 * int64_t{refresh};
        const int64_t latch = pacer.latchTime(blank + 100);
        pacer.onPresent(++id, latch);
        refresh += refreshes;
        pacer.onStatistics(10'000 * int64_t{refresh}, refresh, id, refresh);
        return latch - blank;
    };
    pacer.onStatistics(10'000, refresh, id, refresh);
    CHECK(showFrame(1) == 7000);
    for (int i = 0; i < 100; ++i) {
        showFrame(1);
    }
    CHECK(std::abs(pacer.latency() - 3000) < 20);
    CHECK(pacer.missedFrames() == 0);

    showFrame(2);
    CHECK(pacer.missedFrames() == 1);
    CHECK(showFrame(1) < 6100);
    for (int i = 0; i < 2000; ++i) {
        showFrame(1);
    }
    CHECK(pacer.margin() == 3000);
}

} // namespace

void testRotationVectorRoundTrip() {
    const Vec3 axes[] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0.3f, -0.5f, 0.8f}};
    for (const Vec3& axis : axes) {
        for (float degrees : {0.01f, 1.0f, 45.0f, 170.0f}) {
            const Vec3 v = axis.normalized() * (degrees * kDeg);
            const Quat q = Quat::fromRotationVector(v);
            const Vec3 back = q.toRotationVector();
            CHECK((back - v).length() < 1e-4f);
        }
    }
    CHECK((Quat::identity().toRotationVector()).length() < 1e-6f);
}

int main() {
    testRotationVectorRoundTrip();
    testGravitySeedAndDriftCorrection();
    testRecoversFromWrongTilt();
    testViewAxes();
    testRecenterAdoptsFullPose();
    testBiasLearning();
    testFramePacer();
    if (failures == 0) {
        std::puts("tracking tests passed");
    }
    return failures == 0 ? 0 : 1;
}
