#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

namespace aether {

struct CapturedFrame {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture; // B8G8R8A8_UNORM, even width/height
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t timestamp_ms = 0;
    bool resolution_changed = false;
};

struct CursorState {
    bool visible = false;
    int32_t x = 0;
    int32_t y = 0;
};

class DxgiCapturer {
public:
    DxgiCapturer() = default;
    ~DxgiCapturer();

    bool Initialize();
    void Shutdown();

    ID3D11Device* Device() const { return device_.Get(); }
    ID3D11DeviceContext* Context() const { return context_.Get(); }
    uint32_t Width() const { return even_width_; }
    uint32_t Height() const { return even_height_; }
    CursorState LastCursor() const { return cursor_; }

    // Acquires next desktop frame (timeoutMs). Returns false if timed out or temporarily lost.
    // On temporary loss (UAC / resolution change / fullscreen switch), auto-reinitializes.
    // If outFrame.texture is valid with repeatLast=true, returns cached texture for instant IDR on static desktop.
    bool CaptureFrame(uint32_t timeoutMs, bool allowCached, CapturedFrame& outFrame);

private:
    bool InitDevice();
    bool InitDuplication();
    void ReleaseDuplication();
    bool EnsureWorkTexture(uint32_t rawW, uint32_t rawH, DXGI_FORMAT fmt);
    bool EnsureCursorRenderer();
    void UpdatePointerShape(const DXGI_OUTDUPL_FRAME_INFO& info);
    void DrawCursorOverlay();
    void SwitchToInputDesktop();

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> work_tex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> work_rtv_;

    // GPU cursor renderer
    bool cursor_renderer_ready_ = false;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> cursor_vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> cursor_ps_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> cursor_sampler_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> cursor_blend_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursor_tex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursor_srv_;
    uint32_t cursor_w_ = 0;
    uint32_t cursor_h_ = 0;
    int32_t cursor_hot_x_ = 0;
    int32_t cursor_hot_y_ = 0;
    std::vector<uint8_t> cursor_shape_buf_;

    uint32_t raw_width_ = 0;
    uint32_t raw_height_ = 0;
    uint32_t even_width_ = 0;
    uint32_t even_height_ = 0;
    bool has_cached_frame_ = false;
    bool pending_res_change_ = false;
    CursorState cursor_;
    uint64_t last_reinit_ms_ = 0;
};

} // namespace aether
