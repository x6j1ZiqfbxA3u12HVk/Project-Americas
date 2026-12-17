#pragma once

// Run log: every line goes to stderr and, once opened, to <root>\logs\run.log.

#include <sal.h>

#include <filesystem>
#include <string>

namespace am::rt {

void log_open(const std::filesystem::path& file);
void log_line(const std::string& line);
// Lines to the console too (on by default; americas --compile draws its own view there).
void log_console(bool on);
void logf(_Printf_format_string_ const char* format, ...);
// Seconds since the process started (its creation time): the run's timeline on the lines that tell
// the load's progress (storage, frames, the world entered).
double run_seconds();

}  // namespace am::rt
