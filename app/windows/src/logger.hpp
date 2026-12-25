#pragma once

namespace s2d {

// Appends a timestamped line to %TEMP%\Switch2Display-host.log and echoes
// it to the console. Safe to call from any thread; never throws.
void log(const char* fmt, ...);

// Path of the log file (for display at startup).
const char* logFilePath();

} // namespace s2d
