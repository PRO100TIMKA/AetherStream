#include "ws_signaling.hpp"
#include "config.hpp"

#include <windows.h>
#include <winhttp.h>

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <sstream>
#include <vector>

namespace aether {

ParsedWsUrl ParseWsUrl(const std::string& url) {
    ParsedWsUrl out;
    std::string work = url;
    if (work.rfind("wss://", 0) == 0) {
        out.secure = true;
        out.port = 443;
        work = work.substr(6);
    } else if (work.rfind("ws://", 0) == 0) {
        out.secure = false;
        out.port = 80;
        work = work.substr(5);
    } else {
        return out;
    }

    auto slash = work.find('/');
    std::string authority = (slash == std::string::npos) ? work : work.substr(0, slash);
    out.path = (slash == std::string::npos) ? "/" : work.substr(slash);

    auto colon = authority.rfind(':');
    if (colon != std::string::npos) {
        out.host = authority.substr(0, colon);
        int p = std::atoi(authority.substr(colon + 1).c_str());
        if (p <= 0 || p > 65535) return out;
        out.port = static_cast<uint16_t>(p);
    } else {
        out.host = authority;
    }

    out.valid = !out.host.empty();
    return out;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        switch (c) {
        case '\"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
            break;
        }
    }
    return out;
}

std::string JsonGetString(const std::string& json, const std::string& key) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return {};
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || json[pos] != '\"') return {};
    ++pos;
    std::string val;
    while (pos < json.size() && json[pos] != '\"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) {
            ++pos;
            switch (json[pos]) {
            case '\"': val.push_back('\"'); break;
            case '\\': val.push_back('\\'); break;
            case 'n': val.push_back('\n'); break;
            case 'r': val.push_back('\r'); break;
            case 't': val.push_back('\t'); break;
            default: val.push_back(json[pos]); break;
            }
        } else {
            val.push_back(json[pos]);
        }
        ++pos;
    }
    return val;
}

int64_t JsonGetInt(const std::string& json, const std::string& key, int64_t fallback) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return fallback;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return fallback;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size()) return fallback;
    char* endPtr = nullptr;
    long long v = std::strtoll(json.c_str() + pos, &endPtr, 10);
    if (endPtr == json.c_str() + pos) return fallback;
    return static_cast<int64_t>(v);
}

WsSignalingClient::~WsSignalingClient() {
    Stop();
}

void WsSignalingClient::SetCallbacks(MessageCallback onMsg, StatusCallback onStatus) {
    on_message_ = std::move(onMsg);
    on_status_ = std::move(onStatus);
}

void WsSignalingClient::Start(const std::string& wsUrl) {
    Stop();
    url_ = ParseWsUrl(wsUrl);
    if (!url_.valid) {
        if (on_status_) on_status_(false, "Invalid relay URL");
        return;
    }
    running_.store(true);
    worker_ = std::thread(&WsSignalingClient::RunLoop, this);
}

void WsSignalingClient::Stop() {
    running_.store(false);
    CloseHandles();
    if (worker_.joinable()) {
        worker_.join();
    }
    connected_.store(false);
}

void WsSignalingClient::CloseHandles() {
    std::lock_guard<std::mutex> lock(send_mutex_);
    if (websocket_) {
        WinHttpWebSocketClose(static_cast<HINTERNET>(websocket_), WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
        WinHttpCloseHandle(static_cast<HINTERNET>(websocket_));
        websocket_ = nullptr;
    }
    if (request_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(request_));
        request_ = nullptr;
    }
    if (connect_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(connect_));
        connect_ = nullptr;
    }
    if (session_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(session_));
        session_ = nullptr;
    }
}

bool WsSignalingClient::SendText(const std::string& text) {
    std::lock_guard<std::mutex> lock(send_mutex_);
    if (!connected_.load() || !websocket_) return false;
    DWORD err = WinHttpWebSocketSend(
        static_cast<HINTERNET>(websocket_),
        WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        const_cast<char*>(text.data()),
        static_cast<DWORD>(text.size()));
    return err == ERROR_SUCCESS;
}

void WsSignalingClient::RunLoop() {
    int backoffMs = 1000;
    while (running_.load()) {
        HINTERNET hSession = WinHttpOpen(
            L"AetherStreamHost/1.0",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
        if (!hSession) {
            if (on_status_) on_status_(false, "WinHttpOpen failed");
            std::this_thread::sleep_for(std::chrono::milliseconds(backoffMs));
            continue;
        }

        std::wstring wHost = Utf8ToWide(url_.host);
        std::wstring wPath = Utf8ToWide(url_.path);
        HINTERNET hConnect = WinHttpConnect(hSession, wHost.c_str(), url_.port, 0);
        if (!hConnect) {
            WinHttpCloseHandle(hSession);
            if (on_status_) on_status_(false, "Cannot resolve relay server");
            std::this_thread::sleep_for(std::chrono::milliseconds(backoffMs));
            backoffMs = (backoffMs < 10000) ? backoffMs * 2 : 10000;
            continue;
        }

        DWORD reqFlags = url_.secure ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hRequest = WinHttpOpenRequest(
            hConnect, L"GET", wPath.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
        if (!hRequest) {
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            std::this_thread::sleep_for(std::chrono::milliseconds(backoffMs));
            continue;
        }

        WinHttpSetOption(hRequest, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0);

        BOOL ok = WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
        if (ok) ok = WinHttpReceiveResponse(hRequest, nullptr);
        HINTERNET hWs = nullptr;
        if (ok) hWs = WinHttpWebSocketCompleteUpgrade(hRequest, 0);

        if (!hWs) {
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            if (on_status_) on_status_(false, "Relay WS offline — retrying...");
            for (int i = 0; i < backoffMs / 100 && running_.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            backoffMs = (backoffMs < 10000) ? backoffMs * 2 : 10000;
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(send_mutex_);
            session_ = hSession;
            connect_ = hConnect;
            request_ = hRequest;
            websocket_ = hWs;
        }

        backoffMs = 1000;
        connected_.store(true);
        if (on_status_) on_status_(true, "Connected to signaling server");

        std::string message;
        std::vector<char> chunk(8192);
        while (running_.load()) {
            DWORD bytesRead = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE bufType = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
            DWORD err = WinHttpWebSocketReceive(hWs, chunk.data(), static_cast<DWORD>(chunk.size()), &bytesRead, &bufType);
            if (err != ERROR_SUCCESS || bufType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                break;
            }
            message.append(chunk.data(), bytesRead);
            if (bufType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                if (on_message_) on_message_(message);
                message.clear();
            }
        }

        connected_.store(false);
        CloseHandles();
        if (running_.load()) {
            if (on_status_) on_status_(false, "Signaling lost — reconnecting...");
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        }
    }
}

} // namespace aether
