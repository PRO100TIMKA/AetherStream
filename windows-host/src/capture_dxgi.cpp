#include "capture_dxgi.hpp"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <algorithm>
#include <cstring>

#pragma comment(lib, "d3dcompiler.lib")

namespace aether {

namespace {
uint64_t NowMs() {
    return GetTickCount64();
}

const char* kCursorVS = R"(
cbuffer CursorParams : register(b0) {
    float4 rect; // x, y, w, h in NDC-ready pixel space normalized [0..1]
};
struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};
VSOut main(uint id : SV_VertexID) {
    float2 corners[4] = {
        float2(0.0, 0.0),
        float2(1.0, 0.0),
        float2(0.0, 1.0),
        float2(1.0, 1.0)
    };
    float2 c = corners[id];
    float2 p = rect.xy + c * rect.zw;
    VSOut o;
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    o.uv = c;
    return o;
}
)";

const char* kCursorPS = R"(
Texture2D tex : register(t0);
SamplerState samp : register(s0);
float4 main(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET {
    return tex.Sample(samp, uv);
}
)";
} // namespace

DxgiCapturer::~DxgiCapturer() {
    Shutdown();
}

bool DxgiCapturer::Initialize() {
    Shutdown();
    if (!InitDevice()) return false;
    EnsureCursorRenderer();
    return InitDuplication();
}

void DxgiCapturer::Shutdown() {
    ReleaseDuplication();
    cursor_srv_.Reset();
    cursor_tex_.Reset();
    cursor_blend_.Reset();
    cursor_sampler_.Reset();
    cursor_ps_.Reset();
    cursor_vs_.Reset();
    cursor_renderer_ready_ = false;
    work_rtv_.Reset();
    work_tex_.Reset();
    context_.Reset();
    device_.Reset();
    has_cached_frame_ = false;
    raw_width_ = raw_height_ = even_width_ = even_height_ = 0;
}

void DxgiCapturer::ReleaseDuplication() {
    duplication_.Reset();
}

bool DxgiCapturer::InitDevice() {
    D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };
    D3D_FEATURE_LEVEL chosen = D3D_FEATURE_LEVEL_11_0;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        levels, 2, D3D11_SDK_VERSION,
        &device_, &chosen, &context_);
    if (FAILED(hr)) {
        // Fallback without VIDEO_SUPPORT flag on older adapters
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, 2, D3D11_SDK_VERSION,
            &device_, &chosen, &context_);
        if (FAILED(hr)) return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(device_.As(&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }
    return true;
}

void DxgiCapturer::SwitchToInputDesktop() {
    HDESK hDesk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!hDesk) {
        hDesk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_SWITCHDESKTOP);
    }
    if (hDesk) {
        SetThreadDesktop(hDesk);
        CloseDesktop(hDesk);
    }
}

bool DxgiCapturer::InitDuplication() {
    ReleaseDuplication();
    SwitchToInputDesktop();

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(device_.As(&dxgiDevice))) return false;

    // Max GPU scheduling priority + frame latency 1 so heavy 3D games (e.g. CS2) don't starve capture/NVENC
    Microsoft::WRL::ComPtr<IDXGIDevice1> dxgiDevice1;
    if (SUCCEEDED(dxgiDevice.As(&dxgiDevice1)) && dxgiDevice1) {
        dxgiDevice1->SetMaximumFrameLatency(1);
        dxgiDevice1->SetGPUThreadPriority(7);
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(&adapter))) return false;

    Microsoft::WRL::ComPtr<IDXGIOutput> output;
    if (FAILED(adapter->EnumOutputs(0, &output))) return false;

    Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
    if (FAILED(output.As(&output1))) return false;

    DXGI_OUTPUT_DESC desc{};
    output->GetDesc(&desc);
    uint32_t w = static_cast<uint32_t>(std::max<LONG>(2, desc.DesktopCoordinates.right - desc.DesktopCoordinates.left));
    uint32_t h = static_cast<uint32_t>(std::max<LONG>(2, desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top));

    HRESULT hr = output1->DuplicateOutput(device_.Get(), &duplication_);
    if (FAILED(hr)) return false;

    if (!EnsureWorkTexture(w, h, DXGI_FORMAT_B8G8R8A8_UNORM)) return false;
    pending_res_change_ = true;
    return true;
}

bool DxgiCapturer::EnsureWorkTexture(uint32_t rawW, uint32_t rawH, DXGI_FORMAT fmt) {
    uint32_t ew = std::max<uint32_t>(2, rawW & ~1u);
    uint32_t eh = std::max<uint32_t>(2, rawH & ~1u);
    if (work_tex_ && ew == even_width_ && eh == even_height_) {
        raw_width_ = rawW;
        raw_height_ = rawH;
        return true;
    }

    work_rtv_.Reset();
    work_tex_.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = ew;
    td.Height = eh;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = (fmt == DXGI_FORMAT_B8G8R8A8_UNORM) ? fmt : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device_->CreateTexture2D(&td, nullptr, &work_tex_))) return false;
    device_->CreateRenderTargetView(work_tex_.Get(), nullptr, &work_rtv_);

    raw_width_ = rawW;
    raw_height_ = rawH;
    even_width_ = ew;
    even_height_ = eh;
    has_cached_frame_ = false;
    pending_res_change_ = true;
    return true;
}

bool DxgiCapturer::EnsureCursorRenderer() {
    if (cursor_renderer_ready_) return true;

    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    if (FAILED(D3DCompile(kCursorVS, std::strlen(kCursorVS), "CursorVS", nullptr, nullptr,
                          "main", "vs_4_0", 0, 0, &vsBlob, &errBlob))) {
        return false;
    }
    if (FAILED(D3DCompile(kCursorPS, std::strlen(kCursorPS), "CursorPS", nullptr, nullptr,
                          "main", "ps_4_0", 0, 0, &psBlob, &errBlob))) {
        return false;
    }
    if (FAILED(device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &cursor_vs_))) {
        return false;
    }
    if (FAILED(device_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &cursor_ps_))) {
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(device_->CreateSamplerState(&sd, &cursor_sampler_))) return false;

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&bd, &cursor_blend_))) return false;

    cursor_renderer_ready_ = true;
    return true;
}

void DxgiCapturer::UpdatePointerShape(const DXGI_OUTDUPL_FRAME_INFO& info) {
    if (info.PointerShapeBufferSize == 0) return;

    cursor_shape_buf_.resize(info.PointerShapeBufferSize);
    UINT required = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo{};
    HRESULT hr = duplication_->GetFramePointerShape(
        info.PointerShapeBufferSize,
        cursor_shape_buf_.data(),
        &required,
        &shapeInfo);
    if (FAILED(hr) || shapeInfo.Width == 0 || shapeInfo.Height == 0) return;

    uint32_t w = shapeInfo.Width;
    uint32_t h = (shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME)
        ? (shapeInfo.Height / 2)
        : shapeInfo.Height;
    if (h == 0) return;

    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4, 0);
    if (shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(bgra.data() + y * w * 4, cursor_shape_buf_.data() + y * shapeInfo.Pitch, w * 4);
        }
    } else if (shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* srcRow = cursor_shape_buf_.data() + y * shapeInfo.Pitch;
            uint8_t* dstRow = bgra.data() + y * w * 4;
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t b = srcRow[x * 4 + 0];
                uint8_t g = srcRow[x * 4 + 1];
                uint8_t r = srcRow[x * 4 + 2];
                uint8_t m = srcRow[x * 4 + 3];
                dstRow[x * 4 + 0] = b;
                dstRow[x * 4 + 1] = g;
                dstRow[x * 4 + 2] = r;
                dstRow[x * 4 + 3] = (m == 0) ? 255 : 0;
            }
        }
    } else if (shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        const uint8_t* andMask = cursor_shape_buf_.data();
        const uint8_t* xorMask = cursor_shape_buf_.data() + static_cast<size_t>(h) * shapeInfo.Pitch;
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t bitMask = static_cast<uint8_t>(0x80u >> (x & 7));
                size_t byteOff = static_cast<size_t>(y) * shapeInfo.Pitch + (x >> 3);
                bool aBit = (andMask[byteOff] & bitMask) != 0;
                bool xBit = (xorMask[byteOff] & bitMask) != 0;
                uint8_t* px = bgra.data() + (static_cast<size_t>(y) * w + x) * 4;
                if (!aBit && !xBit) {
                    px[0] = px[1] = px[2] = 0; px[3] = 255;
                } else if (!aBit && xBit) {
                    px[0] = px[1] = px[2] = 255; px[3] = 255;
                } else if (aBit && xBit) {
                    px[0] = px[1] = px[2] = 255; px[3] = 200;
                } else {
                    px[3] = 0;
                }
            }
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bgra.data();
    init.SysMemPitch = w * 4;

    cursor_srv_.Reset();
    cursor_tex_.Reset();
    if (SUCCEEDED(device_->CreateTexture2D(&td, &init, &cursor_tex_))) {
        device_->CreateShaderResourceView(cursor_tex_.Get(), nullptr, &cursor_srv_);
        cursor_w_ = w;
        cursor_h_ = h;
        cursor_hot_x_ = shapeInfo.HotSpot.x;
        cursor_hot_y_ = shapeInfo.HotSpot.y;
    }
}

void DxgiCapturer::DrawCursorOverlay() {
    if (!cursor_.visible || !cursor_renderer_ready_ || !cursor_srv_ || !work_rtv_) return;
    if (even_width_ == 0 || even_height_ == 0 || cursor_w_ == 0 || cursor_h_ == 0) return;

    float rect[4] = {
        static_cast<float>(cursor_.x - cursor_hot_x_) / static_cast<float>(even_width_),
        static_cast<float>(cursor_.y - cursor_hot_y_) / static_cast<float>(even_height_),
        static_cast<float>(cursor_w_) / static_cast<float>(even_width_),
        static_cast<float>(cursor_h_) / static_cast<float>(even_height_)
    };

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(rect);
    cbd.Usage = D3D11_USAGE_IMMUTABLE;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = rect;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cb;
    if (FAILED(device_->CreateBuffer(&cbd, &init, &cb))) return;

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(even_width_);
    vp.Height = static_cast<float>(even_height_);
    vp.MaxDepth = 1.0f;

    ID3D11RenderTargetView* rtv = work_rtv_.Get();
    ID3D11ShaderResourceView* srv = cursor_srv_.Get();
    ID3D11SamplerState* samp = cursor_sampler_.Get();
    ID3D11Buffer* cbuf = cb.Get();

    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->OMSetBlendState(cursor_blend_.Get(), nullptr, 0xFFFFFFFF);
    context_->RSSetViewports(1, &vp);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context_->VSSetShader(cursor_vs_.Get(), nullptr, 0);
    context_->VSSetConstantBuffers(0, 1, &cbuf);
    context_->PSSetShader(cursor_ps_.Get(), nullptr, 0);
    context_->PSSetShaderResources(0, 1, &srv);
    context_->PSSetSamplers(0, 1, &samp);
    context_->Draw(4, 0);

    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11RenderTargetView* nullRtv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
}

bool DxgiCapturer::CaptureFrame(uint32_t timeoutMs, bool allowCached, CapturedFrame& outFrame) {
    outFrame = {};
    if (!duplication_) {
        uint64_t now = NowMs();
        if (now - last_reinit_ms_ < 150) return false;
        last_reinit_ms_ = now;
        if (!InitDuplication()) return false;
    }

    DXGI_OUTDUPL_FRAME_INFO info{};
    Microsoft::WRL::ComPtr<IDXGIResource> resource;
    HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &info, &resource);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (allowCached && has_cached_frame_ && work_tex_) {
            outFrame.texture = work_tex_;
            outFrame.width = even_width_;
            outFrame.height = even_height_;
            outFrame.timestamp_ms = NowMs();
            outFrame.resolution_changed = pending_res_change_;
            pending_res_change_ = false;
            return true;
        }
        return false;
    }

    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL || hr == DXGI_ERROR_SESSION_DISCONNECTED) {
        ReleaseDuplication();
        last_reinit_ms_ = NowMs();
        InitDuplication();
        return false;
    }

    if (FAILED(hr)) return false;

    if (info.LastMouseUpdateTime.QuadPart != 0) {
        cursor_.visible = (info.PointerPosition.Visible != FALSE);
        cursor_.x = info.PointerPosition.Position.x;
        cursor_.y = info.PointerPosition.Position.y;
    }
    UpdatePointerShape(info);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> desktopTex;
    bool gotFrame = false;
    if (SUCCEEDED(resource.As(&desktopTex)) && desktopTex) {
        D3D11_TEXTURE2D_DESC d{};
        desktopTex->GetDesc(&d);
        if (EnsureWorkTexture(d.Width, d.Height, d.Format)) {
            D3D11_BOX srcBox{};
            srcBox.left = 0;
            srcBox.top = 0;
            srcBox.front = 0;
            srcBox.right = even_width_;
            srcBox.bottom = even_height_;
            srcBox.back = 1;
            context_->CopySubresourceRegion(work_tex_.Get(), 0, 0, 0, 0, desktopTex.Get(), 0, &srcBox);
            DrawCursorOverlay();
            has_cached_frame_ = true;
            gotFrame = true;
        }
    }

    duplication_->ReleaseFrame();

    if (!gotFrame && !(allowCached && has_cached_frame_)) {
        return false;
    }

    outFrame.texture = work_tex_;
    outFrame.width = even_width_;
    outFrame.height = even_height_;
    outFrame.timestamp_ms = NowMs();
    outFrame.resolution_changed = pending_res_change_;
    pending_res_change_ = false;
    return true;
}

} // namespace aether
