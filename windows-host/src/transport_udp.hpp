#pragma once

#include "config.hpp"
#include "crypto_session.hpp"
#include "stun_client.hpp"
#include "ws_signaling.hpp"

#include <aether_protocol.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aether {

enum class TransportPath {
    None,
    DirectP2P,
    Relay
};

struct ClientFeedback {
    uint32_t rtt_ms = 0;
    float loss_percent = 0.0f;
    uint16_t jitter_ms = 0;
    uint16_t decode_fps = 0;
};

struct TransportCallbacks {
    std::function<void(const uint8_t* data, size_t len)> on_input;
    std::function<void()> on_keyframe_req;
    std::function<void(const AetherBitrateCtrlPayload& ctrl)> on_bitrate_ctrl;
    std::function<void(const ClientFeedback& fb)> on_feedback;
    std::function<void(bool connected, const std::string& status, TransportPath path)> on_state_change;
    std::function<void(bool online, const std::string& msg)> on_signaling_change;
    std::function<void(uint8_t& codec, uint8_t& fps, uint16_t& w, uint16_t& h, uint32_t& br, bool& gp)> get_stream_caps;
};

class HostUdpTransport {
public:
    HostUdpTransport() = default;
    ~HostUdpTransport();

    bool Start(const HostConfig& cfg, TransportCallbacks cbs);
    void Stop();
    void UpdateAuth(const std::string& hostCode, const std::string& pin);
    void UpdateRelayUrl(const std::string& wsUrl);

    bool IsClientConnected() const { return client_connected_.load(); }
    bool IsSignalingOnline() const { return signaling_.IsConnected(); }
    TransportPath ActivePath() const { return active_path_.load(); }
    uint32_t LastRttMs() const { return last_rtt_ms_.load(); }

    void SendVideoFrame(
        uint32_t frameId,
        uint32_t captureTsMs,
        uint32_t encodeUs,
        bool isKeyframe,
        bool intraRefresh,
        uint8_t codec,
        uint8_t fecGroupSize,
        const uint8_t* data,
        size_t len);

    void SendAudioFrame(
        uint32_t frameId,
        uint32_t tsMs,
        const uint8_t* opusData,
        size_t len);

    void SendCursorInfo(bool visible, uint16_t normX, uint16_t normY);

private:
    bool OpenUdpSocket(uint16_t preferredPort);
    void CloseEventHandles();
    void DrainSocketNonBlocking();
    void RecvLoop();
    void MaintenanceLoop();
    void SendSignalingRegister();
    void HandleSignalingMessage(const std::string& json);
    void GatherAndSendCandidates();
    void SendPunchPacket(const sockaddr_in& dst, bool isAck, bool viaRelay);
    void SendRelayBind();
    void SendRawToPeerLocked(const uint8_t* payload, size_t len, bool forceRelay,
                             const sockaddr_in& directAddr, bool hasDirect,
                             const sockaddr_in& relayAddr, bool hasRelay,
                             const std::array<uint8_t, AETHER_RELAY_TOKEN_SIZE>& token, bool hasToken);
    void SendSealedPriority(uint8_t packetType, const uint8_t* payload, size_t payloadLen);
    void HandleIncomingAetherPacket(const uint8_t* pkt, size_t len, const sockaddr_in& from, bool fromRelay);
    void SendPlainPacket(uint8_t type, const uint8_t* body, size_t bodyLen, const sockaddr_in& dst, bool viaRelay);
    void DisconnectClient(const std::string& reason);

    HostConfig cfg_;
    TransportCallbacks cbs_;
    WsSignalingClient signaling_;

    SOCKET sock_ = INVALID_SOCKET;
    uint16_t bound_port_ = 0;
    WSAEVENT rx_event_ = WSA_INVALID_EVENT;
    HANDLE stop_event_ = nullptr;
    HANDLE maint_wake_event_ = nullptr;

    std::atomic<bool> running_{ false };
    std::atomic<bool> client_connected_{ false };
    std::atomic<TransportPath> active_path_{ TransportPath::None };
    std::atomic<uint32_t> last_rtt_ms_{ 0 };

    std::thread recv_thread_;
    std::thread maint_thread_;
    std::thread cand_thread_;

    // Split locks eliminate Head-of-Line blocking between video TX and real-time input RX!
    std::mutex state_mutex_;
    std::mutex rx_mutex_;
    std::mutex tx_mutex_;

    // Pre-allocated zero-allocation TX scratch buffers (used under tx_mutex_)
    std::array<uint8_t, AETHER_MAX_UDP_PAYLOAD + 64> tx_plain_buf_{};
    std::array<uint8_t, AETHER_MAX_UDP_PAYLOAD + 64> tx_wire_buf_{};
    std::array<uint8_t, AETHER_MAX_UDP_PAYLOAD + 96> tx_relay_buf_{};

    HostCryptoSession crypto_;
    std::string room_id_;
    std::array<uint8_t, AETHER_RELAY_TOKEN_SIZE> relay_token_{};
    bool has_relay_token_ = false;
    sockaddr_in relay_addr_{};
    bool has_relay_addr_ = false;

    std::vector<Endpoint> peer_candidates_;
    sockaddr_in direct_peer_addr_{};
    bool has_direct_peer_ = false;
    bool punch_active_ = false;
    uint64_t punch_start_ms_ = 0;
    uint64_t last_punch_tx_ms_ = 0;
    uint64_t last_peer_rx_ms_ = 0;
    uint64_t last_ping_tx_ms_ = 0;
    uint64_t last_relay_bind_ms_ = 0;
    uint64_t last_reg_ping_ms_ = 0;
    uint32_t wsa_started_ = 0;
};

} // namespace aether
