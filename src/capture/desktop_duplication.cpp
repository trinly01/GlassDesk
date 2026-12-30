#include "capture/desktop_duplication.h"

#include <algorithm>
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
// Returns the number of rectangles written, or 0 on failure.
template <typename RectT>
UINT fetchFrameRects(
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
        return 0;
    }
    return sizeOrCount / sizeof(RectT);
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

bool DesktopDuplication::copyFrameTexture(IDXGIResource* resource) {
    ComPtr<ID3D11Texture2D> frameTexture;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&frameTexture)))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC frameDesc{};
    frameTexture->GetDesc(&frameDesc);
    bool textureRecreated = false;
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
        baseSrv_.Reset();
        if (FAILED(device_->CreateTexture2D(&copyDesc, nullptr, &baseTexture_)) ||
            FAILED(device_->CreateShaderResourceView(baseTexture_.Get(), nullptr, &baseSrv_))) {
            baseTexture_.Reset();
            baseSrv_.Reset();
            return false;
        }
        width_ = frameDesc.Width;
        height_ = frameDesc.Height;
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
        gotDirty = fetchFrameRects(
            duplication_.Get(), &IDXGIOutputDuplication::GetFrameDirtyRects, dirtyRects_);
        gotMove = fetchFrameRects(
            duplication_.Get(), &IDXGIOutputDuplication::GetFrameMoveRects, moveRects_);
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
            // is already correct, so there is nothing to copy.
            return true;
        }
        for (UINT i = 0; i < gotDirty; ++i) {
            const RECT& r = dirtyRects_[i];
            changedArea += static_cast<int64_t>(r.right - r.left) * (r.bottom - r.top);
        }
        for (UINT i = 0; i < gotMove; ++i) {
            const RECT& r = moveRects_[i].DestinationRect;
            changedArea += static_cast<int64_t>(r.right - r.left) * (r.bottom - r.top);
        }
        fullCopy = rectTotal > 256 || partialSinceFull_ >= 240 ||
            changedArea * 2 > static_cast<int64_t>(frameDesc.Width) * frameDesc.Height;
    }

    if (!crossDevice_) {
        if (fullCopy) {
            context_->CopyResource(baseTexture_.Get(), frameTexture.Get());
            ++fullCopies_;
            partialSinceFull_ = 0;
            return true;
        }
        // Same-adapter partial path: one subresource copy per changed rect.
        for (UINT i = 0; i < gotDirty; ++i) {
            const RECT& r = dirtyRects_[i];
            const D3D11_BOX box{static_cast<UINT>(r.left), static_cast<UINT>(r.top), 0,
                static_cast<UINT>(r.right), static_cast<UINT>(r.bottom), 1};
            context_->CopySubresourceRegion(
                baseTexture_.Get(), 0, r.left, r.top, 0, frameTexture.Get(), 0, &box);
        }
        for (UINT i = 0; i < gotMove; ++i) {
            const RECT& r = moveRects_[i].DestinationRect;
            const D3D11_BOX box{static_cast<UINT>(r.left), static_cast<UINT>(r.top), 0,
                static_cast<UINT>(r.right), static_cast<UINT>(r.bottom), 1};
            context_->CopySubresourceRegion(
                baseTexture_.Get(), 0, r.left, r.top, 0, frameTexture.Get(), 0, &box);
        }
        ++partialCopies_;
        ++partialSinceFull_;
        return true;
    }

    // Cross-device transfer: copy into the foreign staging texture, then one
    // CPU memcpy straight into the mapped presentation texture. Measured at
    // ~1.2 ms per 1080p frame on the target handheld, and only paid when the
    // foreign desktop actually changes.
    if (!foreignStaging_ || stagingWidth_ != frameDesc.Width ||
        stagingHeight_ != frameDesc.Height || stagingFormat_ != frameDesc.Format) {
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
        stagingWidth_ = frameDesc.Width;
        stagingHeight_ = frameDesc.Height;
        stagingFormat_ = frameDesc.Format;
    }
    // The staging copy stays full-frame: it runs on the foreign adapter
    // where GPU bandwidth is not the bottleneck, and keeping it whole means
    // the CPU side can trust every source pixel it reads.
    foreignContext_->CopyResource(foreignStaging_.Get(), frameTexture.Get());

    D3D11_MAPPED_SUBRESOURCE source{};
    if (FAILED(foreignContext_->Map(foreignStaging_.Get(), 0, D3D11_MAP_READ, 0, &source))) {
        return false;
    }
    // Partial frames must preserve the unchanged texels, so the map drops
    // DISCARD for NO_OVERWRITE: the driver keeps prior contents and only
    // the rect rows written below are replaced. Every partial update relies
    // on the invariant that baseTexture_ always holds a complete correct
    // image, which the full-copy path maintains.
    const D3D11_MAP destMap = fullCopy ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE;
    D3D11_MAPPED_SUBRESOURCE dest{};
    const HRESULT destHr = context_->Map(baseTexture_.Get(), 0, destMap, 0, &dest);
    if (FAILED(destHr)) {
        foreignContext_->Unmap(foreignStaging_.Get(), 0);
        return false;
    }
    if (fullCopy) {
        const uint32_t rowBytes = frameDesc.Width * 4;
        for (uint32_t row = 0; row < frameDesc.Height; ++row) {
            memcpy(static_cast<uint8_t*>(dest.pData) + static_cast<size_t>(row) * dest.RowPitch,
                static_cast<const uint8_t*>(source.pData) + static_cast<size_t>(row) * source.RowPitch,
                rowBytes);
        }
        ++fullCopies_;
        partialSinceFull_ = 0;
    } else {
        // Per-rect row segments: only the changed span of each row crosses
        // the CPU boundary. This is where the 1.2 ms full-frame memcpy
        // becomes proportional to actual desktop churn.
        const auto copyRectRows = [&](const RECT& r) {
            const uint32_t rowBytes = static_cast<uint32_t>(r.right - r.left) * 4;
            const size_t xOffset = static_cast<size_t>(r.left) * 4;
            for (LONG row = r.top; row < r.bottom; ++row) {
                memcpy(
                    static_cast<uint8_t*>(dest.pData) + static_cast<size_t>(row) * dest.RowPitch + xOffset,
                    static_cast<const uint8_t*>(source.pData) + static_cast<size_t>(row) * source.RowPitch + xOffset,
                    rowBytes);
            }
        };
        for (UINT i = 0; i < gotDirty; ++i) {
            copyRectRows(dirtyRects_[i]);
        }
        for (UINT i = 0; i < gotMove; ++i) {
            copyRectRows(moveRects_[i].DestinationRect);
        }
        ++partialCopies_;
        ++partialSinceFull_;
    }
    context_->Unmap(baseTexture_.Get(), 0);
    foreignContext_->Unmap(foreignStaging_.Get(), 0);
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
