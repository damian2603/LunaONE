// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <d2d1.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include "core/runtime_journal.hpp"
#include "video_decoder.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <string>

namespace lunaone::windows
{
// Hardware D3D11 presenter with DXGI flip-model swap chain and GPU NV12/YV12
// -> RGB conversion (BT.709 limited range). Replaces GDI StretchDIBits
// HALFTONE and single-threaded CPU YUV->RGB conversion.
class D3dPresenter
{
  public:
    ~D3dPresenter() { Reset(); }

    bool Init(HWND window, ID2D1Factory* d2d_factory)
    {
        Reset();
        window_ = window;
        d2d_factory_ = d2d_factory;
        if (!window_)
            return false;

        RECT bounds{};
        GetClientRect(window_, &bounds);
        const UINT width = std::max<UINT>(1, static_cast<UINT>(bounds.right));
        const UINT height = std::max<UINT>(1, static_cast<UINT>(bounds.bottom));

        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
        };
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                       levels, static_cast<UINT>(std::size(levels)),
                                       D3D11_SDK_VERSION, device_.GetAddressOf(), &obtained,
                                       context_.GetAddressOf());
        if (FAILED(hr))
        {
            LogHr("d3d11_device_failed", hr);
            Reset();
            return false;
        }

        Microsoft::WRL::ComPtr<IDXGIDevice1> dxgi_device;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
        hr = device_.As(&dxgi_device);
        if (SUCCEEDED(hr))
            dxgi_device->SetMaximumFrameLatency(1);
        if (SUCCEEDED(hr))
            hr = dxgi_device->GetAdapter(adapter.GetAddressOf());
        if (SUCCEEDED(hr))
            hr = adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf()));
        if (FAILED(hr))
        {
            LogHr("dxgi_factory_failed", hr);
            Reset();
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width;
        desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.Stereo = FALSE;
        desc.SampleDesc = {1, 0};
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        desc.Flags = 0;

        hr = factory->CreateSwapChainForHwnd(device_.Get(), window_, &desc, nullptr, nullptr,
                                             swap_chain_.GetAddressOf());
        if (FAILED(hr))
        {
            LogHr("dxgi_swapchain_failed", hr);
            Reset();
            return false;
        }
        factory->MakeWindowAssociation(window_, DXGI_MWA_NO_ALT_ENTER);
        width_ = width;
        height_ = height;

        if (!CreatePipelines())
        {
            Reset();
            return false;
        }

        lunanx::LogRuntimeEvent("windows", "renderer",
            "d3d11_flip_discard feature_level=" + std::to_string(static_cast<unsigned>(obtained)));
        return true;
    }

    bool Ready() const { return swap_chain_ != nullptr && device_ != nullptr && context_ != nullptr; }

    void Reset()
    {
        d2d_target_.Reset();
        rtv_.Reset();
        cb_.Reset();
        sampler_.Reset();
        ps_nv12_.Reset();
        ps_yv12_.Reset();
        ps_bgra_.Reset();
        vs_.Reset();
        rs_.Reset();
        ReleaseFrameTextures();
        swap_chain_.Reset();
        context_.Reset();
        device_.Reset();
        d2d_factory_ = nullptr;
        window_ = nullptr;
        width_ = height_ = 0;
        last_frame_id_ = 0;
        first_frame_logged_ = false;
    }

    // Returns false if the GPU device was lost or failed so the caller can fall back cleanly.
    bool Render(const RECT& bounds, const VideoFrame& frame,
                const std::function<void(ID2D1RenderTarget*)>& overlay)
    {
        if (!Ready() || bounds.right <= 0 || bounds.bottom <= 0 || frame.width <= 0 || frame.height <= 0)
            return false;

        const UINT target_w = static_cast<UINT>(bounds.right);
        const UINT target_h = static_cast<UINT>(bounds.bottom);
        if (target_w != width_ || target_h != height_)
        {
            d2d_target_.Reset();
            rtv_.Reset();
            if (context_)
                context_->OMSetRenderTargets(0, nullptr, nullptr);
            const HRESULT hr = swap_chain_->ResizeBuffers(0, target_w, target_h, DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(hr))
            {
                LogHr("dxgi_resize_failed", hr);
                return false;
            }
            width_ = target_w;
            height_ = target_h;
        }

        if (!EnsureRenderTarget())
            return false;
        if (!UploadFrame(frame))
            return false;

        const float black[4] = {0.f, 0.f, 0.f, 1.f};
        context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), nullptr);
        context_->ClearRenderTargetView(rtv_.Get(), black);

        const double scale = std::min(static_cast<double>(target_w) / frame.width,
                                      static_cast<double>(target_h) / frame.height);
        const float pic_w = static_cast<float>(frame.width * scale);
        const float pic_h = static_cast<float>(frame.height * scale);
        D3D11_VIEWPORT vp{};
        vp.TopLeftX = (static_cast<float>(target_w) - pic_w) * 0.5f;
        vp.TopLeftY = (static_cast<float>(target_h) - pic_h) * 0.5f;
        vp.Width = std::max(1.f, pic_w);
        vp.Height = std::max(1.f, pic_h);
        vp.MinDepth = 0.f;
        vp.MaxDepth = 1.f;

        context_->RSSetViewports(1, &vp);
        context_->RSSetState(rs_.Get());
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
        context_->OMSetDepthStencilState(nullptr, 0);
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(vs_.Get(), nullptr, 0);
        context_->VSSetConstantBuffers(0, 1, cb_.GetAddressOf());
        context_->PSSetSamplers(0, 1, sampler_.GetAddressOf());

        ID3D11ShaderResourceView* srvs[3] = {nullptr, nullptr, nullptr};
        UINT srv_count = 1;
        if (frame.format == PixelFormat::Nv12)
        {
            context_->PSSetShader(ps_nv12_.Get(), nullptr, 0);
            srvs[0] = srv_y_.Get();
            srvs[1] = srv_uv_.Get();
            srv_count = 2;
        }
        else if (frame.format == PixelFormat::Yv12)
        {
            context_->PSSetShader(ps_yv12_.Get(), nullptr, 0);
            srvs[0] = srv_y_.Get();
            srvs[1] = srv_v_.Get();
            srvs[2] = srv_u_.Get();
            srv_count = 3;
        }
        else
        {
            context_->PSSetShader(ps_bgra_.Get(), nullptr, 0);
            srvs[0] = srv_bgra_.Get();
            srv_count = 1;
        }
        context_->PSSetShaderResources(0, srv_count, srvs);
        context_->Draw(3, 0);

        ID3D11ShaderResourceView* clear_srvs[3] = {nullptr, nullptr, nullptr};
        context_->PSSetShaderResources(0, 3, clear_srvs);

        if (overlay && EnsureD2dTarget())
        {
            d2d_target_->BeginDraw();
            overlay(d2d_target_.Get());
            const HRESULT d2d_hr = d2d_target_->EndDraw();
            if (d2d_hr == D2DERR_RECREATE_TARGET)
                d2d_target_.Reset();
        }

        // SyncInterval=0 with FLIP_DISCARD presents immediately without waiting
        // up to 16.6 ms for vsync when a 30 FPS network frame arrives.
        const HRESULT present_hr = swap_chain_->Present(0, 0);
        if (FAILED(present_hr))
        {
            LogHr("dxgi_present_failed", present_hr);
            return false;
        }
        if (!first_frame_logged_)
        {
            first_frame_logged_ = true;
            lunanx::LogRuntimeEvent("windows", "d3d11_first_frame",
                "fmt=" + std::to_string(static_cast<int>(frame.format)) +
                " shown=" + std::to_string(frame.width) + "x" + std::to_string(frame.height) +
                " surface=" + std::to_string(frame.surface_width) + "x" + std::to_string(frame.surface_height) +
                " stride=" + std::to_string(frame.stride) +
                " target=" + std::to_string(target_w) + "x" + std::to_string(target_h));
        }
        return true;
    }

  private:
    struct CropConstants
    {
        float u0, v0, u1, v1;
    };

    static void LogHr(const char* event, HRESULT hr)
    {
        char code[24]{};
        std::snprintf(code, sizeof(code), "hr=0x%08lX", static_cast<unsigned long>(static_cast<DWORD>(hr)));
        lunanx::LogRuntimeEvent("windows", event, code);
    }

    bool CompileShader(const char* src, const char* entry, const char* profile,
                       Microsoft::WRL::ComPtr<ID3DBlob>& blob)
    {
        Microsoft::WRL::ComPtr<ID3DBlob> errors;
        const HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr,
                                      entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                      blob.GetAddressOf(), errors.GetAddressOf());
        if (FAILED(hr))
        {
            LogHr("d3d11_shader_compile_failed", hr);
            return false;
        }
        return true;
    }

    bool CreatePipelines()
    {
        static constexpr const char* kShaders = R"(
cbuffer CropCB : register(b0) { float4 crop; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VSMain(uint id : SV_VertexID) {
    // Clockwise in D3D11 NDC: (-1,1) -> (3,1) -> (-1,-3).
    float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);
    VSOut o;
    o.pos = float4(p, 0.0, 1.0);
    float2 t = float2((p.x + 1.0) * 0.5, (1.0 - p.y) * 0.5);
    o.uv = lerp(crop.xy, crop.zw, t);
    return o;
}
Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);
SamplerState smp : register(s0);
float4 YuvToRgb(float y, float u, float v) {
    // BT.709 limited range (matches video_decoder.cpp Convert()).
    float yy = 1.164383 * (y - (16.0 / 255.0));
    float uu = u - (128.0 / 255.0);
    float vv = v - (128.0 / 255.0);
    float r = yy + 1.792741 * vv;
    float g = yy - 0.213249 * uu - 0.532909 * vv;
    float b = yy + 2.112402 * uu;
    return float4(saturate(float3(r, g, b)), 1.0);
}
float4 PSNv12(VSOut i) : SV_Target {
    float y = tex0.Sample(smp, i.uv).r;
    float2 uv = tex1.Sample(smp, i.uv).rg;
    return YuvToRgb(y, uv.x, uv.y);
}
float4 PSYv12(VSOut i) : SV_Target {
    float y = tex0.Sample(smp, i.uv).r;
    float v = tex1.Sample(smp, i.uv).r;
    float u = tex2.Sample(smp, i.uv).r;
    return YuvToRgb(y, u, v);
}
float4 PSBgra(VSOut i) : SV_Target {
    return float4(tex0.Sample(smp, i.uv).rgb, 1.0);
}
)";
        Microsoft::WRL::ComPtr<ID3DBlob> vs_blob, nv12_blob, yv12_blob, bgra_blob;
        if (!CompileShader(kShaders, "VSMain", "vs_4_0", vs_blob) ||
            !CompileShader(kShaders, "PSNv12", "ps_4_0", nv12_blob) ||
            !CompileShader(kShaders, "PSYv12", "ps_4_0", yv12_blob) ||
            !CompileShader(kShaders, "PSBgra", "ps_4_0", bgra_blob))
            return false;

        if (FAILED(device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                               nullptr, vs_.GetAddressOf())) ||
            FAILED(device_->CreatePixelShader(nv12_blob->GetBufferPointer(), nv12_blob->GetBufferSize(),
                                              nullptr, ps_nv12_.GetAddressOf())) ||
            FAILED(device_->CreatePixelShader(yv12_blob->GetBufferPointer(), yv12_blob->GetBufferSize(),
                                              nullptr, ps_yv12_.GetAddressOf())) ||
            FAILED(device_->CreatePixelShader(bgra_blob->GetBufferPointer(), bgra_blob->GetBufferSize(),
                                              nullptr, ps_bgra_.GetAddressOf())))
            return false;

        D3D11_RASTERIZER_DESC rs_desc{};
        rs_desc.FillMode = D3D11_FILL_SOLID;
        rs_desc.CullMode = D3D11_CULL_NONE;
        rs_desc.DepthClipEnable = TRUE;
        if (FAILED(device_->CreateRasterizerState(&rs_desc, rs_.GetAddressOf())))
            return false;

        D3D11_SAMPLER_DESC samp{};
        samp.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
        samp.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device_->CreateSamplerState(&samp, sampler_.GetAddressOf())))
            return false;

        D3D11_BUFFER_DESC cb_desc{};
        cb_desc.ByteWidth = sizeof(CropConstants);
        cb_desc.Usage = D3D11_USAGE_DYNAMIC;
        cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateBuffer(&cb_desc, nullptr, cb_.GetAddressOf())))
            return false;

        return true;
    }

    bool EnsureRenderTarget()
    {
        if (rtv_)
            return true;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> back_buffer;
        if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(back_buffer.GetAddressOf()))))
            return false;
        return SUCCEEDED(device_->CreateRenderTargetView(back_buffer.Get(), nullptr, rtv_.GetAddressOf()));
    }

    bool EnsureD2dTarget()
    {
        if (d2d_target_)
            return true;
        if (!d2d_factory_)
            return false;
        Microsoft::WRL::ComPtr<IDXGISurface> surface;
        if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(surface.GetAddressOf()))))
            return false;
        const D2D1_RENDER_TARGET_PROPERTIES props{
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED},
            96.f, 96.f, D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT};
        if (FAILED(d2d_factory_->CreateDxgiSurfaceRenderTarget(surface.Get(), &props, d2d_target_.GetAddressOf())))
            return false;
        d2d_target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        return true;
    }

    void ReleaseFrameTextures()
    {
        srv_y_.Reset();
        srv_uv_.Reset();
        srv_u_.Reset();
        srv_v_.Reset();
        srv_bgra_.Reset();
        tex_y_.Reset();
        tex_uv_.Reset();
        tex_u_.Reset();
        tex_v_.Reset();
        tex_bgra_.Reset();
        tex_w_ = tex_h_ = 0;
    }

    bool CreateDynamicTexture(UINT w, UINT h, DXGI_FORMAT fmt,
                              Microsoft::WRL::ComPtr<ID3D11Texture2D>& tex,
                              Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv)
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc = {1, 0};
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, tex.GetAddressOf())))
            return false;
        return SUCCEEDED(device_->CreateShaderResourceView(tex.Get(), nullptr, srv.GetAddressOf()));
    }

    bool EnsureFrameTextures(const VideoFrame& frame)
    {
        const UINT sw = static_cast<UINT>(frame.format == PixelFormat::Bgra32 ? frame.width : frame.surface_width);
        const UINT sh = static_cast<UINT>(frame.format == PixelFormat::Bgra32 ? frame.height : frame.surface_height);
        if (sw == 0 || sh == 0)
            return false;
        if (tex_w_ == sw && tex_h_ == sh && tex_format_ == frame.format)
            return true;

        ReleaseFrameTextures();
        bool ok = false;
        if (frame.format == PixelFormat::Nv12)
        {
            ok = CreateDynamicTexture(sw, sh, DXGI_FORMAT_R8_UNORM, tex_y_, srv_y_) &&
                 CreateDynamicTexture(sw / 2, sh / 2, DXGI_FORMAT_R8G8_UNORM, tex_uv_, srv_uv_);
        }
        else if (frame.format == PixelFormat::Yv12)
        {
            ok = CreateDynamicTexture(sw, sh, DXGI_FORMAT_R8_UNORM, tex_y_, srv_y_) &&
                 CreateDynamicTexture(sw / 2, sh / 2, DXGI_FORMAT_R8_UNORM, tex_v_, srv_v_) &&
                 CreateDynamicTexture(sw / 2, sh / 2, DXGI_FORMAT_R8_UNORM, tex_u_, srv_u_);
        }
        else
        {
            ok = CreateDynamicTexture(sw, sh, DXGI_FORMAT_B8G8R8A8_UNORM, tex_bgra_, srv_bgra_);
        }
        if (!ok)
        {
            ReleaseFrameTextures();
            return false;
        }
        tex_w_ = sw;
        tex_h_ = sh;
        tex_format_ = frame.format;
        return true;
    }

    bool CopyPlane(ID3D11Texture2D* tex, const std::uint8_t* src, UINT src_stride, UINT row_bytes, UINT rows)
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return false;
        auto* dst = static_cast<std::uint8_t*>(mapped.pData);
        if (mapped.RowPitch == src_stride && row_bytes == src_stride)
        {
            std::memcpy(dst, src, static_cast<std::size_t>(row_bytes) * rows);
        }
        else
        {
            for (UINT y = 0; y < rows; ++y)
                std::memcpy(dst + static_cast<std::size_t>(y) * mapped.RowPitch,
                            src + static_cast<std::size_t>(y) * src_stride, row_bytes);
        }
        context_->Unmap(tex, 0);
        return true;
    }

    bool UploadFrame(const VideoFrame& frame)
    {
        if (!EnsureFrameTextures(frame))
            return false;

        // Avoid copying the same decoded frame back to the GPU on HUD/input repaints.
        const bool same_frame = last_frame_id_ == frame.id && frame.id != 0;
        if (!same_frame)
        {
            if (frame.format == PixelFormat::Nv12)
            {
                const UINT stride = static_cast<UINT>(frame.stride);
                const UINT sh = static_cast<UINT>(frame.surface_height);
                const UINT sw = static_cast<UINT>(frame.surface_width);
                const std::size_t min_bytes = static_cast<std::size_t>(stride) * sh * 3 / 2;
                if (frame.planes.size() < min_bytes)
                    return false;
                const auto* y_ptr = frame.planes.data();
                const auto* uv_ptr = y_ptr + static_cast<std::size_t>(stride) * sh;
                if (!CopyPlane(tex_y_.Get(), y_ptr, stride, sw, sh) ||
                    !CopyPlane(tex_uv_.Get(), uv_ptr, stride, sw, sh / 2))
                    return false;
            }
            else if (frame.format == PixelFormat::Yv12)
            {
                const UINT stride = static_cast<UINT>(frame.stride);
                const UINT sh = static_cast<UINT>(frame.surface_height);
                const UINT sw = static_cast<UINT>(frame.surface_width);
                const std::size_t y_size = static_cast<std::size_t>(stride) * sh;
                const std::size_t c_stride = stride / 2;
                const std::size_t c_size = c_stride * (sh / 2);
                if (frame.planes.size() < y_size + 2 * c_size)
                    return false;
                const auto* y_ptr = frame.planes.data();
                const auto* v_ptr = y_ptr + y_size;
                const auto* u_ptr = v_ptr + c_size;
                if (!CopyPlane(tex_y_.Get(), y_ptr, stride, sw, sh) ||
                    !CopyPlane(tex_v_.Get(), v_ptr, c_stride, sw / 2, sh / 2) ||
                    !CopyPlane(tex_u_.Get(), u_ptr, c_stride, sw / 2, sh / 2))
                    return false;
            }
            else
            {
                const UINT row_bytes = static_cast<UINT>(frame.width) * 4;
                if (frame.pixels.size() < static_cast<std::size_t>(frame.width) * frame.height)
                    return false;
                if (!CopyPlane(tex_bgra_.Get(), reinterpret_cast<const std::uint8_t*>(frame.pixels.data()),
                               row_bytes, row_bytes, static_cast<UINT>(frame.height)))
                    return false;
            }
            last_frame_id_ = frame.id;
        }

        // Update crop constants only when needed (tiny 16-byte buffer).
        CropConstants crop{0.f, 0.f, 1.f, 1.f};
        if (frame.format != PixelFormat::Bgra32 && frame.surface_width > 0 && frame.surface_height > 0)
        {
            const float inv_w = 1.f / static_cast<float>(frame.surface_width);
            const float inv_h = 1.f / static_cast<float>(frame.surface_height);
            crop.u0 = static_cast<float>(frame.crop_x) * inv_w;
            crop.v0 = static_cast<float>(frame.crop_y) * inv_h;
            crop.u1 = static_cast<float>(frame.crop_x + frame.width) * inv_w;
            crop.v1 = static_cast<float>(frame.crop_y + frame.height) * inv_h;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        {
            std::memcpy(mapped.pData, &crop, sizeof(crop));
            context_->Unmap(cb_.Get(), 0);
        }
        return true;
    }

    HWND window_{};
    ID2D1Factory* d2d_factory_{};
    UINT width_ = 0, height_ = 0;
    UINT tex_w_ = 0, tex_h_ = 0;
    PixelFormat tex_format_ = PixelFormat::Bgra32;
    std::uint64_t last_frame_id_ = 0;
    bool first_frame_logged_ = false;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap_chain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_;
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> d2d_target_;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_nv12_, ps_yv12_, ps_bgra_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rs_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cb_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex_y_, tex_uv_, tex_u_, tex_v_, tex_bgra_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv_y_, srv_uv_, srv_u_, srv_v_, srv_bgra_;
};
} // namespace lunaone::windows
