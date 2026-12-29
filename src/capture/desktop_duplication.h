#pragma once

#include <cstdint>
#include <memory>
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
    DesktopDuplication() = default;
    ~DesktopDuplication();
    DesktopDuplication(const DesktopDuplication&) = delete;
    DesktopDuplication& operator=(const DesktopDuplication&) = delete;

    // outputDeviceName: Win32 device name such as L"\\\\.\\DISPLAY1".
    // device/context: created on the adapter owning that output.
    void initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        const std::wstring& outputDeviceName);

    // Polls for a new frame without blocking. Copies it into the persistent
    // texture when available. Returns true when the texture was updated.
    // Handles access-lost by recreating the duplication on the next call.
    bool updateFrame();

    ID3D11ShaderResourceView* texture() const { return textureSrv_.Get(); }
    // Debug: copies the persistent texture to CPU memory (BGRA rows). Returns
    // false when no frame has been captured yet.
    bool dumpTextureToFile(const char* path);
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    // DXGI rotation of the desktop image: 1=identity, 2=90, 3=180, 4=270.
    // The texture data is in the panel-native unrotated orientation.
    int rotation() const { return rotation_; }
    bool active() const { return duplication_ != nullptr; }

    uint64_t framesCaptured() const { return framesCaptured_; }
    uint64_t timeouts() const { return timeouts_; }
    uint64_t accessLostCount() const { return accessLostCount_; }

private:
    void releaseDuplication();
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
    int rotation_ = 1;
    uint64_t framesCaptured_ = 0;
    uint64_t timeouts_ = 0;
    uint64_t accessLostCount_ = 0;
};

} // namespace glassdesk
