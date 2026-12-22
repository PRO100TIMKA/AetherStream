#pragma once

#include "streaming_server.hpp"

#include <windows.h>
#include <shellapi.h>

namespace aether {

class TrayHostWindow {
public:
    explicit TrayHostWindow(StreamingServer& server);
    ~TrayHostWindow();

    bool Create(HINSTANCE hInst, bool startMinimized);
    int RunMessageLoop();

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void CreateControls(HWND hwnd);
    void AddTrayIcon(HWND hwnd);
    void RemoveTrayIcon();
    void ShowTrayMenu(HWND hwnd);
    void RefreshStatus();
    void ApplyUiSettings();
    void CopyTextToClipboard(const std::wstring& text);

    StreamingServer& server_;
    HWND hwnd_ = nullptr;
    NOTIFYICONDATAW nid_{};
    bool tray_added_ = false;
    bool exiting_ = false;

    HFONT font_normal_ = nullptr;
    HFONT font_bold_ = nullptr;
    HFONT font_code_ = nullptr;
    HBRUSH bg_brush_ = nullptr;

    HWND lbl_status_ = nullptr;
    HWND lbl_code_ = nullptr;
    HWND lbl_pin_ = nullptr;
    HWND edt_relay_ = nullptr;
    HWND cmb_codec_ = nullptr;
    HWND cmb_fps_ = nullptr;
    HWND edt_bitrate_ = nullptr;
    HWND chk_autostart_ = nullptr;
    HWND lbl_gamepad_ = nullptr;
    HWND lbl_stats_ = nullptr;
};

} // namespace aether
