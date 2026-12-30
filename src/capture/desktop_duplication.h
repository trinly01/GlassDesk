#pragma once

#include <cstdint>
#include <string>
#include <vector>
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
// and there is no cross-GPU copy at all. Outputs owned by a foreign adapter
// (the RTX eGPU monitor) still capture: the duplication runs on a small
// dedicated device on the owning adapter and frames cross through CPU memory,
// measured at ~1.2 ms per 1080p frame — acceptable for a 60 Hz physical
// monitor, and free whenever the content is static. Cross-vendor GPU shared
// textures were measured and do not work (E_INVALIDARG), so there is no
// faster sanctioned path.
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

    // Polls for a new desktop image without blocking and copies it into the
    // persistent texture. If Windows revokes the duplication (lock screen, UAC,
    // mode change), it is recreated periodically and the last image is kept.
    void updateFrame();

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

private:
    bool createDuplication();
    bool copyFrameTexture(IDXGIResource* resource);
    bool readPointerShape(IDXGIOutputDuplication* duplication, uint32_t bufferSize);
    bool createCursorTexture(
        const std::vector<uint8_t>& bgra,
        uint32_t width,
        uint32_t height,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture,
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv);
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    std::wstring outputDeviceName_;

    // Cross-device mode: the output lives on a foreign adapter. The
    // duplication and the readback staging texture run on this dedicated
    // device; frames cross through CPU memory into baseTexture_, which is
    // created dynamic in that mode.
    bool crossDevice_ = false;
    Microsoft::WRL::ComPtr<ID3D11Device> foreignDevice_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> foreignContext_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> foreignStaging_;
    // The staging texture must match the delivered frame exactly: a mode
    // change resizes baseTexture_ but a stale staging buffer turns the
    // full-frame memcpy into an out-of-bounds read.
    uint32_t stagingWidth_ = 0;
    uint32_t stagingHeight_ = 0;
    DXGI_FORMAT stagingFormat_ = DXGI_FORMAT_UNKNOWN;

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

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t quarterTurns_ = 0;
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
};

} // namespace glassdesk
