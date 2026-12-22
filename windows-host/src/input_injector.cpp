#include "input_injector.hpp"
#include "config.hpp"

#include <windows.h>
#include <ViGEm/Client.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace aether {

namespace {
bool IsExtendedVk(uint16_t vk) {
    switch (vk) {
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
    case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END:
    case VK_PRIOR: case VK_NEXT:
    case VK_RCONTROL: case VK_RMENU:
    case VK_LWIN: case VK_RWIN: case VK_APPS:
    case VK_DIVIDE: case VK_NUMLOCK:
        return true;
    default:
        return false;
    }
}

INPUT MakeKeyInput(uint16_t vk, bool down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | (IsExtendedVk(vk) ? KEYEVENTF_EXTENDEDKEY : 0);
    return in;
}

template <typename T>
bool ReadVal(const uint8_t* data, size_t len, size_t& off, T& out) {
    if (off + sizeof(T) > len) return false;
    std::memcpy(&out, data + off, sizeof(T));
    off += sizeof(T);
    return true;
}

void TrySendSasOrTaskMgr() {
    using SendSasFn = VOID(WINAPI*)(BOOL);
    HMODULE sasMod = LoadLibraryW(L"sas.dll");
    if (sasMod) {
        auto fn = reinterpret_cast<SendSasFn>(GetProcAddress(sasMod, "SendSAS"));
        if (fn) {
            fn(FALSE);
            FreeLibrary(sasMod);
            return;
        }
        FreeLibrary(sasMod);
    }
    // Fallback when running without UIAccess / SYSTEM privilege: open Task Manager (Ctrl+Shift+Esc)
    INPUT seq[6] = {
        MakeKeyInput(VK_CONTROL, true),
        MakeKeyInput(VK_SHIFT, true),
        MakeKeyInput(VK_ESCAPE, true),
        MakeKeyInput(VK_ESCAPE, false),
        MakeKeyInput(VK_SHIFT, false),
        MakeKeyInput(VK_CONTROL, false)
    };
    SendInput(6, seq, sizeof(INPUT));
}
} // namespace

InputInjector::~InputInjector() {
    Shutdown();
}

void InputInjector::Initialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (gamepad_ready_) return;

    PVIGEM_CLIENT client = vigem_alloc();
    if (!client) return;

    VIGEM_ERROR err = vigem_connect(client);
    if (!VIGEM_SUCCESS(err)) {
        vigem_free(client);
        return;
    }

    PVIGEM_TARGET pad = vigem_target_x360_alloc();
    if (!pad) {
        vigem_disconnect(client);
        vigem_free(client);
        return;
    }

    err = vigem_target_add(client, pad);
    if (!VIGEM_SUCCESS(err)) {
        vigem_target_free(pad);
        vigem_disconnect(client);
        vigem_free(client);
        return;
    }

    vigem_client_ = client;
    vigem_pad_ = pad;
    gamepad_ready_ = true;
}

void InputInjector::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (vigem_client_ && vigem_pad_) {
        auto* client = static_cast<PVIGEM_CLIENT>(vigem_client_);
        auto* pad = static_cast<PVIGEM_TARGET>(vigem_pad_);
        XUSB_REPORT neutral{};
        vigem_target_x360_update(client, pad, neutral);
        vigem_target_remove(client, pad);
        vigem_target_free(pad);
        vigem_disconnect(client);
        vigem_free(client);
    }
    vigem_client_ = nullptr;
    vigem_pad_ = nullptr;
    gamepad_ready_ = false;
}

void InputInjector::ReleaseAllInputs() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (vigem_client_ && vigem_pad_) {
        XUSB_REPORT neutral{};
        vigem_target_x360_update(
            static_cast<PVIGEM_CLIENT>(vigem_client_),
            static_cast<PVIGEM_TARGET>(vigem_pad_),
            neutral);
    }
    INPUT ups[6] = {
        MakeKeyInput(VK_CONTROL, false),
        MakeKeyInput(VK_SHIFT, false),
        MakeKeyInput(VK_MENU, false),
        MakeKeyInput(VK_LWIN, false),
        {}, {}
    };
    ups[4].type = INPUT_MOUSE;
    ups[4].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    ups[5].type = INPUT_MOUSE;
    ups[5].mi.dwFlags = MOUSEEVENTF_RIGHTUP;
    SendInput(6, ups, sizeof(INPUT));
}

void InputInjector::InjectMouseAbs(float normX, float normY) {
    normX = std::clamp(normX, 0.0f, 1.0f);
    normY = std::clamp(normY, 0.0f, 1.0f);

    // Map normalized [0..1] across primary monitor inside virtual desktop coordinates
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    int vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    int pw = std::max(1, GetSystemMetrics(SM_CXSCREEN));
    int ph = std::max(1, GetSystemMetrics(SM_CYSCREEN));

    double targetPxX = normX * (pw - 1);
    double targetPxY = normY * (ph - 1);

    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = static_cast<LONG>(((targetPxX - vx) * 65535.0) / std::max(1, vw - 1));
    in.mi.dy = static_cast<LONG>(((targetPxY - vy) * 65535.0) / std::max(1, vh - 1));
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &in, sizeof(INPUT));
}

void InputInjector::InjectMouseRel(int16_t dx, int16_t dy) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    in.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &in, sizeof(INPUT));
}

void InputInjector::InjectMouseButton(uint8_t button, bool down) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    switch (button) {
    case AETHER_MBTN_LEFT:   in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
    case AETHER_MBTN_RIGHT:  in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
    case AETHER_MBTN_MIDDLE: in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
    default: return;
    }
    SendInput(1, &in, sizeof(INPUT));
}

void InputInjector::InjectMouseWheel(int16_t deltaY, int16_t deltaX) {
    if (deltaY != 0) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        in.mi.mouseData = static_cast<DWORD>(deltaY);
        SendInput(1, &in, sizeof(INPUT));
    }
    if (deltaX != 0) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
        in.mi.mouseData = static_cast<DWORD>(deltaX);
        SendInput(1, &in, sizeof(INPUT));
    }
}

void InputInjector::InjectKey(uint16_t vk, bool down) {
    INPUT in = MakeKeyInput(vk, down);
    SendInput(1, &in, sizeof(INPUT));
}

void InputInjector::InjectHotkey(uint8_t hotkeyId) {
    switch (hotkeyId) {
    case AETHER_HOTKEY_WIN: {
        INPUT seq[2] = { MakeKeyInput(VK_LWIN, true), MakeKeyInput(VK_LWIN, false) };
        SendInput(2, seq, sizeof(INPUT));
        break;
    }
    case AETHER_HOTKEY_ALT_TAB: {
        INPUT seq[4] = {
            MakeKeyInput(VK_MENU, true),
            MakeKeyInput(VK_TAB, true),
            MakeKeyInput(VK_TAB, false),
            MakeKeyInput(VK_MENU, false)
        };
        SendInput(4, seq, sizeof(INPUT));
        break;
    }
    case AETHER_HOTKEY_ESC: {
        INPUT seq[2] = { MakeKeyInput(VK_ESCAPE, true), MakeKeyInput(VK_ESCAPE, false) };
        SendInput(2, seq, sizeof(INPUT));
        break;
    }
    case AETHER_HOTKEY_CTRL_ALT_DEL: {
        TrySendSasOrTaskMgr();
        break;
    }
    case AETHER_HOTKEY_WIN_D: {
        INPUT seq[4] = {
            MakeKeyInput(VK_LWIN, true),
            MakeKeyInput('D', true),
            MakeKeyInput('D', false),
            MakeKeyInput(VK_LWIN, false)
        };
        SendInput(4, seq, sizeof(INPUT));
        break;
    }
    case AETHER_HOTKEY_ALT_F4: {
        INPUT seq[4] = {
            MakeKeyInput(VK_MENU, true),
            MakeKeyInput(VK_F4, true),
            MakeKeyInput(VK_F4, false),
            MakeKeyInput(VK_MENU, false)
        };
        SendInput(4, seq, sizeof(INPUT));
        break;
    }
    default:
        break;
    }
}

void InputInjector::InjectGamepad(const AetherGamepadState& state) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!gamepad_ready_ || !vigem_client_ || !vigem_pad_) return;
    XUSB_REPORT rep{};
    rep.wButtons = state.buttons;
    rep.bLeftTrigger = state.left_trigger;
    rep.bRightTrigger = state.right_trigger;
    rep.sThumbLX = state.thumb_lx;
    rep.sThumbLY = state.thumb_ly;
    rep.sThumbRX = state.thumb_rx;
    rep.sThumbRY = state.thumb_ry;
    vigem_target_x360_update(
        static_cast<PVIGEM_CLIENT>(vigem_client_),
        static_cast<PVIGEM_TARGET>(vigem_pad_),
        rep);
}

void InputInjector::InjectUtf8Text(const char* utf8, size_t len) {
    std::wstring wide = Utf8ToWide(std::string(utf8, len));
    std::vector<INPUT> inputs;
    inputs.reserve(wide.size() * 2);
    for (wchar_t ch : wide) {
        if (ch == L'\r') continue;
        if (ch == L'\n') {
            inputs.push_back(MakeKeyInput(VK_RETURN, true));
            inputs.push_back(MakeKeyInput(VK_RETURN, false));
            continue;
        }
        if (ch == L'\b') {
            inputs.push_back(MakeKeyInput(VK_BACK, true));
            inputs.push_back(MakeKeyInput(VK_BACK, false));
            continue;
        }
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wScan = static_cast<WORD>(ch);
        down.ki.dwFlags = KEYEVENTF_UNICODE;
        INPUT up = down;
        up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        inputs.push_back(down);
        inputs.push_back(up);
    }
    if (!inputs.empty()) {
        SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
    }
}

void InputInjector::HandleInputPayload(const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        uint8_t evType = 0;
        if (!ReadVal(data, len, off, evType)) break;

        switch (evType) {
        case AETHER_INPUT_MOUSE_ABS: {
            uint16_t nx = 0, ny = 0;
            if (!ReadVal(data, len, off, nx) || !ReadVal(data, len, off, ny)) return;
            InjectMouseAbs(nx / 65535.0f, ny / 65535.0f);
            break;
        }
        case AETHER_INPUT_MOUSE_REL: {
            int16_t dx = 0, dy = 0;
            if (!ReadVal(data, len, off, dx) || !ReadVal(data, len, off, dy)) return;
            InjectMouseRel(dx, dy);
            break;
        }
        case AETHER_INPUT_MOUSE_BTN: {
            uint8_t btn = 0, down = 0;
            if (!ReadVal(data, len, off, btn) || !ReadVal(data, len, off, down)) return;
            InjectMouseButton(btn, down != 0);
            break;
        }
        case AETHER_INPUT_MOUSE_WHEEL: {
            int16_t dy = 0, dx = 0;
            if (!ReadVal(data, len, off, dy) || !ReadVal(data, len, off, dx)) return;
            InjectMouseWheel(dy, dx);
            break;
        }
        case AETHER_INPUT_KEY: {
            uint16_t vk = 0;
            uint8_t down = 0;
            if (!ReadVal(data, len, off, vk) || !ReadVal(data, len, off, down)) return;
            InjectKey(vk, down != 0);
            break;
        }
        case AETHER_INPUT_HOTKEY: {
            uint8_t id = 0;
            if (!ReadVal(data, len, off, id)) return;
            InjectHotkey(id);
            break;
        }
        case AETHER_INPUT_GAMEPAD: {
            AetherGamepadState st{};
            if (!ReadVal(data, len, off, st)) return;
            InjectGamepad(st);
            break;
        }
        case AETHER_INPUT_TEXT_UTF8: {
            uint16_t textLen = 0;
            if (!ReadVal(data, len, off, textLen) || off + textLen > len) return;
            InjectUtf8Text(reinterpret_cast<const char*>(data + off), textLen);
            off += textLen;
            break;
        }
        default:
            return;
        }
    }
}

} // namespace aether
