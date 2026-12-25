#include "logger.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <string>

namespace s2d {
namespace {

std::mutex g_log_mutex;
FILE* g_log_file = nullptr;
char g_log_path[512] = {};

FILE* logFile() {
    if (g_log_file)
        return g_log_file;
    const char* dir = getenv("XDG_STATE_HOME");
    std::string path;
    if (dir && dir[0]) {
        path = std::string(dir) + "/Switch2Display-host.log";
    } else {
        const char* tmp = getenv("TMPDIR");
        if (!tmp || !tmp[0])
            tmp = "/tmp";
        path = std::string(tmp) + "/Switch2Display-host.log";
    }
    std::snprintf(g_log_path, sizeof(g_log_path), "%s", path.c_str());
    g_log_file = std::fopen(g_log_path, "a");
    return g_log_file;
}

} // namespace

const char* logFilePath() {
    std::lock_guard<std::mutex> lk(g_log_mutex);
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
            using namespace std::chrono;
            auto now = system_clock::now();
            auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
            std::time_t tt = system_clock::to_time_t(now);
            std::tm tmv = {};
            localtime_r(&tt, &tmv);
            std::fprintf(f, "[%02d:%02d:%02d.%03d] ",
                         tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
                         (int)ms.count());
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
