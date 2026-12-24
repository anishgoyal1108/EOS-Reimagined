#ifndef EOSR_PLATFORM_PATHS_H
#define EOSR_PLATFORM_PATHS_H

#include <cstddef>
#include <string>

#include "common/types.h"

namespace eosr {
namespace platform {

// The outcome of a bounded file read.
enum class file_read {
    ok,          // the read succeeded and `out` holds the bytes
    missing,     // the file does not exist
    unreadable,  // it exists but could not be opened or read
    too_large    // it is larger than the cap
};

// Reads one byte more than `max_bytes` at most, to tell `too_large`; `out` is then empty.
file_read read_file_capped(const std::string& path, std::size_t max_bytes, std::string& out);

// By this system's rules: a leading '/', and on Windows also '\' or a drive with a separator.
bool path_is_absolute(const std::string& path);

// On Windows a leading slash alone is not enough, because it depends on the current drive.
bool path_is_fully_qualified(const std::string& path);

// The .so or .dll this code runs from; the working directory is never used instead.
bool loaded_module_path(std::string& out);

// Creates the file if needed. With `opened` false nothing was written, so the same data can be tried again.
bool append_file(const std::string& path, const std::string& data, bool* opened = 0);

// False if it exists, so the trace never goes on in another run's file.
bool create_new_file(const std::string& path);

bool directory_exists(const std::string& path);

u64 process_id();

// Best-effort runtime version strings for alpha manifests. `wine_version` is empty outside Wine.
bool system_versions(std::string& os_version, std::string& wine_version);

// Enough for the run id and the time stamps, without a locale.
struct utc_time {
    int year;    // e.g. 2026
    int month;   // 1-12
    int day;     // 1-31
    int hour;    // 0-23
    int minute;  // 0-59
    int second;  // 0-60 (a leap second is possible)
};

// False without a clock; `out` is then untouched.
bool utc_now(utc_time& out);

// Rename `from` to `to`, replacing an existing `to`. Returns false on failure. Used for log rotation.
bool rename_file(const std::string& from, const std::string& to);

// True if it is gone afterwards, even if it never existed.
bool remove_file(const std::string& path);

// EOSR_DATA_DIR overrides it, which gives each local copy a profile of its own. May be empty.
std::string user_data_directory();

// Without EOSR_DATA_DIR, which the caller has looked at already.
std::string default_user_data_directory();

// Create `path` and every missing parent. True when the directory exists afterwards.
bool make_directories(const std::string& path);

// Created with its permissions, so nobody else can read it even for a moment.
bool write_private_file(const std::string& path, const std::string& text);

// The system drops it when the process ends, so a crash leaves no profile locked.
class file_lock {
public:
    file_lock();
    ~file_lock();

    file_lock(const file_lock&) = delete;
    file_lock& operator=(const file_lock&) = delete;

    // False when another process already holds `path`.
    bool acquire(const std::string& path);
    void release();
    bool held() const { return held_; }

private:
    // A descriptor or a HANDLE, so this header needs none of the system's.
    i64 handle_;
    bool held_;
};

} // namespace platform
} // namespace eosr

#endif
