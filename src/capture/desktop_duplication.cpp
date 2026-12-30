#include "capture/desktop_duplication.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <d3dcompiler.h>

using Microsoft::WRL::ComPtr;

namespace glassdesk {
namespace {

const char* kCursorShaderSource = R"(
cbuffer CursorConstants : register(b0) {
    // x, y, w, h in output texture pixels.
    float4 rect;
    float2 texSize;
};

struct PSInput {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

Texture2D cursorTexture : register(t0);
SamplerState cursorSampler : register(s0);

PSInput VSMain(uint id : SV_VertexID) {
    float2 uv = float2(id & 1, id >> 1);
    float2 px = rect.xy + uv * rect.zw;
    PSInput output;
    output.pos = float4(px.x / texSize.x * 2.0 - 1.0, 1.0 - px.y / texSize.y * 2.0, 0.0, 1.0);
    output.uv = uv;
    return output;
}

float4 PSMain(PSInput input) : SV_Target {
    return cursorTexture.Sample(cursorSampler, input.uv);
}
)";

bool debugDumpEnabled() {
    static const bool enabled = [] {
        char* value = nullptr;
        size_t len = 0;
        const bool set =
            _dupenv_s(&value, &len, "GLASSDESK_DEBUG_DUMP") == 0 && value != nullptr;
        std::free(value);
        return set;
    }();
    return enabled;
}

} // namespace

void DesktopDuplication::initialize(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    const std::wstring& outputDeviceName) {
    if (device == nullptr || context == nullptr || outputDeviceName.empty()) {
        throw std::invalid_argument("invalid duplication arguments");
    }
    device_ = device;
    context_ = context;
    outputDeviceName_ = outputDeviceName;
    if (!createDuplication()) {
        throw std::runtime_error("failed to create desktop duplication for the output");
    }

    ComPtr<ID3DBlob> vsBlob;
    ComPtr<ID3DBlob> errors;
    HRESULT hr = D3DCompile(
        kCursorShaderSource,
        std::char_traits<char>::length(kCursorShaderSource),
        "glassdesk_cursor",
        nullptr,
        nullptr,
        "VSMain",
        "vs_4_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &vsBlob,
        &errors);
    if (FAILED(hr)) {
        throw std::runtime_error("cursor vertex shader compile failed");
    }
    if (FAILED(device_->CreateVertexShader(
            vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &cursorVs_))) {
        throw std::runtime_error("cursor vertex shader creation failed");
    }
    ComPtr<ID3DBlob> psBlob;
    hr = D3DCompile(
        kCursorShaderSource,
        std::char_traits<char>::length(kCursorShaderSource),
        "glassdesk_cursor",
        nullptr,
        nullptr,
        "PSMain",
        "ps_4_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &psBlob,
        &errors);
    if (FAILED(hr) ||
        FAILED(device_->CreatePixelShader(
            psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &cursorPs_))) {
        throw std::runtime_error("cursor pixel shader creation failed");
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = 32;
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&cbDesc, nullptr, &cursorConstants_))) {
        throw std::runtime_error("cursor constant buffer creation failed");
    }

    D3D11_BLEND_DESC blendDesc{};
    blendDesc.RenderTarget[0].BlendEnable = TRUE;
    blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&blendDesc, &cursorBlend_))) {
        throw std::runtime_error("cursor blend state creation failed");
    }

    // Inversion layer: src*(1-dst) + dst*(1-src) approximates the bitwise XOR
    // the hardware cursor applies, the same blend FFmpeg's ddagrab uses.
    D3D11_BLEND_DESC xorBlendDesc{};
    xorBlendDesc.RenderTarget[0].BlendEnable = TRUE;
    xorBlendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_INV_DEST_COLOR;
    xorBlendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_COLOR;
    xorBlendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    xorBlendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    xorBlendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    xorBlendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    xorBlendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&xorBlendDesc, &cursorXorBlend_))) {
        throw std::runtime_error("cursor xor blend state creation failed");
    }

    D3D11_SAMPLER_DESC samplerDesc{};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(device_->CreateSamplerState(&samplerDesc, &cursorSampler_))) {
        throw std::runtime_error("cursor sampler creation failed");
    }
}

bool DesktopDuplication::createDuplication() {
    // Find the output across every adapter, not just the presentation
    // device's: outputs owned by a foreign adapter (the RTX eGPU monitor)
    // capture through the CPU-transfer path instead of failing.
    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
        return false;
    }
    ComPtr<IDXGIAdapter> ownAdapter;
    if (FAILED(dxgiDevice->GetAdapter(&ownAdapter))) {
        return false;
    }
    LUID ownLuid{};
    DXGI_ADAPTER_DESC ownDesc{};
    if (SUCCEEDED(ownAdapter->GetDesc(&ownDesc))) {
        ownLuid = ownDesc.AdapterLuid;
    }

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return false;
    }
    ComPtr<IDXGIOutput> targetOutput;
    ComPtr<IDXGIAdapter1> owningAdapter;
    bool sameAdapter = false;
    for (UINT adapterIndex = 0;; ++adapterIndex) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(adapterIndex, &adapter))) {
            break;
        }
        for (UINT outputIndex = 0;; ++outputIndex) {
            ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(outputIndex, &output))) {
                break;
            }
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)) && outputDeviceName_ == desc.DeviceName) {
                targetOutput = output;
                owningAdapter = adapter;
                DXGI_ADAPTER_DESC1 adapterDesc{};
                if (SUCCEEDED(adapter->GetDesc1(&adapterDesc))) {
                    sameAdapter = adapterDesc.AdapterLuid.HighPart == ownLuid.HighPart &&
                        adapterDesc.AdapterLuid.LowPart == ownLuid.LowPart;
                }
                break;
            }
        }
        if (targetOutput) {
            break;
        }
    }
    if (!targetOutput) {
        return false;
    }

    crossDevice_ = !sameAdapter;
    ID3D11Device* duplicationDevice = device_;
    if (crossDevice_) {
        // Cross-vendor shared textures were measured to fail, so the only
        // sanctioned path is duplication on the owning adapter plus a CPU
        // transfer. The device is tiny: duplication and one staging texture.
        foreignDevice_.Reset();
        foreignContext_.Reset();
        foreignStaging_.Reset();
        D3D_FEATURE_LEVEL level;
        if (FAILED(D3D11CreateDevice(owningAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                &foreignDevice_, &level, &foreignContext_))) {
            return false;
        }
        duplicationDevice = foreignDevice_.Get();
    }

    ComPtr<IDXGIOutput1> output1;
    if (FAILED(targetOutput->QueryInterface(IID_PPV_ARGS(&output1)))) {
        return false;
    }
    duplication_.Reset();
    if (FAILED(output1->DuplicateOutput(duplicationDevice, &duplication_))) {
        return false;
    }

    DXGI_OUTDUPL_DESC desc{};
    duplication_->GetDesc(&desc);
    quarterTurns_ = desc.Rotation <= DXGI_MODE_ROTATION_IDENTITY ? 0 : 5u - desc.Rotation;
    needsImage_ = true;
    return true;
}

void DesktopDuplication::updateFrame() {
    if (!duplication_) {
        // DuplicateOutput is slow and keeps failing while the secure desktop is
        // shown, so it must not run on every frame.
        const uint64_t nowMs = GetTickCount64();
        if (nowMs < retryAtMs_) {
            return;
        }
        retryAtMs_ = nowMs + 250;
        if (!createDuplication()) {
            return;
        }
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo{};
    ComPtr<IDXGIResource> resource;
    const HRESULT hr = duplication_->AcquireNextFrame(0, &frameInfo, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        return;
    }
    if (FAILED(hr)) {
        duplication_.Reset();
        return;
    }

    bool shapeChanged = false;
    if (frameInfo.PointerShapeBufferSize > 0) {
        shapeChanged = readPointerShape(duplication_.Get(), frameInfo.PointerShapeBufferSize);
    }

    // PointerPosition is only populated on pointer-generated frames
    // (LastPresentTime == 0) and shape updates. On ordinary desktop-present
    // frames DXGI reports Visible=0 at (0,0); trusting it would erase the
    // cursor every time the desktop image changes, so the last pointer state
    // is kept until a frame that actually carries pointer data arrives.
    const bool pointerData =
        frameInfo.LastPresentTime.QuadPart == 0 || frameInfo.PointerShapeBufferSize > 0;
    bool pointerChanged = false;
    if (pointerData) {
        pointerChanged =
            (frameInfo.PointerPosition.Visible != 0) != cursorVisible_ ||
            (frameInfo.PointerPosition.Visible &&
             (frameInfo.PointerPosition.Position.x != cursorX_ ||
              frameInfo.PointerPosition.Position.y != cursorY_));
        cursorVisible_ = frameInfo.PointerPosition.Visible != 0;
        cursorX_ = frameInfo.PointerPosition.Position.x;
        cursorY_ = frameInfo.PointerPosition.Position.y;
    }

    // A zero present time means only the mouse pointer changed; such frames
    // carry no desktop texture, so the resource can be null.
    const bool newImage =
        resource.Get() != nullptr &&
        (needsImage_ || frameInfo.LastPresentTime.QuadPart != 0) &&
        copyFrameTexture(resource.Get());
    if (newImage) {
        needsImage_ = false;
    }
    if (newImage || pointerChanged || shapeChanged) {
        composeFrame();
        ++framesCaptured_;
    }
    duplication_->ReleaseFrame();
}

bool DesktopDuplication::copyFrameTexture(IDXGIResource* resource) {
    ComPtr<ID3D11Texture2D> frameTexture;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&frameTexture)))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC frameDesc{};
    frameTexture->GetDesc(&frameDesc);
    if (!baseTexture_ || width_ != frameDesc.Width || height_ != frameDesc.Height) {
        D3D11_TEXTURE2D_DESC copyDesc{};
        copyDesc.Width = frameDesc.Width;
        copyDesc.Height = frameDesc.Height;
        copyDesc.MipLevels = 1;
        copyDesc.ArraySize = 1;
        copyDesc.Format = frameDesc.Format;
        copyDesc.SampleDesc.Count = 1;
        copyDesc.Usage = crossDevice_ ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (crossDevice_) {
            copyDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        }

        baseTexture_.Reset();
        if (FAILED(device_->CreateTexture2D(&copyDesc, nullptr, &baseTexture_))) {
            return false;
        }

        // The composite is a pure GPU resource: it is never mapped, only
        // CopyResource'd into and rendered out of. The dynamic usage and CPU
        // access of the cross-device base texture must not leak into it -
        // D3D11 rejects DYNAMIC usage combined with render-target binding,
        // which silently killed every cross-device frame before this reset.
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.CPUAccessFlags = 0;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        compositeTexture_.Reset();
        compositeSrv_.Reset();
        compositeRtv_.Reset();
        if (FAILED(device_->CreateTexture2D(&copyDesc, nullptr, &compositeTexture_)) ||
            FAILED(device_->CreateShaderResourceView(compositeTexture_.Get(), nullptr, &compositeSrv_)) ||
            FAILED(device_->CreateRenderTargetView(compositeTexture_.Get(), nullptr, &compositeRtv_))) {
            compositeTexture_.Reset();
            compositeSrv_.Reset();
            compositeRtv_.Reset();
            return false;
        }
        width_ = frameDesc.Width;
        height_ = frameDesc.Height;
    }

    if (!crossDevice_) {
        context_->CopyResource(baseTexture_.Get(), frameTexture.Get());
        return true;
    }

    // Cross-device transfer: copy into the foreign staging texture, then one
    // CPU memcpy straight into the mapped presentation texture. Measured at
    // ~1.2 ms per 1080p frame on the target handheld, and only paid when the
    // foreign desktop actually changes.
    if (!foreignStaging_) {
        D3D11_TEXTURE2D_DESC stagingDesc{};
        stagingDesc.Width = frameDesc.Width;
        stagingDesc.Height = frameDesc.Height;
        stagingDesc.MipLevels = 1;
        stagingDesc.ArraySize = 1;
        stagingDesc.Format = frameDesc.Format;
        stagingDesc.SampleDesc.Count = 1;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(foreignDevice_->CreateTexture2D(&stagingDesc, nullptr, &foreignStaging_))) {
            return false;
        }
    }
    foreignContext_->CopyResource(foreignStaging_.Get(), frameTexture.Get());

    D3D11_MAPPED_SUBRESOURCE source{};
    if (FAILED(foreignContext_->Map(foreignStaging_.Get(), 0, D3D11_MAP_READ, 0, &source))) {
        return false;
    }
    D3D11_MAPPED_SUBRESOURCE dest{};
    const HRESULT destHr = context_->Map(baseTexture_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &dest);
    if (FAILED(destHr)) {
        foreignContext_->Unmap(foreignStaging_.Get(), 0);
        return false;
    }
    const uint32_t rowBytes = frameDesc.Width * 4;
    for (uint32_t row = 0; row < frameDesc.Height; ++row) {
        memcpy(static_cast<uint8_t*>(dest.pData) + static_cast<size_t>(row) * dest.RowPitch,
            static_cast<const uint8_t*>(source.pData) + static_cast<size_t>(row) * source.RowPitch,
            rowBytes);
    }
    context_->Unmap(baseTexture_.Get(), 0);
    foreignContext_->Unmap(foreignStaging_.Get(), 0);
    return true;
}

// Rotates a BGRA bitmap one quarter turn clockwise. The cursor shape arrives
// in the orientation of the rotated desktop, but compositing happens in the
// panel's native texture space, so shape, hotspot and position all rotate the
// same way the desktop content does.
std::vector<uint8_t> rotateQuarterCw(
    const std::vector<uint8_t>& src, uint32_t width, uint32_t height) {
    std::vector<uint8_t> dst(src.size());
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t nx = height - 1 - y;
            const uint32_t ny = x;
            const uint8_t* spx = src.data() + (static_cast<size_t>(y) * width + x) * 4;
            uint8_t* dpx = dst.data() + (static_cast<size_t>(ny) * height + nx) * 4;
            dpx[0] = spx[0];
            dpx[1] = spx[1];
            dpx[2] = spx[2];
            dpx[3] = spx[3];
        }
    }
    return dst;
}

bool DesktopDuplication::readPointerShape(IDXGIOutputDuplication* duplication, uint32_t bufferSize) {
    shapeScratch_.resize(bufferSize);
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo{};
    UINT written = 0;
    if (FAILED(duplication->GetFramePointerShape(
            bufferSize, shapeScratch_.data(), &written, &shapeInfo))) {
        return false;
    }
    if (shapeInfo.Width == 0 || shapeInfo.Height == 0) {
        return false;
    }

    // DXGI cursor shapes carry no ordinary alpha channel. MONOCHROME is a
    // 1bpp AND mask followed by a 1bpp XOR mask; MASKED_COLOR stores a
    // blend-mode flag in the alpha byte (0x00 = replace with RGB, 0xFF = XOR
    // RGB with the screen pixel); COLOR is straight BGRA with real coverage.
    // Decode into a normal alpha layer plus an optional inversion layer that
    // is drawn with an XOR-style blend state, matching how the hardware
    // cursor composites.
    const uint32_t srcW = shapeInfo.Width;
    const uint32_t srcH = shapeInfo.Height;
    const bool mono = shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
    const bool masked = shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR;
    const uint32_t pitch = shapeInfo.Pitch != 0
        ? shapeInfo.Pitch
        : (mono ? ((srcW + 31) / 32) * 4 : srcW * 4);
    const uint32_t outH = mono ? srcH / 2 : srcH;
    const size_t monoNeed = static_cast<size_t>(pitch) * (srcH - 1) + (srcW + 7) / 8;
    const size_t colorNeed = static_cast<size_t>(pitch) * (srcH - 1) + srcW * 4;
    if (written < (mono ? monoNeed : colorNeed)) {
        return false;
    }

    std::vector<uint8_t> bgra(static_cast<size_t>(srcW) * outH * 4, 0);
    std::vector<uint8_t> bgraXor;
    bool hasXor = false;

    if (mono) {
        bgraXor.assign(bgra.size(), 0);
        const size_t xorPlane = static_cast<size_t>(outH) * pitch;
        for (uint32_t y = 0; y < outH; ++y) {
            for (uint32_t x = 0; x < srcW; ++x) {
                const uint32_t byteIndex = y * pitch + x / 8;
                const uint8_t mask = static_cast<uint8_t>(0x80 >> (x % 8));
                const bool andBit = (shapeScratch_[byteIndex] & mask) != 0;
                const bool xorBit =
                    (shapeScratch_[xorPlane + byteIndex] & mask) != 0;
                const size_t pxIndex = (static_cast<size_t>(y) * srcW + x) * 4;
                uint8_t* px = bgra.data() + pxIndex;
                uint8_t* xx = bgraXor.data() + pxIndex;
                if (!andBit && !xorBit) {
                    px[3] = 255;  // solid black
                } else if (!andBit && xorBit) {
                    px[0] = px[1] = px[2] = 255;
                    px[3] = 255;  // solid white
                } else if (andBit && xorBit) {
                    xx[0] = xx[1] = xx[2] = 255;
                    xx[3] = 255;  // inversion
                    hasXor = true;
                }
                // AND=1, XOR=0 leaves both layers transparent.
            }
        }
    } else if (masked) {
        bgraXor.assign(bgra.size(), 0);
        for (uint32_t y = 0; y < srcH; ++y) {
            const uint8_t* row = shapeScratch_.data() + static_cast<size_t>(y) * pitch;
            for (uint32_t x = 0; x < srcW; ++x) {
                const uint8_t* spx = row + x * 4;
                const size_t pxIndex = (static_cast<size_t>(y) * srcW + x) * 4;
                uint8_t* px = bgra.data() + pxIndex;
                uint8_t* xx = bgraXor.data() + pxIndex;
                px[0] = spx[0];
                px[1] = spx[1];
                px[2] = spx[2];
                xx[0] = spx[0];
                xx[1] = spx[1];
                xx[2] = spx[2];
                if (spx[3] == 0) {
                    px[3] = 255;  // replace with RGB
                } else {
                    xx[3] = 255;  // XOR with screen
                    hasXor = true;
                }
            }
        }
    } else {
        for (uint32_t y = 0; y < srcH; ++y) {
            std::memcpy(
                bgra.data() + static_cast<size_t>(y) * srcW * 4,
                shapeScratch_.data() + static_cast<size_t>(y) * pitch,
                static_cast<size_t>(srcW) * 4);
        }
    }

    uint32_t shapeWidth = srcW;
    uint32_t shapeHeight = outH;
    int32_t hotX = shapeInfo.HotSpot.x;
    int32_t hotY = shapeInfo.HotSpot.y;
    for (uint32_t turn = 0; turn < quarterTurns_; ++turn) {
        bgra = rotateQuarterCw(bgra, shapeWidth, shapeHeight);
        if (hasXor) {
            bgraXor = rotateQuarterCw(bgraXor, shapeWidth, shapeHeight);
        }
        const int32_t nhx = static_cast<int32_t>(shapeHeight) - 1 - hotY;
        hotY = hotX;
        hotX = nhx;
        const uint32_t swap = shapeWidth;
        shapeWidth = shapeHeight;
        shapeHeight = swap;
    }

    if (debugDumpEnabled()) {
        auto dumpLayer = [](const char* name, const std::vector<uint8_t>& px,
                            uint32_t w, uint32_t h) {
            FILE* f = nullptr;
            if (fopen_s(&f, name, "wb") != 0 || f == nullptr) {
                return;
            }
            fwrite(&w, 4, 1, f);
            fwrite(&h, 4, 1, f);
            fwrite(px.data(), 1, px.size(), f);
            fclose(f);
        };
        dumpLayer("cursor_normal.bin", bgra, shapeWidth, shapeHeight);
        if (hasXor) {
            dumpLayer("cursor_xor.bin", bgraXor, shapeWidth, shapeHeight);
        }
    }

    cursorTexture_.Reset();
    cursorSrv_.Reset();
    cursorXorTexture_.Reset();
    cursorXorSrv_.Reset();
    if (!createCursorTexture(bgra, shapeWidth, shapeHeight, cursorTexture_, cursorSrv_)) {
        cursorValid_ = false;
        return false;
    }
    if (hasXor) {
        // Best effort: the cursor still renders without its inversion layer.
        createCursorTexture(bgraXor, shapeWidth, shapeHeight, cursorXorTexture_, cursorXorSrv_);
    }
    cursorWidth_ = shapeWidth;
    cursorHeight_ = shapeHeight;
    cursorHotX_ = hotX;
    cursorHotY_ = hotY;
    cursorValid_ = true;
    return true;
}

bool DesktopDuplication::createCursorTexture(
    const std::vector<uint8_t>& bgra,
    uint32_t width,
    uint32_t height,
    ComPtr<ID3D11Texture2D>& texture,
    ComPtr<ID3D11ShaderResourceView>& srv) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initial{};
    initial.pSysMem = bgra.data();
    initial.SysMemPitch = width * 4;

    const HRESULT hrTex = device_->CreateTexture2D(&desc, &initial, texture.GetAddressOf());
    const HRESULT hrSrv = SUCCEEDED(hrTex)
        ? device_->CreateShaderResourceView(texture.Get(), nullptr, srv.GetAddressOf())
        : hrTex;
    if (FAILED(hrTex) || FAILED(hrSrv)) {
        fprintf(stderr, "cursor texture creation failed: tex=%08lx srv=%08lx %ux%u\n",
            (unsigned long)hrTex, (unsigned long)hrSrv, (unsigned)width, (unsigned)height);
        return false;
    }
    return true;
}


// Temporary diagnostic: dump the composite texture to verify cursor alpha.
static void dumpCompositeDebug(ID3D11Device* device, ID3D11DeviceContext* context,
                               ID3D11Texture2D* texture, int index) {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return;
    context->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return;
    char path[64];
    std::snprintf(path, sizeof(path), "composite_%03d.bin", index);
    FILE* f = nullptr;
    fopen_s(&f, path, "wb");
    if (f) {
        for (UINT y = 0; y < desc.Height; ++y) {
            fwrite(static_cast<const char*>(mapped.pData) + size_t{y} * mapped.RowPitch,
                   1, desc.Width * 4, f);
        }
        fclose(f);
    }
    context->Unmap(staging.Get(), 0);
}

void DesktopDuplication::composeFrame() {
    if (!baseTexture_ || !compositeTexture_) {
        return;
    }
    context_->CopyResource(compositeTexture_.Get(), baseTexture_.Get());
    if (!cursorVisible_ || !cursorValid_) {
        return;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(cursorConstants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return;
    }
    // The pointer position arrives in desktop coordinates; the texture is in
    // the panel's native orientation. Rotate it exactly like the content:
    // each clockwise quarter turn maps (x, y) to (height - 1 - y, x) inside
    // the rotating rectangle.
    int32_t px = cursorX_;
    int32_t py = cursorY_;
    int32_t rectWidth = static_cast<int32_t>(quarterTurns_ % 2 == 0 ? width_ : height_);
    int32_t rectHeight = static_cast<int32_t>(quarterTurns_ % 2 == 0 ? height_ : width_);
    for (uint32_t turn = 0; turn < quarterTurns_; ++turn) {
        const int32_t nx = rectHeight - 1 - py;
        py = px;
        px = nx;
        const int32_t swap = rectWidth;
        rectWidth = rectHeight;
        rectHeight = swap;
    }
    float* constants = static_cast<float*>(mapped.pData);
    constants[0] = static_cast<float>(px - cursorHotX_);
    constants[1] = static_cast<float>(py - cursorHotY_);
    constants[2] = static_cast<float>(cursorWidth_);
    constants[3] = static_cast<float>(cursorHeight_);
    constants[4] = static_cast<float>(width_);
    constants[5] = static_cast<float>(height_);
    context_->Unmap(cursorConstants_.Get(), 0);

    ID3D11RenderTargetView* rtv = compositeRtv_.Get();
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(width_);
    viewport.Height = static_cast<float>(height_);
    viewport.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &viewport);

    context_->VSSetShader(cursorVs_.Get(), nullptr, 0);
    context_->VSSetConstantBuffers(0, 1, cursorConstants_.GetAddressOf());
    context_->PSSetShader(cursorPs_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, cursorConstants_.GetAddressOf());
    context_->PSSetShaderResources(0, 1, cursorSrv_.GetAddressOf());
    context_->PSSetSamplers(0, 1, cursorSampler_.GetAddressOf());
    const float blendFactor[4] = {};
    context_->OMSetBlendState(cursorBlend_.Get(), blendFactor, 0xffffffff);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context_->IASetInputLayout(nullptr);
    context_->Draw(4, 0);

    if (cursorXorSrv_) {
        context_->PSSetShaderResources(0, 1, cursorXorSrv_.GetAddressOf());
        context_->OMSetBlendState(cursorXorBlend_.Get(), blendFactor, 0xffffffff);
        context_->Draw(4, 0);
    }

    // The composite texture samples as a panel input later; unbind everything
    // so render state never leaks across subsystems.
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11RenderTargetView* nullRtv = nullptr;
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);
    context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    static int dumpOnce = 0;
    if (debugDumpEnabled() && dumpOnce++ == 0) {
        dumpCompositeDebug(device_, context_, compositeTexture_.Get(), 0);
    }
}

} // namespace glassdesk
