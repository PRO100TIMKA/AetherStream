#include "tray_ui.hpp"
#include "config.hpp"

#include <commctrl.h>

#include <algorithm>
#include <sstream>
#include <string>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace aether {

namespace {
constexpr UINT kTrayMsg = WM_APP + 42;
constexpr UINT_PTR kTimerRefresh = 1001;

enum ControlId {
    IDC_BTN_COPY_CODE = 2001,
    IDC_BTN_NEW_PIN,
    IDC_EDT_RELAY,
    IDC_CMB_CODEC,
    IDC_CMB_FPS,
    IDC_EDT_BITRATE,
    IDC_CHK_AUTOSTART,
    IDC_BTN_APPLY,
    IDM_TRAY_OPEN = 3001,
    IDM_TRAY_COPY,
    IDM_TRAY_NEW_PIN,
    IDM_TRAY_EXIT
};

constexpr COLORREF kBgColor = RGB(18, 20, 26);
constexpr COLORREF kTextColor = RGB(236, 240, 246);
constexpr COLORREF kAccentColor = RGB(76, 194, 255);
} // namespace

TrayHostWindow::TrayHostWindow(StreamingServer& server) : server_(server) {}

TrayHostWindow::~TrayHostWindow() {
    RemoveTrayIcon();
    if (font_normal_) DeleteObject(font_normal_);
    if (font_bold_) DeleteObject(font_bold_);
    if (font_code_) DeleteObject(font_code_);
    if (bg_brush_) DeleteObject(bg_brush_);
}

bool TrayHostWindow::Create(HINSTANCE hInst, bool startMinimized) {
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    bg_brush_ = CreateSolidBrush(kBgColor);
    font_normal_ = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    font_bold_ = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    font_code_ = CreateFontW(-26, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TrayHostWindow::WndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = bg_brush_;
    wc.lpszClassName = L"AetherStreamHostWnd";
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"AetherStream Host",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 500, 460,
        nullptr, nullptr, hInst, this);
    if (!hwnd_) return false;

    AddTrayIcon(hwnd_);
    SetTimer(hwnd_, kTimerRefresh, 500, nullptr);
    RefreshStatus();

    ShowWindow(hwnd_, startMinimized ? SW_HIDE : SW_SHOW);
    UpdateWindow(hwnd_);
    return true;
}

int TrayHostWindow::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK TrayHostWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    TrayHostWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<TrayHostWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<TrayHostWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void TrayHostWindow::CreateControls(HWND hwnd) {
    auto cfg = server_.CurrentConfig();
    auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id, HFONT font) -> HWND {
        HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style, x, y, w, h, hwnd,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        return c;
    };

    mk(L"STATIC", L"AetherStream Host", SS_LEFT, 24, 18, 280, 26, 0, font_bold_);
    lbl_status_ = mk(L"STATIC", L"Starting...", SS_LEFT, 24, 46, 440, 22, 0, font_normal_);

    mk(L"STATIC", L"HOST CODE (WAN / LAN)", SS_LEFT, 24, 84, 220, 18, 0, font_normal_);
    lbl_code_ = mk(L"STATIC", Utf8ToWide(cfg.host_code).c_str(), SS_LEFT, 24, 104, 210, 36, 0, font_code_);
    mk(L"BUTTON", L"Copy Code", BS_PUSHBUTTON, 340, 106, 120, 32, IDC_BTN_COPY_CODE, font_normal_);

    mk(L"STATIC", L"PAIRING PIN (6 digits)", SS_LEFT, 24, 148, 220, 18, 0, font_normal_);
    lbl_pin_ = mk(L"STATIC", Utf8ToWide(cfg.pin).c_str(), SS_LEFT, 24, 168, 180, 36, 0, font_code_);
    mk(L"BUTTON", L"New PIN", BS_PUSHBUTTON, 340, 170, 120, 32, IDC_BTN_NEW_PIN, font_normal_);

    mk(L"STATIC", L"Signaling / Relay Server (ws:// or wss://):", SS_LEFT, 24, 220, 340, 18, 0, font_normal_);
    edt_relay_ = mk(L"EDIT", Utf8ToWide(cfg.relay_ws_url).c_str(), WS_BORDER | ES_AUTOHSCROLL, 24, 242, 436, 26, IDC_EDT_RELAY, font_normal_);

    mk(L"STATIC", L"Codec:", SS_LEFT, 24, 282, 80, 18, 0, font_normal_);
    cmb_codec_ = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 24, 302, 130, 120, IDC_CMB_CODEC, font_normal_);
    SendMessageW(cmb_codec_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"H.264"));
    SendMessageW(cmb_codec_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"HEVC (H.265)"));
    SendMessageW(cmb_codec_, CB_SETCURSEL, cfg.codec == 2 ? 1 : 0, 0);

    mk(L"STATIC", L"FPS:", SS_LEFT, 174, 282, 60, 18, 0, font_normal_);
    cmb_fps_ = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 174, 302, 110, 120, IDC_CMB_FPS, font_normal_);
    SendMessageW(cmb_fps_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"30 FPS"));
    SendMessageW(cmb_fps_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"60 FPS"));
    SendMessageW(cmb_fps_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"120 FPS"));
    int fpsIdx = (cfg.target_fps <= 30) ? 0 : (cfg.target_fps >= 120 ? 2 : 1);
    SendMessageW(cmb_fps_, CB_SETCURSEL, fpsIdx, 0);

    mk(L"STATIC", L"Bitrate (Mbps):", SS_LEFT, 304, 282, 110, 18, 0, font_normal_);
    std::wstring brStr = std::to_wstring(std::max<uint32_t>(1, cfg.target_bitrate_kbps / 1000));
    edt_bitrate_ = mk(L"EDIT", brStr.c_str(), WS_BORDER | ES_NUMBER, 304, 302, 156, 26, IDC_EDT_BITRATE, font_normal_);

    chk_autostart_ = mk(L"BUTTON", L"Start automatically with Windows (minimized)", BS_AUTOCHECKBOX, 24, 340, 310, 24, IDC_CHK_AUTOSTART, font_normal_);
    SendMessageW(chk_autostart_, BM_SETCHECK, cfg.autostart ? BST_CHECKED : BST_UNCHECKED, 0);
    mk(L"BUTTON", L"Apply & Save", BS_DEFPUSHBUTTON, 340, 336, 120, 30, IDC_BTN_APPLY, font_normal_);

    lbl_gamepad_ = mk(L"STATIC", L"Virtual Gamepad: checking...", SS_LEFT, 24, 376, 440, 20, 0, font_normal_);
    lbl_stats_ = mk(L"STATIC", L"Encoder: standby | RTT: -- ms", SS_LEFT, 24, 398, 440, 20, 0, font_normal_);
}

void TrayHostWindow::AddTrayIcon(HWND hwnd) {
    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = hwnd;
    nid_.uID = 1;
    nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid_.uCallbackMessage = kTrayMsg;
    nid_.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid_.szTip, L"AetherStream Host");
    tray_added_ = Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE;
}

void TrayHostWindow::RemoveTrayIcon() {
    if (tray_added_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        tray_added_ = false;
    }
}

void TrayHostWindow::ShowTrayMenu(HWND hwnd) {
    POINT pt{};
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN, L"Open AetherStream Host");
    AppendMenuW(menu, MF_STRING, IDM_TRAY_COPY, L"Copy Host Code");
    AppendMenuW(menu, MF_STRING, IDM_TRAY_NEW_PIN, L"Regenerate PIN");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, L"Exit");
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

void TrayHostWindow::RefreshStatus() {
    auto snap = server_.Snapshot();
    auto cfg = server_.CurrentConfig();

    std::wstring statusLine = Utf8ToWide(snap.status_text);
    SetWindowTextW(lbl_status_, statusLine.c_str());
    SetWindowTextW(lbl_code_, Utf8ToWide(cfg.host_code).c_str());
    SetWindowTextW(lbl_pin_, Utf8ToWide(cfg.pin).c_str());

    std::wstring gpText = snap.gamepad_ready
        ? L"Virtual Gamepad: ViGEmBus READY (Xbox 360)"
        : L"Virtual Gamepad: ViGEmBus missing (Mouse/Keyboard active)";
    SetWindowTextW(lbl_gamepad_, gpText.c_str());

    std::wostringstream ss;
    ss << L"Encoder: " << Utf8ToWide(snap.encoder_name)
       << L" | " << (snap.effective_bitrate_kbps / 1000) << L" Mbps | Enc: "
       << static_cast<int>(snap.encode_ms * 10.0f) / 10.0f << L"ms | RTT: " << snap.rtt_ms << L"ms";
    if (snap.client_connected) {
        ss << L" | Loss: " << static_cast<int>(snap.loss_percent) << L"% | FEC K=" << static_cast<int>(snap.fec_group_size);
    }
    SetWindowTextW(lbl_stats_, ss.str().c_str());
}

void TrayHostWindow::ApplyUiSettings() {
    HostConfig cfg = server_.CurrentConfig();
    wchar_t buf[512] = {};
    GetWindowTextW(edt_relay_, buf, 512);
    cfg.relay_ws_url = WideToUtf8(buf);

    int codecSel = static_cast<int>(SendMessageW(cmb_codec_, CB_GETCURSEL, 0, 0));
    cfg.codec = (codecSel == 1) ? 2 : 1;

    int fpsSel = static_cast<int>(SendMessageW(cmb_fps_, CB_GETCURSEL, 0, 0));
    cfg.target_fps = (fpsSel == 0) ? 30 : (fpsSel == 2 ? 120 : 60);

    wchar_t brBuf[32] = {};
    GetWindowTextW(edt_bitrate_, brBuf, 32);
    int mbps = _wtoi(brBuf);
    if (mbps < 1) mbps = 1;
    if (mbps > 100) mbps = 100;
    cfg.target_bitrate_kbps = static_cast<uint32_t>(mbps * 1000);

    cfg.autostart = (SendMessageW(chk_autostart_, BM_GETCHECK, 0, 0) == BST_CHECKED);
    server_.ApplySettings(cfg);
    RefreshStatus();
}

void TrayHostWindow::CopyTextToClipboard(const std::wstring& text) {
    if (!OpenClipboard(hwnd_)) return;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        void* ptr = GlobalLock(mem);
        if (ptr) {
            memcpy(ptr, text.c_str(), bytes);
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        }
    }
    CloseClipboard();
}

LRESULT TrayHostWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        CreateControls(hwnd);
        return 0;

    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        HWND ctrl = reinterpret_cast<HWND>(lParam);
        if (ctrl == lbl_code_ || ctrl == lbl_pin_) {
            SetTextColor(hdc, kAccentColor);
        } else {
            SetTextColor(hdc, kTextColor);
        }
        SetBkColor(hdc, kBgColor);
        return reinterpret_cast<LRESULT>(bg_brush_);
    }

    case WM_TIMER:
        if (wParam == kTimerRefresh) RefreshStatus();
        return 0;

    case WM_COMMAND: {
        WORD id = LOWORD(wParam);
        switch (id) {
        case IDC_BTN_COPY_CODE:
        case IDM_TRAY_COPY: {
            auto cfg = server_.CurrentConfig();
            CopyTextToClipboard(Utf8ToWide(cfg.host_code + " / PIN: " + cfg.pin));
            return 0;
        }
        case IDC_BTN_NEW_PIN:
        case IDM_TRAY_NEW_PIN:
            server_.RegeneratePin();
            RefreshStatus();
            return 0;
        case IDC_BTN_APPLY:
            ApplyUiSettings();
            return 0;
        case IDM_TRAY_OPEN:
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            return 0;
        case IDM_TRAY_EXIT:
            exiting_ = true;
            DestroyWindow(hwnd);
            return 0;
        default:
            break;
        }
        break;
    }

    case kTrayMsg:
        if (lParam == WM_LBUTTONDBLCLK) {
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
        } else if (lParam == WM_RBUTTONUP) {
            ShowTrayMenu(hwnd);
        }
        return 0;

    case WM_CLOSE:
        if (!exiting_) {
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        break;

    case WM_DESTROY:
        KillTimer(hwnd, kTimerRefresh);
        RemoveTrayIcon();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace aether
