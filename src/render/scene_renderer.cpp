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

// The cursor needs its real alpha for transparency; the panel content shader
// above forces opaque.
float4 CursorPS(PSInput input) : SV_Target {
    return panelTexture.Sample(panelSampler, input.uv);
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
    createPixelShader("CursorPS", cursorPixelShader_);

    const CD3D11_BUFFER_DESC constantDesc(
        sizeof(PanelConstants),
        D3D11_BIND_CONSTANT_BUFFER,
        D3D11_USAGE_DYNAMIC,
        D3D11_CPU_ACCESS_WRITE);
    checkHr(device->CreateBuffer(&constantDesc, nullptr, &constantBuffer_), "CreateBuffer");

    // The default sampler is trilinear with clamped addressing.
    const CD3D11_SAMPLER_DESC samplerDesc(D3D11_DEFAULT);
    checkHr(device->CreateSamplerState(&samplerDesc, &sampler_), "CreateSamplerState");

    D3D11_BLEND_DESC blendDesc{};
    blendDesc.RenderTarget[0].BlendEnable = TRUE;
    blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    checkHr(device->CreateBlendState(&blendDesc, &cursorBlend_), "CreateBlendState");

    // Inversion layer: src*(1-dst) + dst*(1-src) approximates the bitwise XOR
    // the hardware cursor applies.
    D3D11_BLEND_DESC xorBlendDesc{};
    xorBlendDesc.RenderTarget[0].BlendEnable = TRUE;
    xorBlendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_INV_DEST_COLOR;
    xorBlendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_COLOR;
    xorBlendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    xorBlendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    xorBlendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    xorBlendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    xorBlendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    checkHr(device->CreateBlendState(&xorBlendDesc, &cursorXorBlend_), "CreateXorBlendState");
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
    // Panels are opaque: blend state must not depend on whatever a previous
    // pass or frame left behind.
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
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

    const auto drawQuad = [&](const Mat4& world, ID3D11PixelShader* shader,
                              ID3D11ShaderResourceView* texture, uint32_t quarterTurns) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        checkHr(
            context->Map(constantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped),
            "Map(constants)");
        *static_cast<PanelConstants*>(mapped.pData) = {
            world * viewProj, timeSeconds, quarterTurns, {}};
        context->Unmap(constantBuffer_.Get(), 0);
        context->PSSetShader(shader, nullptr, 0);
        context->PSSetShaderResources(0, 1, &texture);
        context->Draw(4, 0);
    };

    const auto panelWorld = [](const SpatialPanel& panel, Mat4& rotation, Mat4& translation) {
        Mat4 scale = Mat4::identity();
        scale.m[0] = panel.widthMeters;
        scale.m[5] = panel.heightMeters;
        rotation = Mat4::fromQuaternion(
            Quat::fromAxisAngle({0.0f, 1.0f, 0.0f}, panel.yawRadians));
        translation = Mat4::translation(panel.center);
        return scale * rotation * translation;
    };

    // Content pass first, cursor sprites second: there is no depth buffer, so
    // draw order is the only ordering guarantee and every cursor must sit on
    // top of every panel, including at panel edges.
    for (const SpatialPanel& panel : panels) {
        Mat4 rotation;
        Mat4 translation;
        const Mat4 world = panelWorld(panel, rotation, translation);
        drawQuad(world,
            (panel.texture ? texturePixelShader_ : patternPixelShader_).Get(),
            panel.texture, panel.quarterTurns);
    }

    const float blendFactor[4] = {};
    bool blendActive = false;
    for (const SpatialPanel& panel : panels) {
        if (panel.cursorTexture == nullptr || panel.texture == nullptr ||
            panel.cursorSizeU <= 0.0f || panel.cursorSizeV <= 0.0f) {
            continue;
        }
        // The cursor quad is built in the panel's local meter space: UV
        // (0,0) is the panel's top-left, y grows downward in desktop
        // orientation while the panel quad's local y grows upward.
        const float leftX = (panel.cursorU - 0.5f) * panel.widthMeters;
        const float topY = (0.5f - panel.cursorV) * panel.heightMeters;
        const float spriteWidth = panel.cursorSizeU * panel.widthMeters;
        const float spriteHeight = panel.cursorSizeV * panel.heightMeters;
        const float centerX = leftX + spriteWidth * 0.5f;
        const float centerY = topY - spriteHeight * 0.5f;

        Mat4 scale = Mat4::identity();
        scale.m[0] = spriteWidth;
        scale.m[5] = spriteHeight;
        Mat4 rotation;
        Mat4 translation;
        panelWorld(panel, rotation, translation);
        const Mat4 world =
            scale * Mat4::translation({centerX, centerY, 0.0f}) * rotation * translation;

        context->OMSetBlendState(cursorBlend_.Get(), blendFactor, 0xffffffff);
        blendActive = true;
        drawQuad(world, cursorPixelShader_.Get(), panel.cursorTexture, 0);
        if (panel.cursorXorTexture != nullptr) {
            context->OMSetBlendState(cursorXorBlend_.Get(), blendFactor, 0xffffffff);
            drawQuad(world, cursorPixelShader_.Get(), panel.cursorXorTexture, 0);
        }
    }
    if (blendActive) {
        context->OMSetBlendState(nullptr, blendFactor, 0xffffffff);
        ID3D11ShaderResourceView* nullSrv = nullptr;
        context->PSSetShaderResources(0, 1, &nullSrv);
    }
}

} // namespace glassdesk
