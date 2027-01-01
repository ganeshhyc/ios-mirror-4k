#include "mf_decoder.hpp"

#include <strmif.h>
#include <codecapi.h>
#include <d3d11_4.h>
#include <mferror.h>
#include <mfidl.h>
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace mirror {

using Microsoft::WRL::ComPtr;

namespace {

double NowMs() {
    return static_cast<double>(NowNs()) / 1'000'000.0;
}

GUID CodecToMfSubtype(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::H264: return MFVideoFormat_H264;
        case VideoCodec::Hevc: return MFVideoFormat_HEVC;
        default: return GUID_NULL;
    }
}

bool TrySetLowLatency(IMFTransform* mft) {
    ComPtr<ICodecAPI> codec_api;
    if (FAILED(mft->QueryInterface(IID_PPV_ARGS(&codec_api)))) {
        return false;
    }
    VARIANT v{};
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = VARIANT_TRUE;
    HRESULT hr = codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
    return SUCCEEDED(hr);
}

void TryUnlockAsync(IMFTransform* mft, bool& out_is_async) {
    out_is_async = false;
    ComPtr<IMFAttributes> attrs;
    if (FAILED(mft->GetAttributes(&attrs)) || !attrs) {
        return;
    }
    UINT32 is_async = 0;
    if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &is_async)) && is_async != 0) {
        out_is_async = true;
        attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    }
}

}  // namespace

std::string MfDecoder::WideToUtf8(const wchar_t* wstr) {
    if (!wstr || !*wstr) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

MfDecoder::~MfDecoder() {
    Shutdown();
}

bool MfDecoder::Initialize(ID3D11Device* d3d_device, VideoCodec codec,
                           uint32_t width, uint32_t height, uint32_t fps,
                           std::string& out_error) {
    Shutdown();
    if (!d3d_device) {
        out_error = "Null D3D11 device passed to MfDecoder";
        return false;
    }
    const GUID subtype = CodecToMfSubtype(codec);
    if (subtype == GUID_NULL) {
        out_error = "Unsupported video codec";
        return false;
    }

    d3d_device_ = d3d_device;
    d3d_device_->GetImmediateContext(&d3d_ctx_);
    codec_ = codec;
    width_ = width;
    height_ = height;
    fps_ = fps > 0 ? fps : 60;
    frame_index_ = 0;
    has_seen_keyframe_ = false;
    pending_need_input_ = 0;

    HRESULT hr = MFCreateDXGIDeviceManager(&dxgi_reset_token_, &dxgi_manager_);
    if (SUCCEEDED(hr)) {
        hr = dxgi_manager_->ResetDevice(d3d_device_.Get(), dxgi_reset_token_);
    }
    if (FAILED(hr)) {
        out_error = "Failed to create IMFDXGIDeviceManager";
        return false;
    }

    MFT_REGISTER_TYPE_INFO in_info{};
    in_info.guidMajorType = MFMediaType_Video;
    in_info.guidSubtype = subtype;

    // Prefer hardware MFTs first for zero-copy 4K decoding, then fallback to software MFTs.
    const UINT32 attempts[2] = {
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
    };

    for (int pass = 0; pass < 2 && !decoder_; ++pass) {
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, attempts[pass], &in_info, nullptr, &activates, &count);
        if (FAILED(hr) || count == 0) {
            if (activates) CoTaskMemFree(activates);
            continue;
        }

        for (UINT32 i = 0; i < count; ++i) {
            ComPtr<IMFTransform> candidate;
            if (FAILED(activates[i]->ActivateObject(IID_PPV_ARGS(&candidate)))) {
                activates[i]->Release();
                continue;
            }

            wchar_t* friendly = nullptr;
            UINT32 friendly_len = 0;
            std::string name = "MF Decoder";
            if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly, &friendly_len))) {
                name = WideToUtf8(friendly);
                CoTaskMemFree(friendly);
            }
            activates[i]->Release();

            bool async_flag = false;
            TryUnlockAsync(candidate.Get(), async_flag);

            ComPtr<IMFAttributes> attrs;
            if (SUCCEEDED(candidate->GetAttributes(&attrs)) && attrs) {
                // Allow dynamic resolution changes and low-latency DXVA where supported.
                attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
                attrs->SetUINT32(MF_SA_D3D11_AWARE, TRUE);
            }

            // Bind our D3D11 device manager for zero-copy GPU decoding.
            HRESULT bind_hr = candidate->ProcessMessage(
                MFT_MESSAGE_SET_D3D_MANAGER,
                reinterpret_cast<ULONG_PTR>(dxgi_manager_.Get()));
            const bool d3d_bound = SUCCEEDED(bind_hr);

            TrySetLowLatency(candidate.Get());

            decoder_ = candidate;
            is_async_ = async_flag;
            is_hardware_ = (pass == 0) || d3d_bound;
            decoder_name_ = name;

            if (is_async_) {
                if (FAILED(decoder_.As(&event_gen_))) {
                    decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
                    decoder_.Reset();
                    continue;
                }
            }

            std::string type_err;
            if (!ConfigureTypes(type_err)) {
                event_gen_.Reset();
                decoder_.Reset();
                continue;
            }
            break;
        }
        CoTaskMemFree(activates);
    }

    if (!decoder_) {
        if (codec == VideoCodec::Hevc) {
            out_error = "No HEVC decoder found (install 'HEVC Video Extensions' from Microsoft Store or switch sender to H.264)";
        } else {
            out_error = std::string("No working Media Foundation decoder found for ") + CodecName(codec);
        }
        return false;
    }

    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    // Prime initial METransformNeedInput events on async MFTs so DecodeFrame doesn't stall.
    if (is_async_ && event_gen_) {
        ComPtr<IMFMediaEvent> ev;
        while (true) {
            HRESULT ev_hr = event_gen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
            if (FAILED(ev_hr)) break;
            MediaEventType met = MEUnknown;
            ev->GetType(&met);
            ev.Reset();
            if (met == METransformNeedInput) {
                pending_need_input_++;
            }
        }
    }

    initialized_ = true;
    return true;
}

void MfDecoder::Shutdown() {
    if (decoder_) {
        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        decoder_.Reset();
    }
    event_gen_.Reset();
    dxgi_manager_.Reset();
    cpu_upload_tex_.Reset();
    d3d_ctx_.Reset();
    d3d_device_.Reset();
    cpu_upload_w_ = 0;
    cpu_upload_h_ = 0;
    initialized_ = false;
    is_async_ = false;
    is_hardware_ = false;
    has_seen_keyframe_ = false;
    pending_need_input_ = 0;
}

void MfDecoder::Flush() {
    if (!decoder_) return;
    decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    has_seen_keyframe_ = false;
    pending_need_input_ = 0;
}

bool MfDecoder::ConfigureTypes(std::string& out_error) {
    DWORD in_count = 0, out_count = 0;
    if (FAILED(decoder_->GetStreamCount(&in_count, &out_count)) || in_count == 0 || out_count == 0) {
        out_error = "Invalid decoder stream counts";
        return false;
    }
    DWORD in_id = 0, out_id = 0;
    if (FAILED(decoder_->GetStreamIDs(1, &in_id, 1, &out_id))) {
        input_stream_id_ = 0;
        output_stream_id_ = 0;
    } else {
        input_stream_id_ = in_id;
        output_stream_id_ = out_id;
    }

    ComPtr<IMFMediaType> in_type;
    if (FAILED(MFCreateMediaType(&in_type))) {
        out_error = "MFCreateMediaType failed for input";
        return false;
    }
    in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_type->SetGUID(MF_MT_SUBTYPE, CodecToMfSubtype(codec_));
    if (width_ > 0 && height_ > 0) {
        MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, width_, height_);
    }
    MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, fps_, 1);
    in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

    if (FAILED(decoder_->SetInputType(input_stream_id_, in_type.Get(), 0))) {
        out_error = "Decoder rejected input media type";
        return false;
    }

    return ConfigureOutputType(out_error);
}

bool MfDecoder::ConfigureOutputType(std::string& out_error) {
    ComPtr<IMFMediaType> chosen;
    ComPtr<IMFMediaType> p010_candidate;
    for (DWORD i = 0; ; ++i) {
        ComPtr<IMFMediaType> avail;
        HRESULT hr = decoder_->GetOutputAvailableType(output_stream_id_, i, &avail);
        if (hr == MF_E_NO_MORE_TYPES || FAILED(hr)) {
            break;
        }
        GUID sub = GUID_NULL;
        if (SUCCEEDED(avail->GetGUID(MF_MT_SUBTYPE, &sub))) {
            if (sub == MFVideoFormat_NV12) {
                chosen = avail;
                break;
            }
            if (sub == MFVideoFormat_P010 && !p010_candidate) {
                p010_candidate = avail;
            }
        }
    }
    if (!chosen) {
        chosen = p010_candidate;
    }
    if (!chosen) {
        out_error = "Decoder does not expose NV12 or P010 output";
        return false;
    }

    if (FAILED(decoder_->SetOutputType(output_stream_id_, chosen.Get(), 0))) {
        out_error = "Failed to set decoder output type";
        return false;
    }

    UINT32 out_w = 0, out_h = 0;
    if (SUCCEEDED(MFGetAttributeSize(chosen.Get(), MF_MT_FRAME_SIZE, &out_w, &out_h)) && out_w > 0 && out_h > 0) {
        width_ = out_w;
        height_ = out_h;
    }
    return true;
}

bool MfDecoder::CreateInputSample(const uint8_t* data, size_t size,
                                  uint64_t timestamp_100ns,
                                  ComPtr<IMFSample>& out_sample) {
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(size), &buf))) {
        return false;
    }
    BYTE* dst = nullptr;
    if (FAILED(buf->Lock(&dst, nullptr, nullptr))) {
        return false;
    }
    std::memcpy(dst, data, size);
    buf->Unlock();
    buf->SetCurrentLength(static_cast<DWORD>(size));

    if (FAILED(MFCreateSample(&out_sample))) {
        return false;
    }
    out_sample->AddBuffer(buf.Get());
    out_sample->SetSampleTime(static_cast<LONGLONG>(timestamp_100ns));
    const LONGLONG dur = static_cast<LONGLONG>(10'000'000ull / (fps_ > 0 ? fps_ : 60));
    out_sample->SetSampleDuration(dur);
    return true;
}

bool MfDecoder::PullOutput(uint64_t fallback_sender_ts_ns,
                           double decode_start_ms,
                           const std::function<void(DecodedFrame&)>& on_frame,
                           bool& out_had_output,
                           std::string& out_error) {
    out_had_output = false;

    MFT_OUTPUT_STREAM_INFO info{};
    HRESULT hr = decoder_->GetOutputStreamInfo(output_stream_id_, &info);
    if (FAILED(hr)) {
        out_error = "GetOutputStreamInfo failed";
        return false;
    }

    const bool mft_provides_samples =
        (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

    MFT_OUTPUT_DATA_BUFFER out_data{};
    out_data.dwStreamID = output_stream_id_;

    ComPtr<IMFSample> caller_sample;
    if (!mft_provides_samples) {
        if (FAILED(MFCreateSample(&caller_sample))) {
            out_error = "MFCreateSample failed for output";
            return false;
        }
        ComPtr<IMFMediaBuffer> out_buf;
        DWORD alloc_size = info.cbSize > 0 ? info.cbSize : (width_ * height_ * 3 / 2);
        if (FAILED(MFCreateMemoryBuffer(alloc_size, &out_buf))) {
            out_error = "MFCreateMemoryBuffer failed for output";
            return false;
        }
        caller_sample->AddBuffer(out_buf.Get());
        out_data.pSample = caller_sample.Get();
    }

    DWORD status = 0;
    hr = decoder_->ProcessOutput(0, 1, &out_data, &status);

    if (out_data.pEvents) {
        out_data.pEvents->Release();
        out_data.pEvents = nullptr;
    }

    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        return true;
    }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        if (out_data.pSample && mft_provides_samples) {
            out_data.pSample->Release();
        }
        return ConfigureOutputType(out_error);
    }
    if (FAILED(hr)) {
        if (out_data.pSample && mft_provides_samples) {
            out_data.pSample->Release();
        }
        out_error = "ProcessOutput failed";
        return false;
    }

    ComPtr<IMFSample> result_sample;
    if (mft_provides_samples && out_data.pSample) {
        result_sample.Attach(out_data.pSample);
    } else {
        result_sample = caller_sample;
    }

    if (!result_sample) {
        return true;
    }

    // Recover original sender timestamp packed in sample attribute if present.
    UINT64 sample_ts_ns = fallback_sender_ts_ns;
    LONGLONG sample_time_100ns = 0;
    if (SUCCEEDED(result_sample->GetSampleTime(&sample_time_100ns)) && sample_time_100ns > 0) {
        // Store sender ns directly in sample time (100ns ticks would wrap? No, use steady clock ns / 100).
        sample_ts_ns = static_cast<uint64_t>(sample_time_100ns) * 100ull;
    }

    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(result_sample->ConvertToContiguousBuffer(&buf))) {
        buf.Reset();
        result_sample->GetBufferByIndex(0, &buf);
    }
    if (!buf) {
        return true;
    }

    DecodedFrame frame{};
    frame.width = width_;
    frame.height = height_;
    frame.sender_timestamp_ns = sample_ts_ns;
    frame.decode_ms = std::max(0.0, NowMs() - decode_start_ms);

    // Fast path: zero-copy GPU D3D11 texture buffer!
    ComPtr<IMFDXGIBuffer> dxgi_buf;
    if (SUCCEEDED(buf.As(&dxgi_buf))) {
        ComPtr<ID3D11Texture2D> tex;
        UINT subidx = 0;
        if (SUCCEEDED(dxgi_buf->GetResource(IID_PPV_ARGS(&tex))) &&
            SUCCEEDED(dxgi_buf->GetSubresourceIndex(&subidx))) {
            D3D11_TEXTURE2D_DESC desc{};
            tex->GetDesc(&desc);
            frame.texture = tex;
            frame.subresource_index = subidx;
            frame.format = desc.Format;
            frame.width = desc.Width;
            frame.height = desc.Height;
            frame.zero_copy = true;
            out_had_output = true;
            on_frame(frame);
            return true;
        }
    }

    // Fallback path: software MFT returned a CPU NV12 buffer; upload into a reusable GPU texture.
    BYTE* src = nullptr;
    DWORD max_len = 0, cur_len = 0;
    if (SUCCEEDED(buf->Lock(&src, &max_len, &cur_len)) && src && cur_len > 0) {
        const UINT align_w = (width_ + 1) & ~1u;
        const UINT align_h = (height_ + 1) & ~1u;
        if (!cpu_upload_tex_ || cpu_upload_w_ != align_w || cpu_upload_h_ != align_h) {
            cpu_upload_tex_.Reset();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = align_w;
            td.Height = align_h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_DECODER;
            if (SUCCEEDED(d3d_device_->CreateTexture2D(&td, nullptr, &cpu_upload_tex_))) {
                cpu_upload_w_ = align_w;
                cpu_upload_h_ = align_h;
            }
        }
        if (cpu_upload_tex_ && cur_len >= align_w * align_h * 3 / 2) {
            d3d_ctx_->UpdateSubresource(cpu_upload_tex_.Get(), 0, nullptr, src, align_w, 0);
            frame.texture = cpu_upload_tex_;
            frame.subresource_index = 0;
            frame.format = DXGI_FORMAT_NV12;
            frame.zero_copy = false;
            out_had_output = true;
            on_frame(frame);
        }
        buf->Unlock();
    }

    return true;
}

bool MfDecoder::DrainAsyncEvents(const std::function<void(DecodedFrame&)>& on_frame,
                                 double decode_start_ms,
                                 uint64_t sender_ts_ns,
                                 bool wait_for_need_input,
                                 std::string& out_error) {
    if (!event_gen_) return true;

    const double deadline_ms = decode_start_ms + 25.0;
    while (true) {
        DWORD flag = (wait_for_need_input && pending_need_input_ == 0) ? 0 : MF_EVENT_FLAG_NO_WAIT;
        if (flag == 0 && NowMs() > deadline_ms) {
            break;
        }
        ComPtr<IMFMediaEvent> ev;
        HRESULT hr = event_gen_->GetEvent(flag, &ev);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) {
            break;
        }
        if (FAILED(hr) || !ev) {
            break;
        }
        MediaEventType met = MEUnknown;
        ev->GetType(&met);
        ev.Reset();

        if (met == METransformNeedInput) {
            pending_need_input_++;
            if (wait_for_need_input) {
                break;
            }
        } else if (met == METransformHaveOutput) {
            bool had = false;
            if (!PullOutput(sender_ts_ns, decode_start_ms, on_frame, had, out_error)) {
                return false;
            }
        }
    }
    return true;
}

bool MfDecoder::DecodeFrame(const uint8_t* annexb_data, size_t size,
                            bool is_keyframe, uint64_t sender_timestamp_ns,
                            const std::function<void(DecodedFrame&)>& on_frame,
                            std::string& out_error) {
    if (!initialized_ || !decoder_) {
        out_error = "Decoder not initialized";
        return false;
    }
    if (!annexb_data || size == 0) {
        return true;
    }
    if (!has_seen_keyframe_) {
        if (!is_keyframe) {
            return true;
        }
        has_seen_keyframe_ = true;
    }

    const double start_ms = NowMs();
    last_sender_ts_ns_ = sender_timestamp_ns;

    ComPtr<IMFSample> sample;
    // Pack sender timestamp divided by 100 so SampleTime carries monotonic ns directly.
    if (!CreateInputSample(annexb_data, size, sender_timestamp_ns / 100ull, sample)) {
        out_error = "Failed to create input IMFSample";
        return false;
    }
    if (is_keyframe) {
        sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    }
    // Hint lowest latency: no frame dependencies across discontinuity boundaries.
    sample->SetUINT32(MFSampleExtension_Discontinuity, (frame_index_ == 0) ? TRUE : FALSE);
    frame_index_++;

    if (is_async_) {
        if (!DrainAsyncEvents(on_frame, start_ms, sender_timestamp_ns, pending_need_input_ == 0, out_error)) {
            return false;
        }
        if (pending_need_input_ > 0) {
            HRESULT hr = decoder_->ProcessInput(input_stream_id_, sample.Get(), 0);
            if (SUCCEEDED(hr)) {
                pending_need_input_--;
            }
        }
        return DrainAsyncEvents(on_frame, start_ms, sender_timestamp_ns, false, out_error);
    }

    // Synchronous MFT path (common on NVIDIA/Intel/AMD zero-copy decoders too).
    HRESULT hr = decoder_->ProcessInput(input_stream_id_, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        // Drain pending outputs then retry once.
        for (int i = 0; i < 8; ++i) {
            bool had = false;
            if (!PullOutput(sender_timestamp_ns, start_ms, on_frame, had, out_error)) {
                return false;
            }
            if (!had) break;
        }
        hr = decoder_->ProcessInput(input_stream_id_, sample.Get(), 0);
    }
    if (FAILED(hr)) {
        out_error = "ProcessInput failed";
        return false;
    }

    for (int i = 0; i < 8; ++i) {
        bool had = false;
        if (!PullOutput(sender_timestamp_ns, start_ms, on_frame, had, out_error)) {
            return false;
        }
        if (!had) break;
    }
    return true;
}

}  // namespace mirror
