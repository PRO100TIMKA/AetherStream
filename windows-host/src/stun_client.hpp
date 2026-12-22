#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <winsock2.h>

namespace aether {

struct Endpoint {
    std::string ip;
    uint16_t port = 0;

    bool valid() const { return !ip.empty() && port > 0; }
    bool operator==(const Endpoint& o) const { return ip == o.ip && port == o.port; }
};

// Queries a public RFC 5389 STUN server (e.g. stun.l.google.com:19302) using an already bound UDP socket.
Endpoint QueryStunReflexiveAddress(SOCKET sock, const std::string& host, uint16_t port, int timeoutMs = 1500);

// Queries the AetherStream relay server's built-in UDP echo endpoint (0xAF ECHO_REQ/RESP).
Endpoint QueryRelayEchoAddress(SOCKET sock, const std::string& host, uint16_t port, int timeoutMs = 1200);

// Enumerates active local IPv4 LAN addresses.
std::vector<std::string> GetLocalIPv4Addresses();

// Resolves hostname or dotted IPv4 string to sockaddr_in.
bool ResolveIPv4(const std::string& host, uint16_t port, sockaddr_in& outAddr);

} // namespace aether
