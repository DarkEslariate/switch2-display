#pragma once

namespace s2d {

const char* logFilePath();
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

} // namespace s2d
