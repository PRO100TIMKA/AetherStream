#include "config.hpp"

#include <windows.h>
#include <shlobj.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace aether {

namespace {
constexpr const wchar_t* kRunRegKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kRunValueName = L"AetherStreamHost";

bool FillRandomBytes(uint8_t* out, size_t len) {
    return BCRYPT_SUCCESS(BCryptGenRandom(
        nullptr, out, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

std::string Trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}
} // namespace

std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(needed, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

std::string WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(needed, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string GetDefaultHostName() {
    wchar_t buf[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD sz = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(buf, &sz)) {
        return WideToUtf8(std::wstring(buf, sz));
    }
    return "Windows-PC";
}

std::string GenerateHostCode() {
    static constexpr char kAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    constexpr size_t kAlphaLen = sizeof(kAlphabet) - 1;
    uint8_t rnd[8] = {};
    FillRandomBytes(rnd, sizeof(rnd));
    std::string code;
    code.reserve(8);
    for (uint8_t b : rnd) {
        code.push_back(kAlphabet[b % kAlphaLen]);
    }
    return code;
}

std::string GeneratePin() {
    uint8_t rnd[6] = {};
    FillRandomBytes(rnd, sizeof(rnd));
    std::string pin;
    pin.reserve(6);
    for (uint8_t b : rnd) {
        pin.push_back(static_cast<char>('0' + (b % 10)));
    }
    return pin;
}

std::wstring GetConfigFilePath() {
    wchar_t appData[MAX_PATH] = {};
    DWORD len = GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    std::filesystem::path dir = (len > 0 && len < MAX_PATH)
        ? std::filesystem::path(appData) / L"AetherStream"
        : std::filesystem::current_path() / L"AetherStream";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / L"host.ini").wstring();
}

HostConfig LoadConfig() {
    HostConfig cfg;
    cfg.host_name = GetDefaultHostName();
    cfg.host_code = GenerateHostCode();
    cfg.pin = GeneratePin();
    cfg.relay_ws_url = "ws://127.0.0.1:8080";
    cfg.autostart = IsAutostartEnabled();

    bool loadedCode = false;
    bool loadedPin = false;

    std::ifstream in(GetConfigFilePath());
    if (in.is_open()) {
        std::string line;
        while (std::getline(in, line)) {
            line = Trim(line);
            if (line.empty() || line[0] == '#' || line[0] == ';') continue;
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = Trim(line.substr(0, eq));
            std::string val = Trim(line.substr(eq + 1));

            if (key == "host_name" && !val.empty()) cfg.host_name = val;
            else if (key == "host_code" && val.size() >= 4) { cfg.host_code = val; loadedCode = true; }
            else if (key == "pin" && val.size() >= 4) { cfg.pin = val; loadedPin = true; }
            else if (key == "relay_ws_url") cfg.relay_ws_url = val;
            else if (key == "local_udp_port") {
                int p = std::atoi(val.c_str());
                if (p > 0 && p < 65536) cfg.local_udp_port = static_cast<uint16_t>(p);
            } else if (key == "target_bitrate_kbps") {
                int br = std::atoi(val.c_str());
                if (br >= 1000 && br <= 100000) cfg.target_bitrate_kbps = static_cast<uint32_t>(br);
            } else if (key == "target_fps") {
                int fps = std::atoi(val.c_str());
                if (fps >= 30 && fps <= 120) cfg.target_fps = static_cast<uint8_t>(fps);
            } else if (key == "codec") {
                int c = std::atoi(val.c_str());
                if (c == 1 || c == 2) cfg.codec = static_cast<uint8_t>(c);
            } else if (key == "start_minimized") {
                cfg.start_minimized = (val == "1" || val == "true");
            }
        }
    }

    if (!loadedCode || !loadedPin) {
        SaveConfig(cfg);
    }
    return cfg;
}

bool SaveConfig(const HostConfig& cfg) {
    std::ofstream out(GetConfigFilePath(), std::ios::trunc);
    if (!out.is_open()) return false;
    out << "host_name=" << cfg.host_name << "\n";
    out << "host_code=" << cfg.host_code << "\n";
    out << "pin=" << cfg.pin << "\n";
    out << "relay_ws_url=" << cfg.relay_ws_url << "\n";
    out << "local_udp_port=" << cfg.local_udp_port << "\n";
    out << "target_bitrate_kbps=" << cfg.target_bitrate_kbps << "\n";
    out << "target_fps=" << static_cast<int>(cfg.target_fps) << "\n";
    out << "codec=" << static_cast<int>(cfg.codec) << "\n";
    out << "start_minimized=" << (cfg.start_minimized ? 1 : 0) << "\n";
    return out.good();
}

bool IsAutostartEnabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD size = 0;
    LSTATUS st = RegQueryValueExW(key, kRunValueName, nullptr, &type, nullptr, &size);
    RegCloseKey(key);
    return (st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && size > 0);
}

bool SetAutostartEnabled(bool enabled) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunRegKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    LSTATUS st = ERROR_SUCCESS;
    if (enabled) {
        wchar_t exePath[MAX_PATH] = {};
        DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            RegCloseKey(key);
            return false;
        }
        std::wstring cmd = L"\"" + std::wstring(exePath, len) + L"\" --minimized";
        st = RegSetValueExW(
            key,
            kRunValueName,
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(cmd.c_str()),
            static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        st = RegDeleteValueW(key, kRunValueName);
        if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return st == ERROR_SUCCESS;
}

} // namespace aether
