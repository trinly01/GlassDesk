#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <windows.h>
#include <dxgi1_6.h>
#include <d3d11.h>
#include <wrl.h>

namespace glassdesk {

// Owns the D3D11 device and waitable flip-model swapchain for one output.
// The device is created on the exact adapter that owns the target output,
// never on the adapter with the most memory.
class D3D11PresentTarget {
public:
    D3D11PresentTarget() = default;
    ~D3D11PresentTarget();
    D3D11PresentTarget(const D3D11PresentTarget&) = delete;
    D3D11PresentTarget& operator=(const D3D11PresentTarget&) = delete;

    // Creates a device on the adapter with the given LUID and a swapchain for hwnd.
    // Throws std::runtime_error on failure.
    void initialize(
        IDXGIAdapter1* adapter,
        HWND hwnd,
        uint32_t width,
        uint32_t height,
        uint32_t syncInterval = 1);

    // Waits for frame-latency slot, draws through the callback, presents.
    // Returns false if the device was removed or the swapchain needs recreation.
    bool waitFrameLatency(uint32_t timeoutMs = 100);

    void present();

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }
    IDXGISwapChain2* swapChain() const { return swapChain_.Get(); }
    ID3D11RenderTargetView* backBufferRtv() const { return backBufferRtv_.Get(); }
    // Debug: writes the current backbuffer as a BMP. Returns false on failure.
    bool dumpBackbufferToFile(const char* path);
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }

    DXGI_FRAME_STATISTICS frameStatistics() const;
    HRESULT lastDeviceRemovedReason() const;

private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> swapChain_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBufferTexture_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> backBufferRtv_;
    HANDLE frameLatencyWaitable_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t syncInterval_ = 1;
};

// Finds the DXGI adapter that owns the output with the given Win32 device name
// (e.g. L"\\\\.\\DISPLAY2"). Returns nullptr when not found.
Microsoft::WRL::ComPtr<IDXGIAdapter1> findAdapterForOutput(const std::wstring& outputDeviceName);

} // namespace glassdesk
