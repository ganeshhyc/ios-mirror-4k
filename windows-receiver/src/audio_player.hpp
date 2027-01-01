#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace mirror {

class AudioPlayer {
public:
    AudioPlayer() = default;
    ~AudioPlayer();

    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    bool Start(uint32_t sample_rate, uint16_t channels);
    void Stop();
    void PushPcm16(const uint8_t* data, size_t byte_count);

    bool IsRunning() const { return running_.load(); }

private:
    void ThreadMain(uint32_t sample_rate, uint16_t channels);

    std::atomic<bool> running_{false};
    std::thread worker_;
    std::mutex mutex_;
    std::vector<uint8_t> ring_;
    size_t read_pos_ = 0;
    size_t write_pos_ = 0;
    size_t buffered_ = 0;
    size_t max_bytes_ = 0;
};

}  // namespace mirror
