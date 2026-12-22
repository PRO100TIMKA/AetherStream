#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

namespace aether {

class WasapiOpusCapturer {
public:
    using AudioCallback = std::function<void(const uint8_t* opusData, size_t len, uint32_t tsMs)>;

    WasapiOpusCapturer() = default;
    ~WasapiOpusCapturer();

    void Start(AudioCallback cb, int bitrateBps = 128000);
    void Stop();
    bool IsRunning() const { return running_.load(); }

private:
    void CaptureLoop(int bitrateBps);

    AudioCallback on_audio_;
    std::atomic<bool> running_{ false };
    std::thread worker_;
};

} // namespace aether
