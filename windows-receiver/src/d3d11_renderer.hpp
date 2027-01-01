#pragma once

#include <d2d1.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dwrite.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

namespace mirror {

struct HudStats {
    bool connected = false;
    bool zero_copy = false;
    bool hardware_decode = false;
    std::string mode_label;
    std::string status_text;
    std::string codec_name;
    std::string decoder_name;
    uint32_t width = 0;
    uint32_t height = 0;
    double fps = 0.0;
    double bitrate_mbps = 0.0;
    double decode_ms = 0.0;
    double render_ms = 0.0;
    double rtt_ms = 0.0;
    double e2e_ms = 0.0;
    int rotation_deg = 0;
    bool rotation_manual = false;
    uint64_t frames_rendered = 0;
    uint64_t frames_dropped = 0;
};

class D3D11Renderer {
public:
    D3D11Renderer() = default;
    ~D3D11Renderer();

    D3D11Renderer(const D3D11Renderer&) = delete;
    D3D11Renderer& operator=(const D3D11Renderer&) = delete;

    bool Initialize(HWND hwnd, uint32_t width, uint32_t height, std::string& out_error);
    void Shutdown();
    bool Resize(uint32_t width, uint32_t height);

    // Presents a decoded GPU NV12/P010 texture (zero-copy) or idle splash + HUD overlay.
    // Returns present duration in milliseconds.
    double Render(ID3D11Texture2D* video_tex, UINT subresource_index,
                  uint32_t src_width, uint32_t src_height,
                  int rotation_deg,
                  const HudStats& stats, bool show_hud);

    ID3D11Device* Device() const { return device_.Get(); }
    ID3D11DeviceContext* Context() const { return context_.Get(); }
    bool SupportsTearing() const { return allow_tearing_; }

private:
    bool CreateSwapChain(HWND hwnd, uint32_t width, uint32_t height, std::string& out_error);
    bool CreateRenderTarget();
    bool EnsureVideoProcessor(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h);
    void DrawOverlay(const HudStats& stats, bool has_video, bool show_hud);

    HWND hwnd_ = nullptr;
    uint32_t backbuffer_w_ = 0;
    uint32_t backbuffer_h_ = 0;
    bool allow_tearing_ = false;
    HANDLE frame_waitable_ = nullptr;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapchain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_;

    Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_device_;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> video_context_;
    Microsoft::WRL::ComPtr<ID3D11VideoContext1> video_context1_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> vp_;
    uint32_t vp_src_w_ = 0;
    uint32_t vp_src_h_ = 0;
    uint32_t vp_dst_w_ = 0;
    uint32_t vp_dst_h_ = 0;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_factory_;
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> d2d_rt_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hud_bg_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hud_border_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hud_text_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hud_accent_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hud_warn_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hud_cyan_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hud_dim_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hud_card_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hud_key_brush_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_factory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> hud_font_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> hud_label_font_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> hud_badge_font_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> title_font_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> subtitle_font_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> key_font_;
    uint64_t anim_start_ns_ = 0;
};

}  // namespace mirror
