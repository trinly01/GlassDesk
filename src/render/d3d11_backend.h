#pragma once

#include "render/frame_pacer.h"

#include <cstdint>
#include <string>

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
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

    // Throws std::runtime_error on failure.
    void initialize(IDXGIAdapter1* adapter, HWND hwnd, uint32_t width, uint32_t height);
    void setTiming(uint32_t refreshHz, float latchMarginMs);

    // Waits for a free frame slot. Returns false on timeout.
    bool waitForFrameSlot(uint32_t timeoutMs);
    // Sleeps until the latest safe moment to sample the head pose, and returns
    // that moment.
    int64_t waitForLatch();
    // Presents the frame whose pose was sampled at latchTime.
    void present(int64_t latchTime);

    const FramePacer& pacer() const { return pacer_; }
    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }
    ID3D11RenderTargetView* backBufferRtv() const { return backBufferRtv_.Get(); }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }

    // Debug frame capture, split for the render loop: snapshot() copies the
    // backbuffer into a persistent staging texture and must run before
    // present() discards it; writeSnapshotToFile() does the blocking map
    // and encode afterwards, in the slack past the present.
    bool snapshotBackbuffer();
    bool writeSnapshotToFile(const char* path);

private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> swapChain_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> backBufferRtv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> recordStaging_;
    uint32_t recordStagingWidth_ = 0;
    uint32_t recordStagingHeight_ = 0;
    HANDLE frameLatencyWaitable_ = nullptr;
    HANDLE latchTimer_ = nullptr;
    FramePacer pacer_;
    int64_t qpcFrequency_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
};

// Finds the DXGI adapter that owns the output with the given Win32 device name
// (e.g. L"\\\\.\\DISPLAY2"). Returns nullptr when not found.
Microsoft::WRL::ComPtr<IDXGIAdapter1> findAdapterForOutput(const std::wstring& outputDeviceName);

} // namespace glassdesk
