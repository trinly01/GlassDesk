#pragma once

#include "core/math3d.h"
#include "render/d3d11_backend.h"

#include <memory>
#include <vector>
#include <windows.h>
#include <d3d11.h>
#include <wrl.h>

namespace glassdesk {

// One spatial panel in the virtual wall. Positions are world-space meters.
struct SpatialPanel {
    Vec3 center{0, 0, 2.0f};
    float widthMeters = 1.6f;
    float heightMeters = 0.9f;
    // Optional texture; when null, the procedural test pattern is drawn.
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> texture;
    float opacity = 1.0f;
    bool useTexture = false;
    int uvFlipMode = 0;  // 0 normal, 1 flipV, 2 flipU, 3 both
};

// Owns shaders/geometry and draws the spatial wall through a D3D11PresentTarget.
class SceneRenderer {
public:
    SceneRenderer() = default;

    void initialize(ID3D11Device* device, ID3D11DeviceContext* context);

    // cameraOrientation: glasses orientation after recentering, already
    // extrapolated to the predicted scanout time by the caller.
    // verticalFovRadians: projection FOV matching the physical optics estimate.
    void render(
        D3D11PresentTarget& target,
        const Quat& cameraOrientation,
        float verticalFovRadians,
        float timeSeconds,
        const std::vector<SpatialPanel>& panels);

private:
    void createShaders(ID3D11Device* device);
    void createGeometry(ID3D11Device* device);

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixelShader_;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> inputLayout_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> vertexBuffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> indexBuffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constantBuffer_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blendState_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizerState_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depthState_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> whiteTexture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> whiteTextureSrv_;
    ID3D11DeviceContext* context_ = nullptr;
};

} // namespace glassdesk
