#include "capture/desktop_duplication.h"

#include <stdexcept>

using Microsoft::WRL::ComPtr;

namespace glassdesk {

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
}

bool DesktopDuplication::createDuplication() {
    // Find the output object on the device adapter.
    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
        return false;
    }
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(&adapter))) {
        return false;
    }

    ComPtr<IDXGIOutput> targetOutput;
    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIOutput> output;
        if (FAILED(adapter->EnumOutputs(index, &output))) {
            break;
        }
        DXGI_OUTPUT_DESC desc{};
        if (SUCCEEDED(output->GetDesc(&desc)) && outputDeviceName_ == desc.DeviceName) {
            targetOutput = output;
            break;
        }
    }
    if (!targetOutput) {
        return false;
    }

    ComPtr<IDXGIOutput1> output1;
    if (FAILED(targetOutput->QueryInterface(IID_PPV_ARGS(&output1)))) {
        return false;
    }
    if (FAILED(output1->DuplicateOutput(device_, &duplication_))) {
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

    // A zero present time means only the mouse pointer changed.
    if ((needsImage_ || frameInfo.LastPresentTime.QuadPart != 0) &&
        copyFrameTexture(resource.Get())) {
        needsImage_ = false;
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
    if (!texture_ || width_ != frameDesc.Width || height_ != frameDesc.Height) {
        D3D11_TEXTURE2D_DESC copyDesc{};
        copyDesc.Width = frameDesc.Width;
        copyDesc.Height = frameDesc.Height;
        copyDesc.MipLevels = 1;
        copyDesc.ArraySize = 1;
        copyDesc.Format = frameDesc.Format;
        copyDesc.SampleDesc.Count = 1;
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        texture_.Reset();
        textureSrv_.Reset();
        if (FAILED(device_->CreateTexture2D(&copyDesc, nullptr, &texture_))) {
            return false;
        }
        if (FAILED(device_->CreateShaderResourceView(texture_.Get(), nullptr, &textureSrv_))) {
            texture_.Reset();
            return false;
        }
        width_ = frameDesc.Width;
        height_ = frameDesc.Height;
    }

    context_->CopyResource(texture_.Get(), frameTexture.Get());
    return true;
}

} // namespace glassdesk
