#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>
#include <dxgi1_6.h>
#include <d3d11.h>
#include <wrl.h>

namespace glassdesk {

struct CrossCaptureWorker;

// Captures one desktop output with DXGI Desktop Duplication.
//
// The duplication must be created on a device belonging to the adapter that
// owns the captured output. When the render target is on the same adapter —
// the common GlassDesk case, because the glasses and the virtual monitors are
// all pinned to the iGPU — captured frames stay in device memory and copies
// are pure GPU work on the render thread.
//
// Outputs owned by a foreign adapter (the RTX eGPU monitor) capture through
// CPU memory, the only sanctioned cross-vendor path: shared textures were
// measured to fail (E_INVALIDARG). That transfer is entirely owned by a
// dedicated worker thread - acquisition, the foreign staging map that blocks
// on the foreign GPU, and the PCIe readback - publishing complete frames
// through a cached ring. The render thread only ever uploads finished frames
// with UpdateSubresource, so foreign GPU load degrades to a slightly stale
// panel instead of stalling the whole wall, and foreign copies are rate-
// capped because every duplication frame is a complete desktop image.
//
// The mouse cursor is not part of the desktop image: Windows draws it as a
// separate plane and the API reports its shape in frame metadata. Only the
// shape is extracted here - rare updates, complex decode. The cursor is drawn
// as a scene sprite at render time with its position sampled fresh every
// frame, because compositing it into the capture texture costs a full-frame
// copy per mouse move and quantizes positions to frame delivery: the visible
// lag and skipping that this design avoids.
class DesktopDuplication {
public:
    // outputDeviceName: Win32 device name such as L"\\\\.\\DISPLAY1".
    // device/context: created on the adapter owning that output.
    void initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        const std::wstring& outputDeviceName);

    DesktopDuplication() = default;
    ~DesktopDuplication();
    DesktopDuplication(const DesktopDuplication&) = delete;
    DesktopDuplication& operator=(const DesktopDuplication&) = delete;
    // Sources migrate between vectors during relayout. Everything the worker
    // thread touches lives in shared heap state, so a move only transfers a
    // pointer and the running worker never observes it.
    DesktopDuplication(DesktopDuplication&&) = default;
    DesktopDuplication& operator=(DesktopDuplication&&) = default;

    // Same-adapter outputs capture synchronously here. Cross-device outputs
    // are produced by the worker thread: this call only uploads whatever the
    // worker last published, so the render thread never waits on foreign
    // acquisition, a foreign GPU sync point, or duplication recovery.
    void updateFrame();

    // Stops the capture worker for cross-device sources. Called from the
    // destructor; explicit teardown is never required.
    void shutdown();

    // Null until the first image arrives. The clean desktop image: the
    // cursor is never drawn into it.
    ID3D11ShaderResourceView* texture() const { return baseSrv_.Get(); }

    // Cursor shape for the scene-level sprite, in upright desktop
    // orientation. Generation increments on every shape change so callers
    // can detect updates without comparing textures.
    ID3D11ShaderResourceView* cursorTexture() const { return cursorSrv_.Get(); }
    ID3D11ShaderResourceView* cursorXorTexture() const { return cursorXorSrv_.Get(); }
    uint32_t cursorWidth() const { return cursorWidth_; }
    uint32_t cursorHeight() const { return cursorHeight_; }
    int32_t cursorHotX() const { return cursorHotX_; }
    int32_t cursorHotY() const { return cursorHotY_; }
    bool cursorValid() const { return cursorValid_; }
    uint64_t cursorGeneration() const { return cursorGeneration_; }
    // Texture size, in the panel's native orientation.
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    // Quarter turns that bring the texture upright.
    uint32_t quarterTurns() const { return quarterTurns_; }
    uint64_t framesCaptured() const { return framesCaptured_; }
    // Copy-mode counters: how many captured frames used the partial
    // dirty-rectangle path versus a full-frame copy. Diagnostics only.
    uint64_t partialCopies() const { return partialCopies_; }
    uint64_t fullCopies() const { return fullCopies_; }

    // True when capture runs on a foreign adapter: frames arrive via the
    // worker's ring and uploads land on the render thread as CPU copies.
    bool crossDevice() const { return crossDevice_; }

private:
    bool createDuplication();
    bool copyFrameTexture(IDXGIResource* resource);
    bool readPointerShape(IDXGIOutputDuplication* duplication, uint32_t bufferSize);
    bool decodePointerShape(const uint8_t* bytes, uint32_t byteCount,
        const DXGI_OUTDUPL_POINTER_SHAPE_INFO& shapeInfo);
    bool createCursorTexture(
        const std::vector<uint8_t>& bgra,
        uint32_t width,
        uint32_t height,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture,
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv);
    void consumePublishedFrame();
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    std::wstring outputDeviceName_;

    // Cross-device mode: owned by the shared worker state so the running
    // thread never references this object. Null for same-adapter sources.
    bool crossDevice_ = false;
    std::shared_ptr<CrossCaptureWorker> worker_;
    // Render-thread consumption position in the worker's publication ring.
    uint64_t consumedSequence_ = 0;

    // Same-adapter duplication. Cross-device sources keep theirs inside the
    // worker state, confined to the worker thread.
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    // Clean desktop copy; the cursor is never drawn into it.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> baseTexture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> baseSrv_;

    // Cursor shape extraction. Color cursor shapes carry no ordinary alpha:
    // the alpha byte is a blend-mode flag, so decode produces a normal layer
    // plus an optional inversion layer drawn with an XOR-style blend state.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursorTexture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursorSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursorXorTexture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursorXorSrv_;
    std::vector<uint8_t> shapeScratch_;
    int32_t cursorHotX_ = 0;
    int32_t cursorHotY_ = 0;
    uint32_t cursorWidth_ = 0;
    uint32_t cursorHeight_ = 0;
    bool cursorValid_ = false;
    uint64_t cursorGeneration_ = 0;
    uint64_t consumedCursorGeneration_ = 0;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t quarterTurns_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    bool needsImage_ = true;
    uint64_t retryAtMs_ = 0;
    uint64_t framesCaptured_ = 0;
    uint64_t partialCopies_ = 0;
    uint64_t fullCopies_ = 0;
    // Partial copies trust that every pixel delta was covered by a reported
    // rectangle; a silently dropped rect would corrupt the persistent
    // texture forever. Periodic full copies bound that risk.
    uint32_t partialSinceFull_ = 0;
    // Scratch for the per-frame dirty/move rectangle queries; resized only
    // when the driver reports more rectangles than before.
    std::vector<RECT> dirtyRects_;
    std::vector<DXGI_OUTDUPL_MOVE_RECT> moveRects_;
    // Merged dirty+move coverage for the current frame's partial copy;
    // persists across calls so the render path never allocates per frame.
    std::vector<RECT> mergedRects_;
    size_t mergedCount_ = 0;
};

} // namespace glassdesk
