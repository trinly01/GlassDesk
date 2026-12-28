#include "capture/desktop_duplication.h"

#include <stdexcept>

using Microsoft::WRL::ComPtr;

namespace glassdesk {

DesktopDuplication::~DesktopDuplication() {
    releaseDuplication();
}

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

void DesktopDuplication::releaseDuplication() {
    duplication_.Reset();
}

bool DesktopDuplication::createDuplication() {
    releaseDuplication();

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
        if (adapter->EnumOutputs(index, &output) == DXGI_ERROR_NOT_FOUND) {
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

    // Allocate the persistent copy texture once the first frame tells us the
    // real size; preallocate from the output description for the common case.
    DXGI_OUTDUPL_DESC duplicationDesc{};
    duplication_->GetDesc(&duplicationDesc);
    width_ = duplicationDesc.ModeDesc.Width;
    height_ = duplicationDesc.ModeDesc.Height;
    return width_ != 0 && height_ != 0;
}

bool DesktopDuplication::updateFrame() {
    if (!duplication_) {
        return createDuplication() && duplication_;
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo{};
    ComPtr<IDXGIResource> resource;
    const HRESULT hr = duplication_->AcquireNextFrame(0, &frameInfo, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        ++timeouts_;
        return false;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
        ++accessLostCount_;
        releaseDuplication();
        return false;
    }
    if (FAILED(hr)) {
        return false;
    }

    const bool copied = copyFrameTexture(resource.Get());
    duplication_->ReleaseFrame();
    if (copied) {
        ++framesCaptured_;
    }
    return copied;
}

bool DesktopDuplication::copyFrameTexture(IDXGIResource* resource) {
    ComPtr<ID3D11Texture2D> frameTexture;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&frameTexture)))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC frameDesc{};
    frameTexture->GetDesc(&frameDesc);
    if (frameDesc.Width == 0 || frameDesc.Height == 0) {
        return false;
    }

    if (!texture_ || width_ != frameDesc.Width || height_ != frameDesc.Height) {
        width_ = frameDesc.Width;
        height_ = frameDesc.Height;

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
    }

    context_->CopyResource(texture_.Get(), frameTexture.Get());
    return true;
}

} // namespace glassdesk
