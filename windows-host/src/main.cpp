#include "config.hpp"
#include "streaming_server.hpp"
#include "tray_ui.hpp"

#include <windows.h>

#include <cwchar>

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR pCmdLine, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    bool selfTest = (pCmdLine && std::wcsstr(pCmdLine, L"--self-test") != nullptr);
    if (selfTest) {
        // Non-GUI startup verification used by CI
        aether::HostConfig cfg;
        cfg.host_name = aether::GetDefaultHostName();
        cfg.host_code = aether::GenerateHostCode();
        cfg.pin = aether::GeneratePin();
        aether::HostCryptoSession crypto;
        crypto.ConfigureAuth(cfg.host_code, cfg.pin);
        return (cfg.host_code.size() == 8 && cfg.pin.size() == 6) ? 0 : 1;
    }

    HANDLE singleMutex = CreateMutexW(nullptr, TRUE, L"Local\\AetherStreamHostSingleInstance");
    if (singleMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"AetherStreamHostWnd", nullptr);
        if (existing) {
            ShowWindow(existing, SW_SHOW);
            SetForegroundWindow(existing);
        }
        CloseHandle(singleMutex);
        return 0;
    }

    bool startMinimized = (pCmdLine && std::wcsstr(pCmdLine, L"--minimized") != nullptr);

    aether::HostConfig cfg = aether::LoadConfig();
    if (cfg.start_minimized) startMinimized = true;

    aether::StreamingServer server;
    if (!server.Start(cfg)) {
        MessageBoxW(nullptr, L"Failed to initialize AetherStream Host network socket.", L"AetherStream Host", MB_ICONERROR);
        if (singleMutex) CloseHandle(singleMutex);
        return 1;
    }

    aether::TrayHostWindow ui(server);
    if (!ui.Create(hInstance, startMinimized)) {
        server.Stop();
        if (singleMutex) CloseHandle(singleMutex);
        return 1;
    }

    int code = ui.RunMessageLoop();
    server.Stop();
    if (singleMutex) CloseHandle(singleMutex);
    return code;
}
