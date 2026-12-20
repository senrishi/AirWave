#pragma once

#include "protocol.hpp"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <windows.h>
#include <shlobj.h>

namespace airwave {

struct ServerConfig {
    uint16_t audio_port = kDefaultAudioPort;
    uint16_t discovery_port = kDiscoveryPort;
    uint16_t bitrate_kbps = 128;      // 64, 96, 128, 160
    uint8_t redundancy = 2;           // 0, 1, or 2 previous Opus frames piggybacked (best for 2.4 GHz)
    bool enable_qos = true;           // Win32 qWAVE WMM Voice priority tagging
    bool auto_start = true;           // Start streaming immediately on launch
    bool minimize_to_tray = false;    // Exit on close by default (minimize stays in taskbar)
    std::string display_name;         // Defaults to Windows computer name
    std::string device_id;            // Empty = Windows default render device loopback

    static std::string get_default_hostname() {
        wchar_t buf[MAX_COMPUTERNAME_LENGTH + 1] = {};
        DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
        if (GetComputerNameW(buf, &size)) {
            int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
            if (n > 1) {
                std::string out(static_cast<size_t>(n - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, buf, -1, out.data(), n, nullptr, nullptr);
                return out;
            }
        }
        return "Windows PC";
    }

    static std::wstring get_config_path() {
        wchar_t appdata[MAX_PATH] = {};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata))) {
            std::wstring dir = std::wstring(appdata) + L"\\AirWave";
            CreateDirectoryW(dir.c_str(), nullptr);
            return dir + L"\\airwave.ini";
        }
        return L"airwave.ini";
    }

    static std::wstring utf8_to_wide(const std::string& s) {
        if (s.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
        if (n <= 0) return {};
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
        return w;
    }

    static std::string wide_to_utf8(const std::wstring& w) {
        if (w.empty()) return {};
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string s(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
        return s;
    }

    void load() {
        const std::wstring path = get_config_path();
        audio_port = static_cast<uint16_t>(GetPrivateProfileIntW(L"Server", L"AudioPort", kDefaultAudioPort, path.c_str()));
        if (audio_port < 1024) audio_port = kDefaultAudioPort;

        int br = GetPrivateProfileIntW(L"Server", L"BitrateKbps", 128, path.c_str());
        if (br != 64 && br != 96 && br != 128 && br != 160 && br != 192) br = 128;
        bitrate_kbps = static_cast<uint16_t>(br);

        int red = GetPrivateProfileIntW(L"Server", L"Redundancy", 2, path.c_str());
        if (red < 0) red = 0;
        if (red > 2) red = 2;
        redundancy = static_cast<uint8_t>(red);

        enable_qos = GetPrivateProfileIntW(L"Server", L"EnableQoS", 1, path.c_str()) != 0;
        auto_start = GetPrivateProfileIntW(L"Server", L"AutoStart", 1, path.c_str()) != 0;
        minimize_to_tray = GetPrivateProfileIntW(L"Server", L"MinimizeToTray", 0, path.c_str()) != 0;

        wchar_t name_buf[128] = {};
        GetPrivateProfileStringW(L"Server", L"DisplayName", L"", name_buf, 128, path.c_str());
        display_name = wide_to_utf8(name_buf);
        if (display_name.empty()) {
            display_name = get_default_hostname();
        }

        wchar_t dev_buf[512] = {};
        GetPrivateProfileStringW(L"Server", L"DeviceId", L"", dev_buf, 512, path.c_str());
        device_id = wide_to_utf8(dev_buf);
    }

    void save() const {
        const std::wstring path = get_config_path();
        WritePrivateProfileStringW(L"Server", L"AudioPort", std::to_wstring(audio_port).c_str(), path.c_str());
        WritePrivateProfileStringW(L"Server", L"BitrateKbps", std::to_wstring(bitrate_kbps).c_str(), path.c_str());
        WritePrivateProfileStringW(L"Server", L"Redundancy", std::to_wstring(redundancy).c_str(), path.c_str());
        WritePrivateProfileStringW(L"Server", L"EnableQoS", enable_qos ? L"1" : L"0", path.c_str());
        WritePrivateProfileStringW(L"Server", L"AutoStart", auto_start ? L"1" : L"0", path.c_str());
        WritePrivateProfileStringW(L"Server", L"MinimizeToTray", minimize_to_tray ? L"1" : L"0", path.c_str());
        WritePrivateProfileStringW(L"Server", L"DisplayName", utf8_to_wide(display_name).c_str(), path.c_str());
        WritePrivateProfileStringW(L"Server", L"DeviceId", utf8_to_wide(device_id).c_str(), path.c_str());
    }
};

} // namespace airwave
