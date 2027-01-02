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

    // Cursor sprite overlay, drawn when cursorTexture is non-null. Positions
    // are in panel UV space (0..1 over the upright desktop image): the sprite
    // is rendered in scene space, so movement costs no capture work at all.
    ID3D11ShaderResourceView* cursorTexture = nullptr;
    ID3D11ShaderResourceView* cursorXorTexture = nullptr;
    // Top-left corner and size of the cursor quad in panel UV.
    float cursorU = 0.0f;
    float cursorV = 0.0f;
    float cursorSizeU = 0.0f;
    float cursorSizeV = 0.0f;
};

// Draws the spatial wall through a D3D11PresentTarget.
class SceneRenderer {
public:
    void initialize(ID3D11Device* device);

    // cameraOrientation: glasses orientation after recentering, already
    // extrapolated to the predicted scanout time by the caller.
    // warpOrientation: the freshest orientation estimate at warp time; the
    // frame is rendered at cameraOrientation into an overscanned target and
    // then rotationally reprojected to warpOrientation just before Present,
    // so pose age at photon is the warp draw, not the whole render.
    // warpOrientationEnd: same estimate one scanout duration later; the
    // warp interpolates per scanline because the top row's photons leave
    // the panel a full refresh before the bottom row's.
    // verticalFovRadians: projection FOV matching the physical optics estimate.
    void render(
        D3D11PresentTarget& target,
        const Quat& cameraOrientation,
        const Quat& warpOrientation,
        const Quat& warpOrientationEnd,
        float verticalFovRadians,
        float timeSeconds,
        std::span<const SpatialPanel> panels);

private:
    // Overscan factor: the scene target covers this much more angular
    // extent than the final image so a few degrees of warp rotation still
    // samples rendered content instead of clamped edges.
    static constexpr float kOverscan = 1.10f;

    void ensureSceneTarget(ID3D11Device* device, uint32_t width, uint32_t height);

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> texturePixelShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> patternPixelShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> cursorPixelShader_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> warpVertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> warpPixelShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constantBuffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> warpConstantBuffer_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> warpSampler_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> cursorBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> cursorXorBlend_;
    // Overscanned scene target the wall renders into before the warp pass.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> sceneTexture_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> sceneRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sceneSrv_;
    uint32_t sceneWidth_ = 0;
    uint32_t sceneHeight_ = 0;
};

} // namespace glassdesk
