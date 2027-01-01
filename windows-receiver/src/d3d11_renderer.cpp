#include "d3d11_renderer.hpp"

#include "protocol.hpp"

#include <d3d10.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>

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

    anim_start_ns_ = NowNs();

    dwrite_factory_->CreateTextFormat(
        L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        13.0f, L"en-us", &hud_font_);
    if (!hud_font_) {
        dwrite_factory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            13.0f, L"en-us", &hud_font_);
    }
    dwrite_factory_->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        10.5f, L"en-us", &hud_label_font_);
    dwrite_factory_->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        10.0f, L"en-us", &hud_badge_font_);
    if (hud_badge_font_) {
        hud_badge_font_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        hud_badge_font_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    dwrite_factory_->CreateTextFormat(
        L"Segoe UI Variable Display", nullptr, DWRITE_FONT_WEIGHT_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        30.0f, L"en-us", &title_font_);
    if (!title_font_) {
        dwrite_factory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            30.0f, L"en-us", &title_font_);
    }
    if (title_font_) {
        title_font_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        title_font_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    dwrite_factory_->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        14.0f, L"en-us", &subtitle_font_);
    if (subtitle_font_) {
        subtitle_font_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        subtitle_font_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    dwrite_factory_->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        11.5f, L"en-us", &key_font_);
    if (key_font_) {
        key_font_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        key_font_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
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
    hud_warn_brush_.Reset();
    hud_cyan_brush_.Reset();
    hud_dim_brush_.Reset();
    hud_card_brush_.Reset();
    hud_key_brush_.Reset();
    hud_font_.Reset();
    hud_label_font_.Reset();
    hud_badge_font_.Reset();
    title_font_.Reset();
    subtitle_font_.Reset();
    key_font_.Reset();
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
    hud_warn_brush_.Reset();
    hud_cyan_brush_.Reset();
    hud_dim_brush_.Reset();
    hud_card_brush_.Reset();
    hud_key_brush_.Reset();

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
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.043f, 0.055f, 0.086f, 0.78f), &hud_bg_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f), &hud_border_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.97f, 1.0f, 1.0f), &hud_text_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.18f, 0.87f, 0.56f, 1.0f), &hud_accent_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.72f, 0.24f, 1.0f), &hud_warn_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.22f, 0.74f, 0.98f, 1.0f), &hud_cyan_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.58f, 0.65f, 0.75f, 1.0f), &hud_dim_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(0.07f, 0.09f, 0.14f, 0.88f), &hud_card_brush_);
            d2d_rt_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f), &hud_key_brush_);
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
    hud_warn_brush_.Reset();
    hud_cyan_brush_.Reset();
    hud_dim_brush_.Reset();
    hud_card_brush_.Reset();
    hud_key_brush_.Reset();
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

    const float w = static_cast<float>(backbuffer_w_);
    const float h = static_cast<float>(backbuffer_h_);
    const float cx = w * 0.5f;
    const float cy = h * 0.5f;
    const double t_sec = static_cast<double>(NowNs() - anim_start_ns_) / 1e9;

    d2d_rt_->BeginDraw();

    if (!has_video && title_font_ && subtitle_font_) {
        // Rich obsidian vertical gradient backdrop.
        D2D1_GRADIENT_STOP bg_stops[2] = {
            { 0.0f, D2D1::ColorF(0.032f, 0.042f, 0.068f, 1.0f) },
            { 1.0f, D2D1::ColorF(0.055f, 0.072f, 0.118f, 1.0f) },
        };
        ComPtr<ID2D1GradientStopCollection> bg_stop_col;
        if (SUCCEEDED(d2d_rt_->CreateGradientStopCollection(bg_stops, 2, &bg_stop_col))) {
            ComPtr<ID2D1LinearGradientBrush> bg_grad;
            if (SUCCEEDED(d2d_rt_->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, h)),
                    bg_stop_col.Get(), &bg_grad))) {
                d2d_rt_->FillRectangle(D2D1::RectF(0, 0, w, h), bg_grad.Get());
            }
        }

        // Subtle ambient radial glow behind center device card.
        const float glow_r = std::min(w, h) * 0.42f;
        D2D1_GRADIENT_STOP glow_stops[2] = {
            { 0.0f, D2D1::ColorF(0.14f, 0.55f, 0.96f, 0.14f) },
            { 1.0f, D2D1::ColorF(0.14f, 0.55f, 0.96f, 0.0f) },
        };
        ComPtr<ID2D1GradientStopCollection> glow_col;
        if (SUCCEEDED(d2d_rt_->CreateGradientStopCollection(glow_stops, 2, &glow_col))) {
            ComPtr<ID2D1RadialGradientBrush> glow;
            if (SUCCEEDED(d2d_rt_->CreateRadialGradientBrush(
                    D2D1::RadialGradientBrushProperties(
                        D2D1::Point2F(cx, cy - 34.0f), D2D1::Point2F(0, 0), glow_r, glow_r),
                    glow_col.Get(), &glow))) {
                d2d_rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 34.0f), glow_r, glow_r), glow.Get());
            }
        }

        // Minimalist glass iPhone silhouette icon with pulsing ready dot.
        const float icon_cy = cy - 92.0f;
        const float phone_w = 54.0f, phone_h = 98.0f;
        const D2D1_ROUNDED_RECT phone_body = D2D1::RoundedRect(
            D2D1::RectF(cx - phone_w * 0.5f, icon_cy - phone_h * 0.5f,
                        cx + phone_w * 0.5f, icon_cy + phone_h * 0.5f),
            12.0f, 12.0f);
        d2d_rt_->FillRoundedRectangle(phone_body, hud_card_brush_.Get());
        d2d_rt_->DrawRoundedRectangle(phone_body, hud_border_brush_.Get(), 1.5f);

        // Dynamic Island notch
        const D2D1_ROUNDED_RECT island = D2D1::RoundedRect(
            D2D1::RectF(cx - 11.0f, icon_cy - phone_h * 0.5f + 7.0f,
                        cx + 11.0f, icon_cy - phone_h * 0.5f + 13.0f),
            3.0f, 3.0f);
        d2d_rt_->FillRoundedRectangle(island, hud_dim_brush_.Get());

        // Gentle pulsing cyan ring + dot inside screen
        const float pulse = 0.5f + 0.5f * static_cast<float>(std::sin(t_sec * 3.0));
        ComPtr<ID2D1SolidColorBrush> pulse_brush;
        if (SUCCEEDED(d2d_rt_->CreateSolidColorBrush(
                D2D1::ColorF(0.22f, 0.74f, 0.98f, 0.18f + 0.25f * pulse), &pulse_brush))) {
            d2d_rt_->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(cx, icon_cy + 4.0f), 10.0f + 5.0f * pulse, 10.0f + 5.0f * pulse),
                pulse_brush.Get());
        }
        d2d_rt_->FillEllipse(
            D2D1::Ellipse(D2D1::Point2F(cx, icon_cy + 4.0f), 5.0f, 5.0f),
            stats.connected ? hud_accent_brush_.Get() : hud_cyan_brush_.Get());

        // Title & subtitle
        const std::wstring headline = L"iOS Mirror 4K";
        d2d_rt_->DrawText(headline.c_str(), static_cast<UINT32>(headline.size()),
                          title_font_.Get(),
                          D2D1::RectF(cx - 320.0f, cy - 22.0f, cx + 320.0f, cy + 20.0f),
                          hud_text_brush_.Get());

        const std::wstring mode_w = Utf8ToWide(stats.mode_label);
        const D2D1_ROUNDED_RECT mode_pill = D2D1::RoundedRect(
            D2D1::RectF(cx - 108.0f, cy + 26.0f, cx + 108.0f, cy + 52.0f), 13.0f, 13.0f);
        d2d_rt_->FillRoundedRectangle(mode_pill, hud_key_brush_.Get());
        d2d_rt_->DrawRoundedRectangle(mode_pill, hud_border_brush_.Get(), 1.0f);
        if (hud_badge_font_) {
            d2d_rt_->DrawText(mode_w.c_str(), static_cast<UINT32>(mode_w.size()),
                              hud_badge_font_.Get(),
                              D2D1::RectF(cx - 104.0f, cy + 26.0f, cx + 104.0f, cy + 52.0f),
                              hud_cyan_brush_.Get());
        }

        const std::wstring status_w = Utf8ToWide(stats.status_text);
        d2d_rt_->DrawText(status_w.c_str(), static_cast<UINT32>(status_w.size()),
                          subtitle_font_.Get(),
                          D2D1::RectF(cx - 360.0f, cy + 62.0f, cx + 360.0f, cy + 102.0f),
                          hud_dim_brush_.Get());

        // Minimal bottom shortcut dock
        if (key_font_) {
            const struct { const wchar_t* label; float w; } chips[] = {
                { L"F11  Fullscreen", 118.0f },
                { L"R  Rotate", 86.0f },
                { L"H  HUD", 72.0f },
                { L"T  On Top", 86.0f },
                { L"K  Sync", 72.0f },
                { L"Esc  Quit", 82.0f },
            };
            float total_w = 0.0f;
            for (const auto& c : chips) total_w += c.w + 8.0f;
            total_w -= 8.0f;
            float x = cx - total_w * 0.5f;
            const float y = h - 54.0f;
            for (const auto& c : chips) {
                const D2D1_ROUNDED_RECT chip = D2D1::RoundedRect(
                    D2D1::RectF(x, y, x + c.w, y + 28.0f), 7.0f, 7.0f);
                d2d_rt_->FillRoundedRectangle(chip, hud_key_brush_.Get());
                d2d_rt_->DrawRoundedRectangle(chip, hud_border_brush_.Get(), 0.75f);
                d2d_rt_->DrawText(c.label, static_cast<UINT32>(wcslen(c.label)),
                                  key_font_.Get(),
                                  D2D1::RectF(x, y, x + c.w, y + 28.0f),
                                  hud_dim_brush_.Get());
                x += c.w + 8.0f;
            }
        }
    }

    if (show_hud && hud_font_ && hud_label_font_ && hud_badge_font_) {
        // Floating macOS/visionOS-style glass HUD card
        const float px = 16.0f, py = 16.0f;
        const float card_w = 486.0f, card_h = 66.0f;
        const D2D1_ROUNDED_RECT card = D2D1::RoundedRect(
            D2D1::RectF(px, py, px + card_w, py + card_h), 12.0f, 12.0f);
        d2d_rt_->FillRoundedRectangle(card, hud_bg_brush_.Get());
        d2d_rt_->DrawRoundedRectangle(card, hud_border_brush_.Get(), 1.0f);

        // Status dot + LIVE / IDLE badge
        auto* dot_brush = stats.connected ? hud_accent_brush_.Get() : hud_dim_brush_.Get();
        d2d_rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 18.0f, py + 18.0f), 4.0f, 4.0f), dot_brush);
        const std::wstring badge = stats.connected ? L"LIVE" : L"IDLE";
        d2d_rt_->DrawText(badge.c_str(), static_cast<UINT32>(badge.size()),
                          hud_badge_font_.Get(),
                          D2D1::RectF(px + 22.0f, py + 10.0f, px + 60.0f, py + 26.0f),
                          dot_brush);

        // Top row stream summary
        char top_buf[160];
        std::snprintf(top_buf, sizeof(top_buf),
                      "%ux%u  ·  %s %s%s  ·  %d° %s  ·  %llu drop",
                      stats.width, stats.height,
                      stats.codec_name.empty() ? "-" : stats.codec_name.c_str(),
                      stats.hardware_decode ? "HW" : "SW",
                      stats.zero_copy ? " 0-copy" : "",
                      stats.rotation_deg,
                      stats.rotation_manual ? "MAN" : "AUTO",
                      static_cast<unsigned long long>(stats.frames_dropped));
        const std::wstring top_w = Utf8ToWide(top_buf);
        d2d_rt_->DrawText(top_w.c_str(), static_cast<UINT32>(top_w.size()),
                          hud_label_font_.Get(),
                          D2D1::RectF(px + 66.0f, py + 11.0f, px + card_w - 14.0f, py + 27.0f),
                          hud_dim_brush_.Get());

        // Hairline divider
        d2d_rt_->DrawLine(D2D1::Point2F(px + 14.0f, py + 31.0f),
                          D2D1::Point2F(px + card_w - 14.0f, py + 31.0f),
                          hud_border_brush_.Get(), 0.75f);

        // Bottom metric columns
        struct Metric { const wchar_t* label; std::wstring val; ID2D1SolidColorBrush* color; };
        wchar_t fps_s[32], mbps_s[32], dec_s[32], ren_s[32], rtt_s[32];
        std::swprintf(fps_s, 32, L"%.1f fps", stats.fps);
        std::swprintf(mbps_s, 32, L"%.1f Mbps", stats.bitrate_mbps);
        std::swprintf(dec_s, 32, L"%.2f ms", stats.decode_ms);
        std::swprintf(ren_s, 32, L"%.2f ms", stats.render_ms);
        std::swprintf(rtt_s, 32, L"%.2f ms", stats.rtt_ms);

        auto* rtt_color = (stats.rtt_ms <= 5.0) ? hud_accent_brush_.Get()
                        : (stats.rtt_ms <= 15.0) ? hud_warn_brush_.Get()
                        : hud_text_brush_.Get();

        const Metric metrics[] = {
            { L"FPS",     fps_s,  hud_text_brush_.Get() },
            { L"BITRATE", mbps_s, hud_cyan_brush_.Get() },
            { L"DECODE",  dec_s,  hud_accent_brush_.Get() },
            { L"RENDER",  ren_s,  hud_text_brush_.Get() },
            { L"USB RTT", rtt_s,  rtt_color },
        };

        const float col_w = (card_w - 28.0f) / 5.0f;
        for (int i = 0; i < 5; ++i) {
            const float cx_l = px + 14.0f + i * col_w;
            d2d_rt_->DrawText(metrics[i].label, static_cast<UINT32>(wcslen(metrics[i].label)),
                              hud_label_font_.Get(),
                              D2D1::RectF(cx_l, py + 35.0f, cx_l + col_w, py + 48.0f),
                              hud_dim_brush_.Get());
            d2d_rt_->DrawText(metrics[i].val.c_str(), static_cast<UINT32>(metrics[i].val.size()),
                              hud_font_.Get(),
                              D2D1::RectF(cx_l, py + 46.0f, cx_l + col_w, py + 63.0f),
                              metrics[i].color);
        }
    }

    d2d_rt_->EndDraw();
}

}  // namespace mirror
