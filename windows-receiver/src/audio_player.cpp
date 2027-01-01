#include "audio_player.hpp"

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <windows.h>

#include <algorithm>
#include <cstring>

namespace mirror {

AudioPlayer::~AudioPlayer() {
    Stop();
}

bool AudioPlayer::Start(uint32_t sample_rate, uint16_t channels) {
    Stop();
    if (sample_rate == 0 || channels == 0) {
        return false;
    }

    // ~100 ms ring buffer cap keeps audio ultra-low latency without underruns.
    const size_t bytes_per_sec = static_cast<size_t>(sample_rate) * channels * sizeof(int16_t);
    max_bytes_ = (bytes_per_sec / 10);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ring_.assign(max_bytes_, 0);
        read_pos_ = 0;
        write_pos_ = 0;
        buffered_ = 0;
    }

    running_.store(true);
    worker_ = std::thread(&AudioPlayer::ThreadMain, this, sample_rate, channels);
    return true;
}

void AudioPlayer::Stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void AudioPlayer::PushPcm16(const uint8_t* data, size_t byte_count) {
    if (!running_.load() || data == nullptr || byte_count == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (max_bytes_ == 0) {
        return;
    }
    // If incoming chunk exceeds buffer capacity, keep only the tail.
    if (byte_count >= max_bytes_) {
        data += (byte_count - max_bytes_);
        byte_count = max_bytes_;
        read_pos_ = 0;
        write_pos_ = 0;
        buffered_ = 0;
    }
    // Drop oldest audio rather than letting latency drift upwards.
    const size_t overflow = (buffered_ + byte_count > max_bytes_)
                                ? (buffered_ + byte_count - max_bytes_)
                                : 0;
    if (overflow > 0) {
        read_pos_ = (read_pos_ + overflow) % max_bytes_;
        buffered_ -= overflow;
    }
    const size_t first = std::min(byte_count, max_bytes_ - write_pos_);
    std::memcpy(ring_.data() + write_pos_, data, first);
    if (byte_count > first) {
        std::memcpy(ring_.data(), data + first, byte_count - first);
    }
    write_pos_ = (write_pos_ + byte_count) % max_bytes_;
    buffered_ += byte_count;
}

void AudioPlayer::ThreadMain(uint32_t sample_rate, uint16_t channels) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD task_idx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    HANDLE event_handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&enumerator));
    if (SUCCEEDED(hr)) {
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    }
    if (SUCCEEDED(hr)) {
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(&client));
    }

    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = channels;
    wfx.nSamplesPerSec = sample_rate;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = static_cast<WORD>(channels * 2);
    wfx.nAvgBytesPerSec = sample_rate * wfx.nBlockAlign;

    const REFERENCE_TIME buffer_duration = 250000;  // 25 ms
    const DWORD stream_flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                               AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                               AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (SUCCEEDED(hr)) {
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, stream_flags,
                                buffer_duration, 0, &wfx, nullptr);
    }
    if (SUCCEEDED(hr)) {
        hr = client->SetEventHandle(event_handle);
    }
    UINT32 buffer_frames = 0;
    if (SUCCEEDED(hr)) {
        hr = client->GetBufferSize(&buffer_frames);
    }
    if (SUCCEEDED(hr)) {
        hr = client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render));
    }
    if (SUCCEEDED(hr)) {
        hr = client->Start();
    }

    while (SUCCEEDED(hr) && running_.load()) {
        DWORD wait = WaitForSingleObject(event_handle, 20);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_TIMEOUT) {
            break;
        }
        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding))) {
            break;
        }
        const UINT32 avail = buffer_frames - padding;
        if (avail == 0) {
            continue;
        }
        BYTE* out = nullptr;
        if (FAILED(render->GetBuffer(avail, &out))) {
            break;
        }
        const size_t want_bytes = static_cast<size_t>(avail) * wfx.nBlockAlign;
        size_t copied = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const size_t to_copy = std::min(want_bytes, buffered_);
            if (to_copy > 0) {
                const size_t first = std::min(to_copy, max_bytes_ - read_pos_);
                std::memcpy(out, ring_.data() + read_pos_, first);
                if (to_copy > first) {
                    std::memcpy(out + first, ring_.data(), to_copy - first);
                }
                read_pos_ = (read_pos_ + to_copy) % max_bytes_;
                buffered_ -= to_copy;
                copied = to_copy;
            }
        }
        if (copied < want_bytes) {
            std::memset(out + copied, 0, want_bytes - copied);
        }
        render->ReleaseBuffer(avail, 0);
    }

    if (client) {
        client->Stop();
        client->Release();
    }
    if (render) render->Release();
    if (device) device->Release();
    if (enumerator) enumerator->Release();
    if (event_handle) CloseHandle(event_handle);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}

}  // namespace mirror
