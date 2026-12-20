#pragma once

#include "audio_capture.hpp"
#include "audio_server.hpp"
#include "config.hpp"

#include <windows.h>
#include <shellapi.h>
#include <string>
#include <vector>

namespace airwave {

class AppWindow {
public:
    AppWindow(HINSTANCE hinstance, ServerConfig config);
    ~AppWindow();

    bool create();
    int run();

private:
    enum class Tab { Home, Settings };

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle_message(UINT msg, WPARAM wp, LPARAM lp);

    void apply_dark_titlebar();
    void create_controls();
    void switch_tab(Tab tab);
    void populate_devices();
    void populate_ips();
    void load_config_to_ui();
    void read_ui_to_config();
    void toggle_server();
    void start_server();
    void stop_server();
    void refresh_dynamic_state();
    void copy_selected_address();
    void add_firewall_rules();
    void setup_tray_icon();
    void remove_tray_icon();
    void show_tray_menu();
    void restore_from_tray();

    void paint(HDC hdc);
    void draw_owner_button(const DRAWITEMSTRUCT* dis);
    void draw_owner_combo(const DRAWITEMSTRUCT* dis);
    void draw_owner_checkbox(const DRAWITEMSTRUCT* dis);
    void draw_rounded_box(HDC hdc, const RECT& r, int radius, COLORREF fill, COLORREF border) const;
    int scale_px(int logical_px) const;
    RECT srect(int x, int y, int w, int h) const;

    HINSTANCE hinstance_;
    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;
    Tab active_tab_ = Tab::Home;

    HFONT font_title_ = nullptr;
    HFONT font_ui_ = nullptr;
    HFONT font_bold_ = nullptr;
    HFONT font_small_ = nullptr;
    HFONT font_label_ = nullptr;
    HFONT font_mono_ = nullptr;
    HBRUSH bg_brush_ = nullptr;
    HBRUSH input_brush_ = nullptr;

    ServerConfig config_;
    AudioServer server_;
    std::vector<AudioDeviceInfo> devices_;
    ServerStats cached_stats_{};
    std::vector<ConnectedClientView> cached_clients_;

    int copied_ticks_ = 0;
    int saved_ticks_ = 0;
    std::wstring settings_note_ = L"Closing this window exits AirWave.";

    // Shared header + tab controls
    HWND btn_toggle_ = nullptr;
    HWND btn_tab_home_ = nullptr;
    HWND btn_tab_settings_ = nullptr;

    // Home tab controls
    HWND combo_ip_ = nullptr;
    HWND btn_copy_ip_ = nullptr;
    HWND btn_firewall_ = nullptr;
    HWND btn_open_log_ = nullptr;

    // Settings tab controls
    HWND edit_name_ = nullptr;
    HWND edit_port_ = nullptr;
    HWND combo_device_ = nullptr;
    HWND btn_refresh_dev_ = nullptr;
    HWND combo_bitrate_ = nullptr;
    HWND combo_redundancy_ = nullptr;
    HWND chk_qos_ = nullptr;
    HWND chk_autostart_ = nullptr;
    HWND btn_apply_ = nullptr;

    NOTIFYICONDATAW nid_{};
    bool tray_added_ = false;
    bool qos_checked_ = true;
    bool autostart_checked_ = true;
};

} // namespace airwave
