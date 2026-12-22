#pragma once

#include <aether_protocol.h>

#include <cstdint>
#include <mutex>

namespace aether {

class InputInjector {
public:
    InputInjector() = default;
    ~InputInjector();

    void Initialize();
    void Shutdown();

    bool IsGamepadReady() const { return gamepad_ready_; }
    void ReleaseAllInputs();

    // Processes an INPUT_EVENT payload (may contain multiple packed sub-events).
    void HandleInputPayload(const uint8_t* data, size_t len);

private:
    void InjectMouseAbs(float normX, float normY);
    void InjectMouseRel(int16_t dx, int16_t dy);
    void InjectMouseButton(uint8_t button, bool down);
    void InjectMouseWheel(int16_t deltaY, int16_t deltaX);
    void InjectKey(uint16_t vk, bool down);
    void InjectHotkey(uint8_t hotkeyId);
    void InjectGamepad(const AetherGamepadState& state);
    void InjectUtf8Text(const char* utf8, size_t len);

    std::mutex mutex_;
    void* vigem_client_ = nullptr; // PVIGEM_CLIENT
    void* vigem_pad_ = nullptr;    // PVIGEM_TARGET
    bool gamepad_ready_ = false;
};

} // namespace aether
