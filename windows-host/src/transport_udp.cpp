#include "transport_udp.hpp"
#include "fec_xor.hpp"

#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sstream>

namespace aether {

namespace {
uint64_t NowMs() {
    return GetTickCount64();
}

uint64_t NowUs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

bool HexToBytes12(const std::string& hex, std::array<uint8_t, 12>& out) {
    if (hex.size() != 24) return false;
    for (size_t i = 0; i < 12; ++i) {
        auto nibble = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        int hi = nibble(hex[i * 2]);
        int lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}
} // namespace

HostUdpTransport::~HostUdpTransport() {
    Stop();
}

bool HostUdpTransport::OpenUdpSocket(uint16_t preferredPort) {
    sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock_ == INVALID_SOCKET) return false;

    int bufSize = 4 * 1024 * 1024;
    setsockopt(sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));
    setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));

    // Event-driven non-blocking UDP socket (eliminates 50ms SO_RCVTIMEO polling!)
    rx_event_ = WSACreateEvent();
    if (rx_event_ == WSA_INVALID_EVENT || WSAEventSelect(sock_, rx_event_, FD_READ) == SOCKET_ERROR) {
        CloseEventHandles();
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
        return false;
    }

    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    maint_wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = INADDR_ANY;
    local.sin_port = htons(preferredPort);

    if (bind(sock_, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
        local.sin_port = 0;
        if (bind(sock_, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
            CloseEventHandles();
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
            return false;
        }
    }

    int len = sizeof(local);
    if (getsockname(sock_, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
        bound_port_ = ntohs(local.sin_port);
    }
    return true;
}

void HostUdpTransport::CloseEventHandles() {
    if (rx_event_ != WSA_INVALID_EVENT) {
        WSACloseEvent(rx_event_);
        rx_event_ = WSA_INVALID_EVENT;
    }
    if (stop_event_) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
    if (maint_wake_event_) {
        CloseHandle(maint_wake_event_);
        maint_wake_event_ = nullptr;
    }
}

bool HostUdpTransport::Start(const HostConfig& cfg, TransportCallbacks cbs) {
    Stop();
    cfg_ = cfg;
    cbs_ = std::move(cbs);

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
        wsa_started_ = 1;
    }

    if (!OpenUdpSocket(cfg_.local_udp_port)) {
        if (wsa_started_) {
            WSACleanup();
            wsa_started_ = 0;
        }
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        crypto_.ConfigureAuth(cfg_.host_code, cfg_.pin);
    }

    running_.store(true);
    recv_thread_ = std::thread(&HostUdpTransport::RecvLoop, this);
    maint_thread_ = std::thread(&HostUdpTransport::MaintenanceLoop, this);

    signaling_.SetCallbacks(
        [this](const std::string& json) { HandleSignalingMessage(json); },
        [this](bool connected, const std::string& info) {
            if (connected) {
                SendSignalingRegister();
            }
            if (cbs_.on_signaling_change) cbs_.on_signaling_change(connected, info);
        });
    if (!cfg_.relay_ws_url.empty()) {
        signaling_.Start(cfg_.relay_ws_url);
    }

    if (cbs_.on_state_change) cbs_.on_state_change(false, "Waiting for client...", TransportPath::None);
    return true;
}

void HostUdpTransport::Stop() {
    if (client_connected_.load()) {
        SendSealedPriority(AETHER_PKT_DISCONNECT, nullptr, 0);
    }

    running_.store(false);
    if (stop_event_) SetEvent(stop_event_);
    if (maint_wake_event_) SetEvent(maint_wake_event_);
    signaling_.Stop();

    if (recv_thread_.joinable()) recv_thread_.join();
    if (maint_thread_.joinable()) maint_thread_.join();
    if (cand_thread_.joinable()) cand_thread_.join();

    if (sock_ != INVALID_SOCKET) {
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
    CloseEventHandles();

    if (wsa_started_) {
        WSACleanup();
        wsa_started_ = 0;
    }

    client_connected_.store(false);
    active_path_.store(TransportPath::None);
}

void HostUdpTransport::UpdateAuth(const std::string& hostCode, const std::string& pin) {
    std::scoped_lock lock(state_mutex_, rx_mutex_, tx_mutex_);
    cfg_.host_code = hostCode;
    cfg_.pin = pin;
    crypto_.ConfigureAuth(hostCode, pin);
    SendSignalingRegister();
}

void HostUdpTransport::UpdateRelayUrl(const std::string& wsUrl) {
    cfg_.relay_ws_url = wsUrl;
    signaling_.Start(wsUrl);
}

void HostUdpTransport::SendSignalingRegister() {
    uint8_t codec = cfg_.codec, fps = cfg_.target_fps;
    uint16_t w = 1920, h = 1080;
    uint32_t br = cfg_.target_bitrate_kbps;
    bool gp = false;
    if (cbs_.get_stream_caps) cbs_.get_stream_caps(codec, fps, w, h, br, gp);

    std::ostringstream oss;
    oss << "{\"type\":\"register_host\""
        << ",\"hostCode\":\"" << JsonEscape(cfg_.host_code) << "\""
        << ",\"name\":\"" << JsonEscape(cfg_.host_name) << "\""
        << ",\"codec\":\"" << (codec == AETHER_CODEC_HEVC ? "hevc" : "h264") << "\""
        << ",\"width\":" << w
        << ",\"height\":" << h
        << ",\"fps\":" << static_cast<int>(fps)
        << "}";
    signaling_.SendText(oss.str());
}

void HostUdpTransport::HandleSignalingMessage(const std::string& json) {
    std::string type = JsonGetString(json, "type");
    if (type == "host_registered") {
        uint16_t relayPort = static_cast<uint16_t>(JsonGetInt(json, "relayUdpPort", 3479));
        std::lock_guard<std::mutex> lock(state_mutex_);
        has_relay_addr_ = ResolveIPv4(signaling_.ParsedUrl().host, relayPort, relay_addr_);
        return;
    }

    if (type == "peer_matched") {
        std::string roomId = JsonGetString(json, "roomId");
        std::string tokenHex = JsonGetString(json, "relayToken");
        uint16_t relayPort = static_cast<uint16_t>(JsonGetInt(json, "relayUdpPort", 3479));
        {
            std::scoped_lock lock(state_mutex_, rx_mutex_, tx_mutex_);
            room_id_ = roomId;
            peer_candidates_.clear();
            has_direct_peer_ = false;
            crypto_.ResetHandshake();
            client_connected_.store(false);
            active_path_.store(TransportPath::None);
            has_relay_token_ = HexToBytes12(tokenHex, relay_token_);
            if (signaling_.ParsedUrl().valid) {
                has_relay_addr_ = ResolveIPv4(signaling_.ParsedUrl().host, relayPort, relay_addr_);
            }
            punch_active_ = true;
            punch_start_ms_ = NowMs();
            last_punch_tx_ms_ = 0;
        }
        if (maint_wake_event_) SetEvent(maint_wake_event_);
        if (cbs_.on_state_change) cbs_.on_state_change(false, "Pairing with iPhone...", TransportPath::None);
        SendRelayBind();
        GatherAndSendCandidates();
        return;
    }

    if (type == "candidate") {
        std::string ip = JsonGetString(json, "ip");
        uint16_t port = static_cast<uint16_t>(JsonGetInt(json, "port", 0));
        if (!ip.empty() && port > 0) {
            std::lock_guard<std::mutex> lock(state_mutex_);
            Endpoint ep{ ip, port };
            if (std::find(peer_candidates_.begin(), peer_candidates_.end(), ep) == peer_candidates_.end()) {
                peer_candidates_.push_back(ep);
            }
        }
        return;
    }

    if (type == "peer_left") {
        DisconnectClient("Client disconnected");
        return;
    }
}

void HostUdpTransport::GatherAndSendCandidates() {
    std::string roomId;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        roomId = room_id_;
    }
    if (roomId.empty()) return;

    auto sendCand = [&](const char* ctype, const std::string& ip, uint16_t port) {
        std::ostringstream oss;
        oss << "{\"type\":\"candidate\""
            << ",\"roomId\":\"" << JsonEscape(roomId) << "\""
            << ",\"candidateType\":\"" << ctype << "\""
            << ",\"ip\":\"" << JsonEscape(ip) << "\""
            << ",\"port\":" << port << "}";
        signaling_.SendText(oss.str());
    };

    for (const auto& ip : GetLocalIPv4Addresses()) {
        sendCand("local", ip, bound_port_);
    }

    // Discover public reflexive address on a tracked worker thread (no dangling captures!)
    if (cand_thread_.joinable()) cand_thread_.join();
    uint16_t localPort = bound_port_;
    cand_thread_ = std::thread([this, roomId, localPort]() {
        if (!running_.load()) return;
        SOCKET tmp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (tmp == INVALID_SOCKET) return;
        Endpoint rx = QueryStunReflexiveAddress(tmp, "stun.l.google.com", 19302, 1200);
        if (!rx.valid() && running_.load()) {
            rx = QueryStunReflexiveAddress(tmp, "stun.cloudflare.com", 3478, 1200);
        }
        closesocket(tmp);
        if (!running_.load()) return;
        if (rx.valid()) {
            std::ostringstream cand;
            cand << "{\"type\":\"candidate\""
                 << ",\"roomId\":\"" << JsonEscape(roomId) << "\""
                 << ",\"candidateType\":\"reflexive\""
                 << ",\"ip\":\"" << JsonEscape(rx.ip) << "\""
                 << ",\"port\":" << localPort << "}";
            signaling_.SendText(cand.str());
        }
        std::ostringstream ready;
        ready << "{\"type\":\"ready_punch\",\"roomId\":\"" << JsonEscape(roomId) << "\"}";
        signaling_.SendText(ready.str());
    });
}

void HostUdpTransport::SendRelayBind() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!has_relay_token_ || !has_relay_addr_ || sock_ == INVALID_SOCKET) return;
    AetherRelayHeader hdr{};
    hdr.magic = AETHER_RELAY_MAGIC;
    hdr.version = AETHER_PROTOCOL_VERSION;
    hdr.msg_type = AETHER_RELAY_BIND;
    hdr.role = AETHER_ROLE_HOST;
    std::memcpy(hdr.token, relay_token_.data(), AETHER_RELAY_TOKEN_SIZE);
    sendto(sock_, reinterpret_cast<const char*>(&hdr), sizeof(hdr), 0,
           reinterpret_cast<const sockaddr*>(&relay_addr_), sizeof(relay_addr_));
    last_relay_bind_ms_ = NowMs();
}

void HostUdpTransport::SendRawToPeerLocked(
    const uint8_t* payload,
    size_t len,
    bool forceRelay,
    const sockaddr_in& directAddr,
    bool hasDirect,
    const sockaddr_in& relayAddr,
    bool hasRelay,
    const std::array<uint8_t, AETHER_RELAY_TOKEN_SIZE>& token,
    bool hasToken) {
    if (sock_ == INVALID_SOCKET) return;
    if (forceRelay) {
        if (!hasToken || !hasRelay || AETHER_RELAY_HEADER_SIZE + len > tx_relay_buf_.size()) return;
        AetherRelayHeader rh{};
        rh.magic = AETHER_RELAY_MAGIC;
        rh.version = AETHER_PROTOCOL_VERSION;
        rh.msg_type = AETHER_RELAY_DATA;
        rh.role = AETHER_ROLE_HOST;
        std::memcpy(rh.token, token.data(), AETHER_RELAY_TOKEN_SIZE);
        std::memcpy(tx_relay_buf_.data(), &rh, sizeof(rh));
        if (len > 0) std::memcpy(tx_relay_buf_.data() + sizeof(rh), payload, len);
        sendto(sock_, reinterpret_cast<const char*>(tx_relay_buf_.data()),
               static_cast<int>(sizeof(rh) + len), 0,
               reinterpret_cast<const sockaddr*>(&relayAddr), sizeof(relayAddr));
    } else if (hasDirect) {
        sendto(sock_, reinterpret_cast<const char*>(payload), static_cast<int>(len), 0,
               reinterpret_cast<const sockaddr*>(&directAddr), sizeof(directAddr));
    }
}

void HostUdpTransport::SendSealedPriority(uint8_t packetType, const uint8_t* payload, size_t payloadLen) {
    sockaddr_in directAddr{}, relayAddr{};
    bool hasDirect = false, hasRelay = false, hasToken = false;
    std::array<uint8_t, AETHER_RELAY_TOKEN_SIZE> token{};
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        directAddr = direct_peer_addr_;
        hasDirect = has_direct_peer_;
        relayAddr = relay_addr_;
        hasRelay = has_relay_addr_;
        token = relay_token_;
        hasToken = has_relay_token_;
    }
    bool useRelay = (active_path_.load(std::memory_order_relaxed) == TransportPath::Relay) || !hasDirect;

    std::lock_guard<std::mutex> txLock(tx_mutex_);
    size_t written = crypto_.SealPacketInto(packetType, useRelay, payload, payloadLen,
                                            tx_wire_buf_.data(), tx_wire_buf_.size());
    if (written > 0) {
        SendRawToPeerLocked(tx_wire_buf_.data(), written, useRelay,
                            directAddr, hasDirect, relayAddr, hasRelay, token, hasToken);
    }
}

void HostUdpTransport::SendPlainPacket(uint8_t type, const uint8_t* body, size_t bodyLen, const sockaddr_in& dst, bool viaRelay) {
    if (AETHER_HEADER_SIZE + bodyLen > 1280) return;
    uint8_t pkt[1280];
    AetherHeader hdr{};
    hdr.magic = AETHER_MAGIC;
    hdr.version_flags = static_cast<uint8_t>((AETHER_PROTOCOL_VERSION << 4) | (viaRelay ? AETHER_FLAG_RELAYED : 0));
    hdr.packet_type = type;
    hdr.direction = AETHER_DIR_HOST_TO_CLIENT;
    hdr.seq = 0;
    hdr.session_id = 0;
    std::memcpy(pkt, &hdr, sizeof(hdr));
    if (bodyLen > 0) std::memcpy(pkt + AETHER_HEADER_SIZE, body, bodyLen);

    if (viaRelay) {
        std::lock_guard<std::mutex> txLock(tx_mutex_);
        SendRawToPeerLocked(pkt, AETHER_HEADER_SIZE + bodyLen, true,
                            direct_peer_addr_, has_direct_peer_,
                            relay_addr_, has_relay_addr_,
                            relay_token_, has_relay_token_);
    } else if (sock_ != INVALID_SOCKET) {
        sendto(sock_, reinterpret_cast<const char*>(pkt), static_cast<int>(AETHER_HEADER_SIZE + bodyLen), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }
}

void HostUdpTransport::SendPunchPacket(const sockaddr_in& dst, bool isAck, bool viaRelay) {
    uint8_t pkt[AETHER_HEADER_SIZE + 16];
    AetherHeader hdr{};
    hdr.magic = AETHER_MAGIC;
    hdr.version_flags = static_cast<uint8_t>((AETHER_PROTOCOL_VERSION << 4) | (viaRelay ? AETHER_FLAG_RELAYED : 0));
    hdr.packet_type = isAck ? AETHER_PKT_PUNCH_ACK : AETHER_PKT_PUNCH;
    hdr.direction = AETHER_DIR_HOST_TO_CLIENT;
    hdr.seq = 0;
    hdr.session_id = 0;
    std::memcpy(pkt, &hdr, sizeof(hdr));
    Tag16 tag = crypto_.ComputePunchTag(pkt, AETHER_HEADER_SIZE);
    std::memcpy(pkt + AETHER_HEADER_SIZE, tag.data(), 16);

    if (viaRelay) {
        std::lock_guard<std::mutex> txLock(tx_mutex_);
        SendRawToPeerLocked(pkt, sizeof(pkt), true,
                            direct_peer_addr_, has_direct_peer_,
                            relay_addr_, has_relay_addr_,
                            relay_token_, has_relay_token_);
    } else if (sock_ != INVALID_SOCKET) {
        sendto(sock_, reinterpret_cast<const char*>(pkt), static_cast<int>(sizeof(pkt)), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }
}

void HostUdpTransport::DisconnectClient(const std::string& reason) {
    {
        std::scoped_lock lock(state_mutex_, rx_mutex_, tx_mutex_);
        crypto_.ResetHandshake();
        room_id_.clear();
        has_relay_token_ = false;
        has_direct_peer_ = false;
        punch_active_ = false;
        peer_candidates_.clear();
    }
    client_connected_.store(false);
    active_path_.store(TransportPath::None);
    last_rtt_ms_.store(0);
    if (cbs_.on_state_change) cbs_.on_state_change(false, reason, TransportPath::None);
}

void HostUdpTransport::HandleIncomingAetherPacket(const uint8_t* pkt, size_t len, const sockaddr_in& from, bool fromRelay) {
    if (len < AETHER_HEADER_SIZE) return;
    AetherHeader hdr{};
    std::memcpy(&hdr, pkt, sizeof(hdr));
    if (hdr.magic != AETHER_MAGIC) return;
    if ((hdr.version_flags >> 4) != AETHER_PROTOCOL_VERSION) return;

    const bool encrypted = (hdr.version_flags & AETHER_FLAG_ENCRYPTED) != 0;

    if (!encrypted) {
        const uint8_t* body = pkt + AETHER_HEADER_SIZE;
        size_t bodyLen = len - AETHER_HEADER_SIZE;

        if (hdr.packet_type == AETHER_PKT_PUNCH || hdr.packet_type == AETHER_PKT_PUNCH_ACK) {
            if (bodyLen < 16) return;
            Tag16 rxTag{};
            std::memcpy(rxTag.data(), body, 16);
            bool valid = false;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                valid = crypto_.VerifyPunchTag(pkt, AETHER_HEADER_SIZE, rxTag);
                if (valid) {
                    if (!fromRelay) {
                        direct_peer_addr_ = from;
                        has_direct_peer_ = true;
                        active_path_.store(TransportPath::DirectP2P);
                        punch_active_ = false;
                    }
                    if (hdr.packet_type == AETHER_PKT_PUNCH) {
                        SendPunchPacket(from, true, fromRelay);
                    }
                    last_peer_rx_ms_ = NowMs();
                }
            }
            return;
        }

        if (hdr.packet_type == AETHER_PKT_HELLO && bodyLen >= sizeof(AetherHelloPayload)) {
            AetherHelloPayload hello{};
            std::memcpy(&hello, body, sizeof(hello));

            uint8_t codec = cfg_.codec, fps = cfg_.target_fps;
            uint16_t w = 1920, h = 1080;
            uint32_t br = cfg_.target_bitrate_kbps;
            bool gp = false;
            if (cbs_.get_stream_caps) cbs_.get_stream_caps(codec, fps, w, h, br, gp);
            if (hello.preferred_codec == AETHER_CODEC_H264 || hello.preferred_codec == AETHER_CODEC_HEVC) {
                codec = hello.preferred_codec;
            }
            if (hello.preferred_fps >= 30 && hello.preferred_fps <= 120) {
                fps = hello.preferred_fps;
            }
            if (hello.target_bitrate_kbps >= 1000 && hello.target_bitrate_kbps <= 100000) {
                br = hello.target_bitrate_kbps;
            }

            AetherHelloAckPayload ack{};
            bool ok = false;
            {
                std::scoped_lock lock(state_mutex_, rx_mutex_, tx_mutex_);
                // Allow direct LAN connection even without signaling room
                if (!fromRelay) {
                    direct_peer_addr_ = from;
                    has_direct_peer_ = true;
                    active_path_.store(TransportPath::DirectP2P);
                } else if (active_path_.load() == TransportPath::None) {
                    active_path_.store(TransportPath::Relay);
                }
                ok = crypto_.ProcessHello(hello, codec, fps, w, h, br, gp, ack);
                if (ok) {
                    uint8_t pkt[AETHER_HEADER_SIZE + sizeof(ack)];
                    AetherHeader h{};
                    h.magic = AETHER_MAGIC;
                    h.version_flags = static_cast<uint8_t>((AETHER_PROTOCOL_VERSION << 4) | (fromRelay ? AETHER_FLAG_RELAYED : 0));
                    h.packet_type = AETHER_PKT_HELLO_ACK;
                    h.direction = AETHER_DIR_HOST_TO_CLIENT;
                    std::memcpy(pkt, &h, sizeof(h));
                    std::memcpy(pkt + AETHER_HEADER_SIZE, &ack, sizeof(ack));
                    SendRawToPeerLocked(pkt, sizeof(pkt), fromRelay,
                                        direct_peer_addr_, has_direct_peer_,
                                        relay_addr_, has_relay_addr_,
                                        relay_token_, has_relay_token_);
                    last_peer_rx_ms_ = NowMs();
                }
            }
            return;
        }

        if (hdr.packet_type == AETHER_PKT_KEY_CONFIRM && bodyLen >= 32) {
            Key32 clientConfirm{}, hostConfirm{};
            std::memcpy(clientConfirm.data(), body, 32);
            bool ok = false;
            TransportPath path = TransportPath::None;
            {
                std::scoped_lock lock(state_mutex_, rx_mutex_, tx_mutex_);
                ok = crypto_.ProcessKeyConfirm(clientConfirm, hostConfirm);
                if (ok) {
                    if (!fromRelay) {
                        direct_peer_addr_ = from;
                        has_direct_peer_ = true;
                        active_path_.store(TransportPath::DirectP2P);
                    } else if (!has_direct_peer_) {
                        active_path_.store(TransportPath::Relay);
                    }
                    path = active_path_.load();
                    last_peer_rx_ms_ = NowMs();
                    uint8_t pkt[AETHER_HEADER_SIZE + 32];
                    AetherHeader h{};
                    h.magic = AETHER_MAGIC;
                    h.version_flags = static_cast<uint8_t>((AETHER_PROTOCOL_VERSION << 4) | (fromRelay ? AETHER_FLAG_RELAYED : 0));
                    h.packet_type = AETHER_PKT_KEY_CONFIRM_ACK;
                    h.direction = AETHER_DIR_HOST_TO_CLIENT;
                    std::memcpy(pkt, &h, sizeof(h));
                    std::memcpy(pkt + AETHER_HEADER_SIZE, hostConfirm.data(), 32);
                    SendRawToPeerLocked(pkt, sizeof(pkt), fromRelay,
                                        direct_peer_addr_, has_direct_peer_,
                                        relay_addr_, has_relay_addr_,
                                        relay_token_, has_relay_token_);
                }
            }
            if (ok) {
                client_connected_.store(true);
                if (cbs_.on_keyframe_req) cbs_.on_keyframe_req();
                if (cbs_.on_state_change) {
                    std::string label = (path == TransportPath::DirectP2P) ? "Streaming (Direct P2P)" : "Streaming (E2EE Relay)";
                    cbs_.on_state_change(true, label, path);
                }
            }
            return;
        }
        return;
    }

    // Encrypted packet: RX lock is completely decoupled from video TX lock!
    AetherHeader openedHdr{};
    std::vector<uint8_t> plain;
    {
        std::lock_guard<std::mutex> rxLock(rx_mutex_);
        if (!crypto_.OpenPacket(pkt, len, openedHdr, plain)) return;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        last_peer_rx_ms_ = NowMs();
        if (!fromRelay) {
            bool wasRelay = (active_path_.load() == TransportPath::Relay);
            direct_peer_addr_ = from;
            has_direct_peer_ = true;
            if (wasRelay) {
                active_path_.store(TransportPath::DirectP2P);
                if (cbs_.on_state_change) cbs_.on_state_change(true, "Streaming (Direct P2P)", TransportPath::DirectP2P);
            }
        }
    }

    switch (openedHdr.packet_type) {
    case AETHER_PKT_INPUT_EVENT:
        // Executed immediately on THREAD_PRIORITY_TIME_CRITICAL RecvLoop — zero video TX contention!
        if (cbs_.on_input && !plain.empty()) {
            cbs_.on_input(plain.data(), plain.size());
        }
        break;
    case AETHER_PKT_KEYFRAME_REQ:
    case AETHER_PKT_NACK:
        if (cbs_.on_keyframe_req) cbs_.on_keyframe_req();
        break;
    case AETHER_PKT_BITRATE_CTRL:
        if (cbs_.on_bitrate_ctrl && plain.size() >= sizeof(AetherBitrateCtrlPayload)) {
            AetherBitrateCtrlPayload ctrl{};
            std::memcpy(&ctrl, plain.data(), sizeof(ctrl));
            cbs_.on_bitrate_ctrl(ctrl);
        }
        break;
    case AETHER_PKT_PING:
        if (plain.size() >= sizeof(AetherPingPayload)) {
            AetherPingPayload ping{};
            std::memcpy(&ping, plain.data(), sizeof(ping));
            AetherPongPayload pong{};
            pong.echo_ts_us = ping.send_ts_us;
            SendSealedPriority(AETHER_PKT_PONG, reinterpret_cast<const uint8_t*>(&pong), sizeof(pong));
        }
        break;
    case AETHER_PKT_PONG:
        if (plain.size() >= sizeof(AetherPongPayload)) {
            AetherPongPayload pong{};
            std::memcpy(&pong, plain.data(), sizeof(pong));
            uint64_t nowUs = NowUs();
            uint32_t rttMs = (nowUs > pong.echo_ts_us) ? static_cast<uint32_t>((nowUs - pong.echo_ts_us) / 1000ULL) : 0;
            last_rtt_ms_.store(rttMs);
            if (cbs_.on_feedback) {
                ClientFeedback fb;
                fb.rtt_ms = rttMs;
                fb.loss_percent = pong.loss_x100 / 100.0f;
                fb.jitter_ms = pong.jitter_ms;
                fb.decode_fps = pong.decode_fps;
                cbs_.on_feedback(fb);
            }
        }
        break;
    case AETHER_PKT_DISCONNECT:
        DisconnectClient("Client ended stream");
        break;
    default:
        break;
    }
}

void HostUdpTransport::DrainSocketNonBlocking() {
    uint8_t buf[2048];
    while (running_.load(std::memory_order_relaxed)) {
        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = recvfrom(sock_, reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
                         reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n <= 0) {
            int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK || err == WSAEINTR) break;
            break;
        }

        if (n >= AETHER_RELAY_HEADER_SIZE && buf[0] == AETHER_RELAY_MAGIC && buf[2] == AETHER_RELAY_DATA) {
            bool tokenOk = false;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                if (has_relay_token_ && std::memcmp(buf + 4, relay_token_.data(), AETHER_RELAY_TOKEN_SIZE) == 0) {
                    tokenOk = true;
                }
            }
            if (tokenOk) {
                HandleIncomingAetherPacket(
                    buf + AETHER_RELAY_HEADER_SIZE,
                    static_cast<size_t>(n - AETHER_RELAY_HEADER_SIZE),
                    from, true);
            }
        } else {
            HandleIncomingAetherPacket(buf, static_cast<size_t>(n), from, false);
        }
    }
}

void HostUdpTransport::RecvLoop() {
    // Immediate mouse / keyboard / gamepad dispatch priority
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    HANDLE events[2] = { rx_event_, stop_event_ };
    while (running_.load(std::memory_order_acquire)) {
        DWORD res = WSAWaitForMultipleEvents(2, events, FALSE, WSA_INFINITE, FALSE);
        if (!running_.load(std::memory_order_acquire) || res == WSA_WAIT_EVENT_0 + 1) {
            break;
        }
        if (res == WSA_WAIT_EVENT_0) {
            WSAResetEvent(rx_event_);
            DrainSocketNonBlocking();
        }
    }
}

void HostUdpTransport::MaintenanceLoop() {
    HANDLE waitHandles[2] = { stop_event_, maint_wake_event_ };
    while (running_.load(std::memory_order_acquire)) {
        uint64_t now = NowMs();

        if (signaling_.IsConnected() && now - last_reg_ping_ms_ > 20000) {
            signaling_.SendText("{\"type\":\"ping\",\"ts\":" + std::to_string(now) + "}");
            last_reg_ping_ms_ = now;
        }

        bool shouldDisconnect = false;
        bool needSendPing = false;
        DWORD nextWaitMs = 500;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);

            if (has_relay_token_ && has_relay_addr_ && now - last_relay_bind_ms_ > 5000) {
                AetherRelayHeader rh{};
                rh.magic = AETHER_RELAY_MAGIC;
                rh.version = AETHER_PROTOCOL_VERSION;
                rh.msg_type = AETHER_RELAY_BIND;
                rh.role = AETHER_ROLE_HOST;
                std::memcpy(rh.token, relay_token_.data(), AETHER_RELAY_TOKEN_SIZE);
                sendto(sock_, reinterpret_cast<const char*>(&rh), sizeof(rh), 0,
                       reinterpret_cast<const sockaddr*>(&relay_addr_), sizeof(relay_addr_));
                last_relay_bind_ms_ = now;
            }

            if (punch_active_) {
                nextWaitMs = 100;
                if (now - last_punch_tx_ms_ >= 100) {
                    last_punch_tx_ms_ = now;
                    for (const auto& ep : peer_candidates_) {
                        sockaddr_in dst{};
                        if (ResolveIPv4(ep.ip, ep.port, dst)) {
                            SendPunchPacket(dst, false, false);
                        }
                    }
                    if (now - punch_start_ms_ > 2500) {
                        if (!has_direct_peer_ && has_relay_token_ && has_relay_addr_) {
                            active_path_.store(TransportPath::Relay);
                            SendPunchPacket(relay_addr_, false, true);
                        }
                        if (now - punch_start_ms_ > 8000) {
                            punch_active_ = false;
                        }
                    }
                }
            }

            if (client_connected_.load() && crypto_.IsEstablished()) {
                if (now - last_ping_tx_ms_ >= 500) {
                    last_ping_tx_ms_ = now;
                    needSendPing = true;
                } else {
                    DWORD rem = static_cast<DWORD>(500 - (now - last_ping_tx_ms_));
                    if (rem < nextWaitMs) nextWaitMs = rem;
                }
                if (now - last_peer_rx_ms_ > 7000) {
                    shouldDisconnect = true;
                }
            }
        }

        if (needSendPing) {
            AetherPingPayload p{ NowUs() };
            SendSealedPriority(AETHER_PKT_PING, reinterpret_cast<const uint8_t*>(&p), sizeof(p));
        }

        if (shouldDisconnect) {
            DisconnectClient("Client timed out — waiting...");
        }

        // Event-driven wait with exact next deadline (no fixed 40ms polling!)
        WaitForMultipleObjects(2, waitHandles, FALSE, nextWaitMs);
    }
}

void HostUdpTransport::SendVideoFrame(
    uint32_t frameId,
    uint32_t captureTsMs,
    uint32_t encodeUs,
    bool isKeyframe,
    bool intraRefresh,
    uint8_t codec,
    uint8_t fecGroupSize,
    const uint8_t* data,
    size_t len) {
    if (!client_connected_.load(std::memory_order_acquire) || len == 0) return;

    sockaddr_in directAddr{}, relayAddr{};
    bool hasDirect = false, hasRelay = false, hasToken = false;
    std::array<uint8_t, AETHER_RELAY_TOKEN_SIZE> token{};
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        directAddr = direct_peer_addr_;
        hasDirect = has_direct_peer_;
        relayAddr = relay_addr_;
        hasRelay = has_relay_addr_;
        token = relay_token_;
        hasToken = has_relay_token_;
    }

    bool relayed = (active_path_.load(std::memory_order_relaxed) == TransportPath::Relay) || !hasDirect;
    constexpr size_t kMaxFrag = AETHER_VIDEO_FRAG_MTU;
    uint16_t fragCount = static_cast<uint16_t>((len + kMaxFrag - 1) / kMaxFrag);
    uint8_t kGroup = (fecGroupSize >= 2 && fecGroupSize <= AETHER_FEC_MAX_GROUP) ? fecGroupSize : 0;
    uint16_t encX10 = static_cast<uint16_t>(std::min<uint32_t>(65535u, encodeUs / 10u));
    uint8_t vFlags = static_cast<uint8_t>(
        (isKeyframe ? AETHER_VFLAG_KEYFRAME : 0) |
        (codec == AETHER_CODEC_HEVC ? AETHER_VFLAG_HEVC : 0) |
        (intraRefresh ? AETHER_VFLAG_INTRA_REFRESH : 0));

    std::vector<const uint8_t*> groupPtrs;
    std::vector<size_t> groupLens;
    if (kGroup > 0) {
        groupPtrs.reserve(kGroup);
        groupLens.reserve(kGroup);
    }

    // Micro-pace large frames so Wi-Fi AP / iPhone UDP ring buffers don't overflow & drop 30%+ of bursts!
    // Paces every packet when fragCount > 4: ~55us per ~1200B packet ≈ ~175 Mbps burst ceiling (spreads 60-pkt IDR over ~3ms).
    const bool enablePacing = (fragCount > 4);
    const auto paceStep = std::chrono::microseconds(relayed ? 90 : (isKeyframe ? 85 : 50));
    auto nextPaceTime = std::chrono::steady_clock::now();

    for (uint16_t i = 0; i < fragCount; ++i) {
        size_t offset = static_cast<size_t>(i) * kMaxFrag;
        size_t chunkLen = std::min(kMaxFrag, len - offset);
        uint8_t grpIdx = kGroup > 0 ? static_cast<uint8_t>(i / kGroup) : 0;

        AetherVideoFragHeader fh{};
        fh.frame_id = frameId;
        fh.frag_index = i;
        fh.frag_count = fragCount;
        fh.capture_ts_ms = captureTsMs;
        fh.encode_us_x10 = encX10;
        fh.flags = vFlags;
        fh.codec = codec;
        fh.payload_len = static_cast<uint16_t>(chunkLen);
        fh.fec_group_size = kGroup;
        fh.fec_group_idx = grpIdx;

        // Hold tx_mutex_ per single UDP datagram so priority control/PONG packets interleave with zero HoL delay
        {
            std::lock_guard<std::mutex> txLock(tx_mutex_);
            std::memcpy(tx_plain_buf_.data(), &fh, sizeof(fh));
            std::memcpy(tx_plain_buf_.data() + sizeof(fh), data + offset, chunkLen);
            size_t written = crypto_.SealPacketInto(
                AETHER_PKT_VIDEO_FRAG, relayed,
                tx_plain_buf_.data(), sizeof(fh) + chunkLen,
                tx_wire_buf_.data(), tx_wire_buf_.size());
            if (written > 0) {
                SendRawToPeerLocked(tx_wire_buf_.data(), written, relayed,
                                    directAddr, hasDirect, relayAddr, hasRelay, token, hasToken);
            }
        }

        if (enablePacing && (i & 1) == 1) {
            nextPaceTime += paceStep * 2;
            while (std::chrono::steady_clock::now() < nextPaceTime) {
                std::this_thread::yield();
            }
        }

        if (kGroup > 0) {
            groupPtrs.push_back(data + offset);
            groupLens.push_back(chunkLen);
            bool endOfGroup = (groupPtrs.size() == kGroup) || (i + 1 == fragCount);
            if (endOfGroup && groupPtrs.size() >= 2) {
                auto parity = BuildXorParityShard(groupPtrs.data(), groupLens.data(), groupPtrs.size());
                if (sizeof(AetherVideoFragHeader) + parity.size() <= tx_plain_buf_.size()) {
                    AetherVideoFragHeader pf{};
                    pf.frame_id = frameId;
                    pf.frag_index = static_cast<uint16_t>(fragCount + grpIdx);
                    pf.frag_count = fragCount;
                    pf.capture_ts_ms = captureTsMs;
                    pf.encode_us_x10 = encX10;
                    pf.flags = vFlags;
                    pf.codec = codec;
                    pf.payload_len = static_cast<uint16_t>(parity.size());
                    pf.fec_group_size = kGroup;
                    pf.fec_group_idx = grpIdx;

                    std::lock_guard<std::mutex> txLock(tx_mutex_);
                    std::memcpy(tx_plain_buf_.data(), &pf, sizeof(pf));
                    std::memcpy(tx_plain_buf_.data() + sizeof(pf), parity.data(), parity.size());
                    size_t written = crypto_.SealPacketInto(
                        AETHER_PKT_VIDEO_FEC, relayed,
                        tx_plain_buf_.data(), sizeof(pf) + parity.size(),
                        tx_wire_buf_.data(), tx_wire_buf_.size());
                    if (written > 0) {
                        SendRawToPeerLocked(tx_wire_buf_.data(), written, relayed,
                                            directAddr, hasDirect, relayAddr, hasRelay, token, hasToken);
                    }
                }
                groupPtrs.clear();
                groupLens.clear();
            } else if (endOfGroup) {
                groupPtrs.clear();
                groupLens.clear();
            }
        }
    }
}

void HostUdpTransport::SendAudioFrame(
    uint32_t frameId,
    uint32_t tsMs,
    const uint8_t* opusData,
    size_t len) {
    if (!client_connected_.load(std::memory_order_acquire) || len == 0 || len > 1100) return;

    AetherAudioHeader ah{};
    ah.frame_id = frameId;
    ah.ts_ms = tsMs;
    ah.sample_rate_div100 = 480;
    ah.channels = 2;
    ah.frame_ms = 10;

    uint8_t buf[sizeof(ah) + 1100];
    std::memcpy(buf, &ah, sizeof(ah));
    std::memcpy(buf + sizeof(ah), opusData, len);
    SendSealedPriority(AETHER_PKT_AUDIO_FRAME, buf, sizeof(ah) + len);
}

void HostUdpTransport::SendCursorInfo(bool visible, uint16_t normX, uint16_t normY) {
    if (!client_connected_.load(std::memory_order_acquire)) return;
    uint8_t payload[5];
    payload[0] = visible ? 1 : 0;
    std::memcpy(payload + 1, &normX, 2);
    std::memcpy(payload + 3, &normY, 2);
    SendSealedPriority(AETHER_PKT_CURSOR_INFO, payload, sizeof(payload));
}

} // namespace aether
