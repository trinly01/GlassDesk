#pragma once

// Faceted curved-wall layout: given panel physical sizes in display order,
// arrange them on a cylindrical wall centered on the user's forward axis.
// Every panel sits at the same eye distance and is yawed so its surface
// faces the eye, approximating a curved wall with flat meshes.

#include "render/scene_renderer.h"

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

} // namespace glassdesk
