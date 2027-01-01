#include "d3d11_renderer.hpp"

#include "protocol.hpp"

#include <d3d10.h>

#include <algorithm>
#include <cstdio>

namespace mirror {

using Microsoft::WRL::ComPtr;

namespace {

double NowMs() {
    return static_cast<double>(NowNs()) / 1'000'000.0;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

}  // namespace

D3D11Renderer::~D3D11Renderer() {
    Shutdown();
}

bool D3D11Renderer::Initialize(HWND hwnd, uint32_t width, uint32_t height, std::string& out_error) {
    Shutdown();
    hwnd_ = hwnd;
    backbuffer_w_ = std::max<uint32_t>(width, 64);
    backbuffer_h_ = std::max<uint32_t>(height, 64);

    // BGRA_SUPPORT is required for Direct2D overlay; VIDEO_SUPPORT enables D3D11 VideoProcessor & DXVA.
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D_FEATURE_LEVEL created_level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        &device_, &created_level, &context_);
    if (FAILED(hr)) {
        // Fallback without VIDEO_SUPPORT flag (rare virtual GPUs).
        flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &device_, &created_level, &context_);
    }
    if (FAILED(hr)) {
        out_error = "D3D11CreateDevice failed";
        return false;
    }

    // Critical for Media Foundation sharing the D3D11 device across decode/render threads.
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    device_.As(&video_device_);
    context_.As(&video_context_);
    context_.As(&video_context1_);

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory_.GetAddressOf()))) {
        out_error = "D2D1CreateFactory failed";
        return false;
    }
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dwrite_factory_.GetAddressOf())))) {
        out_error = "DWriteCreateFactory failed";
        return false;
    }

    dwrite_factory_->CreateTextFormat(
        L"Cascadia Mono", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        14.0f, L"en-us", &hud_font_);
    if (!hud_font_) {
        dwrite_factory_->CreateTextFormat(
            L"Consolas", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            14.0f, L"en-us", &hud_font_);
    }
    dwrite_factory_->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        24.0f, L"en-us", &title_font_);
    if (title_font_) {
        title_font_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        title_font_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    if (!CreateSwapChain(hwnd, backbuffer_w_, backbuffer_h_, out_error)) {
        return false;
    }
    return CreateRenderTarget();
}

void D3D11Renderer::Shutdown() {
    d2d_rt_.Reset();
    hud_bg_brush_.Reset();
    hud_border_brush_.Reset();
    hud_text_brush_.Reset();
    hud_accent_brush_.Reset();
    hud_dim_brush_.Reset();
    hud_font_.Reset();
    title_font_.Reset();
    dwrite_factory_.Reset();
    d2d_factory_.Reset();

    vp_.Reset();
    vp_enum_.Reset();
    video_context1_.Reset();
    video_context_.Reset();
    video_device_.Reset();
    rtv_.Reset();
    if (frame_waitable_) {
        CloseHandle(frame_waitable_);
        frame_waitable_ = nullptr;
    }
    swapchain_.Reset();
    context_.Reset();
    device_.Reset();
    vp_src_w_ = vp_src_h_ = vp_dst_w_ = vp_dst_h_ = 0;
}

bool D3D11Renderer::CreateSwapChain(HWND hwnd, uint32_t width, uint32_t height, std::string& out_error) {
    ComPtr<IDXGIDevice> dxgi_dev;
    if (FAILED(device_.As(&dxgi_dev))) {
        out_error = "QueryInterface IDXGIDevice failed";
        return false;
    }
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgi_dev->GetAdapter(&adapter))) {
        out_error = "GetAdapter failed";
        return false;
    }
    ComPtr<IDXGIFactory2> factory2;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory2)))) {
        out_error = "GetParent IDXGIFactory2 failed";
        return false;
    }

    allow_tearing_ = false;
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory2.As(&factory5))) {
        BOOL tearing = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(
                DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) {
            allow_tearing_ = (tearing == TRUE);
        }
    }

    DXGI_SWAP_CHAIN_DESC1 sc{};
    sc.Width = width;
    sc.Height = height;
    sc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sc.SampleDesc.Count = 1;
    sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc.BufferCount = 2;
    sc.Scaling = DXGI_SCALING_STRETCH;
    sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
               (allow_tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);

    HRESULT hr = factory2->CreateSwapChainForHwnd(device_.Get(), hwnd, &sc, nullptr, nullptr, &swapchain_);
    if (FAILED(hr)) {
        out_error = "CreateSwapChainForHwnd failed";
        return false;
    }

    factory2->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    ComPtr<IDXGISwapChain2> sc2;
    if (SUCCEEDED(swapchain_.As(&sc2))) {
        // Minimize display queue depth to 1 frame for lowest possible glass-to-glass latency.
        sc2->SetMaximumFrameLatency(1);
        frame_waitable_ = sc2->GetFrameLatencyWaitableObject();
    }
    return true;
}

bool D3D11Renderer::CreateRenderTarget() {
    rtv_.Reset();
    d2d_rt_.Reset();
    hud_bg_brush_.Reset();
    hud_border_brush_.Reset();
    hud_text_brush_.Reset();
    hud_accent_brush_.Reset();
    hud_dim_brush_.Reset();

    ComPtr<ID3D11Texture2D> backbuf;
    if (FAILED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&backbuf)))) {
        return false;
    }
    if (FAILED(device_->CreateRenderTargetView(backbuf.Get(), nullptr, &rtv_))) {
        return false;
    }

    ComPtr<IDXGISurface> surface;
    if (SUCCEEDED(backbuf.As(&surface))) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (SUCCEEDED(d2d_factory_->CreateDxgiSurfaceRenderTarget(surface.Get(), &props, &d2d_rt_))) {
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.05f, 0.08f, 0.80f), &hud_bg_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.24f, 0.72f, 0.98f, 0.45f), &hud_border_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.94f, 0.96f, 0.99f, 1.0f), &hud_text_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.22f, 0.85f, 0.56f, 1.0f), &hud_accent_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.62f, 0.67f, 0.74f, 1.0f), &hud_dim_brush_);
        }
    }
    return true;
}

bool D3D11Renderer::Resize(uint32_t width, uint32_t height) {
    if (!swapchain_ || width == 0 || height == 0) {
        return false;
    }
    if (width == backbuffer_w_ && height == backbuffer_h_) {
        return true;
    }
    rtv_.Reset();
    d2d_rt_.Reset();
    hud_bg_brush_.Reset();
    hud_border_brush_.Reset();
    hud_text_brush_.Reset();
    hud_accent_brush_.Reset();
    hud_dim_brush_.Reset();
    context_->Flush();

    UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                 (allow_tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
    HRESULT hr = swapchain_->ResizeBuffers(2, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, flags);
    if (FAILED(hr)) {
        return false;
    }
    backbuffer_w_ = width;
    backbuffer_h_ = height;
    return CreateRenderTarget();
}

bool D3D11Renderer::EnsureVideoProcessor(uint32_t src_w, uint32_t src_h,
                                         uint32_t dst_w, uint32_t dst_h) {
    if (!video_device_ || !video_context_) {
        return false;
    }
    if (vp_ && vp_src_w_ == src_w && vp_src_h_ == src_h && vp_dst_w_ == dst_w && vp_dst_h_ == dst_h) {
        return true;
    }

    vp_.Reset();
    vp_enum_.Reset();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = src_w;
    desc.InputHeight = src_h;
    desc.OutputWidth = dst_w;
    desc.OutputHeight = dst_h;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    if (FAILED(video_device_->CreateVideoProcessorEnumerator(&desc, &vp_enum_))) {
        return false;
    }
    if (FAILED(video_device_->CreateVideoProcessor(vp_enum_.Get(), 0, &vp_))) {
        vp_enum_.Reset();
        return false;
    }
    vp_src_w_ = src_w;
    vp_src_h_ = src_h;
    vp_dst_w_ = dst_w;
    vp_dst_h_ = dst_h;
    return true;
}

double D3D11Renderer::Render(ID3D11Texture2D* video_tex, UINT subresource_index,
                             uint32_t src_width, uint32_t src_height,
                             int rotation_deg,
                             const HudStats& stats, bool show_hud) {
    if (!swapchain_ || !rtv_) {
        return 0.0;
    }
    if (frame_waitable_) {
        WaitForSingleObjectEx(frame_waitable_, 50, TRUE);
    }

    const double start_ms = NowMs();

    // Clear swapchain backbuffer (black bars for letterboxing / deep slate idle screen).
    const float bg[4] = {
        video_tex ? 0.0f : 0.03f,
        video_tex ? 0.0f : 0.04f,
        video_tex ? 0.0f : 0.06f,
        1.0f
    };
    context_->ClearRenderTargetView(rtv_.Get(), bg);

    bool rendered_video = false;
    if (video_tex && src_width > 0 && src_height > 0) {
        if (EnsureVideoProcessor(src_width, src_height, backbuffer_w_, backbuffer_h_)) {
            ComPtr<ID3D11Texture2D> backbuf;
            if (SUCCEEDED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&backbuf)))) {
                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out_desc{};
                out_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                ComPtr<ID3D11VideoProcessorOutputView> out_view;
                if (SUCCEEDED(video_device_->CreateVideoProcessorOutputView(
                        backbuf.Get(), vp_enum_.Get(), &out_desc, &out_view))) {
                    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in_desc{};
                    in_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                    in_desc.Texture2D.ArraySlice = subresource_index;
                    ComPtr<ID3D11VideoProcessorInputView> in_view;
                    if (SUCCEEDED(video_device_->CreateVideoProcessorInputView(
                            video_tex, vp_enum_.Get(), &in_desc, &in_view))) {
                        RECT src_rect = { 0, 0, static_cast<LONG>(src_width), static_cast<LONG>(src_height) };

                        D3D11_VIDEO_PROCESSOR_ROTATION vp_rot = D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
                        bool swap_dims = false;
                        if (rotation_deg == 90) {
                            vp_rot = D3D11_VIDEO_PROCESSOR_ROTATION_90;
                            swap_dims = true;
                        } else if (rotation_deg == 180) {
                            vp_rot = D3D11_VIDEO_PROCESSOR_ROTATION_180;
                        } else if (rotation_deg == 270) {
                            vp_rot = D3D11_VIDEO_PROCESSOR_ROTATION_270;
                            swap_dims = true;
                        }

                        // Aspect-ratio preserving fit rectangle inside backbuffer (accounting for GPU rotation).
                        const double eff_w = static_cast<double>(swap_dims ? src_height : src_width);
                        const double eff_h = static_cast<double>(swap_dims ? src_width : src_height);
                        const double src_aspect = eff_w / eff_h;
                        const double dst_aspect = static_cast<double>(backbuffer_w_) / static_cast<double>(backbuffer_h_);
                        LONG dst_x = 0, dst_y = 0;
                        LONG dst_w = static_cast<LONG>(backbuffer_w_);
                        LONG dst_h = static_cast<LONG>(backbuffer_h_);
                        if (src_aspect > dst_aspect) {
                            dst_h = static_cast<LONG>(backbuffer_w_ / src_aspect);
                            dst_y = (static_cast<LONG>(backbuffer_h_) - dst_h) / 2;
                        } else {
                            dst_w = static_cast<LONG>(backbuffer_h_ * src_aspect);
                            dst_x = (static_cast<LONG>(backbuffer_w_) - dst_w) / 2;
                        }
                        RECT dst_rect = { dst_x, dst_y, dst_x + dst_w, dst_y + dst_h };

                        D3D11_VIDEO_COLOR black{};
                        black.RGBA = { 0.0f, 0.0f, 0.0f, 1.0f };
                        video_context_->VideoProcessorSetOutputBackgroundColor(vp_.Get(), FALSE, &black);
                        video_context_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE, &dst_rect);
                        video_context_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE, &src_rect);
                        video_context_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &dst_rect);
                        video_context_->VideoProcessorSetStreamFrameFormat(vp_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
                        if (video_context1_) {
                            video_context1_->VideoProcessorSetStreamRotation(
                                vp_.Get(), 0, vp_rot != D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY, vp_rot);
                        }

                        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
                        in_cs.Usage = 0;           // playback
                        in_cs.RGB_Range = 0;       // full
                        in_cs.YCbCr_Matrix = 1;    // BT.709
                        in_cs.YCbCr_xvYCC = 0;
                        in_cs.Nominal_Range = 1;   // studio 16-235 (standard H.264/HEVC)
                        video_context_->VideoProcessorSetStreamColorSpace(vp_.Get(), 0, &in_cs);

                        D3D11_VIDEO_PROCESSOR_STREAM stream{};
                        stream.Enable = TRUE;
                        stream.pInputSurface = in_view.Get();
                        if (SUCCEEDED(video_context_->VideoProcessorBlt(
                                vp_.Get(), out_view.Get(), 0, 1, &stream))) {
                            rendered_video = true;
                        }
                    }
                }
            }
        }
    }

    DrawOverlay(stats, rendered_video, show_hud);

    const UINT present_flags = allow_tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    // SyncInterval = 0 presents immediately without waiting for the next VBlank.
    swapchain_->Present(0, present_flags);
    return std::max(0.0, NowMs() - start_ms);
}

void D3D11Renderer::DrawOverlay(const HudStats& stats, bool has_video, bool show_hud) {
    if (!d2d_rt_) return;

    d2d_rt_->BeginDraw();

    if (!has_video && title_font_ && hud_font_) {
        const float w = static_cast<float>(backbuffer_w_);
        const float h = static_cast<float>(backbuffer_h_);
        const std::wstring headline = L"iOS Mirror 4K — Waiting for Stream";
        D2D1_RECT_F title_rect = D2D1::RectF(40.0f, h * 0.36f, w - 40.0f, h * 0.48f);
        d2d_rt_->DrawText(headline.c_str(), static_cast<UINT32>(headline.size()),
                          title_font_.Get(), title_rect, hud_text_brush_.Get());

        const std::wstring sub = Utf8ToWide(
            stats.mode_label + "\n" +
            stats.status_text + "\n\n" +
            "Hotkeys:  F11 Fullscreen   R Rotate   T Always-on-Top   H HUD   K Keyframe   Esc Quit");
        D2D1_RECT_F sub_rect = D2D1::RectF(60.0f, h * 0.49f, w - 60.0f, h * 0.72f);
        hud_font_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        d2d_rt_->DrawText(sub.c_str(), static_cast<UINT32>(sub.size()),
                          hud_font_.Get(), sub_rect, hud_dim_brush_.Get());
        hud_font_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    if (show_hud && hud_font_) {
        char buf[512];
        std::snprintf(
            buf, sizeof(buf),
            "MODE     %s  [%s]\n"
            "VIDEO    %ux%u  %s  (%s%s)  ROT %d%s\n"
            "FPS      %.1f   BITRATE  %.1f Mbps\n"
            "LATENCY  dec %.2f ms | ren %.2f ms | rtt %.2f ms\n"
            "FRAMES   %llu ok | %llu drop",
            stats.mode_label.c_str(),
            stats.connected ? "LIVE" : "IDLE",
            stats.width, stats.height,
            stats.codec_name.empty() ? "-" : stats.codec_name.c_str(),
            stats.hardware_decode ? "HW" : "SW",
            stats.zero_copy ? "/0-copy" : "",
            stats.rotation_deg,
            stats.rotation_manual ? "M" : "A",
            stats.fps, stats.bitrate_mbps,
            stats.decode_ms, stats.render_ms, stats.rtt_ms,
            static_cast<unsigned long long>(stats.frames_rendered),
            static_cast<unsigned long long>(stats.frames_dropped));

        const std::wstring text = Utf8ToWide(buf);
        const D2D1_ROUNDED_RECT box = D2D1::RoundedRect(
            D2D1::RectF(14.0f, 14.0f, 520.0f, 128.0f), 8.0f, 8.0f);
        d2d_rt_->FillRoundedRectangle(box, hud_bg_brush_.Get());
        d2d_rt_->DrawRoundedRectangle(box, hud_border_brush_.Get(), 1.25f);
        d2d_rt_->DrawText(text.c_str(), static_cast<UINT32>(text.size()),
                          hud_font_.Get(),
                          D2D1::RectF(26.0f, 24.0f, 510.0f, 120.0f),
                          hud_text_brush_.Get());
    }

    d2d_rt_->EndDraw();
}

}  // namespace mirror
