#include "live_status.hpp"

#include "fsutil.hpp"
#include "json.hpp"
#include "log.hpp"
#include "process.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <system_error>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace nexrev {

namespace {

std::string utc_in(int seconds) {
    const std::time_t t = std::time(nullptr) + seconds;
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string mmss(double s) {
    const long t = static_cast<long>(s);
    char buf[32];
    if (t >= 3600) std::snprintf(buf, sizeof buf, "%ld:%02ld:%02ld", t / 3600, (t / 60) % 60, t % 60);
    else std::snprintf(buf, sizeof buf, "%02ld:%02ld", t / 60, t % 60);
    return buf;
}

}  // namespace

LiveStatus& LiveStatus::get() {
    static LiveStatus s;
    return s;
}

void LiveStatus::set_run_dir(const fs::path& dir) {
    if (dir.empty()) {
        file_.clear();
        return;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    file_ = dir / "status.json";
    dirty_ = true;
}

void LiveStatus::service(const std::string& s) {
    if (service_ != s) dirty_ = true;
    service_ = s;
}

void LiveStatus::release(const std::string& id, std::uint64_t sequence) {
    release_id_ = id;
    sequence_ = sequence;
    dirty_ = true;
}

void LiveStatus::phase(const std::string& p) {
    phase_ = p;
    dirty_ = true;
}

void LiveStatus::clear_release() {
    release_id_.clear();
    sequence_ = 0;
    phase_.clear();
    pipeline_.clear();
    step_end();
}

void LiveStatus::step_begin(const std::string& component, const std::string& step, int attempt, int stall_s, int total_s,
                            const std::string& log_file) {
    component_ = component;
    step_ = step;
    attempt_ = attempt;
    stall_s_ = stall_s;
    total_s_ = total_s;
    step_log_ = log_file;
    step_started_at_ = utc_now();
    step_started_mono_ = mono_seconds();
    last_output_at_.clear();
    progress_ = -1;
    sub_phase_.clear();
    message_.clear();
    dirty_ = true;
}

void LiveStatus::step_end() {
    component_.clear();
    step_.clear();
    step_log_.clear();
    attempt_ = 0;
    progress_ = -1;
    sub_phase_.clear();
    dirty_ = true;
}

void LiveStatus::output_seen() {
    last_output_at_ = utc_now();
    dirty_ = true;
}

void LiveStatus::progress(int percent, const std::string& sub_phase, const std::string& msg) {
    if (percent >= 0) progress_ = percent;
    if (!sub_phase.empty()) sub_phase_ = sub_phase;
    if (!msg.empty()) message_ = msg;
    last_output_at_ = utc_now();
    dirty_ = true;
}

void LiveStatus::message(const std::string& m) {
    message_ = m;
    dirty_ = true;
}

void LiveStatus::failure(const Failure& f) {
    last_failure_ = f;
    dirty_ = true;
}

void LiveStatus::next_check_in(int seconds) {
    next_check_at_ = seconds < 0 ? "" : utc_in(seconds);
    dirty_ = true;
}

void LiveStatus::pipeline(std::vector<PipeItem> items) {
    pipeline_ = std::move(items);
    dirty_ = true;
}

void LiveStatus::label(const std::string& component, const std::string& l) {
    for (auto& p : pipeline_) {
        if (p.component == component) p.label = l;
    }
    dirty_ = true;
}

std::string LiveStatus::pipeline_line() const {
    std::string out;
    for (const auto& p : pipeline_) {
        if (!out.empty()) out += " => ";
        out += p.component;
        if (p.in_update) out += " " + (p.from.empty() ? std::string("(none)") : p.from) + "->" + p.to;
        out += " (" + p.label + ")";
    }
    return out;
}

void LiveStatus::print_pipeline(const std::string& header) {
    if (pipeline_.empty()) return;
    if (!header.empty()) say("[pipeline] " + header);
    say("[pipeline] " + pipeline_line());
    flush(true);
}

std::string LiveStatus::one_line() const {
    std::string s;
    if (!step_.empty()) {
        s = component_ + " " + step_;
        if (attempt_ > 1) s += " #" + std::to_string(attempt_);
        if (progress_ >= 0) s += " " + std::to_string(progress_) + "%";
        if (!sub_phase_.empty()) s += " " + sub_phase_;
        s += " (" + mmss(mono_seconds() - step_started_mono_) + ")";
    } else if (!phase_.empty()) {
        s = release_id_ + " " + phase_;
    } else {
        s = service_;
    }
    if (!last_failure_.empty() && step_.empty()) s += " -- last failure: " + last_failure_.code;
    return s;
}

void LiveStatus::watchdog() {
    const char* usec = std::getenv("WATCHDOG_USEC");
    if (!usec) return;
    const char* wpid = std::getenv("WATCHDOG_PID");
    if (wpid && std::atol(wpid) != static_cast<long>(::getpid())) return;
    const double period = std::atof(usec) / 1e6;
    const double now = mono_seconds();
    if (period > 0 && now - last_watchdog_mono_ >= period / 4) {
        last_watchdog_mono_ = now;
        notify("WATCHDOG=1");
    }
}

void LiveStatus::flush(bool force) {
    watchdog();
    const double now = mono_seconds();
    // While a step runs, the elapsed time changes every second.
    if (!step_.empty() && now - last_write_mono_ >= 1.0) dirty_ = true;
    if (!dirty_ || (!force && now - last_write_mono_ < 1.0)) return;
    last_write_mono_ = now;
    dirty_ = false;

    const std::string line = one_line();
    if (line != last_notified_) {
        last_notified_ = line;
        notify("STATUS=" + line);
    }
    if (file_.empty()) return;

    Json j = Json::object();
    j["updatedAt"] = utc_now();
    j["pid"] = static_cast<long long>(::getpid());
    j["service"] = service_;
    j["releaseId"] = release_id_;
    j["sequence"] = static_cast<long long>(sequence_);
    j["phase"] = phase_;
    j["component"] = component_;
    j["step"] = step_;
    j["attempt"] = attempt_;
    j["progress"] = progress_;
    j["subPhase"] = sub_phase_;
    j["message"] = message_;
    j["stepStartedAt"] = step_started_at_;
    j["lastOutputAt"] = last_output_at_;
    j["stepElapsedS"] = step_.empty() ? 0 : static_cast<long long>(now - step_started_mono_);
    j["stallTimeoutS"] = stall_s_;
    j["totalTimeoutS"] = total_s_;
    j["stepLog"] = step_log_;
    j["summary"] = line;
    j["pipeline"] = pipeline_line();
    Json items = Json::array();
    for (const auto& p : pipeline_) {
        Json it = Json::object();
        it["component"] = p.component;
        it["from"] = p.from;
        it["to"] = p.to;
        it["state"] = p.label;
        it["inUpdate"] = p.in_update;
        items.push_back(it);
    }
    j["components"] = items;
    j["lastFailure"] = last_failure_.empty() ? Json() : last_failure_.to_json();
    j["nextCheckAt"] = next_check_at_;
    try {
        write_file_atomic(file_, j.dump(2) + "\n", /*durable=*/false);
    } catch (const std::exception&) {
        // Status is best effort; never fail an update because /run is full.
    }
}

void LiveStatus::notify(const std::string& text) {
    const char* path = std::getenv("NOTIFY_SOCKET");
    if (!path || !*path) return;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::size_t len = std::strlen(path);
    if (len >= sizeof(addr.sun_path)) return;
    std::memcpy(addr.sun_path, path, len);
    socklen_t addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len);
    if (path[0] == '@') addr.sun_path[0] = '\0';  // Linux abstract namespace
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return;
    (void)::sendto(fd, text.data(), text.size(), 0, reinterpret_cast<sockaddr*>(&addr), addr_len);
    ::close(fd);
}

void LiveStatus::ready() { notify("READY=1\nSTATUS=" + one_line()); }

}  // namespace nexrev
