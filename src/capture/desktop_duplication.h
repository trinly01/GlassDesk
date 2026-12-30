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
// separate plane and the API reports its shape and position in frame metadata.
// It is composited into the persistent texture here so the wearer can actually
// use the mouse; a blinking cursor or a moving pointer is also a real visual
// change and therefore counts as a captured frame.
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
    ID3D11ShaderResourceView* texture() const { return compositeSrv_.Get(); }
    // Texture size, in the panel's native orientation.
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    // Quarter turns that bring the texture upright.
    uint32_t quarterTurns() const { return quarterTurns_; }
    uint64_t framesCaptured() const { return framesCaptured_; }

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
    void composeFrame();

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

    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    // Clean desktop copy; the cursor is never drawn into this one.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> baseTexture_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> compositeTexture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> compositeSrv_;

    // Cursor compositing. Color cursor shapes carry no ordinary alpha: the
    // alpha byte is a blend-mode flag, so decode produces a normal layer plus
    // an optional inversion layer drawn with an XOR-style blend state.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursorTexture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursorSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursorXorTexture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursorXorSrv_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> cursorVs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> cursorPs_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cursorConstants_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> cursorBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> cursorXorBlend_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> cursorSampler_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> compositeRtv_;
    std::vector<uint8_t> shapeScratch_;
    int32_t cursorX_ = 0;
    int32_t cursorY_ = 0;
    int32_t cursorHotX_ = 0;
    int32_t cursorHotY_ = 0;
    uint32_t cursorWidth_ = 0;
    uint32_t cursorHeight_ = 0;
    bool cursorVisible_ = false;
    bool cursorValid_ = false;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t quarterTurns_ = 0;
    bool needsImage_ = true;
    uint64_t retryAtMs_ = 0;
    uint64_t framesCaptured_ = 0;
};

} // namespace glassdesk
