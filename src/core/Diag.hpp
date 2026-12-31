#pragma once

#include <cstdarg>
#include <filesystem>
#include <string>

// Diagnostic logging for WorldWhisper.
//
// Every line goes to two places:
//   * a text file, worldwhisper.log, next to config.json (falls back to /sdcard/games/WorldWhisper/)
//   * Android logcat under the tag "WorldWhisper"
//
// Startup steps are always logged (a few dozen lines). Per-second render statistics are only
// written while the "Diagnostics" toggle in the mod menu is on.
namespace worldwhisper::diag {

// Opens the log file. Safe to call more than once; later calls are ignored.
void init(const std::filesystem::path& directory);

// printf-style. Adds a "[+12.345s]" timestamp and a newline.
void log(const char* format, ...) __attribute__((format(printf, 1, 2)));

// Same, but only the first time `key` is seen. Use for things that would repeat every frame.
void logOnce(const char* key, const char* format, ...) __attribute__((format(printf, 2, 3)));

// Per-second statistics are written only while this is true.
void setVerbose(bool enabled);
bool verbose();

// Absolute path of the log file, or an empty string if it could not be opened.
std::string path();

}  // namespace worldwhisper::diag
