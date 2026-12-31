#include "Diag.hpp"

#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace worldwhisper::diag {
namespace {

std::mutex g_mutex;
std::FILE* g_file = nullptr;
std::string g_path;
bool g_verbose = false;
std::unordered_set<std::string> g_once;
const auto g_start = std::chrono::steady_clock::now();
constexpr std::uintmax_t kMaxBytes = 256 * 1024;

std::FILE* openAt(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto file = dir / "worldwhisper.log";
    // Keep one previous log so a crash on the last run is still readable.
    if (std::filesystem::exists(file, ec) && std::filesystem::file_size(file, ec) > kMaxBytes) {
        std::filesystem::rename(file, dir / "worldwhisper.old.log", ec);
    }
    std::FILE* handle = std::fopen(file.string().c_str(), "a");
    if (handle) g_path = file.string();
    return handle;
}

void write(const char* line) {
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "WorldWhisper", line);
#else
    std::fprintf(stderr, "WorldWhisper: %s\n", line);
#endif
    if (g_file) {
        std::fputs(line, g_file);
        std::fputc('\n', g_file);
        std::fflush(g_file);   // flush every line so a crash does not lose the last entries
    }
}

void vlog(const char* format, va_list args) {
    char body[1024];
    std::vsnprintf(body, sizeof(body), format, args);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    char line[1100];
    std::snprintf(line, sizeof(line), "[+%.3fs] %s", seconds, body);
    std::lock_guard lock(g_mutex);
    write(line);
}

}  // namespace

void init(const std::filesystem::path& directory) {
    {
        std::lock_guard lock(g_mutex);
        if (g_file) return;
        g_file = openAt(directory);
        if (!g_file) g_file = openAt("/sdcard/games/WorldWhisper");
        if (g_file) {
            std::fputs("\n==================== new session ====================\n", g_file);
        }
    }
    log("log file: %s", g_path.empty() ? "(could not open any location, logcat only)" : g_path.c_str());
}

void log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vlog(format, args);
    va_end(args);
}

void logOnce(const char* key, const char* format, ...) {
    {
        std::lock_guard lock(g_mutex);
        if (!g_once.insert(key).second) return;
    }
    va_list args;
    va_start(args, format);
    vlog(format, args);
    va_end(args);
}

void setVerbose(bool enabled) {
    std::lock_guard lock(g_mutex);
    g_verbose = enabled;
}

bool verbose() {
    std::lock_guard lock(g_mutex);
    return g_verbose;
}

std::string path() {
    std::lock_guard lock(g_mutex);
    return g_path;
}

}  // namespace worldwhisper::diag
