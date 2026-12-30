#pragma once

#include "core/math3d.h"
#include "render/d3d11_backend.h"

#include <span>

#include <d3d11.h>
#include <wrl.h>

namespace glassdesk {

// One flat, opaque panel in the virtual wall. Positions are world-space meters.
struct SpatialPanel {
    Vec3 center{0, 0, 2.0f};
    float widthMeters = 1.6f;
    float heightMeters = 0.9f;
    // Rotation about world +Y, so wall panels can face the eye when placed
    // off-center. Zero means the panel faces -Z directly ahead.
    float yawRadians = 0.0f;
    // Not owned. When null, the procedural test pattern is drawn.
    ID3D11ShaderResourceView* texture = nullptr;
    // Quarter turns that bring the texture upright.
    uint32_t quarterTurns = 0;
};

// Draws the spatial wall through a D3D11PresentTarget.
class SceneRenderer {
public:
    void initialize(ID3D11Device* device);

    // cameraOrientation: glasses orientation after recentering, already
    // extrapolated to the predicted scanout time by the caller.
    // verticalFovRadians: projection FOV matching the physical optics estimate.
    void render(
        D3D11PresentTarget& target,
        const Quat& cameraOrientation,
        float verticalFovRadians,
        float timeSeconds,
        std::span<const SpatialPanel> panels);

private:
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> texturePixelShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> patternPixelShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constantBuffer_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
};

} // namespace glassdesk
