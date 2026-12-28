#include "app_window.hpp"
#include "logger.hpp"

#include <commctrl.h>
#include <cstdio>
#include <cstring>
#include <string>

namespace airwave {

namespace {

constexpr UINT kTimerUpdateId = 1;
constexpr UINT kTrayMsg = WM_APP + 1;
constexpr UINT kTrayIconId = 1001;

constexpr int ID_BTN_TOGGLE = 101;
constexpr int ID_TAB_HOME = 102;
constexpr int ID_TAB_SETTINGS = 103;
constexpr int ID_COMBO_IP = 104;
constexpr int ID_BTN_COPY_IP = 105;
constexpr int ID_BTN_FIREWALL = 106;
constexpr int ID_BTN_OPEN_LOG = 107;
constexpr int ID_BTN_REFRESH_DEV = 108;
constexpr int ID_CHK_QOS = 109;
constexpr int ID_CHK_AUTOSTART = 110;
constexpr int ID_BTN_APPLY = 111;

constexpr int ID_MENU_OPEN = 201;
constexpr int ID_MENU_TOGGLE = 202;
constexpr int ID_MENU_EXIT = 203;

// Monochrome dark palette matching the Android app
constexpr COLORREF kBg        = RGB(14, 14, 16);
constexpr COLORREF kCard      = RGB(23, 23, 26);
constexpr COLORREF kInputBg   = RGB(17, 17, 19);
constexpr COLORREF kBtnDark   = RGB(34, 34, 38);
constexpr COLORREF kBtnDarkHi = RGB(48, 48, 54);
constexpr COLORREF kBorder    = RGB(42, 42, 48);
constexpr COLORREF kWhite     = RGB(255, 255, 255);
constexpr COLORREF kWhiteDim  = RGB(224, 224, 228);
constexpr COLORREF kMuted     = RGB(142, 142, 149);
constexpr COLORREF kDotIdle   = RGB(92, 92, 99);

std::wstring get_window_text_w(HWND h) {
    int len = GetWindowTextLengthW(h);
    if (len <= 0) return {};
    std::wstring buf(static_cast<size_t>(len), L'\0');
    GetWindowTextW(h, buf.data(), len + 1);
    return buf;
}

std::wstring format_packets(uint64_t n) {
    std::wstring raw = std::to_wstring(n);
    std::wstring out;
    int count = 0;
    for (int i = static_cast<int>(raw.size()) - 1; i >= 0; --i) {
        if (count > 0 && count % 3 == 0) out.push_back(L',');
        out.push_back(raw[static_cast<size_t>(i)]);
        ++count;
    }
    return std::wstring(out.rbegin(), out.rend());
}

} // namespace

AppWindow::AppWindow(HINSTANCE hinstance, ServerConfig config)
    : hinstance_(hinstance),
      config_(std::move(config)),
      qos_checked_(config_.enable_qos),
      autostart_checked_(config_.auto_start) {}

AppWindow::~AppWindow() {
    remove_tray_icon();
    server_.stop();
    if (font_title_) DeleteObject(font_title_);
    if (font_ui_) DeleteObject(font_ui_);
    if (font_bold_) DeleteObject(font_bold_);
    if (font_small_) DeleteObject(font_small_);
    if (font_label_) DeleteObject(font_label_);
    if (font_mono_) DeleteObject(font_mono_);
    if (bg_brush_) DeleteObject(bg_brush_);
    if (input_brush_) DeleteObject(input_brush_);
}

int AppWindow::scale_px(int logical_px) const {
    return MulDiv(logical_px, static_cast<int>(dpi_), 96);
}

RECT AppWindow::srect(int x, int y, int w, int h) const {
    RECT r;
    r.left = scale_px(x);
    r.top = scale_px(y);
    r.right = scale_px(x + w);
    r.bottom = scale_px(y + h);
    return r;
}

void AppWindow::apply_dark_titlebar() {
    // Load dwmapi dynamically so there are zero extra link dependencies
    using FnDwmSetWindowAttribute = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) return;
    auto fn = reinterpret_cast<FnDwmSetWindowAttribute>(
        reinterpret_cast<void*>(GetProcAddress(dwm, "DwmSetWindowAttribute")));
    if (fn) {
        BOOL dark = TRUE;
        constexpr DWORD kDwmUseImmersiveDarkMode = 20;
        fn(hwnd_, kDwmUseImmersiveDarkMode, &dark, sizeof(dark));
    }
    FreeLibrary(dwm);
}

bool AppWindow::create() {
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    bg_brush_ = CreateSolidBrush(kBg);
    input_brush_ = CreateSolidBrush(kInputBg);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = AppWindow::wnd_proc;
    wc.hInstance = hinstance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = bg_brush_;
    wc.lpszClassName = L"AirWaveServerWindow";
    RegisterClassExW(&wc);

    HDC screen = GetDC(nullptr);
    dpi_ = static_cast<UINT>(GetDeviceCaps(screen, LOGPIXELSX));
    ReleaseDC(nullptr, screen);
    if (dpi_ < 96) dpi_ = 96;

    const int w = scale_px(500);
    const int h = scale_px(468);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT rc = {0, 0, w, h};
    AdjustWindowRect(&rc, style, FALSE);

    hwnd_ = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"AirWave",
        style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hinstance_, this);
    if (!hwnd_) return false;

    apply_dark_titlebar();

    auto mk_font = [&](int px, int weight, const wchar_t* face) -> HFONT {
        return CreateFontW(-scale_px(px), 0, 0, 0, weight, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, face);
    };
    font_title_ = mk_font(22, FW_BOLD, L"Segoe UI");
    font_ui_    = mk_font(13, FW_NORMAL, L"Segoe UI");
    font_bold_  = mk_font(13, FW_SEMIBOLD, L"Segoe UI");
    font_small_ = mk_font(12, FW_NORMAL, L"Segoe UI");
    font_label_ = mk_font(11, FW_SEMIBOLD, L"Segoe UI");
    font_mono_  = mk_font(14, FW_SEMIBOLD, L"Consolas");

    create_controls();
    populate_devices();
    populate_ips();
    load_config_to_ui();
    switch_tab(Tab::Home);
    setup_tray_icon();

    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);

    if (config_.auto_start) {
        start_server();
    } else {
        refresh_dynamic_state();
    }

    SetTimer(hwnd_, kTimerUpdateId, 750, nullptr);
    return true;
}

int AppWindow::run() {
    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void AppWindow::create_controls() {
    auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h,
                  int id = 0, HFONT font = nullptr, DWORD ex = 0) -> HWND {
        HWND ctrl = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style,
                                    scale_px(x), scale_px(y), scale_px(w), scale_px(h),
                                    hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                    hinstance_, nullptr);
        SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : font_ui_), TRUE);
        return ctrl;
    };

    // Header primary action & tabs (always visible)
    btn_toggle_ = mk(L"BUTTON", L"Start", BS_OWNERDRAW | WS_TABSTOP, 386, 22, 92, 38, ID_BTN_TOGGLE, font_bold_);
    btn_tab_home_ = mk(L"BUTTON", L"Home", BS_OWNERDRAW, 22, 82, 68, 30, ID_TAB_HOME, font_bold_);
    btn_tab_settings_ = mk(L"BUTTON", L"Settings", BS_OWNERDRAW, 96, 82, 80, 30, ID_TAB_SETTINGS, font_bold_);

    // ---- Home Tab Controls ----
    combo_ip_ = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
                   38, 170, 326, 220, ID_COMBO_IP, font_mono_);
    SendMessageW(combo_ip_, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), scale_px(30));
    SendMessageW(combo_ip_, CB_SETITEMHEIGHT, 0, scale_px(28));

    btn_copy_ip_ = mk(L"BUTTON", L"Copy", BS_OWNERDRAW | WS_TABSTOP, 374, 170, 88, 36, ID_BTN_COPY_IP, font_bold_);
    btn_firewall_ = mk(L"BUTTON", L"Allow Firewall", BS_OWNERDRAW | WS_TABSTOP, 286, 424, 112, 28, ID_BTN_FIREWALL, font_small_);
    btn_open_log_ = mk(L"BUTTON", L"Log", BS_OWNERDRAW | WS_TABSTOP, 406, 424, 72, 28, ID_BTN_OPEN_LOG, font_small_);

    // ---- Settings Tab Controls ----
    edit_name_ = mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP | WS_BORDER,
                    38, 172, 304, 30, 0, font_ui_);
    edit_port_ = mk(L"EDIT", L"", ES_NUMBER | WS_TABSTOP | WS_BORDER,
                    354, 172, 108, 30, 0, font_ui_);
    const LPARAM edit_pad = MAKELPARAM(scale_px(8), scale_px(6));
    SendMessageW(edit_name_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, edit_pad);
    SendMessageW(edit_port_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, edit_pad);

    combo_device_ = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
                       38, 236, 336, 240, 0, font_ui_);
    SendMessageW(combo_device_, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), scale_px(26));
    SendMessageW(combo_device_, CB_SETITEMHEIGHT, 0, scale_px(26));
    btn_refresh_dev_ = mk(L"BUTTON", L"Refresh", BS_OWNERDRAW | WS_TABSTOP,
                          384, 236, 78, 32, ID_BTN_REFRESH_DEV, font_small_);

    combo_bitrate_ = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
                        38, 300, 206, 200, 0, font_ui_);
    SendMessageW(combo_bitrate_, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), scale_px(26));
    SendMessageW(combo_bitrate_, CB_SETITEMHEIGHT, 0, scale_px(26));
    SendMessageW(combo_bitrate_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"64 kbps (Light)"));
    SendMessageW(combo_bitrate_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"96 kbps (Balanced)"));
    SendMessageW(combo_bitrate_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"128 kbps (Default)"));
    SendMessageW(combo_bitrate_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"160 kbps (High)"));

    combo_redundancy_ = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
                           256, 300, 206, 200, 0, font_ui_);
    SendMessageW(combo_redundancy_, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), scale_px(26));
    SendMessageW(combo_redundancy_, CB_SETITEMHEIGHT, 0, scale_px(26));
    SendMessageW(combo_redundancy_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Off (5 GHz)"));
    SendMessageW(combo_redundancy_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Medium (1x copy)"));
    SendMessageW(combo_redundancy_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Strong (2x · 2.4 GHz)"));

    chk_qos_ = mk(L"BUTTON", L"Wi-Fi priority (QoS)", BS_OWNERDRAW | WS_TABSTOP,
                  38, 350, 186, 24, ID_CHK_QOS, font_ui_);
    chk_autostart_ = mk(L"BUTTON", L"Start on launch", BS_OWNERDRAW | WS_TABSTOP,
                        256, 350, 186, 24, ID_CHK_AUTOSTART, font_ui_);

    btn_apply_ = mk(L"BUTTON", L"Save & Apply", BS_OWNERDRAW | WS_TABSTOP,
                    322, 392, 140, 36, ID_BTN_APPLY, font_bold_);
}

void AppWindow::switch_tab(Tab tab) {
    active_tab_ = tab;
    const int show_home = (tab == Tab::Home) ? SW_SHOW : SW_HIDE;
    const int show_set  = (tab == Tab::Settings) ? SW_SHOW : SW_HIDE;

    ShowWindow(combo_ip_, show_home);
    ShowWindow(btn_copy_ip_, show_home);
    ShowWindow(btn_firewall_, show_home);
    ShowWindow(btn_open_log_, show_home);

    ShowWindow(edit_name_, show_set);
    ShowWindow(edit_port_, show_set);
    ShowWindow(combo_device_, show_set);
    ShowWindow(btn_refresh_dev_, show_set);
    ShowWindow(combo_bitrate_, show_set);
    ShowWindow(combo_redundancy_, show_set);
    ShowWindow(chk_qos_, show_set);
    ShowWindow(chk_autostart_, show_set);
    ShowWindow(btn_apply_, show_set);

    InvalidateRect(btn_tab_home_, nullptr, FALSE);
    InvalidateRect(btn_tab_settings_, nullptr, FALSE);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::populate_devices() {
    devices_ = WasapiLoopbackCapture::enumerate_devices();
    SendMessageW(combo_device_, CB_RESETCONTENT, 0, 0);
    int select_idx = 0;
    for (size_t i = 0; i < devices_.size(); ++i) {
        std::wstring wname = ServerConfig::utf8_to_wide(devices_[i].name);
        SendMessageW(combo_device_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wname.c_str()));
        if (!config_.device_id.empty() && devices_[i].id == config_.device_id) {
            select_idx = static_cast<int>(i);
        }
    }
    SendMessageW(combo_device_, CB_SETCURSEL, select_idx, 0);
}

void AppWindow::populate_ips() {
    const auto ifaces = AudioServer::get_local_interfaces();
    std::vector<std::wstring> items;
    items.reserve(ifaces.size());
    for (const auto& info : ifaces) {
        std::wstring item = ServerConfig::utf8_to_wide(info.ip) + L":" + std::to_wstring(config_.audio_port);
        if (info.is_usb) {
            item += L"  (USB)";
        }
        items.push_back(std::move(item));
    }

    const int existing_count = static_cast<int>(SendMessageW(combo_ip_, CB_GETCOUNT, 0, 0));
    bool changed = (existing_count != static_cast<int>(items.size()));
    if (!changed) {
        for (int i = 0; i < existing_count; ++i) {
            int len = static_cast<int>(SendMessageW(combo_ip_, CB_GETLBTEXTLEN, i, 0));
            std::wstring cur(static_cast<size_t>(len > 0 ? len : 0), L'\0');
            if (len > 0) {
                SendMessageW(combo_ip_, CB_GETLBTEXT, i, reinterpret_cast<LPARAM>(cur.data()));
            }
            if (cur != items[static_cast<size_t>(i)]) {
                changed = true;
                break;
            }
        }
    }
    if (!changed) return;

    SendMessageW(combo_ip_, CB_RESETCONTENT, 0, 0);
    for (const auto& item : items) {
        SendMessageW(combo_ip_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
    }
    SendMessageW(combo_ip_, CB_SETCURSEL, 0, 0);
}

void AppWindow::load_config_to_ui() {
    SetWindowTextW(edit_name_, ServerConfig::utf8_to_wide(config_.display_name).c_str());
    SetWindowTextW(edit_port_, std::to_wstring(config_.audio_port).c_str());

    int br_idx = 2;
    if (config_.bitrate_kbps <= 64) br_idx = 0;
    else if (config_.bitrate_kbps <= 96) br_idx = 1;
    else if (config_.bitrate_kbps <= 128) br_idx = 2;
    else br_idx = 3;
    SendMessageW(combo_bitrate_, CB_SETCURSEL, br_idx, 0);

    SendMessageW(combo_redundancy_, CB_SETCURSEL, config_.redundancy <= 2 ? config_.redundancy : 2, 0);
    qos_checked_ = config_.enable_qos;
    autostart_checked_ = config_.auto_start;
    InvalidateRect(chk_qos_, nullptr, FALSE);
    InvalidateRect(chk_autostart_, nullptr, FALSE);
}

void AppWindow::read_ui_to_config() {
    config_.display_name = ServerConfig::wide_to_utf8(get_window_text_w(edit_name_));
    if (config_.display_name.empty()) {
        config_.display_name = ServerConfig::get_default_hostname();
    }

    int port = _wtoi(get_window_text_w(edit_port_).c_str());
    if (port < 1024 || port > 65535) port = kDefaultAudioPort;
    config_.audio_port = static_cast<uint16_t>(port);

    int dev_idx = static_cast<int>(SendMessageW(combo_device_, CB_GETCURSEL, 0, 0));
    if (dev_idx >= 0 && static_cast<size_t>(dev_idx) < devices_.size()) {
        config_.device_id = devices_[static_cast<size_t>(dev_idx)].id;
    } else {
        config_.device_id.clear();
    }

    int br_idx = static_cast<int>(SendMessageW(combo_bitrate_, CB_GETCURSEL, 0, 0));
    static const uint16_t kBitrates[] = {64, 96, 128, 160};
    config_.bitrate_kbps = (br_idx >= 0 && br_idx < 4) ? kBitrates[br_idx] : 128;

    int red_idx = static_cast<int>(SendMessageW(combo_redundancy_, CB_GETCURSEL, 0, 0));
    config_.redundancy = static_cast<uint8_t>((red_idx >= 0 && red_idx <= 2) ? red_idx : 2);

    config_.enable_qos = qos_checked_;
    config_.auto_start = autostart_checked_;
    config_.minimize_to_tray = false;
}

void AppWindow::start_server() {
    read_ui_to_config();
    populate_ips();
    if (!server_.start(config_)) {
        const auto s = server_.get_stats();
        std::wstring msg = ServerConfig::utf8_to_wide(
            s.last_error.empty() ? "Failed to start server." : s.last_error);
        MessageBoxW(hwnd_, msg.c_str(), L"AirWave Error", MB_OK | MB_ICONERROR);
    }
    refresh_dynamic_state();
}

void AppWindow::stop_server() {
    server_.stop();
    refresh_dynamic_state();
}

void AppWindow::toggle_server() {
    if (server_.is_running()) {
        stop_server();
    } else {
        start_server();
    }
}

void AppWindow::copy_selected_address() {
    int idx = static_cast<int>(SendMessageW(combo_ip_, CB_GETCURSEL, 0, 0));
    if (idx < 0) return;
    int len = static_cast<int>(SendMessageW(combo_ip_, CB_GETLBTEXTLEN, idx, 0));
    if (len <= 0) return;
    std::wstring text(static_cast<size_t>(len), L'\0');
    SendMessageW(combo_ip_, CB_GETLBTEXT, idx, reinterpret_cast<LPARAM>(text.data()));
    const size_t sp = text.find(L' ');
    if (sp != std::wstring::npos) {
        text.resize(sp);
    }

    if (OpenClipboard(hwnd_)) {
        EmptyClipboard();
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (hmem) {
            void* p = GlobalLock(hmem);
            std::memcpy(p, text.c_str(), bytes);
            GlobalUnlock(hmem);
            SetClipboardData(CF_UNICODETEXT, hmem);
        }
        CloseClipboard();
    }
    SetWindowTextW(btn_copy_ip_, L"Copied");
    InvalidateRect(btn_copy_ip_, nullptr, FALSE);
    copied_ticks_ = 3; // Reset back to "Copy" after ~2.2 seconds
}

void AppWindow::add_firewall_rules() {
    read_ui_to_config();
    const std::wstring ports = std::to_wstring(config_.audio_port) + L"," +
                               std::to_wstring(config_.discovery_port);
    const std::wstring cmd =
        L"/c netsh advfirewall firewall delete rule name=\"AirWave Audio Server\" >nul 2>&1 & "
        L"netsh advfirewall firewall add rule name=\"AirWave Audio Server\" dir=in action=allow "
        L"protocol=UDP localport=" + ports + L" profile=any";

    HINSTANCE res = ShellExecuteW(hwnd_, L"runas", L"cmd.exe", cmd.c_str(), nullptr, SW_HIDE);
    if (reinterpret_cast<INT_PTR>(res) > 32) {
        MessageBoxW(hwnd_,
                    (L"Accept the Windows prompt to allow UDP ports " + ports +
                     L" so your phone can discover and receive audio from this PC.").c_str(),
                    L"AirWave Firewall", MB_OK | MB_ICONINFORMATION);
    }
}

void AppWindow::refresh_dynamic_state() {
    cached_stats_ = server_.get_stats();
    cached_clients_ = server_.get_clients();

    SetWindowTextW(btn_toggle_, cached_stats_.running ? L"Stop" : L"Start");
    InvalidateRect(btn_toggle_, nullptr, FALSE);

    if (copied_ticks_ > 0 && --copied_ticks_ == 0) {
        SetWindowTextW(btn_copy_ip_, L"Copy");
        InvalidateRect(btn_copy_ip_, nullptr, FALSE);
    }
    if (saved_ticks_ > 0 && --saved_ticks_ == 0) {
        settings_note_ = L"Closing this window exits AirWave.";
    }

    static int iface_ticks = 0;
    if (++iface_ticks >= 4) {
        iface_ticks = 0;
        populate_ips();
    }

    if (tray_added_) {
        swprintf_s(nid_.szTip, L"AirWave (%s, %zu device%s)",
                   cached_stats_.running ? L"Running" : L"Stopped",
                   cached_clients_.size(), cached_clients_.size() == 1 ? L"" : L"s");
        Shell_NotifyIconW(NIM_MODIFY, &nid_);
    }

    InvalidateRect(hwnd_, nullptr, FALSE);
}

void AppWindow::draw_rounded_box(HDC hdc, const RECT& r, int radius, COLORREF fill, COLORREF border) const {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ old_br = SelectObject(hdc, br);
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    const int rad = scale_px(radius);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(hdc, old_br);
    SelectObject(hdc, old_pen);
    DeleteObject(br);
    DeleteObject(pen);
}

void AppWindow::paint(HDC hdc) {
    RECT client = {};
    GetClientRect(hwnd_, &client);
    const int cw = client.right - client.left;
    const int ch = client.bottom - client.top;

    // Double-buffered offscreen paint for zero flicker
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ old_bmp = SelectObject(mem, bmp);

    FillRect(mem, &client, bg_brush_);
    SetBkMode(mem, TRANSPARENT);

    // Header title
    HGDIOBJ old_font = SelectObject(mem, font_title_);
    SetTextColor(mem, kWhite);
    RECT r_title = srect(22, 16, 340, 30);
    DrawTextW(mem, L"AirWave", -1, &r_title, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // Status dot + single clean status line
    const bool is_streaming = cached_stats_.running && cached_stats_.client_count > 0;
    const COLORREF dot_col = cached_stats_.running ? kWhite : kDotIdle;
    {
        HBRUSH dbr = CreateSolidBrush(dot_col);
        HPEN dpen = CreatePen(PS_SOLID, 1, dot_col);
        HGDIOBJ ob = SelectObject(mem, dbr);
        HGDIOBJ op = SelectObject(mem, dpen);
        Ellipse(mem, scale_px(24), scale_px(53), scale_px(31), scale_px(60));
        SelectObject(mem, ob);
        SelectObject(mem, op);
        DeleteObject(dbr);
        DeleteObject(dpen);
    }

    std::wstring status_text;
    if (!cached_stats_.running) {
        status_text = L"Stopped";
    } else if (!cached_stats_.last_error.empty()) {
        status_text = ServerConfig::utf8_to_wide(cached_stats_.last_error);
    } else if (is_streaming) {
        wchar_t buf[160];
        swprintf_s(buf, L"Streaming to %zu phone%s  ·  %.0f kbps",
                   cached_stats_.client_count,
                   cached_stats_.client_count == 1 ? L"" : L"s",
                   cached_stats_.current_kbps);
        status_text = buf;
    } else {
        status_text = L"Ready — open AirWave on your phone";
    }
    SelectObject(mem, font_ui_);
    SetTextColor(mem, cached_stats_.running ? kWhiteDim : kMuted);
    RECT r_status = srect(38, 47, 340, 20);
    DrawTextW(mem, status_text.c_str(), -1, &r_status, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    // Tab bar baseline hairline
    {
        HPEN hpen = CreatePen(PS_SOLID, 1, kBorder);
        HGDIOBJ op = SelectObject(mem, hpen);
        MoveToEx(mem, scale_px(20), scale_px(114), nullptr);
        LineTo(mem, scale_px(480), scale_px(114));
        SelectObject(mem, op);
        DeleteObject(hpen);
    }

    if (active_tab_ == Tab::Home) {
        // Card 1: Connect Your Phone
        draw_rounded_box(mem, srect(20, 130, 460, 112), 14, kCard, kBorder);
        SelectObject(mem, font_label_);
        SetTextColor(mem, kMuted);
        RECT r_c1 = srect(38, 146, 300, 18);
        DrawTextW(mem, L"CONNECT YOUR PHONE", -1, &r_c1, DT_LEFT | DT_SINGLELINE);

        SelectObject(mem, font_small_);
        SetTextColor(mem, kMuted);
        RECT r_hint = srect(38, 214, 424, 18);
        DrawTextW(mem, L"Same Wi-Fi or USB tethering finds this PC automatically.",
                  -1, &r_hint, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

        // Card 2: Connected Devices
        draw_rounded_box(mem, srect(20, 256, 460, 156), 14, kCard, kBorder);
        SelectObject(mem, font_label_);
        SetTextColor(mem, kMuted);
        RECT r_c2 = srect(38, 272, 260, 18);
        DrawTextW(mem, L"CONNECTED DEVICES", -1, &r_c2, DT_LEFT | DT_SINGLELINE);

        std::wstring cnt = std::to_wstring(cached_clients_.size());
        SetTextColor(mem, cached_clients_.empty() ? kMuted : kWhite);
        RECT r_cnt = srect(410, 272, 52, 18);
        DrawTextW(mem, cnt.c_str(), -1, &r_cnt, DT_RIGHT | DT_SINGLELINE);

        HPEN lpen = CreatePen(PS_SOLID, 1, kBorder);
        HGDIOBJ olp = SelectObject(mem, lpen);
        MoveToEx(mem, scale_px(38), scale_px(296), nullptr);
        LineTo(mem, scale_px(462), scale_px(296));
        SelectObject(mem, olp);
        DeleteObject(lpen);

        if (cached_clients_.empty()) {
            SelectObject(mem, font_ui_);
            SetTextColor(mem, kMuted);
            RECT r_empty = srect(38, 326, 424, 40);
            DrawTextW(mem, L"No phone connected yet", -1, &r_empty, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else {
            const size_t max_rows = cached_clients_.size() < 3 ? cached_clients_.size() : 3;
            for (size_t i = 0; i < max_rows; ++i) {
                const auto& c = cached_clients_[i];
                const int ry = 306 + static_cast<int>(i) * 34;

                SelectObject(mem, font_bold_);
                SetTextColor(mem, kWhite);
                RECT rn = srect(38, ry, 185, 22);
                std::wstring wname = ServerConfig::utf8_to_wide(c.name);
                if (c.is_usb) wname += L"  (USB)";
                DrawTextW(mem, wname.c_str(), -1, &rn, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                SelectObject(mem, font_small_);
                SetTextColor(mem, kMuted);
                RECT rip = srect(228, ry, 110, 22);
                std::wstring wip = ServerConfig::utf8_to_wide(c.ip);
                DrawTextW(mem, wip.c_str(), -1, &rip, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

                RECT rpkt = srect(342, ry, 120, 22);
                std::wstring wmeta = std::to_wstring(c.requested_latency_ms) + L" ms  ·  " + format_packets(c.packets_sent);
                DrawTextW(mem, wmeta.c_str(), -1, &rpkt, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
            }
        }

        // Footer audio source readout
        SelectObject(mem, font_small_);
        SetTextColor(mem, kMuted);
        std::wstring src = L"Audio: " + ServerConfig::utf8_to_wide(
            cached_stats_.active_device.empty() ? "Default System Audio" : cached_stats_.active_device);
        RECT r_src = srect(22, 428, 256, 20);
        DrawTextW(mem, src.c_str(), -1, &r_src, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    } else {
        // Settings Tab Card
        draw_rounded_box(mem, srect(20, 130, 460, 316), 14, kCard, kBorder);

        SelectObject(mem, font_label_);
        SetTextColor(mem, kMuted);
        auto draw_lbl = [&](const wchar_t* text, int x, int y, int w) {
            RECT r = srect(x, y, w, 18);
            DrawTextW(mem, text, -1, &r, DT_LEFT | DT_SINGLELINE);
        };
        draw_lbl(L"PC NAME", 38, 150, 200);
        draw_lbl(L"PORT", 354, 150, 100);
        draw_lbl(L"AUDIO SOURCE", 38, 214, 200);
        draw_lbl(L"AUDIO QUALITY", 38, 278, 200);
        draw_lbl(L"DROP PROTECTION", 256, 278, 200);

        SelectObject(mem, font_small_);
        SetTextColor(mem, saved_ticks_ > 0 ? kWhite : kMuted);
        RECT r_note = srect(38, 398, 274, 22);
        DrawTextW(mem, settings_note_.c_str(), -1, &r_note, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    SelectObject(mem, old_font);
    BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void AppWindow::draw_owner_button(const DRAWITEMSTRUCT* dis) {
    HDC hdc = dis->hDC;
    const RECT& r = dis->rcItem;
    const int id = static_cast<int>(dis->CtlID);
    const bool pressed = (dis->itemState & ODS_SELECTED) != 0;

    // Tab buttons (minimal underline style)
    if (id == ID_TAB_HOME || id == ID_TAB_SETTINGS) {
        const bool active = (id == ID_TAB_HOME && active_tab_ == Tab::Home) ||
                            (id == ID_TAB_SETTINGS && active_tab_ == Tab::Settings);
        FillRect(hdc, &r, bg_brush_);
        SetBkMode(hdc, TRANSPARENT);
        SelectObject(hdc, font_bold_);
        SetTextColor(hdc, active ? kWhite : kMuted);
        RECT tr = r;
        DrawTextW(hdc, id == ID_TAB_HOME ? L"Home" : L"Settings", -1, &tr,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (active) {
            HBRUSH ubr = CreateSolidBrush(kWhite);
            RECT line = {r.left + scale_px(10), r.bottom - scale_px(2), r.right - scale_px(10), r.bottom};
            FillRect(hdc, &line, ubr);
            DeleteObject(ubr);
        }
        return;
    }

    // Checkboxes
    if (id == ID_CHK_QOS || id == ID_CHK_AUTOSTART) {
        draw_owner_checkbox(dis);
        return;
    }

    // Primary white buttons (Start/Stop, Save & Apply) vs secondary dark buttons
    const bool is_primary = (id == ID_BTN_TOGGLE || id == ID_BTN_APPLY);
    const COLORREF parent_bg = (id == ID_BTN_TOGGLE || id == ID_BTN_FIREWALL || id == ID_BTN_OPEN_LOG) ? kBg : kCard;
    HBRUSH pbr = CreateSolidBrush(parent_bg);
    FillRect(hdc, &r, pbr);
    DeleteObject(pbr);

    COLORREF fill = is_primary ? (pressed ? kWhiteDim : kWhite) : (pressed ? kBtnDarkHi : kBtnDark);
    COLORREF border = is_primary ? fill : kBorder;
    COLORREF fg = is_primary ? kBg : kWhite;
    draw_rounded_box(hdc, r, 10, fill, border);

    wchar_t text[128] = {};
    GetWindowTextW(dis->hwndItem, text, 128);
    SetBkMode(hdc, TRANSPARENT);
    SelectObject(hdc, (is_primary || id == ID_BTN_COPY_IP) ? font_bold_ : font_small_);
    SetTextColor(hdc, fg);
    RECT tr = r;
    DrawTextW(hdc, text, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

void AppWindow::draw_owner_checkbox(const DRAWITEMSTRUCT* dis) {
    HDC hdc = dis->hDC;
    const RECT& r = dis->rcItem;
    const bool checked = (dis->CtlID == ID_CHK_QOS) ? qos_checked_ : autostart_checked_;

    HBRUSH cbr = CreateSolidBrush(kCard);
    FillRect(hdc, &r, cbr);
    DeleteObject(cbr);

    const int box_sz = scale_px(16);
    const int by = r.top + ((r.bottom - r.top) - box_sz) / 2;
    RECT box = {r.left, by, r.left + box_sz, by + box_sz};
    draw_rounded_box(hdc, box, 5, checked ? kWhite : kInputBg, checked ? kWhite : kBorder);

    if (checked) {
        HPEN pen = CreatePen(PS_SOLID, scale_px(2), kBg);
        HGDIOBJ op = SelectObject(hdc, pen);
        MoveToEx(hdc, box.left + scale_px(3), box.top + scale_px(8), nullptr);
        LineTo(hdc, box.left + scale_px(7), box.top + scale_px(12));
        LineTo(hdc, box.left + scale_px(13), box.top + scale_px(4));
        SelectObject(hdc, op);
        DeleteObject(pen);
    }

    wchar_t text[128] = {};
    GetWindowTextW(dis->hwndItem, text, 128);
    SetBkMode(hdc, TRANSPARENT);
    SelectObject(hdc, font_ui_);
    SetTextColor(hdc, kWhiteDim);
    RECT tr = {box.right + scale_px(9), r.top, r.right, r.bottom};
    DrawTextW(hdc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
}

void AppWindow::draw_owner_combo(const DRAWITEMSTRUCT* dis) {
    HDC hdc = dis->hDC;
    const RECT& r = dis->rcItem;
    const bool selected = (dis->itemState & ODS_SELECTED) != 0;
    const bool edit_face = (dis->itemState & ODS_COMBOBOXEDIT) != 0;

    COLORREF bg = selected && !edit_face ? kBtnDarkHi : kInputBg;
    HBRUSH br = CreateSolidBrush(bg);
    FillRect(hdc, &r, br);
    DeleteObject(br);

    if (dis->itemID != static_cast<UINT>(-1)) {
        int len = static_cast<int>(SendMessageW(dis->hwndItem, CB_GETLBTEXTLEN, dis->itemID, 0));
        if (len > 0) {
            std::wstring text(static_cast<size_t>(len), L'\0');
            SendMessageW(dis->hwndItem, CB_GETLBTEXT, dis->itemID, reinterpret_cast<LPARAM>(text.data()));
            SetBkMode(hdc, TRANSPARENT);
            SelectObject(hdc, (dis->CtlID == ID_COMBO_IP) ? font_mono_ : font_ui_);
            SetTextColor(hdc, kWhite);
            const int right_pad = edit_face ? scale_px(24) : scale_px(8);
            RECT tr = {r.left + scale_px(10), r.top, r.right - right_pad, r.bottom};
            DrawTextW(hdc, text.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
    }

    if (edit_face) {
        // Subtle downward chevron indicator
        const int cx = r.right - scale_px(14);
        const int cy = (r.top + r.bottom) / 2;
        HPEN pen = CreatePen(PS_SOLID, scale_px(1) > 0 ? scale_px(1) : 1, kMuted);
        HGDIOBJ op = SelectObject(hdc, pen);
        MoveToEx(hdc, cx - scale_px(4), cy - scale_px(2), nullptr);
        LineTo(hdc, cx, cy + scale_px(2));
        LineTo(hdc, cx + scale_px(4), cy - scale_px(2));
        SelectObject(hdc, op);
        DeleteObject(pen);
    }
}

void AppWindow::setup_tray_icon() {
    nid_ = {};
    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = hwnd_;
    nid_.uID = kTrayIconId;
    nid_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid_.uCallbackMessage = kTrayMsg;
    nid_.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid_.szTip, L"AirWave");
    tray_added_ = Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE;
}

void AppWindow::remove_tray_icon() {
    if (tray_added_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        tray_added_ = false;
    }
}

void AppWindow::show_tray_menu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_MENU_OPEN, L"Open AirWave");
    AppendMenuW(menu, MF_STRING, ID_MENU_TOGGLE, server_.is_running() ? L"Stop Server" : L"Start Server");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_MENU_EXIT, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
}

void AppWindow::restore_from_tray() {
    ShowWindow(hwnd_, SW_RESTORE);
    SetForegroundWindow(hwnd_);
}

LRESULT CALLBACK AppWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    AppWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<AppWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<AppWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->handle_message(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT AppWindow::handle_message(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd_, &ps);
            paint(hdc);
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
            if (!dis) break;
            if (dis->CtlType == ODT_BUTTON) {
                draw_owner_button(dis);
                return TRUE;
            }
            if (dis->CtlType == ODT_COMBOBOX) {
                draw_owner_combo(dis);
                return TRUE;
            }
            break;
        }
        case WM_MEASUREITEM: {
            auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            if (mis && mis->CtlType == ODT_COMBOBOX) {
                mis->itemHeight = static_cast<UINT>(scale_px(28));
                return TRUE;
            }
            break;
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, kWhite);
            SetBkColor(hdc, kInputBg);
            return reinterpret_cast<LRESULT>(input_brush_);
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == ID_TAB_HOME) {
                switch_tab(Tab::Home);
                return 0;
            }
            if (id == ID_TAB_SETTINGS) {
                switch_tab(Tab::Settings);
                return 0;
            }
            if (id == ID_BTN_TOGGLE || id == ID_MENU_TOGGLE) {
                toggle_server();
                return 0;
            }
            if (id == ID_BTN_COPY_IP) {
                copy_selected_address();
                return 0;
            }
            if (id == ID_BTN_FIREWALL) {
                add_firewall_rules();
                return 0;
            }
            if (id == ID_BTN_OPEN_LOG) {
                const std::wstring lp_path = ServerLogger::log_path();
                ShellExecuteW(hwnd_, L"open", L"notepad.exe", (L"\"" + lp_path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
                return 0;
            }
            if (id == ID_BTN_REFRESH_DEV) {
                populate_devices();
                populate_ips();
                return 0;
            }
            if (id == ID_CHK_QOS) {
                qos_checked_ = !qos_checked_;
                InvalidateRect(chk_qos_, nullptr, FALSE);
                return 0;
            }
            if (id == ID_CHK_AUTOSTART) {
                autostart_checked_ = !autostart_checked_;
                InvalidateRect(chk_autostart_, nullptr, FALSE);
                return 0;
            }
            if (id == ID_BTN_APPLY) {
                read_ui_to_config();
                config_.save();
                populate_ips();
                if (server_.is_running()) {
                    start_server();
                }
                settings_note_ = L"Saved & applied.";
                saved_ticks_ = 3;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (id == ID_MENU_OPEN) {
                restore_from_tray();
                return 0;
            }
            if (id == ID_MENU_EXIT) {
                DestroyWindow(hwnd_);
                return 0;
            }
            break;
        }
        case WM_TIMER:
            if (wp == kTimerUpdateId) {
                refresh_dynamic_state();
                return 0;
            }
            break;
        case kTrayMsg:
            if (lp == WM_LBUTTONDBLCLK || lp == WM_LBUTTONUP) {
                restore_from_tray();
            } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                show_tray_menu();
            }
            return 0;
        case WM_CLOSE:
            // Always exit cleanly on close (sends BYE to connected phones and removes tray icon)
            read_ui_to_config();
            config_.save();
            DestroyWindow(hwnd_);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd_, kTimerUpdateId);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace airwave
