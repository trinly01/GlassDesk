#include "render/d3d11_backend.h"

#include <cstdio>
#include <format>
#include <fstream>
#include <stdexcept>
#include <string>

using Microsoft::WRL::ComPtr;

namespace glassdesk {
namespace {

void checkHr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        throw std::runtime_error(
            std::format("{} failed (hr=0x{:08x})", what, static_cast<uint32_t>(hr)));
    }
}

} // namespace

D3D11PresentTarget::~D3D11PresentTarget() {
    for (HANDLE handle : {frameLatencyWaitable_, latchTimer_}) {
        if (handle != nullptr) {
            CloseHandle(handle);
        }
    }
}

void D3D11PresentTarget::initialize(
    IDXGIAdapter1* adapter,
    HWND hwnd,
    uint32_t width,
    uint32_t height) {
    if (adapter == nullptr || hwnd == nullptr || width == 0 || height == 0) {
        throw std::invalid_argument("invalid present-target arguments");
    }
    width_ = width;
    height_ = height;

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

    checkHr(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_)), "GetBuffer(0)");
    checkHr(
        device_->CreateRenderTargetView(backBuffer_.Get(), nullptr, &backBufferRtv_),
        "CreateRenderTargetView");

    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    qpcFrequency_ = frequency.QuadPart;
    latchTimer_ = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (latchTimer_ == nullptr) {
        // Without the high-resolution timer the pose latch degenerates to
        // returning immediately, adding roughly one frame of latency to
        // every present. Degraded but functional - make it diagnosable.
        std::fprintf(stderr,
            "warning: high-resolution latch timer unavailable; "
            "pose latching adds about one frame of latency\n");
    }
}

void D3D11PresentTarget::setTiming(uint32_t refreshHz, float latchMarginMs) {
    pacer_.configure(
        qpcFrequency_, refreshHz, static_cast<int64_t>(latchMarginMs * qpcFrequency_ / 1000.0f));
}

bool D3D11PresentTarget::waitForFrameSlot(uint32_t timeoutMs) {
    return WaitForSingleObjectEx(frameLatencyWaitable_, timeoutMs, FALSE) == WAIT_OBJECT_0;
}

int64_t D3D11PresentTarget::waitForLatch() {
    DXGI_FRAME_STATISTICS stats{};
    if (SUCCEEDED(swapChain_->GetFrameStatistics(&stats)) && stats.SyncQPCTime.QuadPart != 0) {
        pacer_.onStatistics(
            stats.SyncQPCTime.QuadPart,
            stats.SyncRefreshCount,
            stats.PresentCount,
            stats.PresentRefreshCount);
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    LARGE_INTEGER delay{};
    delay.QuadPart =
        -(pacer_.latchTime(now.QuadPart) - now.QuadPart) * 10'000'000 / qpcFrequency_;
    if (delay.QuadPart < 0 && latchTimer_ != nullptr &&
        SetWaitableTimer(latchTimer_, &delay, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(latchTimer_, 100);
        QueryPerformanceCounter(&now);
    }
    return now.QuadPart;
}

void D3D11PresentTarget::present(int64_t latchTime) {
    checkHr(swapChain_->Present(1, 0), "Present");
    UINT presentId = 0;
    if (SUCCEEDED(swapChain_->GetLastPresentCount(&presentId))) {
        pacer_.onPresent(presentId, latchTime);
    }
}

ComPtr<IDXGIAdapter1> findAdapterForOutput(const std::wstring& outputDeviceName) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return nullptr;
    }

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
            if (SUCCEEDED(output->GetDesc(&desc)) &&
                outputDeviceName == desc.DeviceName) {
                return adapter;
            }
        }
    }
    return nullptr;
}

// The snapshot/encode split exists for the render loop's benefit: the copy
// is a cheap GPU-side operation that must happen before Present discards
// the backbuffer, while the map and file write are milliseconds of blocking
// that belong in the slack after Present, not in the latch-to-present
// window they used to inflate.
bool D3D11PresentTarget::snapshotBackbuffer() {
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer_->GetDesc(&desc);
    if (!recordStaging_ || recordStagingWidth_ != desc.Width ||
        recordStagingHeight_ != desc.Height) {
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        recordStaging_.Reset();
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &recordStaging_))) {
            return false;
        }
        recordStagingWidth_ = desc.Width;
        recordStagingHeight_ = desc.Height;
    }
    context_->CopyResource(recordStaging_.Get(), backBuffer_.Get());
    return true;
}

bool D3D11PresentTarget::writeSnapshotToFile(const char* path) {
    if (!recordStaging_) {
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    recordStaging_->GetDesc(&desc);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(recordStaging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }

    BITMAPINFOHEADER info{};
    info.biSize = sizeof(info);
    info.biWidth = static_cast<LONG>(desc.Width);
    info.biHeight = -static_cast<LONG>(desc.Height);  // top-down rows
    info.biPlanes = 1;
    info.biBitCount = 32;
    BITMAPFILEHEADER header{};
    header.bfType = 0x4d42;  // "BM"
    header.bfOffBits = sizeof(header) + sizeof(info);
    header.bfSize = header.bfOffBits + desc.Width * desc.Height * 4;

    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(&header), sizeof(header));
    file.write(reinterpret_cast<const char*>(&info), sizeof(info));
    for (UINT y = 0; y < desc.Height; ++y) {
        file.write(
            static_cast<const char*>(mapped.pData) + size_t{y} * mapped.RowPitch, desc.Width * 4);
    }
    context_->Unmap(recordStaging_.Get(), 0);
    return file.good();
}

} // namespace glassdesk
