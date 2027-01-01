#include "audio_player.hpp"
#include "d3d11_renderer.hpp"
#include "mf_decoder.hpp"
#include "protocol.hpp"
#include "usbmux_client.hpp"

#include <mfapi.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace mirror {

struct AppConfig {
    bool usbmux_mode = true;  // Default to wired USB iPhone mode on double-click
    uint16_t port = kDefaultPort;
    int duration_sec = 0;  // 0 = run until user closes window
    bool show_hud = true;
    uint32_t win_w = 1280;
    uint32_t win_h = 720;
};

struct SharedState {
    std::mutex mutex;
    ComPtr<ID3D11Texture2D> latest_tex;
    DXGI_FORMAT latest_format = DXGI_FORMAT_UNKNOWN;
    uint32_t latest_w = 0;
    uint32_t latest_h = 0;
    int latest_auto_rot_deg = 0;
    uint64_t frame_seq = 0;

    double last_active_fps = 0.0;
    double last_active_bitrate_mbps = 0.0;
    HudStats hud;
    std::atomic<bool> quit{false};
    std::atomic<bool> request_keyframe{false};
    std::atomic<bool> show_hud{true};
    std::atomic<bool> has_new_frame{false};
    std::atomic<int> manual_rot_mode{0};  // 0=Auto, 1=90°, 2=180°, 3=270°, 4=0° forced
    std::atomic<bool> force_redraw{false};
};

class ReceiverApp {
public:
    explicit ReceiverApp(AppConfig cfg) : cfg_(cfg) {
        shared_.show_hud.store(cfg.show_hud);
        shared_.hud.mode_label = cfg.usbmux_mode
            ? ("USB (usbmuxd:" + std::to_string(cfg.port) + ")")
            : ("TCP listen :" + std::to_string(cfg.port));
        shared_.hud.status_text = cfg.usbmux_mode
            ? "Plug in iPhone via USB, tap Trust, and start Broadcast."
            : "Waiting for iOS sender or test_sender.exe connection...";
    }

    int Run(HINSTANCE hinst) {
        WinsockGuard wsa;
        if (!wsa.ok) {
            std::fprintf(stderr, "WSAStartup failed\n");
            return 1;
        }
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
            std::fprintf(stderr, "CoInitializeEx failed\n");
            return 1;
        }
        if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
            std::fprintf(stderr, "MFStartup failed\n");
            CoUninitialize();
            return 1;
        }

        EnableHighDpi();
        if (!CreateAppWindow(hinst)) {
            MFShutdown();
            CoUninitialize();
            return 1;
        }

        std::string err;
        if (!renderer_.Initialize(hwnd_, cfg_.win_w, cfg_.win_h, err)) {
            std::fprintf(stderr, "D3D11Renderer init failed: %s\n", err.c_str());
            DestroyWindow(hwnd_);
            MFShutdown();
            CoUninitialize();
            return 1;
        }

        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);

        std::thread net_thread(&ReceiverApp::NetworkLoop, this);

        const uint64_t start_ns = NowNs();
        uint64_t last_presented_seq = 0;
        uint64_t last_idle_draw_ns = 0;

        MSG msg{};
        while (!shared_.quit.load()) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    shared_.quit.store(true);
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (shared_.quit.load()) break;

            if (cfg_.duration_sec > 0) {
                const double elapsed = static_cast<double>(NowNs() - start_ns) / 1e9;
                if (elapsed >= static_cast<double>(cfg_.duration_sec)) {
                    shared_.quit.store(true);
                    break;
                }
            }

            if (pending_resize_w_ > 0 && pending_resize_h_ > 0) {
                renderer_.Resize(pending_resize_w_, pending_resize_h_);
                pending_resize_w_ = 0;
                pending_resize_h_ = 0;
            }

            ComPtr<ID3D11Texture2D> tex;
            uint32_t src_w = 0, src_h = 0;
            int auto_rot = 0;
            uint64_t seq = 0;
            HudStats hud_copy;
            {
                std::lock_guard<std::mutex> lock(shared_.mutex);
                tex = shared_.latest_tex;
                src_w = shared_.latest_w;
                src_h = shared_.latest_h;
                auto_rot = shared_.latest_auto_rot_deg;
                seq = shared_.frame_seq;
                hud_copy = shared_.hud;
            }

            const int rot_mode = shared_.manual_rot_mode.load();
            int eff_rot = auto_rot;
            bool is_manual = false;
            if (rot_mode == 1) { eff_rot = 90; is_manual = true; }
            else if (rot_mode == 2) { eff_rot = 180; is_manual = true; }
            else if (rot_mode == 3) { eff_rot = 270; is_manual = true; }
            else if (rot_mode == 4) { eff_rot = 0; is_manual = true; }
            hud_copy.rotation_deg = eff_rot;
            hud_copy.rotation_manual = is_manual;

            const uint64_t now = NowNs();
            const bool need_draw = shared_.force_redraw.exchange(false) ||
                                   (seq != last_presented_seq) ||
                                   ((now - last_idle_draw_ns) >= 33'000'000ull);
            if (need_draw) {
                const double ren_ms = renderer_.Render(
                    tex.Get(), 0, src_w, src_h, eff_rot, hud_copy, shared_.show_hud.load());
                last_presented_seq = seq;
                last_idle_draw_ns = now;
                if (tex && seq > 0) {
                    std::lock_guard<std::mutex> lock(shared_.mutex);
                    shared_.hud.render_ms = shared_.hud.render_ms * 0.8 + ren_ms * 0.2;
                    shared_.hud.frames_rendered++;
                }
            } else {
                Sleep(1);
            }
        }

        // Wake any blocking accept/recv socket.
        CloseActiveSockets();
        if (net_thread.joinable()) {
            net_thread.join();
        }
        SetThreadExecutionState(ES_CONTINUOUS);
        audio_.Stop();

        {
            std::lock_guard<std::mutex> lock(shared_.mutex);
            std::printf(
                "RECEIVER_SUMMARY connected=%d width=%u height=%u codec=%s hw=%d zero_copy=%d "
                "fps=%.1f bitrate_mbps=%.2f decode_ms=%.2f render_ms=%.2f rtt_ms=%.2f "
                "frames_rendered=%llu frames_dropped=%llu\n",
                shared_.hud.connected ? 1 : 0,
                shared_.hud.width,
                shared_.hud.height,
                shared_.hud.codec_name.empty() ? "none" : shared_.hud.codec_name.c_str(),
                shared_.hud.hardware_decode ? 1 : 0,
                shared_.hud.zero_copy ? 1 : 0,
                shared_.hud.connected ? shared_.hud.fps : shared_.last_active_fps,
                shared_.hud.connected ? shared_.hud.bitrate_mbps : shared_.last_active_bitrate_mbps,
                shared_.hud.decode_ms,
                shared_.hud.render_ms,
                shared_.hud.rtt_ms,
                static_cast<unsigned long long>(shared_.hud.frames_rendered),
                static_cast<unsigned long long>(shared_.hud.frames_dropped));
            std::fflush(stdout);
        }

        renderer_.Shutdown();
        DestroyWindow(hwnd_);
        MFShutdown();
        CoUninitialize();
        return 0;
    }

private:
    static void EnableHighDpi() {
        using Fn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        if (user32) {
            auto fn = reinterpret_cast<Fn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
            if (fn) {
                fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            }
        }
    }

    bool CreateAppWindow(HINSTANCE hinst) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &ReceiverApp::StaticWndProc;
        wc.hInstance = hinst;
        wc.hIcon = LoadIconW(hinst, MAKEINTRESOURCEW(101));
        wc.hIconSm = wc.hIcon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = L"IosMirror4KWindow";
        RegisterClassExW(&wc);

        RECT r = { 0, 0, static_cast<LONG>(cfg_.win_w), static_cast<LONG>(cfg_.win_h) };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);

        hwnd_ = CreateWindowExW(
            0, wc.lpszClassName, L"iOS Mirror 4K — Ultra-Low-Latency Receiver",
            WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT,
            r.right - r.left, r.bottom - r.top,
            nullptr, nullptr, hinst, this);
        return hwnd_ != nullptr;
    }

    void ToggleFullscreen() {
        if (!fullscreen_) {
            saved_style_ = GetWindowLongW(hwnd_, GWL_STYLE);
            GetWindowRect(hwnd_, &saved_rect_);
            HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            GetMonitorInfoW(mon, &mi);
            SetWindowLongW(hwnd_, GWL_STYLE, saved_style_ & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(hwnd_, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen_ = true;
        } else {
            SetWindowLongW(hwnd_, GWL_STYLE, saved_style_);
            SetWindowPos(hwnd_, nullptr,
                         saved_rect_.left, saved_rect_.top,
                         saved_rect_.right - saved_rect_.left,
                         saved_rect_.bottom - saved_rect_.top,
                         SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen_ = false;
        }
    }

    void ToggleTopmost() {
        topmost_ = !topmost_;
        SetWindowPos(hwnd_, topmost_ ? HWND_TOPMOST : HWND_NOTOPMOST,
                     0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    }

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        ReceiverApp* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<ReceiverApp*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<ReceiverApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->WndProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_SIZE: {
                UINT w = LOWORD(lp);
                UINT h = HIWORD(lp);
                if (w > 0 && h > 0) {
                    pending_resize_w_ = w;
                    pending_resize_h_ = h;
                }
                return 0;
            }
            case WM_KEYDOWN: {
                if (wp == VK_F11) {
                    ToggleFullscreen();
                    return 0;
                }
                if (wp == 'H') {
                    shared_.show_hud.store(!shared_.show_hud.load());
                    return 0;
                }
                if (wp == 'T') {
                    ToggleTopmost();
                    return 0;
                }
                if (wp == 'K') {
                    shared_.request_keyframe.store(true);
                    return 0;
                }
                if (wp == 'R') {
                    // Cycle: Auto -> 90° -> 180° -> 270° -> 0° forced -> Auto
                    const int next = (shared_.manual_rot_mode.load() + 1) % 5;
                    shared_.manual_rot_mode.store(next);
                    shared_.force_redraw.store(true);
                    return 0;
                }
                if (wp == VK_ESCAPE) {
                    if (fullscreen_) {
                        ToggleFullscreen();
                    } else {
                        shared_.quit.store(true);
                    }
                    return 0;
                }
                break;
            }
            case WM_CLOSE:
            case WM_DESTROY:
                shared_.quit.store(true);
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void CloseActiveSockets() {
        std::lock_guard<std::mutex> lock(sock_mutex_);
        if (listen_sock_ != INVALID_SOCKET) {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
        }
        if (client_sock_ != INVALID_SOCKET) {
            closesocket(client_sock_);
            client_sock_ = INVALID_SOCKET;
        }
    }

    SOCKET WaitForTcpClient() {
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ls == INVALID_SOCKET) return INVALID_SOCKET;

        BOOL reuse = TRUE;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(cfg_.port);
        if (bind(ls, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(ls, 1) != 0) {
            closesocket(ls);
            SetStatus("Failed to bind TCP port " + std::to_string(cfg_.port));
            Sleep(500);
            return INVALID_SOCKET;
        }

        {
            std::lock_guard<std::mutex> lock(sock_mutex_);
            listen_sock_ = ls;
        }
        SetStatus("Listening on 0.0.0.0:" + std::to_string(cfg_.port) + " ...");

        SOCKET cs = accept(ls, nullptr, nullptr);
        {
            std::lock_guard<std::mutex> lock(sock_mutex_);
            if (listen_sock_ == ls) {
                closesocket(listen_sock_);
                listen_sock_ = INVALID_SOCKET;
            }
            if (cs != INVALID_SOCKET) {
                SetLowLatencySocket(cs);
                client_sock_ = cs;
            }
        }
        return cs;
    }

    SOCKET WaitForUsbmuxClient() {
        while (!shared_.quit.load()) {
            std::vector<UsbDeviceInfo> devices;
            std::string err;
            if (!UsbmuxClient::ListDevices(devices, err)) {
                SetStatus(err);
                Sleep(1000);
                continue;
            }
            if (devices.empty()) {
                SetStatus("No iPhone detected over USB. Connect cable and tap Trust.");
                Sleep(750);
                continue;
            }
            SOCKET s = UsbmuxClient::ConnectDevicePort(devices[0].device_id, cfg_.port, err);
            if (s == INVALID_SOCKET) {
                SetStatus(err);
                Sleep(600);
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(sock_mutex_);
                client_sock_ = s;
            }
            return s;
        }
        return INVALID_SOCKET;
    }

    void SetStatus(const std::string& text) {
        std::lock_guard<std::mutex> lock(shared_.mutex);
        shared_.hud.status_text = text;
    }

    void HandleClientSession(SOCKET s) {
        {
            std::lock_guard<std::mutex> lock(shared_.mutex);
            shared_.hud.connected = true;
            shared_.hud.status_text = "Connected — waiting for HELLO header...";
        }

        // Request an immediate keyframe so playback starts on frame 1.
        SendPacket(s, PacketType::RequestKeyframe, 0, nullptr, 0);

        MfDecoder decoder;
        ComPtr<ID3D11Texture2D> gpu_copy_tex;
        UINT gpu_copy_w = 0, gpu_copy_h = 0;
        DXGI_FORMAT gpu_copy_fmt = DXGI_FORMAT_UNKNOWN;

        PacketHeader hdr{};
        std::vector<uint8_t> payload;

        uint64_t stats_window_start = NowNs();
        uint64_t window_bytes = 0;
        uint64_t window_frames = 0;
        uint64_t last_ping_ns = 0;
        uint64_t last_video_ns = NowNs();
        uint64_t last_auto_idr_ns = 0;
        std::mutex send_mutex;

        // Keep Windows PC display awake while actively mirroring.
        SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);

        while (!shared_.quit.load()) {
            const uint64_t now = NowNs();
            if ((now - last_ping_ns) >= 1'000'000'000ull) {
                std::lock_guard<std::mutex> sl(send_mutex);
                SendPacket(s, PacketType::Ping, 0, &now, sizeof(now));
                last_ping_ns = now;
            }
            if ((now - last_video_ns) >= 1'500'000'000ull &&
                (now - last_auto_idr_ns) >= 1'000'000'000ull) {
                // Phone screen likely locked/woke up: ask for a fresh IDR keyframe automatically.
                std::lock_guard<std::mutex> sl(send_mutex);
                SendPacket(s, PacketType::RequestKeyframe, 0, nullptr, 0);
                last_auto_idr_ns = now;
            }
            if (shared_.request_keyframe.exchange(false)) {
                std::lock_guard<std::mutex> sl(send_mutex);
                SendPacket(s, PacketType::RequestKeyframe, 0, nullptr, 0);
            }

            if (!RecvPacket(s, hdr, payload)) {
                break;
            }
            window_bytes += sizeof(hdr) + payload.size();

            const auto type = static_cast<PacketType>(hdr.type);
            if (type == PacketType::Hello && payload.size() >= sizeof(HelloPayload)) {
                HelloPayload hello{};
                std::memcpy(&hello, payload.data(), sizeof(hello));
                const auto codec = static_cast<VideoCodec>(hello.codec);
                std::string dec_err;
                if (!decoder.Initialize(renderer_.Device(), codec, hello.width, hello.height, hello.fps, dec_err)) {
                    SetStatus("Decoder error: " + dec_err);
                    std::fprintf(stderr, "Decoder init failed: %s\n", dec_err.c_str());
                    break;
                }
                if (hello.audio_format == static_cast<uint8_t>(AudioFormat::Pcm16LE) &&
                    hello.audio_sample_rate > 0 && hello.audio_channels > 0) {
                    audio_.Start(hello.audio_sample_rate, hello.audio_channels);
                }
                {
                    std::lock_guard<std::mutex> lock(shared_.mutex);
                    shared_.hud.width = hello.width;
                    shared_.hud.height = hello.height;
                    shared_.hud.codec_name = CodecName(codec);
                    shared_.hud.hardware_decode = decoder.IsHardwareAccelerated();
                    shared_.hud.decoder_name = decoder.DecoderName();
                    shared_.hud.status_text = "Streaming via " + decoder.DecoderName();
                }
                std::lock_guard<std::mutex> sl(send_mutex);
                SendPacket(s, PacketType::RequestKeyframe, 0, nullptr, 0);
            } else if (type == PacketType::Video && payload.size() > sizeof(uint64_t)) {
                last_video_ns = NowNs();
                uint64_t sender_ts_ns = 0;
                std::memcpy(&sender_ts_ns, payload.data(), sizeof(sender_ts_ns));
                const uint8_t* frame_data = payload.data() + sizeof(uint64_t);
                const size_t frame_size = payload.size() - sizeof(uint64_t);
                const bool is_key = (hdr.flags & kVideoFlagKeyframe) != 0;
                const uint32_t rot_code = (hdr.flags & kVideoFlagRotationMask) >> kVideoFlagRotationShift;
                const int pkt_rot_deg = static_cast<int>(rot_code) * 90;

                std::string dec_err;
                decoder.DecodeFrame(
                    frame_data, frame_size, is_key, sender_ts_ns,
                    [&](DecodedFrame& df) {
                        if (!df.texture) return;
                        // GPU-to-GPU copy into a single reusable texture avoids ever racing
                        // with the decoder's DPB reference array slices (zero CPU copies!).
                        if (!gpu_copy_tex || gpu_copy_w != df.width || gpu_copy_h != df.height ||
                            gpu_copy_fmt != df.format) {
                            gpu_copy_tex.Reset();
                            D3D11_TEXTURE2D_DESC td{};
                            td.Width = df.width;
                            td.Height = df.height;
                            td.MipLevels = 1;
                            td.ArraySize = 1;
                            td.Format = df.format;
                            td.SampleDesc.Count = 1;
                            td.Usage = D3D11_USAGE_DEFAULT;
                            td.BindFlags = D3D11_BIND_DECODER;
                            if (SUCCEEDED(renderer_.Device()->CreateTexture2D(&td, nullptr, &gpu_copy_tex))) {
                                gpu_copy_w = df.width;
                                gpu_copy_h = df.height;
                                gpu_copy_fmt = df.format;
                            }
                        }
                        if (gpu_copy_tex) {
                            renderer_.Context()->CopySubresourceRegion(
                                gpu_copy_tex.Get(), 0, 0, 0, 0,
                                df.texture.Get(), df.subresource_index, nullptr);
                            std::lock_guard<std::mutex> lock(shared_.mutex);
                            shared_.latest_tex = gpu_copy_tex;
                            shared_.latest_format = df.format;
                            shared_.latest_w = df.width;
                            shared_.latest_h = df.height;
                            shared_.latest_auto_rot_deg = pkt_rot_deg;
                            shared_.frame_seq++;
                            shared_.hud.zero_copy = df.zero_copy;
                            shared_.hud.decode_ms = shared_.hud.decode_ms * 0.8 + df.decode_ms * 0.2;
                            window_frames++;
                        }
                    },
                    dec_err);
                if (!dec_err.empty()) {
                    std::lock_guard<std::mutex> lock(shared_.mutex);
                    shared_.hud.frames_dropped++;
                }
            } else if (type == PacketType::Audio && payload.size() > sizeof(uint64_t)) {
                audio_.PushPcm16(payload.data() + sizeof(uint64_t),
                                 payload.size() - sizeof(uint64_t));
            } else if (type == PacketType::Ping && payload.size() >= sizeof(uint64_t)) {
                uint64_t t_sender = 0;
                std::memcpy(&t_sender, payload.data(), sizeof(t_sender));
                uint64_t reply[2] = { t_sender, NowNs() };
                std::lock_guard<std::mutex> sl(send_mutex);
                SendPacket(s, PacketType::Pong, 0, reply, sizeof(reply));
            } else if (type == PacketType::Pong && payload.size() >= sizeof(uint64_t)) {
                uint64_t t_sent = 0;
                std::memcpy(&t_sent, payload.data(), sizeof(t_sent));
                const uint64_t t_now = NowNs();
                if (t_now >= t_sent) {
                    const double rtt_ms = static_cast<double>(t_now - t_sent) / 1'000'000.0;
                    std::lock_guard<std::mutex> lock(shared_.mutex);
                    shared_.hud.rtt_ms = shared_.hud.rtt_ms * 0.7 + rtt_ms * 0.3;
                }
            } else if (type == PacketType::Goodbye) {
                break;
            }

            const uint64_t elapsed_ns = NowNs() - stats_window_start;
            if (elapsed_ns >= 500'000'000ull) {
                const double sec = static_cast<double>(elapsed_ns) / 1e9;
                const double fps = static_cast<double>(window_frames) / sec;
                const double mbps = (static_cast<double>(window_bytes) * 8.0) / (sec * 1e6);
                std::lock_guard<std::mutex> lock(shared_.mutex);
                shared_.hud.fps = fps;
                shared_.hud.bitrate_mbps = mbps;
                if (window_frames > 0) {
                    shared_.last_active_fps = fps;
                    shared_.last_active_bitrate_mbps = mbps;
                }
                stats_window_start = NowNs();
                window_bytes = 0;
                window_frames = 0;
            }
        }

        SetThreadExecutionState(ES_CONTINUOUS);
        audio_.Stop();
        decoder.Shutdown();
        {
            std::lock_guard<std::mutex> lock(shared_.mutex);
            shared_.hud.connected = false;
            shared_.hud.fps = 0.0;
            shared_.hud.bitrate_mbps = 0.0;
            shared_.hud.status_text = "Stream ended — waiting for reconnection...";
        }
    }

    void NetworkLoop() {
        while (!shared_.quit.load()) {
            SOCKET s = cfg_.usbmux_mode ? WaitForUsbmuxClient() : WaitForTcpClient();
            if (s == INVALID_SOCKET) {
                if (shared_.quit.load()) break;
                Sleep(250);
                continue;
            }
            HandleClientSession(s);
            {
                std::lock_guard<std::mutex> lock(sock_mutex_);
                if (client_sock_ == s) {
                    closesocket(client_sock_);
                    client_sock_ = INVALID_SOCKET;
                }
            }
        }
    }

    AppConfig cfg_;
    SharedState shared_;
    D3D11Renderer renderer_;
    AudioPlayer audio_;
    HWND hwnd_ = nullptr;

    bool fullscreen_ = false;
    bool topmost_ = false;
    LONG saved_style_ = 0;
    RECT saved_rect_{};
    uint32_t pending_resize_w_ = 0;
    uint32_t pending_resize_h_ = 0;

    std::mutex sock_mutex_;
    SOCKET listen_sock_ = INVALID_SOCKET;
    SOCKET client_sock_ = INVALID_SOCKET;
};

}  // namespace mirror

int main(int argc, char** argv) {
    mirror::AppConfig cfg{};
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--listen" && i + 1 < argc) {
            cfg.usbmux_mode = false;
            cfg.port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--usbmux") {
            cfg.usbmux_mode = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                cfg.port = static_cast<uint16_t>(std::atoi(argv[++i]));
            }
        } else if (arg == "--duration" && i + 1 < argc) {
            cfg.duration_sec = std::atoi(argv[++i]);
        } else if (arg == "--no-hud") {
            cfg.show_hud = false;
        } else if (arg == "--width" && i + 1 < argc) {
            cfg.win_w = static_cast<uint32_t>(std::atoi(argv[++i]));
        } else if (arg == "--height" && i + 1 < argc) {
            cfg.win_h = static_cast<uint32_t>(std::atoi(argv[++i]));
        } else if (arg == "--help" || arg == "-h") {
            std::printf(
                "Usage: ios_mirror_receiver.exe [options]\n"
                "  --listen <port>    Listen on TCP port (default: 9000)\n"
                "  --usbmux [port]    Connect via Apple usbmuxd over USB (default port: 9000)\n"
                "  --width <px>       Initial window width (default: 1280)\n"
                "  --height <px>      Initial window height (default: 720)\n"
                "  --no-hud           Start with HUD hidden\n"
                "  --duration <sec>   Auto-exit after N seconds (for benchmarking)\n");
            return 0;
        }
    }

    mirror::ReceiverApp app(cfg);
    return app.Run(GetModuleHandleW(nullptr));
}
