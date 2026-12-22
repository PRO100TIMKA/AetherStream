#pragma once

#include "audio_wasapi.hpp"
#include "capture_dxgi.hpp"
#include "config.hpp"
#include "encoder_mf.hpp"
#include "input_injector.hpp"
#include "transport_udp.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace aether {

struct HostStatusSnapshot {
    std::string status_text = "Starting...";
    bool signaling_online = false;
    bool client_connected = false;
    TransportPath path = TransportPath::None;
    bool gamepad_ready = false;
    bool hardware_encoder = false;
    std::string encoder_name = "Standby";
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t target_fps = 60;
    uint32_t effective_bitrate_kbps = 15000;
    uint32_t rtt_ms = 0;
    float encode_ms = 0.0f;
    float loss_percent = 0.0f;
    uint8_t fec_group_size = 4;
};

class StreamingServer {
public:
    StreamingServer() = default;
    ~StreamingServer();

    bool Start(const HostConfig& cfg);
    void Stop();

    void ApplySettings(const HostConfig& cfg);
    void RegeneratePin();
    HostConfig CurrentConfig() const;
    HostStatusSnapshot Snapshot() const;

private:
    void VideoLoop();
    void ApplyAdaptiveBitrate(const ClientFeedback& fb);

    mutable std::mutex cfg_mutex_;
    HostConfig cfg_;

    mutable std::mutex status_mutex_;
    HostStatusSnapshot status_;

    DxgiCapturer capturer_;
    MediaFoundationEncoder encoder_;
    WasapiOpusCapturer audio_;
    InputInjector input_;
    HostUdpTransport transport_;

    std::atomic<bool> running_{ false };
    std::atomic<bool> need_reinit_encoder_{ false };
    std::atomic<bool> need_keyframe_{ false };
    std::atomic<uint32_t> target_bitrate_kbps_{ 15000 };
    std::atomic<uint32_t> effective_bitrate_kbps_{ 15000 };
    std::atomic<uint8_t> desired_codec_{ 1 };
    std::atomic<uint8_t> desired_fps_{ 60 };
    std::atomic<uint32_t> baseline_rtt_ms_{ 9999 };
    std::atomic<uint64_t> last_abr_adjust_ms_{ 0 };
    std::atomic<uint64_t> last_keyframe_req_ms_{ 0 };
    std::atomic<uint32_t> idr_count_{ 0 };

    std::atomic<uint32_t> video_frame_id_{ 1 };
    std::atomic<uint32_t> audio_frame_id_{ 1 };

    std::thread video_thread_;
};

} // namespace aether
