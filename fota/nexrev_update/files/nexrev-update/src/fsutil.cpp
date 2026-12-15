#include "fsutil.hpp"

#include "errors.hpp"
#include "sha256.hpp"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace nexrev {

namespace {

void fsync_dir(const fs::path& dir) {
    const int fd = ::open(dir.empty() ? "." : dir.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}

void write_all(int fd, const char* p, std::size_t left, const fs::path& what) {
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            throw Fatal("error: cannot write " + what.string() + ": " + std::strerror(errno));
        }
        p += n;
        left -= static_cast<std::size_t>(n);
    }
}

}  // namespace

std::string read_file(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw Fatal("error: cannot read " + path.string());
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::optional<std::string> read_file_opt(const fs::path& path) {
    std::error_code ec;
    if (!fs::exists(path, ec)) return std::nullopt;
    return read_file(path);
}

void write_file_atomic(const fs::path& path, const std::string& content, bool durable) {
    fs::path tmp = path;
    tmp += ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) throw Fatal("error: cannot write " + tmp.string() + ": " + std::strerror(errno));
    try {
        write_all(fd, content.data(), content.size(), tmp);
    } catch (...) {
        ::close(fd);
        throw;
    }
    if (durable) ::fsync(fd);
    ::close(fd);
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) throw Fatal("error: cannot replace " + path.string() + ": " + ec.message());
    if (durable) fsync_dir(path.parent_path());
}

void copy_file_atomic(const fs::path& from, const fs::path& to) {
    const int in = ::open(from.c_str(), O_RDONLY);
    if (in < 0) throw Fatal("error: cannot read " + from.string() + ": " + std::strerror(errno));
    fs::path tmp = to;
    tmp += ".tmp";
    const int out = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        ::close(in);
        throw Fatal("error: cannot write " + tmp.string() + ": " + std::strerror(errno));
    }
    std::vector<char> buf(1024 * 1024);
    try {
        for (;;) {
            const ssize_t n = ::read(in, buf.data(), buf.size());
            if (n < 0) {
                if (errno == EINTR) continue;
                throw Fatal("error: cannot read " + from.string() + ": " + std::strerror(errno));
            }
            if (n == 0) break;
            write_all(out, buf.data(), static_cast<std::size_t>(n), tmp);
        }
    } catch (...) {
        ::close(in);
        ::close(out);
        throw;
    }
    ::close(in);
    ::fsync(out);
    ::close(out);
    std::error_code ec;
    fs::rename(tmp, to, ec);
    if (ec) throw Fatal("error: cannot replace " + to.string() + ": " + ec.message());
    fsync_dir(to.parent_path());
}

std::string sha256_file(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot read " + path.string());
    Sha256 digest;
    std::vector<char> buf(1024 * 1024);
    while (f) {
        f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        if (f.gcount() > 0) digest.update(buf.data(), static_cast<std::size_t>(f.gcount()));
    }
    if (f.bad()) throw std::runtime_error("error reading " + path.string());
    return digest.hex_digest();
}

std::uintmax_t free_space(const fs::path& dir) {
    std::error_code ec;
    const fs::space_info info = fs::space(dir, ec);
    return ec ? 0 : info.available;
}

FileLock::~FileLock() {
    if (fd_ >= 0) ::close(fd_);  // closing releases the flock
}

bool FileLock::try_lock(const fs::path& path, const std::string& holder) {
    // O_CLOEXEC: handler scripts (and anything they leave running) must not
    // inherit the lock, or they would block every later run.
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0) throw Fatal("error: cannot open lock file " + path.string() + ": " + std::strerror(errno));
    if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    if (!holder.empty()) {
        // Who holds it, for the "busy" message of others. Rewritten only when
        // it differs, so the service's checks don't write flash every minute.
        const std::string line = holder + "\n";
        char buf[512];
        const ssize_t n = ::pread(fd_, buf, sizeof buf, 0);
        if (n != static_cast<ssize_t>(line.size()) || line.compare(0, line.size(), buf, static_cast<std::size_t>(n)) != 0) {
            if (::ftruncate(fd_, 0) == 0) {
                ssize_t ignored = ::pwrite(fd_, line.data(), line.size(), 0);
                (void)ignored;
            }
        }
    }
    return true;
}

std::string lock_holder(const fs::path& path) {
    const auto text = read_file_opt(path);
    if (!text) return "";
    const auto nl = text->find('\n');
    return text->substr(0, nl);
}

}  // namespace nexrev
