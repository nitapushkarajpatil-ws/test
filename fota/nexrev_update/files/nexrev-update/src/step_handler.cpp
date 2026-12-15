// ============================================================================
//  STEP HANDLER INTERFACE -- see step_handler.hpp and docs/HANDLERS.md.
//
//  Every handler script the updater ever runs is started from run_script()
//  below. To see exactly what a script receives for a step, read the matching
//  wrapper (get_version, install, ...) further down.
// ============================================================================

#include "step_handler.hpp"

#include "fsutil.hpp"
#include "json.hpp"
#include "live_status.hpp"
#include "log.hpp"
#include "process.hpp"
#include "util.hpp"

#include <algorithm>
#include <cstdio>
#include <csignal>
#include <cstring>
#include <system_error>

#include <fcntl.h>

namespace fs = std::filesystem;

namespace nexrev {

namespace {

// Default per-step TOTAL timeouts, seconds. Override with "timeouts" in the
// config (or a handler's "capabilities"). When a step runs past it, it is
// stopped (SIGTERM, then SIGKILL to its process group) and counts as failed.
const std::map<std::string, int> kDefaultTimeouts = {
    {"get_version", 30},   // must be quick: called after apply and after the reboot
    {"capabilities", 30},
    {"check", 300},
    {"install", 900},      // e.g. 1.7 MB over UART/SMP
    {"abort", 60},
    {"apply", 600},        // MCU reset + waiting for it to come back
    {"rollback", 900},     // may reflash a full image (modem)
    {"commit", 60},
    {"health_check", 60},  // one attempt; retried until health_check_timeout_s
};

// Default STALL timeouts: the longest a step may go without printing a line
// or writing to the progress fd. "Slow but alive" is never stopped by these.
const std::map<std::string, int> kDefaultStallTimeouts = {
    {"get_version", 60}, {"capabilities", 30}, {"check", 120}, {"install", 120}, {"apply", 180},
    {"rollback", 180},   {"commit", 60},       {"abort", 60},
};

const char* const kRequiredToRead[] = {"get_version"};
const char* const kRequiredToUpdate[] = {"get_version", "install", "apply", "rollback", "commit"};

// Environment variable names allow only [A-Za-z0-9_]; other characters in a
// prop name (e.g. '-' or ',' in device tree names) become '_'.
std::string env_name(const std::string& prop) {
    std::string out;
    for (char c : prop) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        out += ok ? c : '_';
    }
    return out;
}

std::string last_line(const std::string& text) {
    const std::string s = strip(text);
    const auto nl = s.rfind('\n');
    return nl == std::string::npos ? s : strip(s.substr(nl + 1));
}

std::string fmt_seconds(double s) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1fs", s);
    return buf;
}

std::string signal_name(int sig) {
    switch (sig) {
        case SIGTERM: return "SIGTERM";
        case SIGKILL: return "SIGKILL";
        case SIGINT: return "SIGINT";
        case SIGSEGV: return "SIGSEGV";
        case SIGABRT: return "SIGABRT";
        default: return "signal " + std::to_string(sig);
    }
}

// The per-step log file: every line prefixed with the monotonic offset since
// the step started and the wall-clock time.
class StepLog {
public:
    StepLog(const fs::path& file) : path_(file), t0_(mono_seconds()) {
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        f_ = std::fopen(file.c_str(), "w");
        if (f_) ::fcntl(::fileno(f_), F_SETFD, FD_CLOEXEC);
    }
    ~StepLog() {
        if (f_) std::fclose(f_);
    }
    void line(const char* kind, const std::string& text) {
        if (!f_) return;
        std::fprintf(f_, "+%9.3f %s [%s] %s\n", mono_seconds() - t0_, utc_now().c_str(), kind, text.c_str());
        std::fflush(f_);
    }
    std::string path() const { return f_ ? path_.string() : ""; }

private:
    fs::path path_;
    double t0_;
    std::FILE* f_ = nullptr;
};

// Progress channel (fd 3), one message per line:
//   PROGRESS <0-100> [text]   PHASE <name> [text]   INFO <text>   HEARTBEAT
// Returns false for unknown / malformed lines (ignored, step log only).
bool parse_progress(const std::string& raw, int& pct, std::string& sub_phase, std::string& msg, bool& heartbeat) {
    const std::string line = strip(raw);
    const auto sp = line.find(' ');
    const std::string verb = line.substr(0, sp);
    const std::string rest = sp == std::string::npos ? "" : strip(line.substr(sp + 1));
    heartbeat = false;
    if (verb == "HEARTBEAT") {
        heartbeat = true;
        return true;
    }
    if (verb == "INFO" && !rest.empty()) {
        msg = rest;
        return true;
    }
    if (verb == "PHASE" && !rest.empty()) {
        const auto s2 = rest.find(' ');
        sub_phase = rest.substr(0, s2);
        if (s2 != std::string::npos) msg = strip(rest.substr(s2 + 1));
        return true;
    }
    if (verb == "PROGRESS" && !rest.empty()) {
        const auto s2 = rest.find(' ');
        const std::string num = rest.substr(0, s2);
        if (num.empty() || num.size() > 3 || num.find_first_not_of("0123456789") != std::string::npos) return false;
        pct = std::min(100, std::stoi(num));
        if (s2 != std::string::npos) msg = strip(rest.substr(s2 + 1));
        return true;
    }
    return false;
}

std::string sanitize(const std::string& s) {
    std::string out = s.empty() ? "_manual" : s;
    for (char& c : out) {
        if (c == '/' || c == '\0') c = '_';
    }
    return is_safe_name(out) ? out : "_release";
}

}  // namespace

// ------------------------------------------------------------ capabilities

std::string Capabilities::to_json_text() const {
    if (!known) return "";
    Json j = Json::object();
    j["contract"] = contract;
    j["rollback"] = rollback;
    j["progress"] = progress;
    j["check"] = check;
    Json t = Json::object();
    for (const auto& [k, v] : timeouts) t[k] = v;
    j["timeouts"] = t;
    Json st = Json::object();
    for (const auto& [k, v] : stall_timeouts) st[k] = v;
    j["stallTimeouts"] = st;
    return j.dump();
}

Capabilities Capabilities::from_json_text(const std::string& text) {
    Capabilities c;
    if (strip(text).empty()) return c;
    Json j;
    try {
        j = Json::parse(text);
    } catch (const JsonError&) {
        return c;
    }
    if (!j.is_object()) return c;
    c.known = true;
    if (const Json* v = j.find("contract"); v && v->is_number()) c.contract = static_cast<int>(v->as_number());
    if (const Json* v = j.find("rollback"); v && v->is_string()) {
        const std::string r = v->as_string();
        if (r == "full" || r == "before_apply_only" || r == "none") c.rollback = r;
    }
    if (const Json* v = j.find("progress"); v && v->is_bool()) c.progress = v->as_bool();
    if (const Json* v = j.find("check"); v && v->is_bool()) c.check = v->as_bool();
    for (auto [key, map] : {std::pair<const char*, std::map<std::string, int>*>{"timeouts", &c.timeouts},
                            {"stallTimeouts", &c.stall_timeouts}}) {
        const Json* t = j.find(key);
        if (!t || !t->is_object()) continue;
        for (const auto& k : t->keys()) {
            const Json* n = t->find(k);
            if (n && n->is_number() && n->as_number() > 0 && n->as_number() <= 86400) (*map)[k] = static_cast<int>(n->as_number());
        }
    }
    return c;
}

// ------------------------------------------------------------ StepHandlers

StepHandlers::StepHandlers(const Config& cfg, const Paths& paths, Props props)
    : cfg_(cfg),
      handler_dir_(cfg.handler_dir),
      scripts_root_(paths.handler_scripts),
      scratch_root_(paths.handler_state),
      logs_root_(paths.logs),
      props_(std::move(props)) {}

int StepHandlers::timeout_for(const std::string& handler, const std::string& step) const {
    if (const auto it = cfg_.timeouts.find(step); it != cfg_.timeouts.end() && it->second > 0) return it->second;
    if (const auto c = caps_.find(handler); c != caps_.end()) {
        if (const auto it = c->second.timeouts.find(step); it != c->second.timeouts.end()) return it->second;
    }
    const auto it = kDefaultTimeouts.find(step);
    return it != kDefaultTimeouts.end() ? it->second : 60;
}

int StepHandlers::stall_timeout_for(const std::string& handler, const std::string& step) const {
    if (const auto it = cfg_.stall_timeouts.find(step); it != cfg_.stall_timeouts.end()) return it->second;  // 0 = off
    if (const auto c = caps_.find(handler); c != caps_.end()) {
        if (const auto it = c->second.stall_timeouts.find(step); it != c->second.stall_timeouts.end()) return it->second;
    }
    const auto it = kDefaultStallTimeouts.find(step);
    return it != kDefaultStallTimeouts.end() ? it->second : 0;
}

const Capabilities& StepHandlers::capabilities(const std::string& handler) const {
    static const Capabilities kDefaults;
    const auto it = caps_.find(handler);
    return it != caps_.end() ? it->second : kDefaults;
}

fs::path StepHandlers::handler_path(const std::string& handler) const { return handler_dir_ / handler; }

fs::path StepHandlers::downloaded_script(const std::string& handler, const std::string& sha256) const {
    return scripts_root_ / handler / (sha256 + ".sh");
}

fs::path StepHandlers::cached_script(const std::string& handler) const { return scripts_root_ / handler / "current.sh"; }

void StepHandlers::cache_script(const std::string& handler, const fs::path& script) const {
    const fs::path dest = cached_script(handler);
    if (fs::absolute(script) == fs::absolute(dest)) return;
    copy_file_atomic(script, dest);
}

void StepHandlers::prune_scripts(const std::string& handler, const std::vector<std::string>& keep) const {
    std::error_code ec;
    const fs::path dir = scripts_root_ / handler;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path p = it->path();
        if (p.filename() == "current.sh") continue;
        if (std::find(keep.begin(), keep.end(), p.string()) != keep.end()) continue;
        std::error_code rm_ec;
        fs::remove(p, rm_ec);
    }
}

// A handler is either one script for all steps, <handler>/handler.sh, run as
// "handler.sh <step> <component> [args...]", or one <step>.sh per step.
// handler.sh wins when both exist. A handler with neither in <handler_dir>
// falls back to the script cached from the last committed manifest.
fs::path StepHandlers::single_script(const std::string& handler) const {
    std::error_code ec;
    const fs::path p = handler_path(handler) / kSingleScript;
    if (fs::is_regular_file(p, ec)) return p;
    if (fs::is_regular_file(handler_path(handler) / "get_version.sh", ec)) return fs::path();
    const fs::path cached = cached_script(handler);
    return fs::is_regular_file(cached, ec) ? cached : fs::path();
}

std::vector<std::string> StepHandlers::missing_scripts(const std::string& handler, bool for_update) const {
    std::vector<std::string> missing;
    std::error_code ec;
    if (!single_script(handler).empty()) return missing;  // handler.sh handles every step
    auto check = [&](const char* step) {
        const fs::path script = handler_path(handler) / (std::string(step) + ".sh");
        if (!fs::is_regular_file(script, ec)) missing.push_back(script.string());
    };
    if (for_update) {
        for (const char* step : kRequiredToUpdate) check(step);
    } else {
        for (const char* step : kRequiredToRead) check(step);
    }
    return missing;
}

bool StepHandlers::has_check(const HandlerTarget& t) const {
    if (capabilities(t.handler).check) return true;
    if (!t.script.empty() || !single_script(t.handler).empty()) return false;
    std::error_code ec;
    return fs::is_regular_file(handler_path(t.handler) / "check.sh", ec);
}

// Environment every script gets (in addition to the updater's own):
//   NEXREV_COMPONENT, NEXREV_HANDLER, NEXREV_VERSION_FROM, NEXREV_VERSION_TO,
//   NEXREV_RELEASE_ID, NEXREV_STATE_DIR (the handler's own scratch directory,
//   persistent across reboots), NEXREV_PROP_<key> for every device prop,
//   NEXREV_STEP, NEXREV_ATTEMPT, NEXREV_PROGRESS_FD=3 (progress channel),
//   NEXREV_DEBUG=1 when "debug_handlers" is on.
std::vector<std::string> StepHandlers::environment(const HandlerTarget* t, const std::string& release_id) const {
    std::vector<std::string> env;
    env.push_back("NEXREV_RELEASE_ID=" + release_id);
    for (const auto& [key, value] : props_) env.push_back("NEXREV_PROP_" + env_name(key) + "=" + value);
    if (cfg_.debug_handlers) env.push_back("NEXREV_DEBUG=1");
    if (t) {
        const fs::path scratch = scratch_root_ / t->handler;
        std::error_code ec;
        fs::create_directories(scratch, ec);
        env.push_back("NEXREV_COMPONENT=" + t->component);
        env.push_back("NEXREV_HANDLER=" + t->handler);
        env.push_back("NEXREV_VERSION_FROM=" + t->from_version);
        env.push_back("NEXREV_VERSION_TO=" + t->to_version);
        env.push_back("NEXREV_STATE_DIR=" + scratch.string());
        env.push_back("NEXREV_ATTEMPT=" + std::to_string(t->attempt));
    }
    return env;
}

// The system()-like call:
//   /bin/sh <handler_dir>/<handler>/handler.sh <step> <component> <args...>   or
//   /bin/sh <handler_dir>/<handler>/<step>.sh <component> <args...>
// Returns the script's exit code in StepResult::return_code, classified in
// StepResult::failure when it failed.
//   capture_stdout=true  (get_version, capabilities): stdout is the return
//                        value -- captured, and also logged.
StepResult StepHandlers::run_script(const HandlerTarget& t, const std::string& step,
                                    const std::vector<std::string>& args, bool capture_stdout,
                                    std::string* stdout_text) {
    (void)capture_stdout;  // stdout is always logged; stdout_text receives it when wanted
    StepResult result;
    result.started_at = utc_now();
    const fs::path single = t.script.empty() ? single_script(t.handler) : fs::path(t.script);
    const fs::path script = single.empty() ? handler_path(t.handler) / (step + ".sh") : single;
    // How the script is named in error messages.
    const std::string name = single.empty() ? step + ".sh" : std::string(kSingleScript) + " " + step;
    auto finish_missing = [&](const std::string& why) {
        result.missing_script = true;
        result.return_code = 127;
        result.detail = why;
        StepEnd end;
        end.missing = true;
        result.failure = classify_step(step, end);
        result.failure.component = t.component;
        result.failure.step = step;
        result.failure.attempt = t.attempt;
        result.failure.message = why;
        result.ended_at = utc_now();
        return result;
    };
    std::error_code ec;
    if (!fs::is_regular_file(script, ec)) return finish_missing("script not found: " + script.string());

    // SV-2: a downloaded handler lives on writable storage -- re-check it
    // right before running it. A changed script is never executed.
    std::string script_sha;
    try {
        script_sha = sha256_file(script);
    } catch (const std::exception& e) {
        return finish_missing(std::string("cannot read ") + script.string() + ": " + e.what());
    }
    if (!t.script.empty() && !t.script_sha256.empty() && script_sha != t.script_sha256) {
        result.script_changed = true;
        result.return_code = -1;
        result.detail = "handler script " + script.string() + " changed on disk (sha256 " + script_sha + ", expected " +
                        t.script_sha256 + ") -- not executed";
        result.failure = make_failure(FailureClass::Transient, "HANDLER_CHANGED", result.detail, t.component, step, t.attempt);
        result.ended_at = utc_now();
        warn("[" + t.component + " " + step + "] " + result.detail);
        return result;
    }

    std::vector<std::string> argv = {"/bin/sh", script.string()};
    if (!single.empty()) argv.push_back(step);
    argv.push_back(t.component);
    argv.insert(argv.end(), args.begin(), args.end());

    const int total_s = timeout_for(t.handler, step);
    const int stall_s = stall_timeout_for(t.handler, step);
    const fs::path log_path = logs_root_ / sanitize(t.release_id) /
                              (t.component + "." + step + "." + std::to_string(t.attempt) + ".log");
    StepLog slog(log_path);
    result.log_file = slog.path();

    ProcessOptions opts;
    opts.extra_env = environment(&t, t.release_id);
    opts.extra_env.push_back("NEXREV_STEP=" + step);
    opts.extra_env.push_back("NEXREV_PROGRESS_FD=3");
    if (!result.log_file.empty()) opts.extra_env.push_back("NEXREV_STEP_LOG=" + result.log_file);
    opts.progress_fd = true;
    opts.timeout_seconds = total_s;
    opts.stall_timeout_seconds = stall_s;
    opts.kill_grace_seconds = cfg_.kill_grace_s;

    // Step log header: what ran, which script exactly, with what environment.
    slog.line("info", "command: " + join(argv, " "));
    slog.line("info", "script: " + script.string() + " sha256 " + script_sha);
    for (const auto& e : opts.extra_env) {
        if (starts_with(e, "NEXREV_")) slog.line("env", e);
    }
    slog.line("info", "limits: total " + std::to_string(total_s) + "s, stall " +
                          (stall_s > 0 ? std::to_string(stall_s) + "s" : std::string("off")) + ", kill grace " +
                          std::to_string(cfg_.kill_grace_s) + "s");

    LineContext ctx{t.release_id, t.component, step, t.attempt};
    log_only(ctx.prefix() + " run: " + join(argv, " ") + (result.log_file.empty() ? "" : "  (log " + result.log_file + ")"));
    LiveStatus& live = LiveStatus::get();
    live.step_begin(t.component, step, t.attempt, stall_s, total_s, result.log_file);
    live.flush(true);

    int last_reported_pct = -100;
    std::string last_phase;
    opts.on_line = [&](Stream s, const std::string& line) {
        if (s == Stream::Progress) {
            int pct = -1;
            bool heartbeat = false;
            std::string sub, msg;
            if (!parse_progress(line, pct, sub, msg, heartbeat)) {
                slog.line("prg?", line);  // unknown / malformed: ignored
                return;
            }
            slog.line("prg", line);
            live.progress(pct, sub, msg);
            // Into the journal only what is worth reading there: phases,
            // INFO, and progress in 10 % steps.
            const bool phase_changed = !sub.empty() && sub != last_phase;
            if (phase_changed) last_phase = sub;
            const bool pct_step = pct >= 0 && (pct >= last_reported_pct + 10 || pct == 100);
            if (pct_step) last_reported_pct = pct;
            if (!heartbeat && (phase_changed || pct_step || starts_with(strip(line), "INFO"))) {
                log_handler_line(ctx, false, "progress: " + strip(line));
            }
            return;
        }
        const bool is_err = s == Stream::Err;
        slog.line(is_err ? "err" : "out", line);
        live.output_seen();
        log_handler_line(ctx, is_err, line);
    };
    opts.on_tick = [&]() { live.tick(); };

    ProcessResult pr;
    try {
        pr = run_process(argv, opts);
    } catch (const std::exception& e) {
        live.step_end();
        return finish_missing(name + " could not be started: " + e.what());
    }
    live.step_end();

    result.return_code = pr.returncode;
    result.timed_out = pr.timed_out;
    result.stalled = pr.stalled;
    result.kill_signal = pr.kill_signal;
    result.duration_s = pr.duration_s;
    result.ended_at = utc_now();
    if (stdout_text) *stdout_text = pr.out;

    if (pr.timed_out || pr.stalled) {
        const std::string why = pr.stalled ? "no output or progress for " + std::to_string(stall_s) + "s (stall timeout)"
                                           : "total timeout of " + std::to_string(total_s) + "s";
        result.detail = name + " stopped after " + fmt_seconds(pr.duration_s) + ": " + why + ", ended by " +
                        signal_name(pr.kill_signal);
    } else if (pr.returncode != 0) {
        const std::string why = last_line(pr.err);
        result.detail = name + " exited with " +
                        (pr.returncode < 0 ? signal_name(-pr.returncode) : std::to_string(pr.returncode)) +
                        (why.empty() ? "" : ": " + why);
    }
    if (pr.leftovers_killed) {
        slog.line("info", "processes of the step were still running after it exited -- stopped (handler bug: HC-6)");
        warn(ctx.prefix() + " left processes running after it exited -- stopped them");
    }
    // abort: 3 = nothing to undo -> success.
    const bool ok = result.ok() || (step == "abort" && pr.returncode == kNotSupported && !pr.timed_out && !pr.stalled);
    if (!ok) {
        StepEnd end;
        end.exit_code = pr.returncode;
        end.timed_out = pr.timed_out;
        end.stalled = pr.stalled;
        result.failure = classify_step(step, end);
        result.failure.component = t.component;
        result.failure.step = step;
        result.failure.attempt = t.attempt;
        result.failure.message = result.detail;
    }
    // Step log footer: how it ended and how long it took.
    std::string end_line = "end: ";
    if (pr.timed_out || pr.stalled) {
        end_line += std::string(pr.stalled ? "STEP_STALLED" : "STEP_TIMEOUT") + ", killed by " + signal_name(pr.kill_signal);
    } else if (pr.returncode < 0) {
        end_line += "died from " + signal_name(-pr.returncode);
    } else {
        end_line += "exit " + std::to_string(pr.returncode);
    }
    end_line += ", duration " + fmt_seconds(pr.duration_s);
    if (!ok) end_line += ", " + result.failure.summary();
    slog.line("info", end_line);
    log_only(ctx.prefix() + " " + end_line);
    if (!ok) result.return_code = result.return_code == 0 ? -1 : result.return_code;
    else if (step == "abort") result.return_code = 0;
    return result;
}

// ---------------------------------------------------------------- the steps

// capabilities                                         (contract v2, optional)
//   One JSON object on stdout, exit 0. Any failure (unknown step: v1 handler)
//   simply means "v1, all defaults".
Capabilities StepHandlers::query_capabilities(const HandlerTarget& t) {
    std::error_code ec;
    const bool per_step = t.script.empty() && single_script(t.handler).empty();
    if (per_step && !fs::is_regular_file(handler_path(t.handler) / "capabilities.sh", ec)) {
        caps_[t.handler] = Capabilities{};
        return caps_[t.handler];
    }
    HandlerTarget q = t;
    q.attempt = 1;
    std::string out;
    const StepResult r = run_script(q, "capabilities", {}, true, &out);
    Capabilities c = r.ok() ? Capabilities::from_json_text(out) : Capabilities{};
    caps_[t.handler] = c;
    return c;
}

// get_version.sh <component>
//   Print the installed version on stdout (one line, nothing else), or an
//   empty line if nothing is installed. Exit 0. Must be fast and read-only.
StepResult StepHandlers::get_version(const HandlerTarget& t, std::string& version) {
    std::string out;
    StepResult r = run_script(t, "get_version", {}, true, &out);
    if (!r.ok()) return r;
    version = strip(out);
    if (version.find('\n') != std::string::npos) {
        r.return_code = kExSoftware;
        r.detail = "get_version.sh printed more than one line: " + quote(version);
        r.failure = make_failure(FailureClass::ReleaseFatal, "HANDLER_BUG", r.detail, t.component, "get_version", t.attempt);
    }
    return r;
}

// check.sh <component> <file> <sha256>                         (contract v2)
//   Validate everything possible WITHOUT changing the target: tools present,
//   target reachable, image readable, version inside the image ==
//   NEXREV_VERSION_TO. Exit codes as for every step (65 = image rejected).
StepResult StepHandlers::check(const HandlerTarget& t, const fs::path& file, const std::string& sha256) {
    return run_script(t, "check", {file.string(), sha256}, false, nullptr);
}

// install.sh <component> <file> <sha256>
//   Copy the verified image into place (MCUboot secondary slot, inactive A/B
//   slot, ...) WITHOUT activating it. The device keeps running the old version.
//   Must be safe to run again (retries, power loss).
StepResult StepHandlers::install(const HandlerTarget& t, const fs::path& file, const std::string& sha256) {
    return run_script(t, "install", {file.string(), sha256}, false, nullptr);
}

// abort.sh <component>                                         (optional)
//   Throw away what install.sh staged. Must also succeed if nothing was staged.
//   A missing abort.sh, or exit code 3, means "nothing to undo".
StepResult StepHandlers::abort(const HandlerTarget& t) {
    StepResult r = run_script(t, "abort", {}, false, nullptr);
    if (r.missing_script && t.script.empty() && single_script(t.handler).empty()) {
        r = StepResult{};  // no abort.sh: nothing to undo
    }
    return r;
}

// apply.sh <component>
//   Activate the staged image: MCUboot test swap + MCU reset, modem flash,
//   A/B boot slot switch... Must NOT reboot the i.MX93 itself. For a
//   rebootRequired component it only prepares the next boot.
//   Exit 75 ONLY if the target was not changed (then it is retried).
StepResult StepHandlers::apply(const HandlerTarget& t) { return run_script(t, "apply", {}, false, nullptr); }

// rollback.sh <component>
//   Return the component to NEXREV_VERSION_FROM, from the handler's own backup
//   (A/B slot, kept previous image, ...). Must be safe to run more than once, and also if apply never ran or only
//   half-ran. Exit 80 if it is impossible (e.g. MCUboot downgrade prevention).
StepResult StepHandlers::rollback(const HandlerTarget& t) { return run_script(t, "rollback", {}, false, nullptr); }

// commit.sh <component>
//   Make the new version permanent (MCUboot confirm, clear bootcount, ...).
//   Must be safe to run more than once.
StepResult StepHandlers::commit(const HandlerTarget& t) { return run_script(t, "commit", {}, false, nullptr); }

// The health check script: /bin/sh <script>, exit 0 = healthy. Gets
// NEXREV_RELEASE_ID, NEXREV_COMPONENTS (space separated) and NEXREV_PROP_*.
StepResult StepHandlers::health_check(const fs::path& script, int timeout_s, const std::string& release_id,
                                      const std::vector<std::string>& components, int attempt) {
    StepResult result;
    result.started_at = utc_now();
    std::error_code ec;
    if (!fs::is_regular_file(script, ec)) {
        result.missing_script = true;
        result.return_code = 127;
        result.detail = "health check script not found: " + script.string();
        result.failure = make_failure(FailureClass::ReleaseFatal, "HEALTH_FAILED", result.detail, "", "health_check", attempt);
        return result;
    }
    const fs::path log_path = logs_root_ / sanitize(release_id) / ("health_check." + std::to_string(attempt) + ".log");
    StepLog slog(log_path);
    result.log_file = slog.path();
    LineContext ctx{release_id, "", "health_check", attempt};
    ProcessOptions opts;
    opts.extra_env = environment(nullptr, release_id);
    opts.extra_env.push_back("NEXREV_COMPONENTS=" + join(components, " "));
    opts.timeout_seconds = timeout_s;
    opts.kill_grace_seconds = cfg_.kill_grace_s;
    slog.line("info", "command: /bin/sh " + script.string());
    LiveStatus& live = LiveStatus::get();
    live.step_begin("", "health_check", attempt, 0, timeout_s, result.log_file);
    opts.on_line = [&](Stream s, const std::string& line) {
        if (s == Stream::Progress) return;
        slog.line(s == Stream::Err ? "err" : "out", line);
        live.output_seen();
        log_handler_line(ctx, s == Stream::Err, line);
    };
    opts.on_tick = [&]() { live.tick(); };
    ProcessResult pr;
    try {
        pr = run_process({"/bin/sh", script.string()}, opts);
    } catch (const std::exception& e) {
        live.step_end();
        result.return_code = -1;
        result.detail = std::string("health check could not be started: ") + e.what();
        result.failure = make_failure(FailureClass::ReleaseFatal, "HEALTH_FAILED", result.detail, "", "health_check", attempt);
        return result;
    }
    live.step_end();
    result.return_code = pr.returncode;
    result.timed_out = pr.timed_out;
    result.duration_s = pr.duration_s;
    result.kill_signal = pr.kill_signal;
    result.ended_at = utc_now();
    if (pr.timed_out) {
        result.detail = "health check timed out after " + std::to_string(timeout_s) + "s";
    } else if (pr.returncode != 0) {
        const std::string why = last_line(pr.err);
        result.detail = "health check exited with " + std::to_string(pr.returncode) + (why.empty() ? "" : ": " + why);
    }
    if (!result.ok()) {
        result.failure = make_failure(FailureClass::ReleaseFatal, "HEALTH_FAILED", result.detail, "", "health_check", attempt);
    }
    slog.line("info", "end: " + (pr.timed_out ? std::string("timeout") : "exit " + std::to_string(pr.returncode)) +
                          ", duration " + fmt_seconds(pr.duration_s));
    return result;
}

// -------------------------------------------------------------- log pruning

void StepHandlers::prune_logs(const std::string& current_release) const {
    std::error_code ec;
    struct Dir {
        fs::path path;
        fs::file_time_type mtime;
        std::uintmax_t bytes = 0;
    };
    std::vector<Dir> dirs;
    const std::string current = sanitize(current_release);
    for (fs::directory_iterator it(logs_root_, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec) || it->path().filename() == current) continue;
        Dir d{it->path(), fs::last_write_time(it->path(), ec), 0};
        for (fs::recursive_directory_iterator f(it->path(), ec), fe; !ec && f != fe; f.increment(ec)) {
            if (f->is_regular_file(ec)) d.bytes += f->file_size(ec);
        }
        dirs.push_back(d);
    }
    std::sort(dirs.begin(), dirs.end(), [](const Dir& a, const Dir& b) { return a.mtime > b.mtime; });  // newest first
    const std::uintmax_t cap = static_cast<std::uintmax_t>(cfg_.step_logs_max_total_mib) * 1024 * 1024;
    std::uintmax_t total = 0;
    // The current release counts too.
    for (fs::recursive_directory_iterator f(logs_root_ / current, ec), fe; !ec && f != fe; f.increment(ec)) {
        if (f->is_regular_file(ec)) total += f->file_size(ec);
    }
    std::size_t kept = 1;  // the current release
    for (const auto& d : dirs) {
        if (kept < static_cast<std::size_t>(cfg_.step_logs_keep_releases) && total + d.bytes <= cap) {
            ++kept;
            total += d.bytes;
            continue;
        }
        std::error_code rm;
        fs::remove_all(d.path, rm);
    }
}

}  // namespace nexrev
