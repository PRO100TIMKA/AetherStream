#include "stun_client.hpp"
#include "crypto_session.hpp"

#include <aether_protocol.h>

#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <cstring>

namespace aether {

bool ResolveIPv4(const std::string& host, uint16_t port, sockaddr_in& outAddr) {
    std::memset(&outAddr, 0, sizeof(outAddr));
    outAddr.sin_family = AF_INET;
    outAddr.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &outAddr.sin_addr) == 1) {
        return true;
    }

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) {
        return false;
    }
    auto* sin = reinterpret_cast<sockaddr_in*>(res->ai_addr);
    outAddr.sin_addr = sin->sin_addr;
    freeaddrinfo(res);
    return true;
}

static bool WaitReadable(SOCKET sock, int timeoutMs) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sock, &rfds);
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    return select(0, &rfds, nullptr, nullptr, &tv) > 0;
}

Endpoint QueryStunReflexiveAddress(SOCKET sock, const std::string& host, uint16_t port, int timeoutMs) {
    sockaddr_in dst{};
    if (!ResolveIPv4(host, port, dst)) return {};

    // RFC 5389 Binding Request (20 bytes)
    uint8_t req[20] = {};
    req[0] = 0x00; req[1] = 0x01; // Binding Request
    req[2] = 0x00; req[3] = 0x00; // Message Length = 0
    // Magic Cookie 0x2112A442
    req[4] = 0x21; req[5] = 0x12; req[6] = 0xA4; req[7] = 0x42;
    RandomBytes(req + 8, 12); // Transaction ID

    if (sendto(sock, reinterpret_cast<const char*>(req), sizeof(req), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) != sizeof(req)) {
        return {};
    }

    DWORD deadline = GetTickCount() + timeoutMs;
    uint8_t resp[512];
    while (GetTickCount() < deadline) {
        int remaining = static_cast<int>(deadline - GetTickCount());
        if (remaining <= 0) break;
        if (!WaitReadable(sock, remaining)) break;

        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = recvfrom(sock, reinterpret_cast<char*>(resp), sizeof(resp), 0,
                         reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n < 20) continue;
        if (resp[0] != 0x01 || resp[1] != 0x01) continue; // Binding Response
        if (std::memcmp(resp + 8, req + 8, 12) != 0) continue;

        uint16_t msgLen = static_cast<uint16_t>((resp[2] << 8) | resp[3]);
        size_t pos = 20;
        size_t limit = (20 + msgLen <= static_cast<size_t>(n)) ? (20 + msgLen) : static_cast<size_t>(n);

        while (pos + 4 <= limit) {
            uint16_t attrType = static_cast<uint16_t>((resp[pos] << 8) | resp[pos + 1]);
            uint16_t attrLen = static_cast<uint16_t>((resp[pos + 2] << 8) | resp[pos + 3]);
            pos += 4;
            if (pos + attrLen > limit) break;

            if ((attrType == 0x0020 || attrType == 0x0001) && attrLen >= 8 && resp[pos + 1] == 0x01) {
                uint16_t rxPort = static_cast<uint16_t>((resp[pos + 2] << 8) | resp[pos + 3]);
                uint8_t ipBytes[4];
                std::memcpy(ipBytes, resp + pos + 4, 4);
                if (attrType == 0x0020) {
                    // XOR-MAPPED-ADDRESS
                    rxPort ^= 0x2112;
                    ipBytes[0] ^= 0x21;
                    ipBytes[1] ^= 0x12;
                    ipBytes[2] ^= 0xA4;
                    ipBytes[3] ^= 0x42;
                }
                char ipStr[INET_ADDRSTRLEN] = {};
                inet_ntop(AF_INET, ipBytes, ipStr, sizeof(ipStr));
                return Endpoint{ ipStr, rxPort };
            }
            pos += (attrLen + 3) & ~size_t(3);
        }
    }
    return {};
}

Endpoint QueryRelayEchoAddress(SOCKET sock, const std::string& host, uint16_t port, int timeoutMs) {
    sockaddr_in dst{};
    if (!ResolveIPv4(host, port, dst)) return {};

    AetherRelayHeader req{};
    req.magic = AETHER_RELAY_MAGIC;
    req.version = AETHER_PROTOCOL_VERSION;
    req.msg_type = AETHER_RELAY_ECHO_REQ;
    req.role = AETHER_ROLE_HOST;
    RandomBytes(req.token, sizeof(req.token));

    sendto(sock, reinterpret_cast<const char*>(&req), sizeof(req), 0,
           reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));

    DWORD deadline = GetTickCount() + timeoutMs;
    uint8_t resp[256];
    while (GetTickCount() < deadline) {
        int remaining = static_cast<int>(deadline - GetTickCount());
        if (remaining <= 0) break;
        if (!WaitReadable(sock, remaining)) break;

        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = recvfrom(sock, reinterpret_cast<char*>(resp), sizeof(resp), 0,
                         reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n < AETHER_RELAY_HEADER_SIZE + 6) continue;
        if (resp[0] != AETHER_RELAY_MAGIC || resp[2] != AETHER_RELAY_ECHO_RESP) continue;
        if (std::memcmp(resp + 4, req.token, AETHER_RELAY_TOKEN_SIZE) != 0) continue;

        char ipStr[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, resp + AETHER_RELAY_HEADER_SIZE, ipStr, sizeof(ipStr));
        uint16_t rxPort = static_cast<uint16_t>(
            (resp[AETHER_RELAY_HEADER_SIZE + 4] << 8) | resp[AETHER_RELAY_HEADER_SIZE + 5]);
        return Endpoint{ ipStr, rxPort };
    }
    return {};
}

std::vector<std::string> GetLocalIPv4Addresses() {
    std::vector<std::string> result;
    ULONG outBufLen = 15000;
    std::vector<uint8_t> buf(outBufLen);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                     nullptr, addrs, &outBufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(outBufLen);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                   nullptr, addrs, &outBufLen);
    }
    if (ret != NO_ERROR) return result;

    for (auto* a = addrs; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            char ip[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
            std::string s(ip);
            if (!s.empty() && s.rfind("169.254.", 0) != 0) {
                result.push_back(s);
            }
        }
    }
    return result;
}

} // namespace aether
