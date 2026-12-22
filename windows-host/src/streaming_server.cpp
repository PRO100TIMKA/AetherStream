#include "streaming_server.hpp"

#include <windows.h>
#include <avrt.h>
#include <timeapi.h>

#include <algorithm>
#include <chrono>

namespace aether {

StreamingServer::~StreamingServer() {
    Stop();
}

bool StreamingServer::Start(const HostConfig& cfg) {
    Stop();
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        cfg_ = cfg;
    }
    target_bitrate_kbps_.store(cfg.target_bitrate_kbps);
    effective_bitrate_kbps_.store(cfg.target_bitrate_kbps);
    desired_codec_.store(cfg.codec);
    desired_fps_.store(cfg.target_fps);

    timeBeginPeriod(1);
    input_.Initialize();
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_.gamepad_ready = input_.IsGamepadReady();
        status_.target_fps = cfg.target_fps;
        status_.effective_bitrate_kbps = cfg.target_bitrate_kbps;
        status_.status_text = "Initializing...";
    }

    TransportCallbacks cbs;
    cbs.on_input = [this](const uint8_t* data, size_t len) {
        input_.HandleInputPayload(data, len);
    };
    cbs.on_keyframe_req = [this]() {
        need_keyframe_.store(true);
        encoder_.RequestKeyFrame();
    };
    cbs.on_bitrate_ctrl = [this](const AetherBitrateCtrlPayload& ctrl) {
        if (ctrl.target_bitrate_kbps >= 1000 && ctrl.target_bitrate_kbps <= 100000) {
            target_bitrate_kbps_.store(ctrl.target_bitrate_kbps);
            effective_bitrate_kbps_.store(ctrl.target_bitrate_kbps);
            encoder_.SetBitrateKbps(ctrl.target_bitrate_kbps);
        }
        if (ctrl.target_fps >= 30 && ctrl.target_fps <= 120) {
            desired_fps_.store(ctrl.target_fps);
        }
        if (ctrl.codec == AETHER_CODEC_H264 || ctrl.codec == AETHER_CODEC_HEVC) {
            if (ctrl.codec != desired_codec_.load()) {
                desired_codec_.store(ctrl.codec);
                need_reinit_encoder_.store(true);
            }
        }
    };
    cbs.on_feedback = [this](const ClientFeedback& fb) {
        ApplyAdaptiveBitrate(fb);
    };
    cbs.on_state_change = [this](bool connected, const std::string& text, TransportPath path) {
        {
            std::lock_guard<std::mutex> lock(status_mutex_);
            status_.client_connected = connected;
            status_.status_text = text;
            status_.path = path;
        }
        if (connected) {
            baseline_rtt_ms_.store(9999);
            need_keyframe_.store(true);
            encoder_.RequestKeyFrame();
            audio_.Start([this](const uint8_t* opus, size_t len, uint32_t tsMs) {
                transport_.SendAudioFrame(audio_frame_id_.fetch_add(1), tsMs, opus, len);
            });
        } else {
            audio_.Stop();
            input_.ReleaseAllInputs();
        }
    };
    cbs.on_signaling_change = [this](bool online, const std::string& msg) {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_.signaling_online = online;
        if (!status_.client_connected) status_.status_text = msg;
    };
    cbs.get_stream_caps = [this](uint8_t& codec, uint8_t& fps, uint16_t& w, uint16_t& h, uint32_t& br, bool& gp) {
        codec = desired_codec_.load();
        fps = desired_fps_.load();
        auto snap = Snapshot();
        w = static_cast<uint16_t>(snap.width > 0 ? snap.width : GetSystemMetrics(SM_CXSCREEN));
        h = static_cast<uint16_t>(snap.height > 0 ? snap.height : GetSystemMetrics(SM_CYSCREEN));
        br = effective_bitrate_kbps_.load();
        gp = input_.IsGamepadReady();
    };

    if (!transport_.Start(cfg, std::move(cbs))) {
        timeEndPeriod(1);
        return false;
    }

    running_.store(true);
    video_thread_ = std::thread(&StreamingServer::VideoLoop, this);
    return true;
}

void StreamingServer::Stop() {
    running_.store(false);
    audio_.Stop();
    transport_.Stop();
    if (video_thread_.joinable()) {
        video_thread_.join();
    }
    encoder_.Shutdown();
    capturer_.Shutdown();
    input_.Shutdown();
    timeEndPeriod(1);
}

void StreamingServer::ApplySettings(const HostConfig& cfg) {
    bool relayChanged = false;
    bool codecChanged = false;
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        relayChanged = (cfg_.relay_ws_url != cfg.relay_ws_url);
        codecChanged = (cfg_.codec != cfg.codec || cfg_.target_fps != cfg.target_fps);
        cfg_ = cfg;
    }
    SaveConfig(cfg);
    SetAutostartEnabled(cfg.autostart);

    target_bitrate_kbps_.store(cfg.target_bitrate_kbps);
    effective_bitrate_kbps_.store(cfg.target_bitrate_kbps);
    desired_codec_.store(cfg.codec);
    desired_fps_.store(cfg.target_fps);
    encoder_.SetBitrateKbps(cfg.target_bitrate_kbps);

    if (codecChanged) need_reinit_encoder_.store(true);
    if (relayChanged) transport_.UpdateRelayUrl(cfg.relay_ws_url);
}

void StreamingServer::RegeneratePin() {
    HostConfig copy;
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        cfg_.pin = GeneratePin();
        copy = cfg_;
    }
    SaveConfig(copy);
    transport_.UpdateAuth(copy.host_code, copy.pin);
}

HostConfig StreamingServer::CurrentConfig() const {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    return cfg_;
}

HostStatusSnapshot StreamingServer::Snapshot() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    HostStatusSnapshot s = status_;
    s.rtt_ms = transport_.LastRttMs();
    s.effective_bitrate_kbps = effective_bitrate_kbps_.load();
    s.target_fps = desired_fps_.load();
    s.signaling_online = transport_.IsSignalingOnline();
    s.client_connected = transport_.IsClientConnected();
    s.path = transport_.ActivePath();
    return s;
}

void StreamingServer::ApplyAdaptiveBitrate(const ClientFeedback& fb) {
    uint64_t now = GetTickCount64();
    uint32_t base = baseline_rtt_ms_.load();
    if (fb.rtt_ms > 0 && fb.rtt_ms < base) {
        baseline_rtt_ms_.store(fb.rtt_ms);
        base = fb.rtt_ms;
    }

    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_.rtt_ms = fb.rtt_ms;
        status_.loss_percent = fb.loss_percent;
    }

    uint64_t last = last_abr_adjust_ms_.load();
    uint32_t cur = effective_bitrate_kbps_.load();
    uint32_t target = target_bitrate_kbps_.load();
    bool congested = (fb.loss_percent > 3.0f) || (base < 5000 && fb.rtt_ms > base + 45);

    if (congested && now - last > 800) {
        uint32_t next = std::max<uint32_t>(1000, static_cast<uint32_t>(cur * 0.8f));
        if (next != cur) {
            effective_bitrate_kbps_.store(next);
            encoder_.SetBitrateKbps(next);
            last_abr_adjust_ms_.store(now);
        }
    } else if (!congested && fb.loss_percent < 0.2f && cur < target && now - last > 3000) {
        uint32_t next = std::min<uint32_t>(target, static_cast<uint32_t>(cur * 1.1f) + 250);
        if (next != cur) {
            effective_bitrate_kbps_.store(next);
            encoder_.SetBitrateKbps(next);
            last_abr_adjust_ms_.store(now);
        }
    }
}

void StreamingServer::VideoLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIdx = 0;
    HANDLE mmTask = AvSetMmThreadCharacteristicsW(L"Games", &taskIdx);

    if (!capturer_.Initialize()) {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_.encoder_name = "DXGI Unavailable";
    }

    bool encoderReady = false;
    uint32_t encW = 0, encH = 0;
    uint8_t encCodec = desired_codec_.load();
    uint8_t encFps = desired_fps_.load();
    std::vector<EncodedPacket> encoded;

    while (running_.load()) {
        if (!transport_.IsClientConnected()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            continue;
        }

        uint8_t wantFps = std::clamp<uint8_t>(desired_fps_.load(), 15, 120);
        uint32_t frameIntervalMs = std::max<uint32_t>(1, 1000u / wantFps);

        bool allowCached = need_keyframe_.exchange(false);
        CapturedFrame frame;
        // DXGI AcquireNextFrame already paces frame capture event-driven — no extra post-encode sleep!
        if (!capturer_.CaptureFrame(frameIntervalMs, allowCached, frame)) {
            continue;
        }

        uint8_t wantCodec = desired_codec_.load();
        if (!encoderReady || need_reinit_encoder_.exchange(false) ||
            frame.resolution_changed || encW != frame.width || encH != frame.height ||
            encCodec != wantCodec || encFps != wantFps) {
            EncoderConfig ecfg;
            ecfg.width = frame.width;
            ecfg.height = frame.height;
            ecfg.fps = wantFps;
            ecfg.bitrate_kbps = effective_bitrate_kbps_.load();
            ecfg.codec = wantCodec;

            encoderReady = encoder_.Initialize(capturer_.Device(), capturer_.Context(), ecfg);
            encW = frame.width;
            encH = frame.height;
            encCodec = encoder_.ActiveCodec();
            encFps = wantFps;

            std::lock_guard<std::mutex> lock(status_mutex_);
            status_.width = encW;
            status_.height = encH;
            status_.hardware_encoder = encoder_.IsHardware();
            status_.encoder_name = encoderReady ? encoder_.EncoderName() : "Encoder init failed";
        }

        if (!encoderReady) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        if (allowCached) encoder_.RequestKeyFrame();

        if (encoder_.EncodeFrame(frame.texture.Get(), frame.timestamp_ms, encoded)) {
            float lossPct = 0.0f;
            {
                std::lock_guard<std::mutex> lock(status_mutex_);
                lossPct = status_.loss_percent;
            }
            uint32_t rttMs = transport_.LastRttMs();
            uint8_t baseFecK = (lossPct > 3.0f) ? 2 : ((lossPct < 0.1f && rttMs < 15) ? 8 : 4);

            for (const auto& pkt : encoded) {
                // Strongest XOR FEC protection (K=2) on keyframes so one lost UDP shard never freezes the stream
                uint8_t fecK = pkt.is_keyframe ? 2 : baseFecK;
                transport_.SendVideoFrame(
                    video_frame_id_.fetch_add(1),
                    static_cast<uint32_t>(pkt.timestamp_ms),
                    pkt.encode_us,
                    pkt.is_keyframe,
                    pkt.intra_refresh,
                    pkt.codec,
                    fecK,
                    pkt.data.data(),
                    pkt.data.size());
                {
                    std::lock_guard<std::mutex> lock(status_mutex_);
                    status_.encode_ms = pkt.encode_us / 1000.0f;
                    status_.fec_group_size = fecK;
                }
            }
        }
    }

    if (mmTask) AvRevertMmThreadCharacteristics(mmTask);
    if (SUCCEEDED(comHr)) CoUninitialize();
}

} // namespace aether
