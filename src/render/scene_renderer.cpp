#include "render/scene_renderer.h"

#include <stdexcept>
#include <string>
#include <d3dcompiler.h>

using Microsoft::WRL::ComPtr;

namespace glassdesk {
namespace {

const char* kShaderSource = R"(
cbuffer FrameConstants : register(b0) {
    row_major float4x4 model;
    row_major float4x4 viewProj;
    float4 params; // x: time seconds, y: useTexture, z: opacity, w: panelAspect
    float4 params2; // x: uv flip mode
};

struct VSInput {
    float3 pos : POSITION;
    float2 uv : TEXCOORD0;
};

struct PSInput {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

Texture2D panelTexture : register(t0);
SamplerState panelSampler : register(s0);

PSInput VSMain(VSInput input) {
    PSInput output;
    float4 world = mul(float4(input.pos, 1.0), model);
    output.pos = mul(world, viewProj);
    output.uv = input.uv;
    return output;
}

float gridLine(float value, float scale, float width) {
    float scaled = value * scale;
    float cell = abs(frac(scaled) - 0.5);
    return smoothstep(width, 0.0, cell) ;
}

float4 proceduralPattern(float2 uv, float timeSec) {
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
    float stripe = frac(uv.x - timeSec * 0.25);
    float stripeMask = smoothstep(0.02, 0.0, abs(stripe - 0.5) - 0.02);
    color += stripeMask * float3(0.20, 0.20, 0.22);

    return float4(color, 1.0);
}

float4 PSMain(PSInput input) : SV_Target {
    if (params.y > 0.5) {
        float2 uv = input.uv;
        // 90-degree rotation steps (handheld panels are often natively
        // portrait, so DXGI duplication delivers rotated textures).
        const int flipMode = (int)(params2.x + 0.5);
        if (flipMode == 1) uv = float2(1.0 - uv.y, uv.x);
        else if (flipMode == 2) uv = float2(1.0 - uv.x, 1.0 - uv.y);
        else if (flipMode == 3) uv = float2(uv.y, 1.0 - uv.x);
        float4 texel = panelTexture.Sample(panelSampler, uv);
        return float4(texel.rgb, texel.a * params.z);
    }
    return proceduralPattern(input.uv, params.x);
}
)";

struct FrameConstants {
    Mat4 model;
    Mat4 viewProj;
    float params[4];
    float params2[4];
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

void SceneRenderer::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    context_ = context;
    createShaders(device);
    createGeometry(device);

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(FrameConstants);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    checkHr(device->CreateBuffer(&cbDesc, nullptr, &constantBuffer_), "CreateBuffer(constants)");

    D3D11_SAMPLER_DESC samplerDesc{};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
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
    checkHr(device->CreateBlendState(&blendDesc, &blendState_), "CreateBlendState");

    D3D11_RASTERIZER_DESC rastDesc{};
    rastDesc.FillMode = D3D11_FILL_SOLID;
    rastDesc.CullMode = D3D11_CULL_NONE;
    rastDesc.DepthClipEnable = TRUE;
    checkHr(device->CreateRasterizerState(&rastDesc, &rasterizerState_), "CreateRasterizerState");

    D3D11_DEPTH_STENCIL_DESC depthDesc{};
    depthDesc.DepthEnable = FALSE;
    depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    depthDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
    checkHr(device->CreateDepthStencilState(&depthDesc, &depthState_), "CreateDepthStencilState");

    // 1x1 white texture used when a panel has no capture content yet.
    const uint32_t whitePixel = 0xffffffffu;
    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = 1;
    texDesc.Height = 1;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initial{};
    initial.pSysMem = &whitePixel;
    initial.SysMemPitch = 4;
    checkHr(device->CreateTexture2D(&texDesc, &initial, &whiteTexture_), "CreateTexture2D(white)");
    checkHr(
        device->CreateShaderResourceView(whiteTexture_.Get(), nullptr, &whiteTextureSrv_),
        "CreateShaderResourceView(white)");
}

void SceneRenderer::createShaders(ID3D11Device* device) {
    ComPtr<ID3DBlob> vsBlob = compileShader("VSMain", "vs_5_0");
    ComPtr<ID3DBlob> psBlob = compileShader("PSMain", "ps_5_0");
    checkHr(
        device->CreateVertexShader(
            vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vertexShader_),
        "CreateVertexShader");
    checkHr(
        device->CreatePixelShader(
            psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &pixelShader_),
        "CreatePixelShader");

    const D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    checkHr(
        device->CreateInputLayout(
            layout,
            static_cast<UINT>(std::size(layout)),
            vsBlob->GetBufferPointer(),
            vsBlob->GetBufferSize(),
            &inputLayout_),
        "CreateInputLayout");
}

void SceneRenderer::createGeometry(ID3D11Device* device) {
    // Unit quad centered at origin in the XY plane, facing -Z.
    struct Vertex {
        float pos[3];
        float uv[2];
    };
    const Vertex vertices[] = {
        {{-0.5f, 0.5f, 0.0f}, {0.0f, 0.0f}},   // top-left
        {{0.5f, 0.5f, 0.0f}, {1.0f, 0.0f}},    // top-right
        {{0.5f, -0.5f, 0.0f}, {1.0f, 1.0f}},   // bottom-right
        {{-0.5f, -0.5f, 0.0f}, {0.0f, 1.0f}},  // bottom-left
    };
    const uint16_t indices[] = {0, 1, 2, 0, 2, 3};

    D3D11_BUFFER_DESC vbDesc{};
    vbDesc.ByteWidth = sizeof(vertices);
    vbDesc.Usage = D3D11_USAGE_IMMUTABLE;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vbData{};
    vbData.pSysMem = vertices;
    checkHr(device->CreateBuffer(&vbDesc, &vbData, &vertexBuffer_), "CreateBuffer(vb)");

    D3D11_BUFFER_DESC ibDesc{};
    ibDesc.ByteWidth = sizeof(indices);
    ibDesc.Usage = D3D11_USAGE_IMMUTABLE;
    ibDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA ibData{};
    ibData.pSysMem = indices;
    checkHr(device->CreateBuffer(&ibDesc, &ibData, &indexBuffer_), "CreateBuffer(ib)");
}

void SceneRenderer::render(
    D3D11PresentTarget& target,
    const Quat& cameraOrientation,
    float verticalFovRadians,
    float timeSeconds,
    const std::vector<SpatialPanel>& panels) {
    ID3D11DeviceContext* context = context_;

    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    ID3D11RenderTargetView* rtv = target.backBufferRtv();
    context->OMSetRenderTargets(1, &rtv, nullptr);
    context->ClearRenderTargetView(rtv, clearColor);

    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(target.width());
    viewport.Height = static_cast<float>(target.height());
    viewport.MaxDepth = 1.0f;
    context->RSSetViewports(1, &viewport);
    context->RSSetState(rasterizerState_.Get());

    context->VSSetShader(vertexShader_.Get(), nullptr, 0);
    context->PSSetShader(pixelShader_.Get(), nullptr, 0);
    context->IASetInputLayout(inputLayout_.Get());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const UINT stride = 5 * sizeof(float);
    const UINT offset = 0;
    context->IASetVertexBuffers(0, 1, vertexBuffer_.GetAddressOf(), &stride, &offset);
    context->IASetIndexBuffer(indexBuffer_.Get(), DXGI_FORMAT_R16_UINT, 0);
    context->OMSetBlendState(blendState_.Get(), nullptr, 0xffffffffu);
    context->OMSetDepthStencilState(depthState_.Get(), 0);
    context->PSSetSamplers(0, 1, sampler_.GetAddressOf());

    // Camera at origin; rotating the world by the inverse head orientation
    // keeps panels world-locked.
    const Mat4 view = Mat4::fromQuaternion(cameraOrientation.conjugate());
    const float aspect = static_cast<float>(target.width()) / static_cast<float>(target.height());
    const Mat4 projection = Mat4::perspectiveFovLH(verticalFovRadians, aspect, 0.05f, 100.0f);
    const Mat4 viewProj = view * projection;

    for (const SpatialPanel& panel : panels) {
        FrameConstants constants{};
        // Scale unit quad to panel dimensions, then translate into the world.
        Mat4 scale = Mat4::identity();
        scale.m[0] = panel.widthMeters;
        scale.m[5] = panel.heightMeters;
        constants.model = scale * Mat4::translation(panel.center);
        constants.viewProj = viewProj;
        constants.params[0] = timeSeconds;
        constants.params[1] = panel.useTexture && panel.texture ? 1.0f : 0.0f;
        constants.params[2] = panel.opacity;
        constants.params[3] = panel.widthMeters / panel.heightMeters;
        constants.params2[0] = static_cast<float>(panel.uvFlipMode);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        checkHr(
            context->Map(constantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped),
            "Map(constants)");
        std::memcpy(mapped.pData, &constants, sizeof(constants));
        context->Unmap(constantBuffer_.Get(), 0);
        context->VSSetConstantBuffers(0, 1, constantBuffer_.GetAddressOf());
        context->PSSetConstantBuffers(0, 1, constantBuffer_.GetAddressOf());

        ID3D11ShaderResourceView* srv =
            (panel.useTexture && panel.texture) ? panel.texture.Get() : whiteTextureSrv_.Get();
        context->PSSetShaderResources(0, 1, &srv);

        context->DrawIndexed(6, 0, 0);
    }
}

} // namespace glassdesk
