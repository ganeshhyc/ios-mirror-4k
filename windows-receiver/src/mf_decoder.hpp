#pragma once

#include "protocol.hpp"

#include <d3d11.h>
#include <mfapi.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <string>

namespace mirror {

struct DecodedFrame {
    // Either a GPU decoder texture (zero-copy) or a staging-uploaded CPU-backed NV12 texture.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    UINT subresource_index = 0;
    DXGI_FORMAT format = DXGI_FORMAT_NV12;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t sender_timestamp_ns = 0;
    double decode_ms = 0.0;
    bool zero_copy = false;
};

class MfDecoder {
public:
    MfDecoder() = default;
    ~MfDecoder();

    MfDecoder(const MfDecoder&) = delete;
    MfDecoder& operator=(const MfDecoder&) = delete;

    bool Initialize(ID3D11Device* d3d_device, VideoCodec codec,
                    uint32_t width, uint32_t height, uint32_t fps,
                    std::string& out_error);
    void Shutdown();
    void Flush();

    // Feeds one Annex-B frame (with SPS/PPS/VPS prepended on keyframes).
    // Invokes `on_frame` synchronously for every frame immediately output by the decoder.
    bool DecodeFrame(const uint8_t* annexb_data, size_t size,
                     bool is_keyframe, uint64_t sender_timestamp_ns,
                     const std::function<void(DecodedFrame&)>& on_frame,
                     std::string& out_error);

    bool IsHardwareAccelerated() const { return is_hardware_; }
    const std::string& DecoderName() const { return decoder_name_; }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    VideoCodec Codec() const { return codec_; }

private:
    bool ConfigureTypes(std::string& out_error);
    bool ConfigureOutputType(std::string& out_error);
    bool CreateInputSample(const uint8_t* data, size_t size,
                           uint64_t timestamp_100ns,
                           Microsoft::WRL::ComPtr<IMFSample>& out_sample);
    bool PullOutput(uint64_t fallback_sender_ts_ns,
                    double decode_start_ms,
                    const std::function<void(DecodedFrame&)>& on_frame,
                    bool& out_had_output,
                    std::string& out_error);
    bool DrainAsyncEvents(const std::function<void(DecodedFrame&)>& on_frame,
                          double decode_start_ms,
                          uint64_t sender_ts_ns,
                          bool wait_for_need_input,
                          std::string& out_error);

    static std::string WideToUtf8(const wchar_t* wstr);

    Microsoft::WRL::ComPtr<ID3D11Device> d3d_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_ctx_;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> dxgi_manager_;
    UINT dxgi_reset_token_ = 0;

    Microsoft::WRL::ComPtr<IMFTransform> decoder_;
    Microsoft::WRL::ComPtr<IMFMediaEventGenerator> event_gen_;

    // Fallback dynamic NV12 texture if a software MFT returns CPU memory buffers.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cpu_upload_tex_;
    UINT cpu_upload_w_ = 0;
    UINT cpu_upload_h_ = 0;

    VideoCodec codec_ = VideoCodec::Unknown;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t fps_ = 60;
    uint64_t frame_index_ = 0;
    uint64_t last_sender_ts_ns_ = 0;

    bool is_async_ = false;
    bool is_hardware_ = false;
    bool has_seen_keyframe_ = false;
    bool initialized_ = false;
    DWORD input_stream_id_ = 0;
    DWORD output_stream_id_ = 0;
    int pending_need_input_ = 0;
    std::string decoder_name_;
};

}  // namespace mirror
