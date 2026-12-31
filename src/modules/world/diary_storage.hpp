// Save files: safe writing, recovery and location choice. Plain C++ so it can be tested on a PC.
#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

namespace worldwhisper::storage {
namespace fs = std::filesystem;

// Writes to a temporary file, forces it to disk, then renames it over the target.
inline bool writeFile(const fs::path& target, const std::string& text) {
    const fs::path temporary = target.string() + ".tmp";
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0660);
    if (fd < 0) return false;
    std::size_t done = 0;
    while (done < text.size()) {
        const auto n = ::write(fd, text.data() + done, text.size() - done);
        if (n <= 0) break;
        done += static_cast<std::size_t>(n);
    }
    const bool synced = done == text.size() && ::fsync(fd) == 0;
    if (::close(fd) != 0 || !synced) return false;
    std::error_code error;
    fs::rename(temporary, target, error);
    if (error) return false;
    if (const int dir = ::open(target.parent_path().c_str(), O_RDONLY); dir >= 0) {
        ::fsync(dir);  // best effort: not every Android filesystem allows it
        ::close(dir);
    }
    return true;
}

// Like writeFile, but keeps the previous copy as .prev.
inline bool save(const fs::path& target, const std::string& text) {
    std::error_code error;
    if (fs::exists(target, error)) fs::copy_file(target, target.string() + ".prev", fs::copy_options::overwrite_existing, error);
    return writeFile(target, text);
}

inline bool writable(const fs::path& directory) {
    std::error_code error;
    fs::create_directories(directory, error);
    const auto probe = directory / ".probe";
    const bool ok = writeFile(probe, "ok");
    fs::remove(probe, error);
    return ok;
}

enum class Check { Bad, Good, Newer };
enum class Status { Fresh, Loaded, Damaged, Newer };

struct Loaded {
    Status status = Status::Fresh;
    std::string text;
    fs::path from;
};

// Picks the most recently written usable copy of one world's save across all folders.
inline Loaded load(const std::vector<fs::path>& directories, const std::string& name,
                   const std::function<Check(const std::string&)>& check) {
    Loaded result;
    fs::file_time_type best{};
    for (const char* suffix : {"", ".prev"}) {
        for (const auto& directory : directories) {
            const auto path = directory / (name + suffix);
            std::error_code error;
            if (!fs::exists(path, error)) continue;
            std::ifstream input(path, std::ios::binary);
            const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
            const auto verdict = input ? check(text) : Check::Bad;
            if (verdict == Check::Newer) return {Status::Newer, {}, path};
            if (verdict == Check::Bad) {
                if (result.status == Status::Fresh) result.status = Status::Damaged;
                continue;
            }
            const auto time = fs::last_write_time(path, error);
            if (result.status != Status::Loaded || time > best) {
                best = time;
                result = {Status::Loaded, text, path};
            }
        }
    }
    return result;
}

}
