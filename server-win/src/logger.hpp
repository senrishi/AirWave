#pragma once

#include "config.hpp"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <windows.h>

namespace airwave {

// Lightweight file logger writing %APPDATA%\AirWave\airwave_server.log (caps at 256 KB).
class ServerLogger {
public:
    static std::wstring log_path() {
        return ServerConfig::get_config_path().substr(0, ServerConfig::get_config_path().find_last_of(L'\\'))
               + L"\\airwave_server.log";
    }

    static void log(const char* fmt, ...) {
        static std::mutex mtx;
        std::lock_guard<std::mutex> lock(mtx);

        const std::wstring path = log_path();
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        const bool truncate = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) &&
                              fad.nFileSizeLow > 256 * 1024;

        FILE* fp = _wfopen(path.c_str(), truncate ? L"w" : L"a");
        if (!fp) return;

        SYSTEMTIME st = {};
        GetLocalTime(&st);
        std::fprintf(fp, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

        va_list args;
        va_start(args, fmt);
        std::vfprintf(fp, fmt, args);
        va_end(args);

        std::fputc('\n', fp);
        std::fclose(fp);
    }
};

} // namespace airwave
