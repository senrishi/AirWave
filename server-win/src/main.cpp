#include "app_window.hpp"
#include "audio_server.hpp"
#include "config.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <string>
#include <windows.h>

namespace {
std::atomic<bool> g_cli_running{true};

BOOL WINAPI console_ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_CLOSE_EVENT || type == CTRL_BREAK_EVENT) {
        g_cli_running.store(false, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}

int run_cli(int argc, wchar_t** argv, airwave::ServerConfig config) {
    // Attach parent console or allocate a new one since subsystem is WINDOWS
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
        AllocConsole();
    }
    FILE* fp = nullptr;
    freopen_s(&fp, "CONOUT$", "w", stdout);
    freopen_s(&fp, "CONOUT$", "w", stderr);

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"--port" && i + 1 < argc) {
            config.audio_port = static_cast<uint16_t>(_wtoi(argv[++i]));
        } else if (arg == L"--bitrate" && i + 1 < argc) {
            config.bitrate_kbps = static_cast<uint16_t>(_wtoi(argv[++i]));
        } else if (arg == L"--redundancy" && i + 1 < argc) {
            int r = _wtoi(argv[++i]);
            config.redundancy = static_cast<uint8_t>(r < 0 ? 0 : (r > 2 ? 2 : r));
        } else if (arg == L"--no-qos") {
            config.enable_qos = false;
        } else if (arg == L"--name" && i + 1 < argc) {
            config.display_name = airwave::ServerConfig::wide_to_utf8(argv[++i]);
        }
    }

    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    airwave::AudioServer server;
    if (!server.start(config)) {
        std::fprintf(stderr, "Error: %s\n", server.get_stats().last_error.c_str());
        return 1;
    }

    std::printf("AirWave Audio Server (CLI mode)\n");
    std::printf("  Name      : %s\n", config.display_name.c_str());
    std::printf("  Audio Port: %u (Discovery: %u)\n", config.audio_port, config.discovery_port);
    std::printf("  Opus      : 48 kHz stereo, 5 ms, %u kbps, redundancy=%u\n",
                config.bitrate_kbps, config.redundancy);
    std::printf("  LAN IPs   :");
    for (const auto& ip : airwave::AudioServer::get_local_ipv4_addresses()) {
        std::printf(" %s:%u", ip.c_str(), config.audio_port);
    }
    std::printf("\nPress Ctrl+C to stop.\n");

    while (g_cli_running.load(std::memory_order_acquire)) {
        Sleep(1000);
    }
    server.stop();
    std::printf("Server stopped.\n");
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int) {
    airwave::ServerConfig config;
    config.load();

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool cli_mode = false;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            if (wcscmp(argv[i], L"--cli") == 0) {
                cli_mode = true;
                break;
            }
        }
    }

    int rc = 0;
    if (cli_mode) {
        rc = run_cli(argc, argv, config);
    } else {
        HANDLE instance_mutex = CreateMutexW(nullptr, TRUE, L"Local\\AirWaveAudioServer_SingleInstance");
        if (instance_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            HWND existing = FindWindowW(L"AirWaveServerWindow", nullptr);
            if (existing) {
                ShowWindow(existing, SW_RESTORE);
                SetForegroundWindow(existing);
            }
            CloseHandle(instance_mutex);
            if (argv) LocalFree(argv);
            return 0;
        }
        airwave::AppWindow window(hInstance, config);
        if (!window.create()) {
            rc = 1;
        } else {
            rc = window.run();
        }
        if (instance_mutex) CloseHandle(instance_mutex);
    }

    if (argv) LocalFree(argv);
    return rc;
}
