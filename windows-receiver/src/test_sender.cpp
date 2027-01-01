#include "protocol.hpp"

#include <strmif.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

struct SenderConfig {
    std::string host = "127.0.0.1";
    uint16_t port = mirror::kDefaultPort;
    mirror::VideoCodec codec = mirror::VideoCodec::H264;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrate_mbps = 25;
    int duration_sec = 10;
};

void FillAnimatedNv12(uint8_t* dst, uint32_t w, uint32_t h, uint64_t frame_idx) {
    // Fast animated test pattern in NV12 (full-width moving vertical sweep bar + grid + pulse).
    uint8_t* y_plane = dst;
    uint8_t* uv_plane = dst + static_cast<size_t>(w) * h;

    const uint32_t bar_w = std::max<uint32_t>(w / 18, 24);
    const uint32_t bar_x = static_cast<uint32_t>((frame_idx * (w / 45 + 6)) % (w - bar_w));
    const uint8_t pulse_y = (frame_idx % 2 == 0) ? 235 : 40;
    const uint32_t tile = std::max<uint32_t>(w / 16, 64);

    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = y_plane + static_cast<size_t>(y) * w;
        const bool h_grid = ((y % tile) < 2);
        const bool is_pulse_band = (y < h / 10);
        const uint8_t base_y = static_cast<uint8_t>(26 + ((y * 40) / h));
        std::memset(row, h_grid ? 95 : base_y, w);

        // Moving bright bar (ideal to visually verify frame smoothness & zero tearing).
        std::memset(row + bar_x, 232, bar_w);

        // Top-left alternating frame strobe block (proves every single frame renders!).
        if (is_pulse_band) {
            std::memset(row, pulse_y, std::min<uint32_t>(w / 10, w));
        }
    }

    const uint32_t uv_h = h / 2;
    for (uint32_t y = 0; y < uv_h; ++y) {
        uint8_t* row = uv_plane + static_cast<size_t>(y) * w;
        const uint8_t u = static_cast<uint8_t>(110 + ((y * 60) / uv_h));
        const uint8_t v = static_cast<uint8_t>(145 - ((y * 60) / uv_h));
        for (uint32_t x = 0; x < w; x += 2) {
            if (x >= bar_x && x < bar_x + bar_w) {
                row[x] = 90;       // cyan-green bar tint
                row[x + 1] = 75;
            } else {
                row[x] = u;
                row[x + 1] = v;
            }
        }
    }
}

bool TrySetBool(ICodecAPI* api, const GUID& key, bool val) {
    VARIANT v{};
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    return SUCCEEDED(api->SetValue(&key, &v));
}

bool TrySetUint32(ICodecAPI* api, const GUID& key, uint32_t val) {
    VARIANT v{};
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = val;
    return SUCCEEDED(api->SetValue(&key, &v));
}

bool CreateEncoder(const SenderConfig& cfg, ComPtr<IMFTransform>& out_enc, bool& out_is_async,
                   std::string& out_name, std::string& out_err) {
    const GUID subtype = (cfg.codec == mirror::VideoCodec::Hevc)
                             ? MFVideoFormat_HEVC
                             : MFVideoFormat_H264;
    MFT_REGISTER_TYPE_INFO out_info{ MFMediaType_Video, subtype };

    const UINT32 flags_order[2] = {
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
    };

    for (int pass = 0; pass < 2 && !out_enc; ++pass) {
        IMFActivate** acts = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags_order[pass],
                               nullptr, &out_info, &acts, &count);
        if (FAILED(hr) || count == 0) {
            if (acts) CoTaskMemFree(acts);
            continue;
        }
        for (UINT32 i = 0; i < count; ++i) {
            ComPtr<IMFTransform> enc;
            if (FAILED(acts[i]->ActivateObject(IID_PPV_ARGS(&enc)))) {
                acts[i]->Release();
                continue;
            }
            wchar_t* fname = nullptr;
            UINT32 flen = 0;
            std::string name = "MF Encoder";
            if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &fname, &flen))) {
                int need = WideCharToMultiByte(CP_UTF8, 0, fname, -1, nullptr, 0, nullptr, nullptr);
                if (need > 1) {
                    name.resize(static_cast<size_t>(need - 1));
                    WideCharToMultiByte(CP_UTF8, 0, fname, -1, name.data(), need, nullptr, nullptr);
                }
                CoTaskMemFree(fname);
            }
            acts[i]->Release();

            bool is_async = false;
            ComPtr<IMFAttributes> attrs;
            if (SUCCEEDED(enc->GetAttributes(&attrs)) && attrs) {
                UINT32 async_val = 0;
                if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_val)) && async_val) {
                    is_async = true;
                    attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                }
            }

            ComPtr<ICodecAPI> api;
            if (SUCCEEDED(enc.As(&api))) {
                TrySetBool(api.Get(), CODECAPI_AVLowLatencyMode, true);
                TrySetUint32(api.Get(), CODECAPI_AVEncCommonMeanBitRate, cfg.bitrate_mbps * 1'000'000u);
                TrySetUint32(api.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
                TrySetUint32(api.Get(), CODECAPI_AVEncMPVGOPSize, cfg.fps);
                TrySetUint32(api.Get(), CODECAPI_AVEncCommonQualityVsSpeed, 10);  // favor speed
            }

            ComPtr<IMFMediaType> out_type;
            MFCreateMediaType(&out_type);
            out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            out_type->SetGUID(MF_MT_SUBTYPE, subtype);
            out_type->SetUINT32(MF_MT_AVG_BITRATE, cfg.bitrate_mbps * 1'000'000u);
            out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, cfg.width, cfg.height);
            MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, cfg.fps, 1);
            MFSetAttributeRatio(out_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

            if (FAILED(enc->SetOutputType(0, out_type.Get(), 0))) {
                continue;
            }

            ComPtr<IMFMediaType> in_type;
            MFCreateMediaType(&in_type);
            in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, cfg.width, cfg.height);
            MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, cfg.fps, 1);
            MFSetAttributeRatio(in_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

            if (FAILED(enc->SetInputType(0, in_type.Get(), 0))) {
                continue;
            }

            out_enc = enc;
            out_is_async = is_async;
            out_name = name;
            break;
        }
        CoTaskMemFree(acts);
    }

    if (!out_enc) {
        out_err = std::string("No working Media Foundation encoder found for ") +
                  mirror::CodecName(cfg.codec);
        return false;
    }
    out_enc->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    out_enc->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool PullEncodedSample(IMFTransform* enc, SOCKET sock, std::mutex& send_mutex,
                       uint64_t& sent_frames, uint64_t& sent_bytes) {
    MFT_OUTPUT_STREAM_INFO info{};
    if (FAILED(enc->GetOutputStreamInfo(0, &info))) {
        return false;
    }
    const bool provides =
        (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

    MFT_OUTPUT_DATA_BUFFER out{};
    out.dwStreamID = 0;
    ComPtr<IMFSample> caller_sample;
    if (!provides) {
        MFCreateSample(&caller_sample);
        ComPtr<IMFMediaBuffer> buf;
        DWORD sz = info.cbSize > 0 ? info.cbSize : (4u * 1024u * 1024u);
        MFCreateMemoryBuffer(sz, &buf);
        caller_sample->AddBuffer(buf.Get());
        out.pSample = caller_sample.Get();
    }

    DWORD status = 0;
    HRESULT hr = enc->ProcessOutput(0, 1, &out, &status);
    if (out.pEvents) out.pEvents->Release();
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr)) {
        if (provides && out.pSample) out.pSample->Release();
        return false;
    }

    ComPtr<IMFSample> sample;
    if (provides && out.pSample) sample.Attach(out.pSample);
    else sample = caller_sample;
    if (!sample) return false;

    UINT32 clean = 0;
    sample->GetUINT32(MFSampleExtension_CleanPoint, &clean);
    const uint32_t vflags = clean ? mirror::kVideoFlagKeyframe : 0u;

    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf))) {
        return false;
    }
    BYTE* ptr = nullptr;
    DWORD max_len = 0, cur_len = 0;
    if (FAILED(buf->Lock(&ptr, &max_len, &cur_len)) || !ptr || cur_len == 0) {
        return false;
    }
    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        ok = mirror::SendTimedPacket(
            sock, mirror::PacketType::Video, vflags, mirror::NowNs(), ptr, cur_len);
    }
    buf->Unlock();
    if (ok) {
        sent_frames++;
        sent_bytes += cur_len;
    }
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    SenderConfig cfg{};
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--host" && i + 1 < argc) cfg.host = argv[++i];
        else if (a == "--port" && i + 1 < argc) cfg.port = static_cast<uint16_t>(std::atoi(argv[++i]));
        else if (a == "--codec" && i + 1 < argc) {
            std::string c = argv[++i];
            cfg.codec = (c == "hevc" || c == "h265") ? mirror::VideoCodec::Hevc : mirror::VideoCodec::H264;
        } else if (a == "--width" && i + 1 < argc) cfg.width = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--height" && i + 1 < argc) cfg.height = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--fps" && i + 1 < argc) cfg.fps = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--bitrate-mbps" && i + 1 < argc) cfg.bitrate_mbps = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--duration" && i + 1 < argc) cfg.duration_sec = std::atoi(argv[++i]);
        else if (a == "--help" || a == "-h") {
            std::printf(
                "Usage: test_sender.exe [options]\n"
                "  --host <ip>            Receiver IP (default: 127.0.0.1)\n"
                "  --port <port>          Receiver port (default: 9000)\n"
                "  --codec h264|hevc      Video codec (default: h264)\n"
                "  --width <px>           Frame width (default: 1920)\n"
                "  --height <px>          Frame height (default: 1080)\n"
                "  --fps <n>              Target FPS (default: 60)\n"
                "  --bitrate-mbps <n>     Target bitrate in Mbps (default: 25)\n"
                "  --duration <sec>       Seconds to stream (default: 10, 0 = infinite)\n");
            return 0;
        }
    }

    mirror::WinsockGuard wsa;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);

    ComPtr<IMFTransform> enc;
    bool is_async = false;
    std::string enc_name, err;
    if (!CreateEncoder(cfg, enc, is_async, enc_name, err)) {
        std::fprintf(stderr, "Encoder init failed: %s\n", err.c_str());
        return 1;
    }
    std::printf("Encoder: %s (%s %ux%u @ %u fps, %u Mbps, async=%d)\n",
                enc_name.c_str(), mirror::CodecName(cfg.codec),
                cfg.width, cfg.height, cfg.fps, cfg.bitrate_mbps, is_async ? 1 : 0);

    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg.port);
    inet_pton(AF_INET, cfg.host.c_str(), &addr.sin_addr);
    if (connect(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::fprintf(stderr, "Failed to connect to %s:%u\n", cfg.host.c_str(), cfg.port);
        return 1;
    }
    mirror::SetLowLatencySocket(sock);

    mirror::HelloPayload hello{};
    hello.codec = static_cast<uint8_t>(cfg.codec);
    hello.audio_format = static_cast<uint8_t>(mirror::AudioFormat::None);
    hello.fps = static_cast<uint16_t>(cfg.fps);
    hello.width = cfg.width;
    hello.height = cfg.height;
    mirror::SendPacket(sock, mirror::PacketType::Hello, 0, &hello, sizeof(hello));

    std::mutex send_mutex;
    // Tiny listener thread to echo PING -> PONG and honor REQUEST_KEYFRAME.
    std::atomic<bool> stop{false};
    std::atomic<bool> force_idr{true};
    std::thread ctrl_thread([&]() {
        mirror::PacketHeader hdr{};
        std::vector<uint8_t> payload;
        while (!stop.load()) {
            if (!mirror::RecvPacket(sock, hdr, payload)) break;
            const auto t = static_cast<mirror::PacketType>(hdr.type);
            if (t == mirror::PacketType::RequestKeyframe) {
                force_idr.store(true);
            } else if (t == mirror::PacketType::Ping && payload.size() >= sizeof(uint64_t)) {
                uint64_t t_sender = 0;
                std::memcpy(&t_sender, payload.data(), sizeof(t_sender));
                uint64_t reply[2] = { t_sender, mirror::NowNs() };
                std::lock_guard<std::mutex> lock(send_mutex);
                mirror::SendPacket(sock, mirror::PacketType::Pong, 0, reply, sizeof(reply));
            }
        }
    });

    const size_t nv12_size = static_cast<size_t>(cfg.width) * cfg.height * 3 / 2;
    std::vector<uint8_t> nv12(nv12_size);
    const uint64_t frame_period_ns = 1'000'000'000ull / std::max<uint32_t>(cfg.fps, 1);
    const uint64_t start_ns = mirror::NowNs();
    uint64_t next_frame_ns = start_ns;
    uint64_t frame_idx = 0;
    uint64_t sent_frames = 0;
    uint64_t sent_bytes = 0;

    ComPtr<IMFMediaEventGenerator> ev_gen;
    if (is_async) enc.As(&ev_gen);

    while (true) {
        if (cfg.duration_sec > 0 &&
            (mirror::NowNs() - start_ns) >= static_cast<uint64_t>(cfg.duration_sec) * 1'000'000'000ull) {
            break;
        }
        FillAnimatedNv12(nv12.data(), cfg.width, cfg.height, frame_idx);

        if (force_idr.exchange(false)) {
            ComPtr<ICodecAPI> api;
            if (SUCCEEDED(enc.As(&api))) {
                TrySetUint32(api.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
            }
        }

        ComPtr<IMFMediaBuffer> buf;
        MFCreateMemoryBuffer(static_cast<DWORD>(nv12_size), &buf);
        BYTE* dst = nullptr;
        buf->Lock(&dst, nullptr, nullptr);
        std::memcpy(dst, nv12.data(), nv12_size);
        buf->Unlock();
        buf->SetCurrentLength(static_cast<DWORD>(nv12_size));

        ComPtr<IMFSample> sample;
        MFCreateSample(&sample);
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime(static_cast<LONGLONG>((frame_idx * 10'000'000ull) / cfg.fps));
        sample->SetSampleDuration(static_cast<LONGLONG>(10'000'000ull / cfg.fps));

        if (is_async && ev_gen) {
            bool fed = false;
            while (!fed) {
                ComPtr<IMFMediaEvent> ev;
                if (FAILED(ev_gen->GetEvent(0, &ev))) break;
                MediaEventType met = MEUnknown;
                ev->GetType(&met);
                if (met == METransformNeedInput) {
                    enc->ProcessInput(0, sample.Get(), 0);
                    fed = true;
                } else if (met == METransformHaveOutput) {
                    PullEncodedSample(enc.Get(), sock, send_mutex, sent_frames, sent_bytes);
                }
            }
        } else {
            enc->ProcessInput(0, sample.Get(), 0);
            while (PullEncodedSample(enc.Get(), sock, send_mutex, sent_frames, sent_bytes)) {}
        }

        frame_idx++;
        next_frame_ns += frame_period_ns;
        const uint64_t now = mirror::NowNs();
        if (next_frame_ns > now) {
            const DWORD sleep_ms = static_cast<DWORD>((next_frame_ns - now) / 1'000'000ull);
            if (sleep_ms > 1) Sleep(sleep_ms - 1);
        }
    }

    stop.store(true);
    {
        std::lock_guard<std::mutex> lock(send_mutex);
        mirror::SendPacket(sock, mirror::PacketType::Goodbye, 0, nullptr, 0);
    }
    closesocket(sock);
    if (ctrl_thread.joinable()) ctrl_thread.join();

    const double total_sec = std::max(0.001, static_cast<double>(mirror::NowNs() - start_ns) / 1e9);
    std::printf("SENDER_SUMMARY frames_fed=%llu frames_sent=%llu fps=%.1f bitrate_mbps=%.2f\n",
                static_cast<unsigned long long>(frame_idx),
                static_cast<unsigned long long>(sent_frames),
                static_cast<double>(sent_frames) / total_sec,
                (static_cast<double>(sent_bytes) * 8.0) / (total_sec * 1e6));
    std::fflush(stdout);

    if (enc) {
        enc->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        enc->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    ev_gen.Reset();
    enc.Reset();
    MFShutdown();
    CoUninitialize();
    return 0;
}
