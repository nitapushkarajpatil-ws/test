#include "log.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <system_error>

#include <cstdlib>

#include <fcntl.h>
#include <unistd.h>

#ifdef NEXREV_HAVE_LIBSYSTEMD
#include <systemd/sd-journal.h>
#endif

namespace fs = std::filesystem;

namespace nexrev {

namespace {

std::FILE* g_log = nullptr;
fs::path g_log_path;
std::map<std::string, std::string> g_partial;  // unfinished output line per tag

// update.log is rotated to update.log.1 once it grows past this -- at start
// and while running (the update service runs for weeks).
constexpr std::uintmax_t kMaxLogBytes = 1024 * 1024;

void open_log_file() {
    std::error_code ec;
    if (fs::exists(g_log_path, ec) && fs::file_size(g_log_path, ec) > kMaxLogBytes) {
        fs::path old = g_log_path;
        old += ".1";
        fs::rename(g_log_path, old, ec);
    }
    g_log = std::fopen(g_log_path.c_str(), "a");
    if (!g_log) {
        std::fprintf(stderr, "warning: cannot open log %s: %s\n", g_log_path.c_str(), std::strerror(errno));
        return;
    }
    ::fcntl(::fileno(g_log), F_SETFD, FD_CLOEXEC);  // not inherited by handler scripts
}

void write_log_line(const std::string& line) {
    if (!g_log) return;
    std::fprintf(g_log, "%s %s\n", utc_now().c_str(), line.c_str());
    std::fflush(g_log);
    if (std::ftell(g_log) > static_cast<long>(kMaxLogBytes)) {
        std::fclose(g_log);
        g_log = nullptr;
        open_log_file();
    }
}

}  // namespace

std::string utc_now() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

void log_open(const fs::path& file) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    g_log_path = file;
    open_log_file();
    write_log_line("---- nexrev_update started (pid " + std::to_string(::getpid()) + ") ----");
}

void say(const std::string& line) {
    std::fputs(line.c_str(), stdout);
    std::fputc('\n', stdout);
    write_log_line(line);
}

void warn(const std::string& line) {
    std::fflush(stdout);
    std::fputs(line.c_str(), stderr);
    std::fputc('\n', stderr);
    write_log_line(line);
}

void log_only(const std::string& line) { write_log_line(line); }

void log_output(const std::string& tag, const char* data, std::size_t len) {
    std::string& buf = g_partial[tag];
    buf.append(data, len);
    std::size_t pos;
    while ((pos = buf.find('\n')) != std::string::npos) {
        std::string line = buf.substr(0, pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        write_log_line(tag + " " + line);
        buf.erase(0, pos + 1);
    }
}

std::string LineContext::prefix() const {
    return "[" + component + (component.empty() ? "" : " ") + step + "#" + std::to_string(attempt) + "]";
}

void log_handler_line(const LineContext& ctx, bool is_stderr, const std::string& line) {
    const std::string text = ctx.prefix() + " " + line;
#ifdef NEXREV_HAVE_LIBSYSTEMD
    static const bool journal = std::getenv("JOURNAL_STREAM") != nullptr;
    if (journal) {
        sd_journal_send("MESSAGE=%s", text.c_str(), "PRIORITY=%d", is_stderr ? 4 : 6, "SYSLOG_IDENTIFIER=nexrev_update",
                        "NEXREV_RELEASE=%s", ctx.release.c_str(), "NEXREV_COMPONENT=%s", ctx.component.c_str(),
                        "NEXREV_STEP=%s", ctx.step.c_str(), "NEXREV_ATTEMPT=%d", ctx.attempt, nullptr);
        write_log_line(text);
        return;
    }
#endif
    std::FILE* out = is_stderr ? stderr : stdout;
    if (is_stderr) std::fflush(stdout);
    std::fputs(text.c_str(), out);
    std::fputc('\n', out);
    std::fflush(out);
    write_log_line(text);
}

void log_output_flush(const std::string& tag) {
    const auto it = g_partial.find(tag);
    if (it == g_partial.end()) return;
    if (!it->second.empty()) write_log_line(tag + " " + it->second);
    g_partial.erase(it);
}

}  // namespace nexrev
