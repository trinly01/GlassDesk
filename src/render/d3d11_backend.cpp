#include "render/d3d11_backend.h"

#include <stdexcept>
#include <string>

using Microsoft::WRL::ComPtr;

namespace glassdesk {
namespace {

[[noreturn]] void throwHr(HRESULT hr, const char* what) {
    std::string message = what;
    message += " (hr=0x" + std::to_string(static_cast<uint32_t>(hr)) + ")";
    throw std::runtime_error(message);
}

void checkHr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        throwHr(hr, what);
    }
}

} // namespace

D3D11PresentTarget::~D3D11PresentTarget() {
    // Release the waitable before the swapchain.
    if (frameLatencyWaitable_ != nullptr) {
        CloseHandle(frameLatencyWaitable_);
        frameLatencyWaitable_ = nullptr;
    }
    backBufferRtv_.Reset();
    swapChain_.Reset();
    context_.Reset();
    device_.Reset();
}

void D3D11PresentTarget::initialize(
    IDXGIAdapter1* adapter,
    HWND hwnd,
    uint32_t width,
    uint32_t height,
    uint32_t syncInterval) {
    if (adapter == nullptr || hwnd == nullptr || width == 0 || height == 0) {
        throw std::invalid_argument("invalid present-target arguments");
    }
    width_ = width;
    height_ = height;
    syncInterval_ = syncInterval;

    const UINT deviceFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const D3D_FEATURE_LEVEL requestedLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D_FEATURE_LEVEL actualLevel{};
    checkHr(
        D3D11CreateDevice(
            adapter,
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            deviceFlags,
            requestedLevels,
            static_cast<UINT>(std::size(requestedLevels)),
            D3D11_SDK_VERSION,
            &device_,
            &actualLevel,
            &context_),
        "D3D11CreateDevice on output-owning adapter");

    ComPtr<IDXGIDevice> dxgiDevice;
    checkHr(device_->QueryInterface(IID_PPV_ARGS(&dxgiDevice)), "query IDXGIDevice");
    ComPtr<IDXGIAdapter> deviceAdapter;
    checkHr(dxgiDevice->GetAdapter(&deviceAdapter), "get device adapter");
    ComPtr<IDXGIFactory2> factory;
    checkHr(deviceAdapter->GetParent(IID_PPV_ARGS(&factory)), "get DXGI factory");

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_NONE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
    fullscreen.Windowed = TRUE;

    ComPtr<IDXGISwapChain1> swapChain1;
    checkHr(
        factory->CreateSwapChainForHwnd(
            device_.Get(), hwnd, &desc, &fullscreen, nullptr, &swapChain1),
        "CreateSwapChainForHwnd");

    checkHr(swapChain1->QueryInterface(IID_PPV_ARGS(&swapChain_)), "query IDXGISwapChain2");

    // Frame latency 1 is the lowest-latency configuration for flip model.
    checkHr(swapChain_->SetMaximumFrameLatency(1), "SetMaximumFrameLatency(1)");
    frameLatencyWaitable_ = swapChain_->GetFrameLatencyWaitableObject();
    if (frameLatencyWaitable_ == nullptr) {
        throw std::runtime_error("GetFrameLatencyWaitableObject returned null");
    }

    // Prevent the legacy fullscreen-exclusive transition path; we stay borderless.
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    ComPtr<ID3D11Texture2D> backBuffer;
    checkHr(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer)), "GetBuffer(0)");
    checkHr(
        device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &backBufferRtv_),
        "CreateRenderTargetView");
}

bool D3D11PresentTarget::waitFrameLatency(uint32_t timeoutMs) {
    const DWORD result = WaitForSingleObjectEx(frameLatencyWaitable_, timeoutMs, FALSE);
    return result == WAIT_OBJECT_0;
}

void D3D11PresentTarget::present() {
    const HRESULT hr = swapChain_->Present(syncInterval_, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        throw std::runtime_error("device removed during present");
    }
}

DXGI_FRAME_STATISTICS D3D11PresentTarget::frameStatistics() const {
    DXGI_FRAME_STATISTICS stats{};
    if (swapChain_) {
        swapChain_->GetFrameStatistics(&stats);
    }
    return stats;
}

HRESULT D3D11PresentTarget::lastDeviceRemovedReason() const {
    return device_ ? device_->GetDeviceRemovedReason() : S_OK;
}

ComPtr<IDXGIAdapter1> findAdapterForOutput(const std::wstring& outputDeviceName) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return nullptr;
    }

    for (UINT adapterIndex = 0;; ++adapterIndex) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(adapterIndex, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        for (UINT outputIndex = 0;; ++outputIndex) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(outputIndex, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)) &&
                outputDeviceName == desc.DeviceName) {
                return adapter;
            }
        }
    }
    return nullptr;
}

} // namespace glassdesk
