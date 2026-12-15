#pragma once
// File helpers. Everything the updater persists (state.json, last_update.json,
// rollback images) is written atomically: <file>.tmp + fsync + rename + fsync
// of the directory, so a power cut leaves either the old or the new file,
// never a truncated one.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace nexrev {

std::string read_file(const std::filesystem::path& path);                  // throws Fatal
std::optional<std::string> read_file_opt(const std::filesystem::path& path);  // nullopt if missing
// durable=false: skip the fsyncs (files on tmpfs, e.g. /run/nexrev/status.json).
void write_file_atomic(const std::filesystem::path& path, const std::string& content, bool durable = true);  // throws Fatal
void copy_file_atomic(const std::filesystem::path& from, const std::filesystem::path& to);  // throws Fatal

// Hex SHA-256 of a file; throws std::runtime_error if it can't be read.
std::string sha256_file(const std::filesystem::path& path);

// Bytes available to us on the filesystem holding `dir` (0 if unknown).
std::uintmax_t free_space(const std::filesystem::path& dir);

// Exclusive, non-blocking lock (flock). Used for the two single-instance
// rules (see docs/README.md, "Single instance"):
//   <state_dir>/lock         one operation at a time (any command, or one
//                            check of the service)
//   <state_dir>/daemon.lock  one update service, held for its whole lifetime
// flock() locks are released by the kernel when the process ends in any way
// (exit, crash, kill -9, power loss), so a lock can never be left stale --
// unlike a PID file or a POSIX named semaphore.
class FileLock {
public:
    FileLock() = default;
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    ~FileLock();
    // holder: written into the file (e.g. "pid 1234: nexrev_update --daemon")
    // so a refused process can say who is busy.
    bool try_lock(const std::filesystem::path& path, const std::string& holder = "");

private:
    int fd_ = -1;
};

// The holder text of a lock file ("" if none). Only meaningful while locked.
std::string lock_holder(const std::filesystem::path& path);

}  // namespace nexrev
