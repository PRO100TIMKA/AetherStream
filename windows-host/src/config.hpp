#pragma once

#include <cstdint>
#include <string>

namespace aether {

struct HostConfig {
    std::string host_name;
    std::string host_code;      // 8 uppercase alphanumeric chars
    std::string pin;            // 6-digit numeric PIN
    std::string relay_ws_url;   // e.g. ws://127.0.0.1:8080 or wss://relay.example.com
    uint16_t local_udp_port = 47998;
    uint32_t target_bitrate_kbps = 15000;
    uint8_t target_fps = 60;
    uint8_t codec = 1;          // 1 = H.264, 2 = HEVC
    bool autostart = false;
    bool start_minimized = false;
};

std::string GenerateHostCode();
std::string GeneratePin();
std::wstring GetConfigFilePath();
HostConfig LoadConfig();
bool SaveConfig(const HostConfig& cfg);

bool IsAutostartEnabled();
bool SetAutostartEnabled(bool enabled);

std::wstring Utf8ToWide(const std::string& utf8);
std::string WideToUtf8(const std::wstring& wide);
std::string GetDefaultHostName();

} // namespace aether
