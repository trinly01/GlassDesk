#pragma once

// Faceted curved-wall layout: given panel physical sizes in display order,
// arrange them on a cylindrical wall centered on the user's forward axis.
// Every panel sits at the same eye distance and is yawed so its surface
// faces the eye, approximating a curved wall with flat meshes.

#include "render/scene_renderer.h"

#include <algorithm>
#include <cmath>
#include <span>
#include <vector>

namespace glassdesk {

struct WallLayoutParams {
    // Eye-to-panel distance. 2.2 m matches the comfortable productivity
    // distance established for the single-panel layout.
    float distanceMeters = 2.2f;
    // Angular breathing room between adjacent panels, radians.
    float gapRadians = 0.015f;
};

// sizes: (width, height) in meters for each panel in display order, e.g.
// monitor arrangement left-to-right. The wall is centered as a whole on the
// forward axis regardless of how many panels there are.
inline std::vector<SpatialPanel> arrangeCurvedWall(
    std::span<const std::pair<float, float>> sizes,
    const WallLayoutParams& params = {}) {
    const float d = params.distanceMeters;

    // Angular half-width of each flat panel at the eye distance.
    std::vector<float> halfWidths;
    halfWidths.reserve(sizes.size());
    float totalSpan = 0.0f;
    for (const auto& [width, height] : sizes) {
        const float half = std::atan((width * 0.5f) / d);
        halfWidths.push_back(half);
        totalSpan += 2.0f * half;
    }
    if (!sizes.empty()) {
        totalSpan += params.gapRadians * static_cast<float>(sizes.size() - 1);
    }

    std::vector<SpatialPanel> panels;
    panels.reserve(sizes.size());
    // Walk from the left edge of the wall toward the right. Positive x is to
    // the user's right in the left-handed world, so the left edge is the most
    // negative angle.
    float angle = -totalSpan * 0.5f;
    for (size_t i = 0; i < sizes.size(); ++i) {
        const float center = angle + halfWidths[i];
        angle = center + halfWidths[i] + params.gapRadians;

        SpatialPanel panel;
        panel.widthMeters = sizes[i].first;
        panel.heightMeters = sizes[i].second;
        panel.center = {std::sin(center) * d, 0.0f, std::cos(center) * d};
        // Rotate the panel by the same angle it is offset, so its surface
        // faces the eye. The sign is pinned by the layout tests, which rotate
        // through the same row-vector matrix path as the vertex shader.
        panel.yawRadians = center;
        panels.push_back(panel);
    }
    return panels;
}

// One input to the topology-driven arrangement: a captured output with its
// position in the Windows virtual desktop.
struct TopologyPanelInput {
    float widthMeters = 1.55f;
    float heightMeters = 0.87f;
    // Center of the output in virtual desktop pixels. Desktop x grows right,
    // y grows down.
    float desktopCenterX = 0.0f;
    float desktopCenterY = 0.0f;
    uint32_t pixelWidth = 1920;
    // True for the Windows primary display. The primary panel is anchored
    // dead-center ahead of the eye and the rest of the wall grows outward
    // from it, so the user's main screen is always where they look first.
    bool isPrimary = false;
};

// Arranges panels so the wall mirrors the real display topology: horizontal
// order follows the desktop x order with edge-to-edge tiling (exactly right
// for the common contiguous monitor strip), and vertical offsets reproduce
// the desktop y offsets at the same meters-per-pixel density as the panel
// sizes, so a monitor that sits below another in Windows also sits below it
// in the glasses. Returns one panel per input, in input order.
inline std::vector<SpatialPanel> arrangeTopologyWall(
    std::span<const TopologyPanelInput> inputs,
    const WallLayoutParams& params = {}) {
    const float d = params.distanceMeters;

    // Wall order: desktop left-to-right.
    std::vector<size_t> order(inputs.size());
    for (size_t i = 0; i < inputs.size(); ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return inputs[a].desktopCenterX < inputs[b].desktopCenterX;
    });

    std::vector<SpatialPanel> panels(inputs.size());
    if (inputs.empty()) {
        return panels;
    }

    // The primary display anchors the wall at the forward axis. When no input
    // is flagged (e.g. the primary is the glasses themselves, which are never
    // captured), the middle panel of the strip takes the role.
    size_t primarySlot = order.size() / 2;
    for (size_t slot = 0; slot < order.size(); ++slot) {
        if (inputs[order[slot]].isPrimary) {
            primarySlot = slot;
            break;
        }
    }
    const TopologyPanelInput& primary = inputs[order[primarySlot]];

    // Angular half-width of each panel in wall order.
    std::vector<float> halfWidths(inputs.size());
    for (size_t slot = 0; slot < order.size(); ++slot) {
        halfWidths[slot] =
            std::atan((inputs[order[slot]].widthMeters * 0.5f) / d);
    }

    // Center angles: primary at zero, tiled edge-to-edge outward in both
    // directions. Desktop x order maps to increasing angle (left to right).
    std::vector<float> centers(order.size());
    centers[primarySlot] = 0.0f;
    for (size_t slot = primarySlot + 1; slot < order.size(); ++slot) {
        centers[slot] = centers[slot - 1] + halfWidths[slot - 1] +
            params.gapRadians + halfWidths[slot];
    }
    for (size_t step = primarySlot; step-- > 0;) {
        centers[step] = centers[step + 1] - halfWidths[step + 1] -
            params.gapRadians - halfWidths[step];
    }

    // Meters per desktop pixel, assuming uniform text density: a 1920 px
    // panel spans its width in meters, so offsets in desktop pixels scale by
    // the same ratio.
    const float metersPerPixel =
        primary.widthMeters / static_cast<float>(primary.pixelWidth);

    for (size_t slot = 0; slot < order.size(); ++slot) {
        const size_t index = order[slot];
        const TopologyPanelInput& input = inputs[index];
        const float center = centers[slot];

        SpatialPanel panel;
        panel.widthMeters = input.widthMeters;
        panel.heightMeters = input.heightMeters;
        // Desktop y grows downward, world y upward; a monitor below the
        // primary in Windows appears below it in the glasses, while the
        // primary itself sits at eye level.
        const float yOffset =
            -(input.desktopCenterY - primary.desktopCenterY) * metersPerPixel;
        panel.center = {std::sin(center) * d, yOffset, std::cos(center) * d};
        panel.yawRadians = center;
        panels[index] = panel;
    }
    return panels;
}

} // namespace glassdesk

