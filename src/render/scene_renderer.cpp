#include "render/scene_renderer.h"

#include <stdexcept>
#include <string>
#include <d3dcompiler.h>

using Microsoft::WRL::ComPtr;

namespace glassdesk {
namespace {

const char* kShaderSource = R"(
cbuffer PanelConstants : register(b0) {
    row_major float4x4 worldViewProj;
    float timeSeconds;
    uint quarterTurns;
};

struct PSInput {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

Texture2D panelTexture : register(t0);
SamplerState panelSampler : register(s0);

// Unit quad as a four-vertex strip, generated without vertex buffers.
PSInput VSMain(uint id : SV_VertexID) {
    float2 uv = float2(id & 1, id >> 1);
    PSInput output;
    output.pos = mul(float4(uv.x - 0.5, 0.5 - uv.y, 0.0, 1.0), worldViewProj);
    // Handheld panels are often natively portrait, and desktop duplication
    // delivers the image in that native orientation.
    if (quarterTurns == 1) uv = float2(1.0 - uv.y, uv.x);
    else if (quarterTurns == 2) uv = 1.0 - uv;
    else if (quarterTurns == 3) uv = float2(uv.y, 1.0 - uv.x);
    output.uv = uv;
    return output;
}

float4 TexturePS(PSInput input) : SV_Target {
    return float4(panelTexture.Sample(panelSampler, input.uv).rgb, 1.0);
}

float gridLine(float value, float scale, float width) {
    float scaled = value * scale;
    float cell = abs(frac(scaled) - 0.5);
    return smoothstep(width, 0.0, cell) ;
}

float4 PatternPS(PSInput input) : SV_Target {
    float2 uv = input.uv;
    // Dark productivity-friendly background.
    float3 color = float3(0.02, 0.02, 0.03);

    // Fine grid every 10% of the panel.
    float grid = max(gridLine(uv.x, 10.0, 0.03), gridLine(uv.y, 10.0, 0.03));
    color += grid * float3(0.10, 0.12, 0.16);

    // Center crosshair.
    float cx = smoothstep(0.0035, 0.0, abs(uv.x - 0.5));
    float cy = smoothstep(0.0035, 0.0, abs(uv.y - 0.5));
    color += max(cx, cy) * float3(0.25, 0.5, 0.25);

    // Edge markers: red left, green right, blue top, yellow bottom.
    float edge = 0.012;
    if (uv.x < edge) color = float3(0.8, 0.1, 0.1);
    if (uv.x > 1.0 - edge) color = float3(0.1, 0.8, 0.1);
    if (uv.y < edge) color = float3(0.1, 0.3, 0.9);
    if (uv.y > 1.0 - edge) color = float3(0.8, 0.8, 0.1);

    // Moving stripe for motion smoothness judgment.
    float stripe = frac(uv.x - timeSeconds * 0.25);
    float stripeMask = smoothstep(0.02, 0.0, abs(stripe - 0.5) - 0.02);
    color += stripeMask * float3(0.20, 0.20, 0.22);

    return float4(color, 1.0);
}

)";

struct PanelConstants {
    Mat4 worldViewProj;
    float timeSeconds;
    uint32_t quarterTurns;
    float padding[2];
};

void checkHr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        throw std::runtime_error(std::string(what) + " failed");
    }
}

ComPtr<ID3DBlob> compileShader(const char* entryPoint, const char* target) {
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(
        kShaderSource,
        std::char_traits<char>::length(kShaderSource),
        "glassdesk_scene",
        nullptr,
        nullptr,
        entryPoint,
        target,
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &blob,
        &errors);
    if (FAILED(hr)) {
        std::string message = "shader compile failed";
        if (errors) {
            message += ": ";
            message += static_cast<const char*>(errors->GetBufferPointer());
        }
        throw std::runtime_error(message);
    }
    return blob;
}

} // namespace

void SceneRenderer::initialize(ID3D11Device* device) {
    const ComPtr<ID3DBlob> vs = compileShader("VSMain", "vs_5_0");
    checkHr(
        device->CreateVertexShader(
            vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertexShader_),
        "CreateVertexShader");
    const auto createPixelShader = [&](const char* entryPoint, ComPtr<ID3D11PixelShader>& shader) {
        const ComPtr<ID3DBlob> ps = compileShader(entryPoint, "ps_5_0");
        checkHr(
            device->CreatePixelShader(
                ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &shader),
            "CreatePixelShader");
    };
    createPixelShader("TexturePS", texturePixelShader_);
    createPixelShader("PatternPS", patternPixelShader_);

    const CD3D11_BUFFER_DESC constantDesc(
        sizeof(PanelConstants),
        D3D11_BIND_CONSTANT_BUFFER,
        D3D11_USAGE_DYNAMIC,
        D3D11_CPU_ACCESS_WRITE);
    checkHr(device->CreateBuffer(&constantDesc, nullptr, &constantBuffer_), "CreateBuffer");

    // The default sampler is trilinear with clamped addressing.
    const CD3D11_SAMPLER_DESC samplerDesc(D3D11_DEFAULT);
    checkHr(device->CreateSamplerState(&samplerDesc, &sampler_), "CreateSamplerState");
}

void SceneRenderer::render(
    D3D11PresentTarget& target,
    const Quat& cameraOrientation,
    float verticalFovRadians,
    float timeSeconds,
    std::span<const SpatialPanel> panels) {
    ID3D11DeviceContext* context = target.context();
    const float width = static_cast<float>(target.width());
    const float height = static_cast<float>(target.height());

    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    ID3D11RenderTargetView* rtv = target.backBufferRtv();
    context->ClearRenderTargetView(rtv, clearColor);
    context->OMSetRenderTargets(1, &rtv, nullptr);
    const CD3D11_VIEWPORT viewport(0.0f, 0.0f, width, height);
    context->RSSetViewports(1, &viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(vertexShader_.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, constantBuffer_.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, constantBuffer_.GetAddressOf());
    context->PSSetSamplers(0, 1, sampler_.GetAddressOf());

    // Camera at origin; rotating the world by the inverse head orientation
    // keeps panels world-locked.
    const Mat4 viewProj = Mat4::fromQuaternion(cameraOrientation.conjugate()) *
        Mat4::perspectiveFovLH(verticalFovRadians, width / height, 0.05f, 100.0f);

    for (const SpatialPanel& panel : panels) {
        Mat4 scale = Mat4::identity();
        scale.m[0] = panel.widthMeters;
        scale.m[5] = panel.heightMeters;
        const Mat4 rotation = Mat4::fromQuaternion(
            Quat::fromAxisAngle({0.0f, 1.0f, 0.0f}, panel.yawRadians));
        const Mat4 world = scale * rotation * Mat4::translation(panel.center);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        checkHr(
            context->Map(constantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped),
            "Map(constants)");
        *static_cast<PanelConstants*>(mapped.pData) = {
            world * viewProj, timeSeconds, panel.quarterTurns, {}};
        context->Unmap(constantBuffer_.Get(), 0);

        context->PSSetShader(
            (panel.texture ? texturePixelShader_ : patternPixelShader_).Get(), nullptr, 0);
        context->PSSetShaderResources(0, 1, &panel.texture);
        context->Draw(4, 0);
    }
}

} // namespace glassdesk
