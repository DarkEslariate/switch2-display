#include "logger.hpp"

#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <mutex>

namespace s2d {
namespace {

std::mutex g_log_mutex;
FILE* g_log_file = nullptr;
char g_log_path[MAX_PATH] = {};

FILE* logFile() {
    if (g_log_file)
        return g_log_file;
    const char* tmp = getenv("TEMP");
    if (!tmp || !tmp[0])
        tmp = getenv("TMP");
    if (!tmp || !tmp[0])
        tmp = ".";
    std::snprintf(g_log_path, sizeof(g_log_path), "%s\\Switch2Display-host.log", tmp);
    g_log_file = std::fopen(g_log_path, "a");
    return g_log_file;
}

} // namespace

const char* logFilePath() {
    if (!g_log_path[0])
        logFile();
    return g_log_path;
}

void log(const char* fmt, ...) {
    va_list a1;
    va_start(a1, fmt);
    va_list a2;
    va_copy(a2, a1);
    {
        std::lock_guard<std::mutex> lk(g_log_mutex);
        FILE* f = logFile();
        if (f) {
            SYSTEMTIME st = {};
            GetLocalTime(&st);
            std::fprintf(f, "[%02u:%02u:%02u.%03u] ",
                         (unsigned)st.wHour, (unsigned)st.wMinute,
                         (unsigned)st.wSecond, (unsigned)st.wMilliseconds);
            std::vfprintf(f, fmt, a1);
            std::fputc('\n', f);
            std::fflush(f);
        }
    }
    va_end(a1);
    std::vprintf(fmt, a2);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    va_end(a2);
}

} // namespace s2d
