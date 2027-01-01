#include "capture/desktop_duplication.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <immintrin.h>
#include <d3dcompiler.h>

using Microsoft::WRL::ComPtr;

namespace glassdesk {
namespace {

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

// Fetches one frame's rectangle list (dirty or move) through the
// duplication getters. Both reject a null buffer, so the scratch vector is
// pre-sized and grown only when DXGI_ERROR_MORE_DATA reports the required
// byte count. Must be called between AcquireNextFrame and ReleaseFrame.
// Returns the number of rectangles written, or -1 on failure - a failed
// query must never be mistaken for "no changes", which would silently
// discard real desktop updates.
template <typename RectT>
int fetchFrameRects(
    IDXGIOutputDuplication* duplication,
    HRESULT (IDXGIOutputDuplication::*query)(UINT, RectT*, UINT*),
    std::vector<RectT>& rects) {
    if (rects.empty()) {
        rects.resize(64);
    }
    UINT sizeOrCount = 0;
    HRESULT hr = (duplication->*query)(
        static_cast<UINT>(rects.size() * sizeof(RectT)), rects.data(), &sizeOrCount);
    if (hr == DXGI_ERROR_MORE_DATA) {
        rects.resize(sizeOrCount / sizeof(RectT));
        hr = (duplication->*query)(
            static_cast<UINT>(rects.size() * sizeof(RectT)), rects.data(), &sizeOrCount);
    }
    if (FAILED(hr)) {
        return -1;
    }
    return static_cast<int>(sizeOrCount / sizeof(RectT));
}

// Streaming loads for write-combining memory: mapped USAGE_STAGING surfaces
// are uncached on most drivers, where ordinary loads run several times
// slower than MOVNTDQA. Alignment is not guaranteed for vector storage or
// driver pitches, so unaligned rows fall back to memcpy; aligned bulk runs
// use the streaming path. SSE4.1 is universal on every CPU this targets.
void copyStagingRows(uint8_t* dst, size_t dstPitch,
    const uint8_t* src, size_t srcPitch,
    uint32_t width, uint32_t height) {
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    const bool aligned =
        (reinterpret_cast<uintptr_t>(dst) & 15) == 0 &&
        (reinterpret_cast<uintptr_t>(src) & 15) == 0 &&
        (dstPitch & 15) == 0 && (srcPitch & 15) == 0;
    for (uint32_t row = 0; row < height; ++row) {
        uint8_t* d = dst + static_cast<size_t>(row) * dstPitch;
        const uint8_t* s = src + static_cast<size_t>(row) * srcPitch;
        if (aligned) {
            size_t off = 0;
            for (; off + 16 <= rowBytes; off += 16) {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d + off),
                    _mm_stream_load_si128(reinterpret_cast<const __m128i*>(s + off)));
            }
            for (; off < rowBytes; ++off) {
                d[off] = s[off];
            }
        } else {
            memcpy(d, s, rowBytes);
        }
    }
    _mm_sfence();
}

// Clamps a driver rectangle into the frame bounds. Coordinates are expected
// inside the image, but an out-of-bounds rect would wrap to a huge UINT
// offset and be silently dropped by the copy calls - lost coverage with no
// diagnostic. Anything fully outside collapses to empty and is dropped by
// the caller.
RECT sanitizeRect(const RECT& r, uint32_t width, uint32_t height) {
    RECT clamped{};
    clamped.left = std::clamp<LONG>(r.left, 0, static_cast<LONG>(width));
    clamped.top = std::clamp<LONG>(r.top, 0, static_cast<LONG>(height));
    clamped.right = std::clamp<LONG>(r.right, clamped.left, static_cast<LONG>(width));
    clamped.bottom = std::clamp<LONG>(r.bottom, clamped.top, static_cast<LONG>(height));
    return clamped;
}

// Merges overlapping or touching rectangles. DXGI dirty lists arrive
// fragmented per tile/window; collapsing them first is what makes the
// per-rect upload path affordable. Sorting by top then left and sweeping
// produces valid (possibly non-maximal) unions - coverage is preserved
// because a merge only ever combines intersecting regions. Operates on a
// caller-owned buffer so the render path never heap-allocates.
void mergeRects(RECT* rects, size_t& count) {
    if (count < 2) {
        return;
    }
    std::sort(rects, rects + count, [](const RECT& a, const RECT& b) {
        return a.top != b.top ? a.top < b.top : a.left < b.left;
    });
    size_t out = 0;
    for (size_t i = 1; i < count; ++i) {
        RECT& cur = rects[out];
        const RECT& next = rects[i];
        // Merge when the regions intersect or touch on both axes; the
        // expanded union stays within frame bounds because inputs were
        // already sanitized.
        if (next.left <= cur.right && next.top <= cur.bottom &&
            next.right >= cur.left && next.bottom >= cur.top) {
            cur.left = std::min(cur.left, next.left);
            cur.top = std::min(cur.top, next.top);
            cur.right = std::max(cur.right, next.right);
            cur.bottom = std::max(cur.bottom, next.bottom);
        } else {
            rects[++out] = next;
        }
    }
    count = out + 1;
}

// Locates the named output across every adapter, not just the presentation
// device's: outputs owned by a foreign adapter capture through the CPU
// transfer path instead of failing.
struct OutputLookup {
    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIAdapter1> owningAdapter;
    bool sameAdapter = false;
};

OutputLookup findOutput(ID3D11Device* presentationDevice, const std::wstring& deviceName) {
    OutputLookup result;
    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(presentationDevice->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
        return result;
    }
    ComPtr<IDXGIAdapter> ownAdapter;
    if (FAILED(dxgiDevice->GetAdapter(&ownAdapter))) {
        return result;
    }
    LUID ownLuid{};
    DXGI_ADAPTER_DESC ownDesc{};
    if (SUCCEEDED(ownAdapter->GetDesc(&ownDesc))) {
        ownLuid = ownDesc.AdapterLuid;
    }

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return result;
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
            if (SUCCEEDED(output->GetDesc(&desc)) && deviceName == desc.DeviceName) {
                result.output = output;
                result.owningAdapter = adapter;
                DXGI_ADAPTER_DESC1 adapterDesc{};
                if (SUCCEEDED(adapter->GetDesc1(&adapterDesc))) {
                    result.sameAdapter =
                        adapterDesc.AdapterLuid.HighPart == ownLuid.HighPart &&
                        adapterDesc.AdapterLuid.LowPart == ownLuid.LowPart;
                }
                return result;
            }
        }
    }
    result.output.Reset();
    result.owningAdapter.Reset();
    return result;
}

} // namespace

// Everything the capture worker thread touches. Kept in shared heap state
// separate from the DesktopDuplication object because sources move between
// vectors during relayout while the worker is running: the thread must
// never reference memory owned by the movable object. The foreign device,
// context and duplication are confined to the worker thread - D3D11 only
// requires that a context is used from one thread at a time, and only the
// worker ever uses these.
struct CrossCaptureWorker {
    std::wstring outputDeviceName;
    // Needed to re-run the adapter lookup when the foreign device dies
    // (TDR, eGPU unplug): the owning adapter must be re-enumerated fresh
    // rather than trusting the stale COM object.
    ID3D11Device* presentationDevice = nullptr;
    ComPtr<IDXGIAdapter1> owningAdapter;
    ComPtr<ID3D11Device> foreignDevice;
    ComPtr<ID3D11DeviceContext> foreignContext;
    ComPtr<IDXGIOutputDuplication> duplication;
    ComPtr<ID3D11Texture2D> foreignStaging;
    uint32_t stagingWidth = 0;
    uint32_t stagingHeight = 0;
    DXGI_FORMAT stagingFormat = DXGI_FORMAT_UNKNOWN;

    // Publication ring: the worker writes one slot fully, then publishes
    // the sequence with release ordering. Three slots give the consumer
    // ~33 ms of slack at the 90 fps cap before a slot can be overwritten
    // mid-read; a torn read would self-correct on the next frame anyway.
    static constexpr int kRingSlots = 3;
    static constexpr UINT kMaxPublishedRects = 64;
    struct FrameSlot {
        std::vector<uint8_t> pixels;  // tight rows, width*4 stride
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t quarterTurns = 0;
        DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
        UINT rectCount = 0;
        bool rectsOverflow = false;
        RECT rects[kMaxPublishedRects]{};
    };
    FrameSlot ring[kRingSlots];
    std::atomic<uint64_t> publishedSequence{0};
    // Highest sequence the render thread has fully consumed (uploaded and
    // released). The worker refuses to overwrite a slot still holding
    // unconsumed data: a stalled consumer would otherwise read pixels
    // mid-copy. Publishes are consecutive and slots round-robin, so the
    // sequence a slot about to be written still holds is derivable.
    std::atomic<uint64_t> consumedAck{0};

    // Dirty/move rectangles accumulate across skipped frames. The driver
    // reports each frame's delta since the previous ACQUIRED frame, but the
    // rate cap skips copying frames it did acquire: without accumulation a
    // partial upload of the next copied frame would miss everything the
    // skipped frames changed. The pending list is emptied into each
    // published slot, so the upload always covers every pixel changed since
    // the last copied frame.
    static constexpr UINT kMaxPendingRects = 64;
    RECT pendingRects[kMaxPendingRects]{};
    UINT pendingCount = 0;
    bool pendingOverflow = false;

    // Cursor shapes arrive inside the acquire/release window, so extraction
    // happens on the worker. Shape changes are rare and the payload small,
    // so a mutex-held copy beats lock-free machinery; the render thread
    // decodes it into textures on its own side.
    struct CursorPacket {
        uint64_t generation = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
        std::vector<uint8_t> bytes;
    };
    std::mutex cursorMutex;
    CursorPacket cursorPacket;

    // Buffers retired by dimension changes. A consumer can still be inside
    // UpdateSubresource reading a slot's pixels when the worker wraps and
    // the frame size changes; resizing in place would free memory under
    // that reader. Retired buffers stay alive here - mode changes are rare,
    // so the footprint stays trivial - and the oldest are dropped past a
    // small bound.
    std::vector<std::vector<uint8_t>> retiredPixels;

    std::vector<RECT> dirtyRects;
    std::vector<DXGI_OUTDUPL_MOVE_RECT> moveRects;
    std::vector<uint8_t> shapeScratch;

    std::thread thread;
    std::atomic<bool> stop{false};
};

namespace {

// Foreign copies are capped below the display rate: every duplication frame
// is a complete desktop image, so skipped frames save real PCIe bandwidth
// and CPU instead of deferring it. 90 Hz (rather than the render rate)
// keeps the cap saving meaningful while bounding the extra content
// staleness the throttle itself adds to ~11 ms worst case. Same-adapter
// copies are pure GPU work and stay uncapped.
constexpr double kForeignCapIntervalMs = 1000.0 / 90.0;

void workerMain(CrossCaptureWorker* state) {
    uint64_t retryAtMs = 0;
    uint64_t nextSlot = 0;
    uint64_t publishCounter = 0;
    int consecutiveFailures = 0;
    bool copiedOnce = false;
    auto lastCopyAt = std::chrono::steady_clock::now() - std::chrono::seconds(1);

    while (!state->stop.load(std::memory_order_relaxed)) {
        if (!state->duplication) {
            const uint64_t nowMs = GetTickCount64();
            if (nowMs < retryAtMs) {
                Sleep(20);
                continue;
            }
            retryAtMs = nowMs + 250;
            if (!state->foreignDevice) {
                D3D_FEATURE_LEVEL level;
                if (FAILED(D3D11CreateDevice(state->owningAdapter.Get(),
                        D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                        &state->foreignDevice, &level, &state->foreignContext))) {
                    continue;
                }
            }
            // Outputs are not ordered by device name, so the exact output
            // must be re-enumerated: the first output may be another monitor.
            ComPtr<IDXGIOutput> targetOutput;
            for (UINT outputIndex = 0;; ++outputIndex) {
                ComPtr<IDXGIOutput> output;
                if (FAILED(state->owningAdapter->EnumOutputs(outputIndex, &output))) {
                    break;
                }
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(output->GetDesc(&desc)) && state->outputDeviceName == desc.DeviceName) {
                    targetOutput = output;
                    break;
                }
            }
            if (!targetOutput) {
                continue;
            }
            ComPtr<IDXGIOutput1> output1;
            if (FAILED(targetOutput->QueryInterface(IID_PPV_ARGS(&output1)))) {
                continue;
            }
            state->duplication.Reset();
            if (FAILED(output1->DuplicateOutput(state->foreignDevice.Get(), &state->duplication))) {
                // A dead foreign device fails here every retry: count it
                // toward the same recreation threshold as acquire errors.
                if (++consecutiveFailures >= 5 && state->presentationDevice != nullptr) {
                    consecutiveFailures = 0;
                    state->foreignDevice.Reset();
                    state->foreignContext.Reset();
                    state->foreignStaging.Reset();
                    const OutputLookup lookup =
                        findOutput(state->presentationDevice, state->outputDeviceName);
                    if (lookup.output) {
                        state->owningAdapter = lookup.owningAdapter;
                    }
                }
                continue;
            }
            consecutiveFailures = 0;
            copiedOnce = false;
            state->pendingCount = 0;
            state->pendingOverflow = false;
        }

        DXGI_OUTDUPL_FRAME_INFO frameInfo{};
        ComPtr<IDXGIResource> resource;
        // A short blocking timeout is correct here: the worker exists to
        // absorb exactly these waits, and it bounds the shutdown latency.
        const HRESULT hr = state->duplication->AcquireNextFrame(16, &frameInfo, &resource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            continue;
        }
        if (FAILED(hr)) {
            state->duplication.Reset();
            // Repeated acquire failures mean the foreign device or adapter
            // itself is gone (TDR, eGPU unplug): recreating only the
            // duplication would retry a dead device forever. Drop the whole
            // foreign stack and re-enumerate the adapter after a few tries.
            if (++consecutiveFailures >= 5 && state->presentationDevice != nullptr) {
                consecutiveFailures = 0;
                state->duplication.Reset();
                state->foreignDevice.Reset();
                state->foreignContext.Reset();
                state->foreignStaging.Reset();
                const OutputLookup lookup =
                    findOutput(state->presentationDevice, state->outputDeviceName);
                if (lookup.output) {
                    state->owningAdapter = lookup.owningAdapter;
                }
            }
            continue;
        }
        consecutiveFailures = 0;

        if (frameInfo.PointerShapeBufferSize > 0) {
            state->shapeScratch.resize(frameInfo.PointerShapeBufferSize);
            DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo{};
            UINT written = 0;
            if (SUCCEEDED(state->duplication->GetFramePointerShape(
                    frameInfo.PointerShapeBufferSize, state->shapeScratch.data(),
                    &written, &shapeInfo)) &&
                shapeInfo.Width != 0 && shapeInfo.Height != 0) {
                std::lock_guard<std::mutex> lock(state->cursorMutex);
                state->cursorPacket.info = shapeInfo;
                state->cursorPacket.bytes.assign(
                    state->shapeScratch.begin(), state->shapeScratch.begin() + written);
                ++state->cursorPacket.generation;
            }
        }

        // A zero present time means only the mouse pointer changed; such
        // frames carry no desktop image. The first frame after creation is
        // the exception: it is the only image source on a static desktop,
        // so it must be processed whatever the timestamp says.
        const bool hasImage = resource.Get() != nullptr &&
            (!copiedOnce || frameInfo.LastPresentTime.QuadPart != 0);
        if (!hasImage) {
            state->duplication->ReleaseFrame();
            continue;
        }

        ComPtr<ID3D11Texture2D> frameTexture;
        if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&frameTexture)))) {
            state->duplication->ReleaseFrame();
            continue;
        }
        D3D11_TEXTURE2D_DESC frameDesc{};
        frameTexture->GetDesc(&frameDesc);
        // The ring copy assumes 4 bytes per pixel. Desktop duplication is
        // contractually B8G8R8A8_UNORM, but a driver quirk must degrade to
        // "no frame" rather than corrupt memory.
        if (frameDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            state->duplication->ReleaseFrame();
            continue;
        }

        DXGI_OUTDUPL_DESC duplDesc{};
        state->duplication->GetDesc(&duplDesc);
        const uint32_t quarterTurns =
            duplDesc.Rotation <= DXGI_MODE_ROTATION_IDENTITY ? 0 : 5u - duplDesc.Rotation;

        // Rect metadata must be read inside the acquire window even for
        // frames the rate cap will skip: their coverage accumulates into
        // the pending list so the next copied frame's upload still covers
        // every pixel that changed since the last copy. Rotated outputs
        // report rects in an orientation the upload cannot trust, so they
        // degrade to full uploads through the overflow flag.
        int gotDirty = 0;
        int gotMove = 0;
        if (quarterTurns == 0) {
            gotDirty = fetchFrameRects(state->duplication.Get(),
                &IDXGIOutputDuplication::GetFrameDirtyRects, state->dirtyRects);
            gotMove = fetchFrameRects(state->duplication.Get(),
                &IDXGIOutputDuplication::GetFrameMoveRects, state->moveRects);
            // A failed query is not "no changes": degrade to full uploads
            // rather than risk discarding real deltas.
            if (gotDirty < 0 || gotMove < 0) {
                state->pendingOverflow = true;
                gotDirty = gotMove = 0;
            }
        } else {
            state->pendingOverflow = true;
        }
        const auto accumulateRect = [&](const RECT& raw) {
            const RECT r = sanitizeRect(raw, frameDesc.Width, frameDesc.Height);
            if (r.right <= r.left || r.bottom <= r.top) {
                return;
            }
            if (state->pendingCount < CrossCaptureWorker::kMaxPendingRects) {
                state->pendingRects[state->pendingCount++] = r;
            } else {
                state->pendingOverflow = true;
            }
        };
        for (int i = 0; i < gotDirty; ++i) {
            accumulateRect(state->dirtyRects[i]);
        }
        for (int i = 0; i < gotMove; ++i) {
            accumulateRect(state->moveRects[i].DestinationRect);
        }

        // A frame with nothing new since the last copy carries pixels the
        // ring already holds, so copying it would be pure waste.
        const bool nothingNew = copiedOnce && state->pendingCount == 0 &&
            !state->pendingOverflow && frameInfo.LastPresentTime.QuadPart != 0;
        const auto now = std::chrono::steady_clock::now();
        const double sinceCopyMs =
            std::chrono::duration<double, std::milli>(now - lastCopyAt).count();
        const bool capAllows = sinceCopyMs >= kForeignCapIntervalMs;
        if (nothingNew || !capAllows) {
            state->duplication->ReleaseFrame();
            continue;
        }

        // Slot retention: publishing sequence S writes the slot that last
        // held S - kRingSlots. If the consumer has not finished with that
        // sequence, overwriting it would tear its read; skip this publish
        // instead. The pending rects stay accumulated, so coverage carries
        // into the next successful publish.
        const uint64_t targetSeq = publishCounter + 1;
        if (targetSeq > CrossCaptureWorker::kRingSlots &&
            targetSeq - CrossCaptureWorker::kRingSlots >
                state->consumedAck.load(std::memory_order_acquire)) {
            state->duplication->ReleaseFrame();
            // Re-arm the throttle: without it a stalled consumer makes the
            // worker acquire and discard at full rate for no benefit.
            lastCopyAt = now;
            continue;
        }

        CrossCaptureWorker::FrameSlot& slot =
            state->ring[nextSlot % CrossCaptureWorker::kRingSlots];
        bool valid = true;
        if (!state->foreignStaging || state->stagingWidth != frameDesc.Width ||
            state->stagingHeight != frameDesc.Height ||
            state->stagingFormat != frameDesc.Format) {
            D3D11_TEXTURE2D_DESC stagingDesc{};
            stagingDesc.Width = frameDesc.Width;
            stagingDesc.Height = frameDesc.Height;
            stagingDesc.MipLevels = 1;
            stagingDesc.ArraySize = 1;
            stagingDesc.Format = frameDesc.Format;
            stagingDesc.SampleDesc.Count = 1;
            stagingDesc.Usage = D3D11_USAGE_STAGING;
            stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            state->foreignStaging.Reset();
            if (FAILED(state->foreignDevice->CreateTexture2D(
                    &stagingDesc, nullptr, &state->foreignStaging))) {
                valid = false;
            } else {
                state->stagingWidth = frameDesc.Width;
                state->stagingHeight = frameDesc.Height;
                state->stagingFormat = frameDesc.Format;
            }
        }
        if (!valid) {
            state->duplication->ReleaseFrame();
            continue;
        }

        // The staging copy stays full-frame: it runs on the foreign adapter
        // where GPU bandwidth is not the bottleneck, and keeping it whole
        // means the CPU side can trust every source pixel it reads.
        state->foreignContext->CopyResource(state->foreignStaging.Get(), frameTexture.Get());
        D3D11_MAPPED_SUBRESOURCE source{};
        if (FAILED(state->foreignContext->Map(
                state->foreignStaging.Get(), 0, D3D11_MAP_READ, 0, &source))) {
            state->duplication->ReleaseFrame();
            continue;
        }
        const size_t tightPitch = static_cast<size_t>(frameDesc.Width) * 4;
        const size_t needed = tightPitch * frameDesc.Height;
        if (slot.pixels.size() != needed) {
            // Retire rather than resize in place: a slow consumer may still
            // be reading this buffer inside UpdateSubresource.
            if (!slot.pixels.empty()) {
                state->retiredPixels.push_back(std::move(slot.pixels));
                if (state->retiredPixels.size() > 8) {
                    state->retiredPixels.erase(state->retiredPixels.begin());
                }
            }
            slot.pixels.resize(needed);
        }
        copyStagingRows(slot.pixels.data(), tightPitch,
            static_cast<const uint8_t*>(source.pData), source.RowPitch,
            frameDesc.Width, frameDesc.Height);
        state->foreignContext->Unmap(state->foreignStaging.Get(), 0);

        slot.width = frameDesc.Width;
        slot.height = frameDesc.Height;
        slot.format = frameDesc.Format;
        slot.quarterTurns = quarterTurns;
        slot.rectCount = state->pendingCount;
        slot.rectsOverflow = state->pendingOverflow;
        for (UINT i = 0; i < state->pendingCount &&
            i < CrossCaptureWorker::kMaxPublishedRects; ++i) {
            slot.rects[i] = state->pendingRects[i];
        }
        if (state->pendingCount > CrossCaptureWorker::kMaxPublishedRects) {
            slot.rectCount = 0;
            slot.rectsOverflow = true;
        }
        state->pendingCount = 0;
        state->pendingOverflow = false;

        ++nextSlot;
        state->publishedSequence.store(++publishCounter, std::memory_order_release);
        copiedOnce = true;
        lastCopyAt = now;
        state->duplication->ReleaseFrame();
    }
}

} // namespace

DesktopDuplication::~DesktopDuplication() {
    shutdown();
}

void DesktopDuplication::shutdown() {
    if (!worker_) {
        return;
    }
    worker_->stop.store(true, std::memory_order_relaxed);
    if (worker_->thread.joinable()) {
        worker_->thread.join();
    }
    worker_.reset();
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

    const OutputLookup lookup = findOutput(device, outputDeviceName);
    if (!lookup.output) {
        throw std::runtime_error("failed to create desktop duplication for the output");
    }
    crossDevice_ = !lookup.sameAdapter;

    if (!crossDevice_) {
        if (!createDuplication()) {
            throw std::runtime_error("failed to create desktop duplication for the output");
        }
        return;
    }

    // Cross-device: the duplication and every blocking primitive move to
    // the worker thread. Initial creation still happens here so a missing
    // output keeps the fail-fast contract, but nothing foreign ever runs
    // on the render thread again after this point.
    worker_ = std::make_shared<CrossCaptureWorker>();
    worker_->outputDeviceName = outputDeviceName;
    worker_->presentationDevice = device;
    worker_->owningAdapter = lookup.owningAdapter;
    D3D_FEATURE_LEVEL level;
    if (FAILED(D3D11CreateDevice(lookup.owningAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN,
            nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            &worker_->foreignDevice, &level, &worker_->foreignContext))) {
        worker_.reset();
        throw std::runtime_error("failed to create the foreign capture device");
    }
    ComPtr<IDXGIOutput1> output1;
    if (FAILED(lookup.output->QueryInterface(IID_PPV_ARGS(&output1))) ||
        FAILED(output1->DuplicateOutput(worker_->foreignDevice.Get(), &worker_->duplication))) {
        worker_.reset();
        throw std::runtime_error("failed to create desktop duplication for the output");
    }
    try {
        worker_->thread = std::thread(workerMain, worker_.get());
    } catch (...) {
        worker_.reset();
        throw;
    }
    // The worker feeds a 60 fps pipeline; a notch above normal keeps its
    // copy deadline safe under CPU contention with the render thread.
    SetThreadPriority(worker_->thread.native_handle(), THREAD_PRIORITY_ABOVE_NORMAL);
}

bool DesktopDuplication::createDuplication() {
    // Same-adapter path only; cross-device recovery lives in the worker.
    const OutputLookup lookup = findOutput(device_, outputDeviceName_);
    if (!lookup.output || !lookup.sameAdapter) {
        return false;
    }

    ComPtr<IDXGIOutput1> output1;
    if (FAILED(lookup.output->QueryInterface(IID_PPV_ARGS(&output1)))) {
        return false;
    }
    duplication_.Reset();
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
    if (crossDevice_) {
        consumePublishedFrame();
        return;
    }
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

    if (frameInfo.PointerShapeBufferSize > 0) {
        readPointerShape(duplication_.Get(), frameInfo.PointerShapeBufferSize);
    }

    // A zero present time means only the mouse pointer changed; such frames
    // carry no desktop texture, so the resource can be null. Pointer
    // positions are deliberately ignored: the cursor is a render-time sprite
    // whose position is sampled fresh at render rate, so pointer-only frames
    // are not desktop changes and must not count as captures.
    const bool newImage =
        resource.Get() != nullptr &&
        (needsImage_ || frameInfo.LastPresentTime.QuadPart != 0) &&
        copyFrameTexture(resource.Get());
    if (newImage) {
        needsImage_ = false;
        ++framesCaptured_;
    }
    duplication_->ReleaseFrame();
}

// Render-thread consumption of the worker's published frames. The only cost
// here is the UpdateSubresource upload itself: the driver copies the source
// into cached staging and the actual PCIe write happens on the GPU copy
// engine, off this thread's timeline. Foreign GPU stalls, PCIe readback and
// duplication recovery are all confined to the worker.
void DesktopDuplication::consumePublishedFrame() {
    if (!worker_) {
        return;
    }

    // Cursor shapes are decode-on-change and rare. Copy the packet under
    // the mutex but decode outside it: texture creation is real work and
    // the worker must never wait on it.
    uint64_t packetGeneration = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO packetInfo{};
    std::vector<uint8_t> packetBytes;
    {
        std::lock_guard<std::mutex> lock(worker_->cursorMutex);
        if (worker_->cursorPacket.generation != consumedCursorGeneration_) {
            packetGeneration = worker_->cursorPacket.generation;
            packetInfo = worker_->cursorPacket.info;
            packetBytes = worker_->cursorPacket.bytes;
        }
    }
    if (packetGeneration != 0) {
        // Consume the generation even on decode failure: a malformed shape
        // would otherwise be re-fetched and re-decoded on every frame.
        decodePointerShape(packetBytes.data(),
            static_cast<uint32_t>(packetBytes.size()), packetInfo);
        consumedCursorGeneration_ = packetGeneration;
    }

    const uint64_t seq = worker_->publishedSequence.load(std::memory_order_acquire);
    if (seq == consumedSequence_ || seq == 0) {
        return;
    }
    using Slot = CrossCaptureWorker::FrameSlot;
    const Slot* newest = &worker_->ring[(seq - 1) % CrossCaptureWorker::kRingSlots];
    if (newest->pixels.empty() || newest->width == 0 || newest->height == 0) {
        // Defensive: an unpublishable slot must not wedge consumption.
        consumedSequence_ = seq;
        worker_->consumedAck.store(seq, std::memory_order_release);
        return;
    }

    // Coverage comes from EVERY slot published since the last consumption,
    // not just the newest: each slot's rect list only spans the delta since
    // the previous publish, and a render hitch can skip publishes entirely.
    // Slots older than the ring depth are gone, which degrades to a full
    // upload - correct, just less cheap. The merge buffer is stack-fixed:
    // at most three live slots of 64 rects each, and no per-frame heap
    // allocation on the render thread.
    RECT mergedRects[CrossCaptureWorker::kRingSlots * CrossCaptureWorker::kMaxPublishedRects];
    size_t mergedCount = 0;
    bool anyOverflow = newest->rectsOverflow;
    bool dimsMismatch = false;
    // The ring only retains the newest kRingSlots publishes; anything older
    // was overwritten before it could be merged.
    const uint64_t ringFloor = seq > CrossCaptureWorker::kRingSlots - 1
        ? seq - (CrossCaptureWorker::kRingSlots - 1)
        : 1;
    const uint64_t oldest = std::max(consumedSequence_ + 1, ringFloor);
    if (oldest > consumedSequence_ + 1) {
        // Some coverage was overwritten before it could be merged.
        anyOverflow = true;
    }
    for (uint64_t s = oldest; s <= seq; ++s) {
        const Slot& slot = worker_->ring[(s - 1) % CrossCaptureWorker::kRingSlots];
        if (slot.width != newest->width || slot.height != newest->height ||
            slot.format != newest->format) {
            // Rect coordinates from a different mode are meaningless.
            dimsMismatch = true;
            break;
        }
        anyOverflow = anyOverflow || slot.rectsOverflow;
        for (UINT i = 0; i < slot.rectCount &&
            mergedCount < CrossCaptureWorker::kRingSlots *
                CrossCaptureWorker::kMaxPublishedRects; ++i) {
            mergedRects[mergedCount++] = slot.rects[i];
        }
    }
    mergeRects(mergedRects, mergedCount);

    // Rotation is static per mode: adopt the newest slot's, since the
    // worker reads it fresh from the duplication descriptor.
    quarterTurns_ = newest->quarterTurns;

    bool textureRecreated = false;
    if (!baseTexture_ || width_ != newest->width || height_ != newest->height ||
        format_ != newest->format) {
        D3D11_TEXTURE2D_DESC copyDesc{};
        copyDesc.Width = newest->width;
        copyDesc.Height = newest->height;
        copyDesc.MipLevels = 1;
        copyDesc.ArraySize = 1;
        copyDesc.Format = newest->format;
        copyDesc.SampleDesc.Count = 1;
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        baseTexture_.Reset();
        baseSrv_.Reset();
        if (FAILED(device_->CreateTexture2D(&copyDesc, nullptr, &baseTexture_)) ||
            FAILED(device_->CreateShaderResourceView(baseTexture_.Get(), nullptr, &baseSrv_))) {
            baseTexture_.Reset();
            baseSrv_.Reset();
            return;
        }
        width_ = newest->width;
        height_ = newest->height;
        format_ = newest->format;
        textureRecreated = true;
    }

    const uint32_t srcPitch = newest->width * 4;
    const int64_t framePixels =
        static_cast<int64_t>(newest->width) * newest->height;
    int64_t changedArea = 0;
    RECT unionBox{static_cast<LONG>(newest->width),
        static_cast<LONG>(newest->height), 0, 0};
    for (size_t i = 0; i < mergedCount; ++i) {
        const RECT& r = mergedRects[i];
        changedArea += static_cast<int64_t>(r.right - r.left) * (r.bottom - r.top);
        unionBox.left = std::min<LONG>(unionBox.left, r.left);
        unionBox.top = std::min<LONG>(unionBox.top, r.top);
        unionBox.right = std::max<LONG>(unionBox.right, r.right);
        unionBox.bottom = std::max<LONG>(unionBox.bottom, r.bottom);
    }
    const int64_t unionArea = mergedCount == 0 ? 0
        : static_cast<int64_t>(unionBox.right - unionBox.left) *
            (unionBox.bottom - unionBox.top);

    // Three-tier upload decision. Per-rect boxes cost one driver call each
    // (~15-40 us) plus a small staging copy, while a full upload stages all
    // 8 MB through the CPU - so scattered rect sets stay per-rect well past
    // the union threshold. Only a tight cluster earns the single union box;
    // oversized or uncertain coverage degrades to full. Every silent-drop
    // vector already degrades to full on its own (overflow, overwrite, dims
    // change, rect-query failure), so the periodic hygiene upload is only a
    // hedge against driver-level rect lies; keep it rare, because this full
    // upload is a multi-millisecond CPU memcpy on the render thread. The
    // trade-off is explicit: if a driver ever lied about coverage, the
    // texture could show stale content for up to ~1200 partial uploads
    // (tens of seconds) before the hedge corrects it.
    bool fullUpload = textureRecreated || anyOverflow || dimsMismatch ||
        mergedCount == 0 || mergedCount > 32 ||
        partialSinceFull_ >= 1200 ||
        changedArea * 2 > framePixels;
    bool unionUpload = false;
    if (!fullUpload && mergedCount > 8 && unionArea * 2 <= framePixels) {
        unionUpload = true;
    }

    if (fullUpload) {
        context_->UpdateSubresource(
            baseTexture_.Get(), 0, nullptr, newest->pixels.data(), srcPitch, 0);
        ++fullCopies_;
        partialSinceFull_ = 0;
    } else if (unionUpload) {
        const uint8_t* src = newest->pixels.data() +
            (static_cast<size_t>(unionBox.top) * newest->width + unionBox.left) * 4;
        const D3D11_BOX box{static_cast<UINT>(unionBox.left),
            static_cast<UINT>(unionBox.top), 0,
            static_cast<UINT>(unionBox.right), static_cast<UINT>(unionBox.bottom), 1};
        context_->UpdateSubresource(baseTexture_.Get(), 0, &box, src, srcPitch, 0);
        ++partialCopies_;
        ++partialSinceFull_;
    } else {
        for (size_t i = 0; i < mergedCount; ++i) {
            const RECT& r = mergedRects[i];
            // The source pitch is the full frame stride, so the box rows
            // read correctly out of the contiguous ring image.
            const uint8_t* src = newest->pixels.data() +
                (static_cast<size_t>(r.top) * newest->width + r.left) * 4;
            const D3D11_BOX box{static_cast<UINT>(r.left), static_cast<UINT>(r.top), 0,
                static_cast<UINT>(r.right), static_cast<UINT>(r.bottom), 1};
            context_->UpdateSubresource(baseTexture_.Get(), 0, &box, src, srcPitch, 0);
        }
        ++partialCopies_;
        ++partialSinceFull_;
    }
    consumedSequence_ = seq;
    // Ack only after the upload completes: the worker may then overwrite
    // the oldest ring slot without tearing this read.
    worker_->consumedAck.store(seq, std::memory_order_release);
    ++framesCaptured_;
}

bool DesktopDuplication::copyFrameTexture(IDXGIResource* resource) {
    // Same-adapter path: pure GPU copies on the render thread.
    ComPtr<ID3D11Texture2D> frameTexture;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&frameTexture)))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC frameDesc{};
    frameTexture->GetDesc(&frameDesc);
    bool textureRecreated = false;
    if (!baseTexture_ || width_ != frameDesc.Width || height_ != frameDesc.Height ||
        format_ != frameDesc.Format) {
        D3D11_TEXTURE2D_DESC copyDesc{};
        copyDesc.Width = frameDesc.Width;
        copyDesc.Height = frameDesc.Height;
        copyDesc.MipLevels = 1;
        copyDesc.ArraySize = 1;
        copyDesc.Format = frameDesc.Format;
        copyDesc.SampleDesc.Count = 1;
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        baseTexture_.Reset();
        baseSrv_.Reset();
        if (FAILED(device_->CreateTexture2D(&copyDesc, nullptr, &baseTexture_)) ||
            FAILED(device_->CreateShaderResourceView(baseTexture_.Get(), nullptr, &baseSrv_))) {
            baseTexture_.Reset();
            baseSrv_.Reset();
            return false;
        }
        width_ = frameDesc.Width;
        height_ = frameDesc.Height;
        format_ = frameDesc.Format;
        textureRecreated = true;
    }

    // Partial-copy decision. The new frame already holds the correct final
    // pixels everywhere, so the changed region is exactly the union of the
    // driver's dirty rectangles and the move destinations - move sources
    // need no reconstruction because their new content arrives as dirty
    // coverage. Anything uncertain falls back to a full copy: a fresh or
    // resized texture, a rotated output (rect coordinates are only trusted
    // in the delivered texture space), an oversized rectangle list, or a
    // dirty area beyond half the frame where per-rect overhead stops
    // paying. The rect queries run once per acquired frame and feed both
    // the decision and the copy below.
    bool fullCopy = needsImage_ || textureRecreated || quarterTurns_ != 0;
    UINT gotDirty = 0;
    UINT gotMove = 0;
    int64_t changedArea = 0;
    if (!fullCopy) {
        // The queries reject a null buffer outright, so fetch into a
        // pre-sized scratch and grow only on DXGI_ERROR_MORE_DATA, which
        // reports the required byte count through the same out-param.
        const int dirtyResult = fetchFrameRects(
            duplication_.Get(), &IDXGIOutputDuplication::GetFrameDirtyRects, dirtyRects_);
        const int moveResult = fetchFrameRects(
            duplication_.Get(), &IDXGIOutputDuplication::GetFrameMoveRects, moveRects_);
        if (dirtyResult < 0 || moveResult < 0) {
            // A failed query is not "no changes": without trustworthy
            // coverage a partial copy could drop real deltas, so degrade
            // to a full copy.
            fullCopy = true;
        } else {
        gotDirty = static_cast<UINT>(dirtyResult);
        gotMove = static_cast<UINT>(moveResult);
        // Compact both lists in place: clamp every rect into the frame and
        // drop empties, so the area math and both copy paths only ever see
        // valid coordinates.
        UINT dirtyKeep = 0;
        for (UINT i = 0; i < gotDirty; ++i) {
            const RECT clamped =
                sanitizeRect(dirtyRects_[i], frameDesc.Width, frameDesc.Height);
            if (clamped.right > clamped.left && clamped.bottom > clamped.top) {
                dirtyRects_[dirtyKeep++] = clamped;
            }
        }
        gotDirty = dirtyKeep;
        UINT moveKeep = 0;
        for (UINT i = 0; i < gotMove; ++i) {
            DXGI_OUTDUPL_MOVE_RECT move = moveRects_[i];
            move.DestinationRect =
                sanitizeRect(move.DestinationRect, frameDesc.Width, frameDesc.Height);
            if (move.DestinationRect.right > move.DestinationRect.left &&
                move.DestinationRect.bottom > move.DestinationRect.top) {
                moveRects_[moveKeep++] = move;
            }
        }
        gotMove = moveKeep;
        const UINT rectTotal = gotDirty + gotMove;
        if (rectTotal == 0) {
            // A presented frame with no image delta: the persistent texture
            // is already correct, so there is nothing to copy. Nothing
            // copied means nothing captured - counting it would defeat the
            // render loop's idle skip with present-only DXGI refreshes.
            return false;
        }
        if (rectTotal > 512) {
            // A rect flood makes the merge itself the cost; go straight
            // to the full copy.
            fullCopy = true;
        } else {
        // Merge overlapping or touching rects across both lists before
        // deciding: driver dirty+move coverage frequently overlaps, and
        // fewer larger copies cost less driver overhead per frame.
        mergedRects_.clear();
        mergedRects_.reserve(rectTotal);
        for (UINT i = 0; i < gotDirty; ++i) {
            mergedRects_.push_back(dirtyRects_[i]);
        }
        for (UINT i = 0; i < gotMove; ++i) {
            mergedRects_.push_back(moveRects_[i].DestinationRect);
        }
        mergedCount_ = mergedRects_.size();
        mergeRects(mergedRects_.data(), mergedCount_);
        for (size_t i = 0; i < mergedCount_; ++i) {
            const RECT& r = mergedRects_[i];
            changedArea += static_cast<int64_t>(r.right - r.left) * (r.bottom - r.top);
        }
        fullCopy = mergedCount_ > 64 || partialSinceFull_ >= 240 ||
            changedArea * 2 > static_cast<int64_t>(frameDesc.Width) * frameDesc.Height;
        }
        }
    }

    if (fullCopy) {
        context_->CopyResource(baseTexture_.Get(), frameTexture.Get());
        ++fullCopies_;
        partialSinceFull_ = 0;
        return true;
    }
    // Same-adapter partial path. A handful of rects copies individually;
    // a larger tight cluster collapses to one union-box copy; an unfocused
    // set stays per-rect because GPU-side subresource copies are far
    // cheaper per call than the CPU-staged UpdateSubresource path.
    if (mergedCount_ > 8) {
        RECT unionBox{static_cast<LONG>(frameDesc.Width),
            static_cast<LONG>(frameDesc.Height), 0, 0};
        for (size_t i = 0; i < mergedCount_; ++i) {
            const RECT& r = mergedRects_[i];
            unionBox.left = std::min<LONG>(unionBox.left, r.left);
            unionBox.top = std::min<LONG>(unionBox.top, r.top);
            unionBox.right = std::max<LONG>(unionBox.right, r.right);
            unionBox.bottom = std::max<LONG>(unionBox.bottom, r.bottom);
        }
        const int64_t unionArea =
            static_cast<int64_t>(unionBox.right - unionBox.left) *
            (unionBox.bottom - unionBox.top);
        if (unionArea * 2 <= static_cast<int64_t>(frameDesc.Width) * frameDesc.Height) {
            const D3D11_BOX box{static_cast<UINT>(unionBox.left),
                static_cast<UINT>(unionBox.top), 0,
                static_cast<UINT>(unionBox.right), static_cast<UINT>(unionBox.bottom), 1};
            context_->CopySubresourceRegion(
                baseTexture_.Get(), 0, unionBox.left, unionBox.top, 0,
                frameTexture.Get(), 0, &box);
            ++partialCopies_;
            ++partialSinceFull_;
            return true;
        }
    }
    for (size_t i = 0; i < mergedCount_; ++i) {
        const RECT& r = mergedRects_[i];
        const D3D11_BOX box{static_cast<UINT>(r.left), static_cast<UINT>(r.top), 0,
            static_cast<UINT>(r.right), static_cast<UINT>(r.bottom), 1};
        context_->CopySubresourceRegion(
            baseTexture_.Get(), 0, r.left, r.top, 0, frameTexture.Get(), 0, &box);
    }
    ++partialCopies_;
    ++partialSinceFull_;
    return true;
}

bool DesktopDuplication::readPointerShape(IDXGIOutputDuplication* duplication, uint32_t bufferSize) {
    shapeScratch_.resize(bufferSize);
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo{};
    UINT written = 0;
    if (FAILED(duplication->GetFramePointerShape(
            bufferSize, shapeScratch_.data(), &written, &shapeInfo))) {
        return false;
    }
    return decodePointerShape(shapeScratch_.data(), written, shapeInfo);
}

bool DesktopDuplication::decodePointerShape(const uint8_t* bytes, uint32_t byteCount,
    const DXGI_OUTDUPL_POINTER_SHAPE_INFO& shapeInfo) {
    if (shapeInfo.Width == 0 || shapeInfo.Height == 0 || bytes == nullptr) {
        return false;
    }
    shapeScratch_.assign(bytes, bytes + byteCount);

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
    if (byteCount < (mono ? monoNeed : colorNeed)) {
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

    // The shape stays in upright desktop orientation: the cursor is drawn as
    // a scene sprite in panel space, which is desktop-oriented because the
    // panel shader already un-rotates the captured content. DXGI delivers
    // shapes in user-facing orientation, so no rotation is needed at all.
    uint32_t shapeWidth = srcW;
    uint32_t shapeHeight = outH;
    int32_t hotX = shapeInfo.HotSpot.x;
    int32_t hotY = shapeInfo.HotSpot.y;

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
    ++cursorGeneration_;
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

} // namespace glassdesk
