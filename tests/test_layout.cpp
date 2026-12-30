// Verifies the curved-wall arrangement geometry: panel distances, wall
// centering, and that every panel surface faces the eye exactly.

#include "render/wall_layout.h"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace glassdesk;

namespace {

int failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

// Rotate v by yaw around +Y exactly the way the vertex shader does:
// row-vector multiplied by the yaw world matrix.
Vec3 rotateYaw(const Vec3& v, float yaw) {
    const Mat4 m = Mat4::fromQuaternion(Quat::fromAxisAngle({0.0f, 1.0f, 0.0f}, yaw));
    return {
        v.x * m.m[0] + v.y * m.m[4] + v.z * m.m[8],
        v.x * m.m[1] + v.y * m.m[5] + v.z * m.m[9],
        v.x * m.m[2] + v.y * m.m[6] + v.z * m.m[10]};
}

} // namespace

int main() {
    // Single panel: dead ahead, no yaw, correct distance.
    {
        std::pair<float, float> sizes[] = {{1.55f, 0.87f}};
        const auto panels = arrangeCurvedWall(sizes, {2.2f, 0.015f});
        expect(panels.size() == 1, "single panel count");
        expect(std::fabs(panels[0].center.x) < 1e-6f, "single panel centered x");
        expect(std::fabs(panels[0].center.z - 2.2f) < 1e-4f, "single panel distance");
        expect(std::fabs(panels[0].yawRadians) < 1e-6f, "single panel zero yaw");
    }

    // Symmetric trio: wall centered, center panel ahead, sides mirrored.
    {
        std::pair<float, float> sizes[] = {
            {1.0f, 0.6f}, {1.55f, 0.87f}, {1.0f, 0.6f}};
        const auto panels = arrangeCurvedWall(sizes, {2.2f, 0.015f});
        expect(panels.size() == 3, "trio count");
        expect(std::fabs(panels[1].center.x) < 1e-6f, "center panel centered");
        expect(std::fabs(panels[0].center.x + panels[2].center.x) < 1e-4f,
            "side panels mirrored in x");
        expect(std::fabs(panels[0].center.z - panels[2].center.z) < 1e-4f,
            "side panels mirrored in z");
        expect(panels[0].center.x < 0.0f && panels[2].center.x > 0.0f,
            "left panel left, right panel right");
    }

    // Every panel: exact eye distance and surface normal pointing at the eye.
    {
        std::pair<float, float> sizes[] = {
            {0.8f, 0.5f}, {1.2f, 0.7f}, {1.6f, 0.9f}, {1.0f, 0.6f}};
        const auto panels = arrangeCurvedWall(sizes, {2.2f, 0.015f});
        for (size_t i = 0; i < panels.size(); ++i) {
            const SpatialPanel& panel = panels[i];
            const float dist = panel.center.length();
            expect(std::fabs(dist - 2.2f) < 1e-3f, "panel at wall distance");

            // Panel surface faces -Z before yaw; after yaw it must point back
            // at the eye, i.e. opposite the center direction.
            const Vec3 facing = rotateYaw({0.0f, 0.0f, -1.0f}, panel.yawRadians);
            const Vec3 toEye = (Vec3{} - panel.center).normalized();
            const float alignment = facing.normalized().dot(toEye);
            if (alignment < 0.999f) {
                std::printf("panel %zu facing alignment %.4f\n", i, alignment);
            }
            expect(alignment > 0.999f, "panel surface faces the eye");
        }
    }

    // Adjacent panels never overlap angularly: center spacing is at least the
    // sum of half-widths.
    {
        std::pair<float, float> sizes[] = {{1.0f, 0.6f}, {1.0f, 0.6f}};
        const auto panels = arrangeCurvedWall(sizes, {2.2f, 0.015f});
        const float halfAngle = std::atan(0.5f / 2.2f);
        const float angle0 = std::atan2(panels[0].center.x, panels[0].center.z);
        const float angle1 = std::atan2(panels[1].center.x, panels[1].center.z);
        expect(angle1 - angle0 >= 2.0f * halfAngle - 1e-4f, "panels do not overlap");
    }

    // Topology arrangement: the flagged primary sits dead-center at eye
    // level regardless of where it falls in the desktop strip.
    {
        // Three side-by-side 1920x1080 desktops; the middle one is primary.
        TopologyPanelInput inputs[3];
        for (int i = 0; i < 3; ++i) {
            inputs[i].widthMeters = 1.55f;
            inputs[i].heightMeters = 0.87f;
            inputs[i].pixelWidth = 1920;
            inputs[i].desktopCenterX = 960.0f + static_cast<float>(i) * 1920.0f;
            inputs[i].desktopCenterY = 540.0f;
        }
        inputs[1].isPrimary = true;
        const auto panels = arrangeTopologyWall(inputs, {2.2f, 0.015f});
        expect(panels.size() == 3, "topology trio count");
        expect(std::fabs(panels[1].center.x) < 1e-6f, "primary centered in x");
        expect(std::fabs(panels[1].center.z - 2.2f) < 1e-4f, "primary at wall distance");
        expect(std::fabs(panels[1].center.y) < 1e-6f, "primary at eye level");
        expect(std::fabs(panels[1].yawRadians) < 1e-6f, "primary faces forward");
        expect(panels[0].center.x < panels[1].center.x &&
                   panels[2].center.x > panels[1].center.x,
            "desktop x order preserved around primary");
    }

    // Primary at the left edge of the desktop: every other panel must land
    // to its right, nothing crosses ahead of the user.
    {
        TopologyPanelInput inputs[3];
        for (int i = 0; i < 3; ++i) {
            inputs[i].widthMeters = 1.55f;
            inputs[i].heightMeters = 0.87f;
            inputs[i].pixelWidth = 1920;
            inputs[i].desktopCenterX = 960.0f + static_cast<float>(i) * 1920.0f;
            inputs[i].desktopCenterY = 540.0f;
        }
        inputs[0].isPrimary = true;
        const auto panels = arrangeTopologyWall(inputs, {2.2f, 0.015f});
        expect(std::fabs(panels[0].center.x) < 1e-6f, "edge primary centered");
        expect(panels[1].center.x > 0.0f && panels[2].center.x > panels[1].center.x,
            "panels right of edge primary in order");
    }

    // Vertical topology: a monitor below the primary in Windows sits lower
    // in the glasses by the desktop pixel offset scaled to meters.
    {
        TopologyPanelInput inputs[2];
        for (int i = 0; i < 2; ++i) {
            inputs[i].widthMeters = 1.55f;
            inputs[i].heightMeters = 0.87f;
            inputs[i].pixelWidth = 1920;
            inputs[i].desktopCenterX = 960.0f;
            inputs[i].desktopCenterY = 540.0f;
        }
        inputs[0].isPrimary = true;
        // Second monitor 1080 px below the primary in the virtual desktop.
        inputs[1].desktopCenterY = 540.0f + 1080.0f;
        inputs[1].desktopCenterX = 960.0f + 100.0f; // slight x offset so it tiles
        const auto panels = arrangeTopologyWall(inputs, {2.2f, 0.015f});
        const float metersPerPixel = 1.55f / 1920.0f;
        expect(std::fabs(panels[1].center.y - (-1080.0f * metersPerPixel)) < 1e-3f,
            "monitor below primary appears below in world");
    }

    // No primary flagged (e.g. primary is the glasses themselves): the
    // middle panel anchors instead of crashing or scattering the wall.
    {
        TopologyPanelInput inputs[3];
        for (int i = 0; i < 3; ++i) {
            inputs[i].widthMeters = 1.55f;
            inputs[i].heightMeters = 0.87f;
            inputs[i].pixelWidth = 1920;
            inputs[i].desktopCenterX = 960.0f + static_cast<float>(i) * 1920.0f;
            inputs[i].desktopCenterY = 540.0f;
        }
        const auto panels = arrangeTopologyWall(inputs, {2.2f, 0.015f});
        expect(panels.size() == 3, "fallback trio count");
        expect(std::fabs(panels[1].center.x) < 1e-6f, "middle panel anchors fallback");
    }

    if (failures == 0) {
        std::printf("layout tests passed\n");
    }
    return failures == 0 ? 0 : 1;
}
