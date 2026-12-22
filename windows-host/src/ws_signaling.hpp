#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace aether {

struct ParsedWsUrl {
    bool valid = false;
    bool secure = false;
    std::string host;
    uint16_t port = 80;
    std::string path = "/";
};

ParsedWsUrl ParseWsUrl(const std::string& url);

// Native WinHTTP WebSocket client supporting ws:// and wss:// with automatic reconnection.
class WsSignalingClient {
public:
    using MessageCallback = std::function<void(const std::string& json)>;
    using StatusCallback = std::function<void(bool connected, const std::string& info)>;

    WsSignalingClient() = default;
    ~WsSignalingClient();

    void SetCallbacks(MessageCallback onMsg, StatusCallback onStatus);
    void Start(const std::string& wsUrl);
    void Stop();

    bool SendText(const std::string& text);
    bool IsConnected() const { return connected_.load(); }
    const ParsedWsUrl& ParsedUrl() const { return url_; }

private:
    void RunLoop();
    void CloseHandles();

    ParsedWsUrl url_;
    MessageCallback on_message_;
    StatusCallback on_status_;

    std::atomic<bool> running_{ false };
    std::atomic<bool> connected_{ false };
    std::thread worker_;

    std::mutex send_mutex_;
    void* session_ = nullptr;
    void* connect_ = nullptr;
    void* request_ = nullptr;
    void* websocket_ = nullptr;
};

// Minimal JSON helpers for flat signaling messages
std::string JsonEscape(const std::string& s);
std::string JsonGetString(const std::string& json, const std::string& key);
int64_t JsonGetInt(const std::string& json, const std::string& key, int64_t fallback = 0);

} // namespace aether
