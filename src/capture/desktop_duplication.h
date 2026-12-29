#pragma once

#include <cstdint>
#include <string>
#include <windows.h>
#include <dxgi1_6.h>
#include <d3d11.h>
#include <wrl.h>

namespace glassdesk {

// Captures one desktop output with DXGI Desktop Duplication.
//
// The duplication must be created on a device belonging to the adapter that
// owns the captured output. When the render target is on the same adapter —
// the common GlassDesk case, because the glasses and the virtual monitors are
// all pinned to the iGPU — the captured frames stay in the same device memory
// and there is no cross-GPU copy at all.
class DesktopDuplication {
public:
    // outputDeviceName: Win32 device name such as L"\\\\.\\DISPLAY1".
    // device/context: created on the adapter owning that output.
    void initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        const std::wstring& outputDeviceName);

    // Polls for a new desktop image without blocking and copies it into the
    // persistent texture. If Windows revokes the duplication (lock screen, UAC,
    // mode change), it is recreated periodically and the last image is kept.
    void updateFrame();

    // Null until the first image arrives.
    ID3D11ShaderResourceView* texture() const { return textureSrv_.Get(); }
    // Texture size, in the panel's native orientation.
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    // Quarter turns that bring the texture upright.
    uint32_t quarterTurns() const { return quarterTurns_; }
    uint64_t framesCaptured() const { return framesCaptured_; }

private:
    bool createDuplication();
    bool copyFrameTexture(IDXGIResource* resource);

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    std::wstring outputDeviceName_;

    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> textureSrv_;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t quarterTurns_ = 0;
    bool needsImage_ = true;
    uint64_t retryAtMs_ = 0;
    uint64_t framesCaptured_ = 0;
};

} // namespace glassdesk
