// The update state machine -- see docs/STATE_MACHINE.md. Sections there are
// referenced here as [SM-n].
//
// Rules that hold everywhere in this file:
//   * state.json is saved BEFORE each handler step (write-ahead) and after it,
//     so an interrupted run can always be finished or undone by --boot-check.
//   * The update list is all-or-nothing: any failure before COMMITTING undoes
//     every component, in reverse order -- except a component that can't be
//     rolled back once applied (irreversible): it is applied LAST, after
//     everything else is applied, (rebooted,) verified and health-checked
//     [SM-5b]; a failure after that point is PARTIAL_IRREVERSIBLE.
//   * Once COMMITTING has started, the only way is forward.
//   * Every failure is classified (failure.hpp); only the class decides:
//     TRANSIENT -> retry the step in place with backoff, then undo WITHOUT
//     marking the release failed (verified downloads are kept for the next
//     attempt); RELEASE_FATAL -> undo, mark failed; DEVICE_FATAL ->
//     RECOVERY_FAILED.

#include "updater.hpp"

#include "errors.hpp"
#include "fsutil.hpp"
#include "http.hpp"
#include "installed.hpp"
#include "telemetry.hpp"
#include "json.hpp"
#include "log.hpp"
#include "process.hpp"
#include "release_history.hpp"
#include "sha256.hpp"
#include "signature.hpp"
#include "util.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <ctime>
#include <random>
#include <set>
#include <system_error>
#include <thread>

#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace nexrev {

namespace {

volatile std::sig_atomic_t g_interrupted = 0;

constexpr std::uint64_t kMaxManifestBytes = 1024 * 1024;
constexpr std::uint64_t kMaxSignatureBytes = 4096;
constexpr std::uint64_t kSpaceMarginBytes = 4 * 1024 * 1024;

std::pair<std::string, std::string> split_manifest_url(const std::string& url) {
    if (ends_with(url, ".json")) return {url, url.substr(0, url.rfind('/') + 1)};
    const std::string base = ends_with(url, "/") ? url : url + "/";
    return {base + "manifest.json", base};
}

bool file_matches(const fs::path& file, std::uint64_t size, const std::string& sha256) {
    std::error_code ec;
    if (!fs::is_regular_file(file, ec) || fs::file_size(file, ec) != size) return false;
    if (sha256.empty()) return true;  // size only (space estimate)
    try {
        return sha256_file(file) == sha256;
    } catch (const std::exception&) {
        return false;
    }
}

// Size and sha256 of a downloaded file (always both, R10/R11). Returns
// an empty failure if it matches; SIZE_MISMATCH / HASH_MISMATCH otherwise
// (their class is decided by the caller: publish window).
Failure verify_file(const fs::path& file, std::uint64_t size, const std::string& sha256, const std::string& component) {
    std::error_code ec;
    const auto actual_size = fs::file_size(file, ec);
    if (ec) return make_failure(FailureClass::Transient, "NO_SPACE", "cannot read " + file.string(), component, "download");
    if (actual_size != size) {
        return make_failure(FailureClass::ReleaseFatal, "SIZE_MISMATCH",
                            "size mismatch for " + file.filename().string() + ": manifest says " + std::to_string(size) +
                                " bytes, got " + std::to_string(actual_size),
                            component, "download");
    }
    std::string actual;
    try {
        actual = sha256_file(file);
    } catch (const std::exception& e) {
        return make_failure(FailureClass::Transient, "NO_SPACE", e.what(), component, "download");
    }
    if (actual != sha256) {
        return make_failure(FailureClass::ReleaseFatal, "HASH_MISMATCH",
                            "sha256 mismatch for " + file.filename().string() + ": manifest says " + sha256 + ", got " + actual,
                            component, "download");
    }
    return Failure{};
}

// Development switch "skip_verify_components" (debug builds only, empty by default).
bool skip_verify(const Config& cfg, const std::string& component) {
#ifdef NEXREV_DEBUG_BUILD
    return std::find(cfg.skip_verify_components.begin(), cfg.skip_verify_components.end(), component) !=
           cfg.skip_verify_components.end();
#else
    (void)cfg;
    (void)component;
    return false;
#endif
}

bool is_window_code(const std::string& code) {
    return code == "HASH_MISMATCH" || code == "SIZE_MISMATCH" || code == "FILE_NOT_FOUND" || code == "MANIFEST_INVALID" ||
           code == "SIGNATURE_INVALID";
}

std::string mb(std::uint64_t bytes) { return std::to_string((bytes + 1024 * 1024 - 1) / (1024 * 1024)) + " MiB"; }

std::mt19937& rng() {
    static std::mt19937 r(std::random_device{}());
    return r;
}

// +/- 20 % random spread (FC-5), at least 1 s.
int jittered(double seconds) {
    std::uniform_real_distribution<double> d(0.8, 1.2);
    return std::max(1, static_cast<int>(std::lround(seconds * d(rng()))));
}

// Sleeps up to `seconds`, waking early on SIGTERM/SIGINT. False if
// interrupted. Keeps the live status and the systemd watchdog fed.
bool sleep_interruptible(int seconds) {
    for (int i = 0; i < seconds * 10; ++i) {
        if (interrupted()) return false;
        if (i % 10 == 0) LiveStatus::get().tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return !interrupted();
}

std::string verb(const std::string& step) {
    if (step == "install") return "INSTALLING";
    if (step == "apply") return "APPLYING";
    if (step == "commit") return "COMMITTING";
    if (step == "rollback") return "ROLLBACK";
    if (step == "abort") return "ABORTING";
    if (step == "get_version") return "VERIFYING";
    if (step == "check") return "CHECKING";
    return step;
}

std::string fmt_s(double s) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1fs", s);
    return buf;
}

long long unix_now() { return static_cast<long long>(std::time(nullptr)); }

bool exists_quiet(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p, ec);
}

// R7: one line per step with a fixed prefix, so the steps stand out from the
// pipeline and handler output.
//   [OTA-STEP] <component> | <step> | <result> (<duration>)
void ota_step(const std::string& component, const std::string& step, const std::string& result, double secs = -1) {
    say("[OTA-STEP] " + (component.empty() ? std::string("release") : component) + " | " + step + " | " + result +
        (secs >= 0 ? " (" + fmt_s(secs) + ")" : ""));
}

// The name a handler step is logged under (R7): get_version during an update
// verifies the new version.
std::string step_label(const std::string& step) { return step == "get_version" ? "verify_version" : step; }

}  // namespace

bool interrupted() { return g_interrupted != 0; }

extern "C" void nexrev_on_signal(int) { g_interrupted = 1; }

Updater::Updater(const Config& config, const Props& props, StepHandlers& handlers)
    : cfg_(config), props_(props), h_(handlers), paths_(config.state_dir) {}

void Updater::ota_state(const std::string& name, const std::string& detail) {
    say("[OTA-STATE] " + name + (detail.empty() ? "" : ": " + detail));
}

// The runbook's state names for the saved phases (D27).
const char* Updater::ota_state_name(Phase phase) {
    switch (phase) {
        case Phase::Staging:
        case Phase::Activating:
        case Phase::ActivatingIrreversible: return "INSTALLING";
        case Phase::AwaitingReboot: return "REBOOT_PENDING";
        case Phase::AwaitingCommit:
        case Phase::Committing: return "INSTALLED";
        case Phase::RollingBack: return "ROLLING_BACK";
        case Phase::RecoveryFailed: return "RECOVERY_FAILED";
    }
    return "?";
}

// ------------------------------------------------------------------ helpers

HandlerTarget Updater::target(const State& st, const CompState& cs, int attempt) const {
    HandlerTarget t;
    t.component = cs.component;
    t.handler = cs.handler;
    t.from_version = cs.from_version;
    t.to_version = cs.to_version;
    t.release_id = st.release_id;
    t.script = cs.handler_script;
    t.script_sha256 = cs.handler_sha256;
    t.attempt = attempt;
    return t;
}

// Write-ahead: record the step that is about to run (and its attempt), before running it.
void Updater::begin_step(State& st, const CompState& cs, const std::string& step, int attempt) {
    st.current_component = cs.component;
    st.current_step = step;
    st.current_attempt = attempt;
    save_state(paths_.state_file, st);
}

void Updater::end_step(State& st) {
    st.current_component.clear();
    st.current_step.clear();
    st.current_attempt = 0;
}

void Updater::write_last_update(const State& st, const std::string& result) {
    Json raw = Json::object();
    raw["releaseId"] = st.release_id;
    raw["sequence"] = static_cast<long long>(st.sequence);
    raw["result"] = result;  // committed | rolled_back | recovery_failed | partial_irreversible
    raw["reason"] = st.reason;
    raw["failure"] = st.last_failure.empty() ? Json() : st.last_failure.to_json();
    raw["startedAt"] = st.started_at;
    raw["finishedAt"] = utc_now();
    Json comps = Json::array();
    for (const auto& cs : st.components) {
        Json c = Json::object();
        c["component"] = cs.component;
        c["fromVersion"] = cs.from_version;
        c["toVersion"] = cs.to_version;
        c["status"] = cs.kept_new ? "kept_new" : status_name(cs.status);
        if (cs.irreversible) c["irreversible"] = true;
        if (!cs.last_error.empty()) c["lastError"] = cs.last_error;
        comps.push_back(c);
    }
    raw["components"] = comps;
    // Every step run: start, end, duration, attempt, result (EX-3).
    Json steps = Json::array();
    for (const auto& t : st.timings) {
        Json e = Json::object();
        e["component"] = t.component;
        e["step"] = t.step;
        e["attempt"] = t.attempt;
        e["startedAt"] = t.started_at;
        e["endedAt"] = t.ended_at;
        e["durationS"] = std::round(t.duration_s * 10) / 10;
        e["exitCode"] = t.exit_code;
        e["outcome"] = t.result;  // "ok" or the failure code
        steps.push_back(e);
    }
    raw["steps"] = steps;
    // D23: the last release looked at, whatever came of it.
    Json seen = Json::object();
    seen["releaseId"] = st.release_id;
    seen["sequence"] = static_cast<long long>(st.sequence);
    seen["result"] = result;
    seen["at"] = utc_now();
    raw["lastSeen"] = seen;
    try {
        write_file_atomic(paths_.last_update, raw.dump(2) + "\n");
    } catch (const Fatal& e) {
        warn(std::string("warning: ") + e.what());
    }
}

// ------------------------------------------------- installed versions (R5)
// <state_dir>/installed.json (installed.hpp). Decides what needs an update;
// the handlers' get_version only verifies an update in progress.

InstalledVersions Updater::installed() const {
    InstalledVersions iv = load_installed(paths_.installed, cfg_.versions_dir, paths_.last_update);
    // D19: recorded before sequences were kept -- take it from the cached
    // manifest of that release, if that is the one cached.
    if (iv.sequence == 0 && !iv.release_id.empty()) {
        if (const auto text = read_file_opt(paths_.manifest)) {
            try {
                const Manifest m = parse_manifest(*text, paths_.manifest.string());
                if (m.release_id == iv.release_id) iv.sequence = m.sequence;
            } catch (const Fatal&) {
            }
        }
    }
    return iv;
}

std::string Updater::release_label(const std::string& id, std::uint64_t sequence) {
    if (id.empty()) return "(none recorded)";
    return id + ", sequence " + (sequence ? std::to_string(sequence) : std::string("unknown"));
}

// D23: the last release looked at (also when nothing was installed), kept
// in last_update.json next to the result of the last real update.
void Updater::record_seen(const std::string& release_id, std::uint64_t sequence, const std::string& result) {
    Json raw = Json::object();
    if (const auto text = read_file_opt(paths_.last_update)) {
        try {
            raw = Json::parse(*text);
        } catch (const JsonError&) {
        }
        if (!raw.is_object()) raw = Json::object();
    }
    Json seen = Json::object();
    seen["releaseId"] = release_id;
    seen["sequence"] = static_cast<long long>(sequence);
    seen["result"] = result;
    seen["at"] = utc_now();
    raw["lastSeen"] = seen;
    try {
        write_file_atomic(paths_.last_update, raw.dump(2) + "\n");
    } catch (const Fatal& e) {
        warn(std::string("warning: ") + e.what());
    }
}

std::optional<std::string> Updater::recorded_version(const std::string& component) const {
    const InstalledVersions iv = installed();
    const auto it = iv.components.find(component);
    if (it == iv.components.end()) return std::nullopt;
    return it->second;
}

std::map<std::string, std::string> Updater::recorded_versions() const { return installed().components; }

// A component verified on its new version, or rolled back to its old one
// ("" = no version known: removed from the list).
void Updater::record_installed(const std::string& component, const std::string& version) {
    InstalledVersions iv = installed();
    const auto it = iv.components.find(component);
    if (version.empty() ? it == iv.components.end() : (it != iv.components.end() && it->second == version)) return;
    if (version.empty()) iv.components.erase(component);
    else iv.components[component] = version;
    try {
        save_installed(paths_.installed, iv);
        say("[" + component + "] installed version " + (version.empty() ? std::string("(none)") : quote(version)) +
            " recorded in " + paths_.installed.string());
        reportInstalledVersions(iv);
    } catch (const Fatal& e) {
        warn("WARNING: could not record the installed version of " + component + ": " + e.what() +
             " -- the next manifest may update it again");
    }
}

// A whole release committed.
void Updater::record_release(const std::string& release_id, std::uint64_t sequence) {
    InstalledVersions iv = installed();
    if (iv.release_id == release_id && iv.sequence == sequence) return;
    iv.release_id = release_id;
    iv.sequence = sequence;
    try {
        save_installed(paths_.installed, iv);
        reportInstalledVersions(iv);
    } catch (const Fatal& e) {
        warn("WARNING: could not record the release in " + paths_.installed.string() + ": " + e.what());
    }
}

// ------------------------------------------------- R12 summary

OtaResult::Component Updater::skipped_entry(const std::string& name, const std::string& note) {
    // "already at X" (D27); "no change X" in a state.json of an older build.
    for (const std::string prefix : {"already at ", "no change "}) {
        if (note.rfind(prefix, 0) == 0) {
            const std::string v = note.substr(prefix.size());
            return {name, v, v, "skipped", "no change"};
        }
    }
    return {name, "", "", "skipped", note};
}

OtaResult Updater::summary_from_state(const State& st) const {
    OtaResult r;
    r.from_release = st.from_release;
    r.to_release = st.release_id;
    for (const auto& cs : st.components) {
        std::string result;
        if (cs.kept_new) {
            result = "updated (irreversible)";
        } else {
            switch (cs.status) {
                case CompStatus::Committed: result = "updated"; break;
                case CompStatus::RolledBack: result = "rolled back"; break;
                case CompStatus::Aborted: result = "aborted"; break;
                case CompStatus::Activated: result = "applied, not committed"; break;
                case CompStatus::Staged: result = "staged, not applied"; break;
                case CompStatus::Pending: result = "not started"; break;
            }
        }
        // The component whose step failed (not a user abort).
        if (!st.last_failure.empty() && st.last_failure.component == cs.component && st.last_failure.code != "ABORTED_BY_USER" &&
            cs.status != CompStatus::Committed && !cs.kept_new) {
            result = "failed (" + result + ")";
        }
        r.components.push_back({cs.component, cs.from_version, cs.to_version, result, cs.last_error});
    }
    for (const auto& [name, note] : st.others) r.components.push_back(skipped_entry(name, note));
    if (st.started_unix > 0) r.duration_s = static_cast<double>(unix_now() - st.started_unix);
    return r;
}

void Updater::print_summary(OtaResult& r, const std::string& result) {
    r.result = result;
    r.installed = installed();
    if (r.duration_s <= 0 && session_t0_ > 0) r.duration_s = mono_seconds() - session_t0_;
    std::size_t w = 9;
    for (const auto& c : r.components) w = std::max(w, c.name.size());
    auto pad = [](std::string s, std::size_t n) {
        if (s.size() < n) s.append(n - s.size(), ' ');
        return s;
    };
    say();
    say("===== OTA SUMMARY =====");
    say("release : " + (r.from_release.empty() ? std::string("(none recorded)") : r.from_release) + " → " + r.to_release);
    say("result  : " + result);
    say(pad("component", w + 2) + pad("from", 14) + pad("to", 14) + "result");
    for (const auto& c : r.components) {
        const bool skipped_other = c.result == "skipped" && c.note != "no change";
        say(pad(c.name, w + 2) + pad(c.from_version.empty() ? "-" : c.from_version, 14) +
            pad(c.to_version.empty() ? "-" : c.to_version, 14) + c.result + (skipped_other ? " (" + c.note + ")" : ""));
    }
    say("installed: " + describe_installed(r.installed) + " (releaseId " +
        (r.installed.release_id.empty() ? std::string("(none recorded)") : r.installed.release_id) + ")");
    const long long secs = std::llround(r.duration_s);
    say("duration: " + (secs >= 60 ? std::to_string(secs / 60) + " min " : std::string()) + std::to_string(secs % 60) + " s");
    say("=======================");
    reportOtaResult(r);
}

// ------------------------------------------------- R13 abort, R1 replay

bool Updater::abort_requested() const {
    std::error_code ec;
    return fs::exists(paths_.abort_flag, ec);
}

void Updater::clear_abort() {
    std::error_code ec;
    if (fs::remove(paths_.abort_flag, ec)) say("abort flag " + paths_.abort_flag.string() + " cleared");
}

Failure Updater::abort_failure(const std::string& where) const {
    return make_failure(FailureClass::Transient, "ABORTED_BY_USER", "aborted by the user (" + paths_.abort_flag.string() +
                                                                        ") during " + where);
}

bool Updater::allow_replay() const {
#ifdef NEXREV_DEBUG_BUILD
    return cfg_.allow_manifest_replay;
#else
    return false;
#endif
}

// ------------------------------------------------- R4 user confirmation

namespace {
std::string read_user_input(const fs::path& file) {
    const auto text = read_file_opt(file);
    if (!text) return "";
    std::string v = strip(*text);
    std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return v;
}
}  // namespace

// After the reboot of an update: may it go on (verify, health check, commit,
// irreversible components)? <state_dir>/user_input:
//   missing / empty / disabled  go on (disabled: no more pauses this session)
//   enabled (or continue)       pause: the file is set to "waiting"
//   while paused: continue / enabled -> go on; disabled -> go on, no more
//   pauses; waiting (or anything else) -> stay paused, at most
//   user_input_timeout_s, then go on.
bool Updater::user_gate(State& st) {
    if (st.user_pauses_off) return true;
    const fs::path& file = paths_.user_input;
    const std::string v = read_user_input(file);
    const long long now = unix_now();
    if (!st.user_paused) {
        if (v.empty() || v == "disabled") {
            if (v == "disabled") {
                st.user_pauses_off = true;
                save_state(paths_.state_file, st);
            }
            return true;
        }
        if (v != "enabled" && v != "continue" && v != "waiting") {
            warn("user_input " + quote(v) + " is not enabled / waiting / continue / disabled -- treated as \"waiting\"");
        }
        try {
            write_file_atomic(file, "waiting\n");
        } catch (const Fatal& e) {
            warn(std::string("warning: ") + e.what());
        }
        st.user_paused = true;
        st.user_wait_since = now;
        save_state(paths_.state_file, st);
        say("=== PAUSED after the reboot: waiting for " + file.string() + " (write continue, enabled or disabled; "
            "continues by itself after " + std::to_string(cfg_.user_input_timeout_s / 60) + " min) ===");
        return false;
    }
    if (v == "continue" || v == "enabled" || v == "disabled") {
        say("user_input " + quote(v) + ": continuing the update" + (v == "disabled" ? " (no more pauses this session)" : ""));
        if (v == "disabled") st.user_pauses_off = true;
        st.user_paused = false;
        st.user_wait_since = 0;
        save_state(paths_.state_file, st);
        return true;
    }
    if (st.user_wait_since == 0) st.user_wait_since = now;
    if (now - st.user_wait_since >= cfg_.user_input_timeout_s) {
        say("user_input: no answer after " + std::to_string(cfg_.user_input_timeout_s / 60) + " min: continuing");
        st.user_paused = false;
        st.user_wait_since = 0;
        save_state(paths_.state_file, st);
        return true;
    }
    return false;
}

void Updater::clean_downloads() {
    std::error_code ec;
    fs::remove_all(paths_.downloads, ec);
}

// Verified images of an earlier (TRANSIENT-failed) attempt are kept for the
// next one; anything not needed by this plan goes.
void Updater::prune_downloads(const std::vector<Planned>& plan) {
    std::set<std::string> keep = {"incoming"};
    for (const auto& p : plan) {
        keep.insert(p.comp->file_name);
        keep.insert(p.comp->file_name + ".part");
        keep.insert(p.comp->file_name + ".part.etag");
    }
    std::error_code ec;
    for (fs::directory_iterator it(paths_.downloads, ec), end; !ec && it != end; it.increment(ec)) {
        if (keep.count(it->path().filename().string())) continue;
        std::error_code rm;
        fs::remove_all(it->path(), rm);
    }
}

void Updater::print_state(const State& st) {
    say("  release   : " + st.release_id + " (sequence " + std::to_string(st.sequence) + ", started " + st.started_at +
        ", updated " + st.updated_at + ")");
    say("  phase     : " + std::string(phase_name(st.phase)) +
        (st.user_paused ? "  -- PAUSED: waiting for " + paths_.user_input.string() + " (since " +
                              std::to_string((unix_now() - st.user_wait_since) / 60) + " min)"
                        : ""));
    if (!st.reason.empty()) say("  reason    : " + st.reason);
    if (!st.last_failure.empty()) say("  failure   : " + st.last_failure.summary());
    if (!st.current_step.empty()) {
        say("  in step   : " + st.current_step + " " + st.current_component + " attempt " +
            std::to_string(st.current_attempt) + " (interrupted?)");
    }
    for (const auto& cs : st.components) {
        say("  " + cs.component + ": " + (cs.kept_new ? std::string("KEPT NEW (irreversible)") : status_name(cs.status)) +
            "  " + quote(cs.from_version) + " -> " + quote(cs.to_version) + " via " + cs.handler +
            (cs.reboot_required ? "  [rebootRequired]" : "") + (cs.irreversible ? "  [irreversible: applied last]" : "") +
            (cs.last_error.empty() ? "" : "\n      last error: " + cs.last_error));
    }
}

// ------------------------------------------------------------- pipeline

std::string Updater::comp_label(const CompState& cs) const {
    if (cs.kept_new) return "KEPT NEW";
    switch (cs.status) {
        case CompStatus::Pending: return cs.irreversible ? "DOWNLOADED, applied last" : "DOWNLOADED";
        case CompStatus::Staged: return cs.irreversible ? "STAGED, applied last" : "STAGED";
        case CompStatus::Activated:
            if (cs.reboot_required && !cs.booted_new) return "APPLIED, reboot pending";
            if (cs.reboot_required) return "BOOTED";
            return "APPLIED";
        case CompStatus::Committed: return "COMMITTED";
        case CompStatus::Aborted: return "ABORTED";
        case CompStatus::RolledBack: return "ROLLED BACK";
    }
    return "?";
}

void Updater::pipeline_from_state(const State& st) {
    std::vector<PipeItem> items;
    for (const auto& cs : st.components) {
        std::string label = comp_label(cs);
        if (st.current_component == cs.component && !st.current_step.empty()) {
            label = verb(st.current_step) + " #" + std::to_string(st.current_attempt);
            if (!cs.last_error.empty() && st.current_attempt > 1) label += " (retry)";
        }
        items.push_back({cs.component, cs.from_version, cs.to_version, label, true});
    }
    for (const auto& [component, note] : st.others) items.push_back({component, "", "", note, false});
    LiveStatus& live = LiveStatus::get();
    live.pipeline(items);
    live.release(st.release_id, st.sequence);
    live.phase(phase_name(st.phase));
}

void Updater::show_pipeline(const State& st, const std::string& note) {
    pipeline_from_state(st);
    int done = 0;
    for (const auto& cs : st.components) {
        if (cs.status == CompStatus::Committed || cs.status == CompStatus::RolledBack || cs.status == CompStatus::Aborted ||
            (cs.status == CompStatus::Activated && !st.current_step.empty() && st.current_component != cs.component)) {
            ++done;
        }
    }
    (void)done;
    LiveStatus::get().print_pipeline("release " + st.release_id + " (seq " + std::to_string(st.sequence) + ") | phase " +
                                     phase_name(st.phase) + (note.empty() ? "" : " | " + note));
}

// ------------------------------------------------------- retries (FC-4/5)

bool Updater::backoff_wait(int attempt, int max_attempts, const std::string& what, const std::string& reason) {
    const double base = cfg_.retry.base_s * std::pow(2.0, attempt - 2);
    const int wait = jittered(std::min<double>(cfg_.retry.cap_s, base));
    say("[retry] " + what + ": attempt " + std::to_string(attempt) + "/" + std::to_string(max_attempts) + " after " +
        std::to_string(wait) + "s: " + reason);
    LiveStatus::get().message("retry " + std::to_string(attempt) + "/" + std::to_string(max_attempts) + " in " +
                              std::to_string(wait) + "s: " + reason);
    LiveStatus::get().flush(true);
    for (int i = 0; i < wait; ++i) {  // R13: an abort also ends the wait
        if (abort_requested() || !sleep_interruptible(1)) return false;
    }
    return !interrupted();
}

// Fetch a downloaded handler again after its copy on disk changed (SV-2).
bool Updater::refetch_handler(CompState& cs) {
    if (cs.handler_url.empty() || cs.handler_script.empty()) return false;
    const fs::path dest = cs.handler_script;
    const fs::path tmp = dest.string() + ".download";
    std::error_code ec;
    fs::remove(dest, ec);
    try {
        DownloadOptions opts;
        opts.stall_timeout_seconds = cfg_.download_stall_timeout_s;
        opts.max_bytes = cs.handler_size;
        opts.ca_bundle = cfg_.ca_bundle;
        opts.on_tick = [] { LiveStatus::get().tick(); };
        download(cs.handler_url, tmp, opts);
        if (!verify_file(tmp, cs.handler_size, cs.handler_sha256, cs.component).empty()) {
            fs::remove(tmp, ec);
            return false;
        }
        fs::permissions(tmp, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                                 fs::perms::others_read | fs::perms::others_exec, ec);
        fs::rename(tmp, dest);
        say("[" + cs.component + "] handler script downloaded again: " + dest.string());
        return true;
    } catch (const std::exception& e) {
        fs::remove(tmp, ec);
        warn("[" + cs.component + "] could not download the handler script again: " + e.what());
        return false;
    }
}

// One handler step: write-ahead, retries with backoff for retry-safe
// TRANSIENT failures, timing record, pipeline line before every attempt.
// On failure st.current_* stay set (the step may have half-run), so unwind()
// treats the component accordingly (e.g. a failed apply is rolled back).
StepResult Updater::run_step(State& st, CompState& cs, const std::string& step,
                             const std::function<StepResult(const HandlerTarget&)>& fn) {
    int max_attempts = cfg_.max_attempts_for(step);
    // Continue the attempt count of an interrupted run of the same step (RB-4).
    int attempt = 1;
    if (st.current_component == cs.component && st.current_step == step && st.current_attempt > 0) {
        attempt = st.current_attempt + 1;
        max_attempts = std::max(max_attempts, attempt);
    }
    StepResult r;
    for (;; ++attempt) {
        begin_step(st, cs, step, attempt);
        show_pipeline(st);
        r = fn(target(st, cs, attempt));
        StepTiming t;
        t.component = cs.component;
        t.step = step;
        t.attempt = attempt;
        t.started_at = r.started_at;
        t.ended_at = r.ended_at;
        t.duration_s = r.duration_s;
        t.exit_code = r.return_code;
        t.result = r.ok() ? "ok" : r.failure.code;
        st.timings.push_back(t);
        if (r.ok()) {
            end_step(st);
            save_state(paths_.state_file, st);
            ota_step(cs.component, step_label(step), attempt > 1 ? "OK attempt " + std::to_string(attempt) : "OK",
                     r.duration_s);
            return r;
        }
        Failure f = r.failure.empty() ? make_failure(FailureClass::ReleaseFatal, "UNCLASSIFIED", r.detail, cs.component, step, attempt)
                                      : r.failure;
        if (f.code == "UNCLASSIFIED") {
            warn("[" + cs.component + " " + step + "] exit code " + std::to_string(r.return_code) +
                 " is not in the classification table -> RELEASE_FATAL (UNCLASSIFIED); handlers should use the "
                 "exit codes of docs/HANDLERS.md");
        }
        bool retry = step_retry_safe(step, f, r.return_code);
        // rollback is the last line of defence: retry everything except "impossible" (80).
        if (step == "rollback") retry = f.cls != FailureClass::DeviceFatal;
        if (r.script_changed) retry = refetch_handler(cs);
        cs.last_error = r.detail;
        st.last_failure = f;
        save_state(paths_.state_file, st);
        LiveStatus::get().failure(f);
        ota_step(cs.component, step_label(step),
                 "FAILED " + std::string(class_name(f.cls)) + " " + f.code + " attempt " + std::to_string(attempt) + "/" +
                     std::to_string(max_attempts),
                 r.duration_s);
        warn("[" + cs.component + "] " + step + " FAILED (attempt " + std::to_string(attempt) + "/" +
             std::to_string(max_attempts) + "): " + f.summary() + (r.log_file.empty() ? "" : "\n    step log: " + r.log_file));
        if (!retry || attempt >= max_attempts || interrupted() || abort_requested()) break;
        if (!backoff_wait(attempt + 1, max_attempts, cs.component + " " + step, f.code)) break;
    }
    if (step == "rollback" && r.failure.cls != FailureClass::DeviceFatal) {
        // A rollback that still fails after its retries: the device may be mixed.
        r.failure = make_failure(FailureClass::DeviceFatal, "ROLLBACK_FAILED", r.detail, cs.component, step, attempt);
        st.last_failure = r.failure;
    }
    return r;
}

// ------------------------------------------------- release bookkeeping

void Updater::record_finished(std::uint64_t sequence) {
    ReleaseHistory h = load_release_history(paths_.releases);
    if (sequence <= h.highest_sequence) return;
    h.highest_sequence = sequence;
    try {
        save_release_history(paths_.releases, h);
    } catch (const Fatal& e) {
        warn(std::string("warning: ") + e.what());
    }
}

void Updater::note_seen(const std::string& sha) {
    ReleaseHistory h = load_release_history(paths_.releases);
    if (h.seen.count(sha)) return;
    h.seen[sha] = unix_now();
    try {
        save_release_history(paths_.releases, h);
    } catch (const Fatal& e) {
        warn(std::string("warning: ") + e.what());
    }
}

FailureClass Updater::window_class() const {
    const ReleaseHistory h = load_release_history(paths_.releases);
    const auto it = h.seen.find(manifest_sha_);
    if (it == h.seen.end()) return FailureClass::Transient;
    return unix_now() - it->second < cfg_.retry.publish_window_s ? FailureClass::Transient : FailureClass::ReleaseFatal;
}

// A release that failed after the device was touched. touched + fatal counts
// for the circuit breaker (FC-8).
void Updater::mark_failed(const State& st, const Failure& f, bool touched) {
    if (st.manifest_sha256.empty()) return;
    ReleaseHistory h = load_release_history(paths_.releases);
    if (!h.find_failed(st.manifest_sha256)) {
        h.failed.push_back({st.manifest_sha256, st.release_id, st.sequence, utc_now(), st.reason, f.code});
    }
    h.interrupted.erase(st.manifest_sha256);
    if (touched) {
        ++h.consecutive_fatal;
        const int n = cfg_.retry.circuit_breaker_releases;
        if (n > 0 && h.consecutive_fatal >= n && !h.paused) {
            h.paused = true;
            h.paused_at = utc_now();
            h.paused_reason = std::to_string(h.consecutive_fatal) + " releases in a row failed after touching the device "
                              "(last: " + st.release_id + ", " + f.code + ")";
            warn("!!! CIRCUIT BREAKER: " + h.paused_reason + " -- automatic updates PAUSED until `nexrev_update --resume` "
                 "or `--retry` !!!");
        }
    }
    try {
        save_release_history(paths_.releases, h);
    } catch (const Fatal& e) {
        warn(std::string("warning: ") + e.what());
    }
}

void Updater::mark_failed_preflight(const Failure& f) {
    if (manifest_sha_.empty()) return;
    ReleaseHistory h = load_release_history(paths_.releases);
    if (h.find_failed(manifest_sha_)) return;
    h.failed.push_back({manifest_sha_, manifest_.release_id.empty() ? "(unparsed manifest)" : manifest_.release_id,
                        manifest_.sequence, utc_now(), f.message, f.code});
    try {
        save_release_history(paths_.releases, h);
    } catch (const Fatal& e) {
        warn(std::string("warning: ") + e.what());
    }
}

// -------------------------------------------------------- [SM-1] pre-flight

int Updater::preflight_failed(Failure f, Outcome& outcome) {
    if (f.code == "ABORTED_BY_USER") {
        // R13: nothing was touched yet. Not marked failed, not retried until
        // the manifest changes (or --retry).
        outcome = Outcome::Refused;
        warn("OTA ABORTED by user (" + paths_.abort_flag.string() + ") during pre-flight -- nothing was installed");
        for (auto& c : session_.components) {
            if (c.result == "failed") c.result = "aborted";
        }
        print_summary(session_, "ABORTED");
        clear_abort();
        LiveStatus::get().service("idle");
        LiveStatus::get().clear_release();
        LiveStatus::get().flush(true);
        return kExitFailed;
    }
    if (is_window_code(f.code)) {
        f.cls = window_class();
        if (f.cls == FailureClass::Transient) {
            f.message += " (TRANSIENT while inside the publish window of " + std::to_string(cfg_.retry.publish_window_s) +
                         "s: the server may be mid-publish or cached)";
        }
    }
    if (f.time.empty()) f.time = utc_now();
    LiveStatus::get().failure(f);
    LiveStatus::get().flush(true);
    warn("PRE-FLIGHT FAILED, nothing was flashed: " + f.summary());
    if (!session_.components.empty()) {
        for (auto& c : session_.components) {
            if (c.result == "failed") c.result = (f.component.empty() || f.component == c.name) ? "failed" : "not started";
        }
        print_summary(session_, "FAILED (pre-flight: " + f.code + ")");
    }
    if (f.cls == FailureClass::Transient) {
        outcome = Outcome::RetryLater;
    } else {
        outcome = Outcome::Refused;
        mark_failed_preflight(f);
        warn("release marked as failed (" + f.code + "): not retried automatically -- publish a new manifest or run "
             "`nexrev_update --retry`");
    }
    return kExitFailed;
}

bool Updater::fetch_manifest(const std::optional<std::string>& url_override, const std::optional<fs::path>& local_dir,
                             std::string& manifest_text, std::optional<std::string>& sig_text) {
    const bool want_sig = cfg_.require_signature;
    if (local_dir) {
        say("source       : local directory " + local_dir->string());
        const fs::path m = *local_dir / "manifest.json";
        std::error_code ec;
        if (!fs::exists(m, ec)) {
            warn("MANIFEST NOT FOUND, nothing was flashed: " + m.string());
            return false;
        }
        manifest_text = read_file(m);
        sig_text = read_file_opt(*local_dir / "manifest.json.sig");
        if (want_sig && !sig_text) {
            warn("MANIFEST SIGNATURE MISSING, nothing was flashed: " + (*local_dir / "manifest.json.sig").string());
            return false;
        }
        return true;
    }

    const std::string url = url_override.value_or(cfg_.url);
    if (url.empty()) throw Fatal("error: no manifest URL -- set \"url\" in " + cfg_.config_path.string() + " or pass --url");
    const auto urls = split_manifest_url(url);
    say("source       : " + urls.first);
    const fs::path incoming = paths_.downloads / "incoming";
    fs::create_directories(incoming);
    DownloadOptions opts;
    opts.stall_timeout_seconds = cfg_.download_stall_timeout_s;
    opts.ca_bundle = cfg_.ca_bundle;
    try {
        opts.max_bytes = kMaxManifestBytes;
        download(urls.first, incoming / "manifest.json", opts);
        manifest_text = read_file(incoming / "manifest.json");
        if (want_sig) {
            opts.max_bytes = kMaxSignatureBytes;
            download(urls.first + ".sig", incoming / "manifest.json.sig", opts);
            sig_text = read_file(incoming / "manifest.json.sig");
        }
    } catch (const DownloadError& e) {
        warn(std::string("MANIFEST DOWNLOAD FAILED, nothing was flashed: ") + class_name(e.cls) + " " + e.code + ": " + e.what());
        return false;
    }
    return true;
}

bool Updater::check_signature(const std::string& manifest_text, const std::optional<std::string>& sig_text) {
    if (!cfg_.require_signature) {
        say("signature    : NOT CHECKED (debug build, \"require_signature\": false)");
        return true;
    }
    std::vector<PublicKey> keys = builtin_public_keys();
#ifdef NEXREV_DEBUG_BUILD
    if (const auto pem = read_file_opt(cfg_.pubkey_file)) keys.push_back({cfg_.pubkey_file.string(), *pem});
#endif
    std::string matched;
    const std::string why = verify_manifest_signature(manifest_text, sig_text.value_or(""), keys, matched);
    if (!why.empty()) {
        warn("MANIFEST SIGNATURE INVALID: " + why);
        return false;
    }
    say("signature    : OK (" + matched + ")");
    return true;
}

// Downloads are retry-safe: TRANSIENT failures are retried in place with
// backoff (FC-4). Window codes (FILE_NOT_FOUND ...) count as TRANSIENT only
// inside the publish window. A large file resumes where it stopped (SV-5).
void Updater::download_with_retry(const std::string& what, const std::string& url, const fs::path& dest,
                                  std::uint64_t max_bytes, bool resume, const std::string& component) {
    const int max_attempts = cfg_.max_attempts_for("download");
    LiveStatus& live = LiveStatus::get();
    for (int attempt = 1;; ++attempt) {
        DownloadOptions opts;
        opts.stall_timeout_seconds = cfg_.download_stall_timeout_s;
        opts.max_bytes = max_bytes;
        opts.ca_bundle = cfg_.ca_bundle;
        opts.resume = resume;
        int last_pct = -1;
        opts.on_progress = [&](std::uint64_t done, std::uint64_t total) {
            if (total == 0) return;
            const int pct = static_cast<int>(done * 100 / total);
            if (pct == last_pct) return;
            last_pct = pct;
            live.progress(pct, "download", "");
            if (!component.empty()) live.label(component, "DOWNLOADING " + std::to_string(pct) + "%");
            live.tick();
        };
        opts.on_tick = [&] { live.tick(); };
        live.step_begin(component, "download", attempt, cfg_.download_stall_timeout_s, 0, "");
        try {
            download(url, dest, opts);
            live.step_end();
            return;
        } catch (DownloadError& e) {
            live.step_end();
            FailureClass cls = e.cls;
            if (is_window_code(e.code)) cls = window_class();
            Failure f = make_failure(cls, e.code, e.what(), component, "download", attempt);
            live.failure(f);
            warn("  " + what + ": download attempt " + std::to_string(attempt) + "/" + std::to_string(max_attempts) +
                 " failed: " + f.summary());
            if (cls != FailureClass::Transient || attempt >= max_attempts || interrupted()) throw;
            if (!backoff_wait(attempt + 1, max_attempts, "download " + what, e.code)) throw;
        }
    }
}

// Handler scripts from the manifest, only for the components being updated.
// Stored by sha256 on the data partition: the same script runs every step
// of this update, also after the reboot and for the rollback. Stored under
// its final name only after verification, executable bit set first (RB-5).
bool Updater::fetch_handlers(const std::vector<Planned>& plan) {
    for (const auto& p : plan) {
        const Component& c = *p.comp;
        if (c.script_url.empty()) continue;
        const fs::path dest = h_.downloaded_script(c.handler, c.script_sha256);
        if (file_matches(dest, c.script_size_bytes, c.script_sha256)) {
            say("  [" + c.name + "] handler script " + c.script_file_name + " already present and verified");
            continue;
        }
        const fs::path tmp = dest.string() + ".download";
        std::error_code ec;
        fs::create_directories(dest.parent_path(), ec);
        if (local_dir_) {
            const fs::path src = *local_dir_ / c.script_file_name;
            if (!fs::is_regular_file(src, ec)) {
                throw DownloadError(c.script_file_name + " not found in " + local_dir_->string(), FailureClass::ReleaseFatal,
                                    "FILE_NOT_FOUND", 404);
            }
            say("  copy " + src.string());
            copy_file_atomic(src, tmp);
        } else {
            download_with_retry("handler " + c.script_file_name, c.script_url, tmp, c.script_size_bytes, false, c.name);
        }
        Failure f = verify_file(tmp, c.script_size_bytes, c.script_sha256, c.name);
        if (!f.empty()) {
            fs::remove(tmp, ec);
            f.message = "handler script: " + f.message;
            throw f;
        }
        fs::permissions(tmp, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec | fs::perms::others_read |
                                 fs::perms::others_exec, ec);
        fs::rename(tmp, dest);
        say("  [" + c.name + "] handler script " + c.script_file_name + " verified");
    }
    return true;
}

bool Updater::fetch_firmware(const std::vector<Planned>& plan) {
    fs::create_directories(paths_.downloads);
    prune_downloads(plan);
    // Space (RB-8): images to download + handler scripts + a staged copy a
    // handler may make of each image + step logs + margin.
    std::uint64_t needed = kSpaceMarginBytes + static_cast<std::uint64_t>(cfg_.step_logs_max_total_mib) * 1024 * 1024;
    for (const auto& p : plan) {
        if (!file_matches(paths_.downloads / p.comp->file_name, p.comp->size_bytes, "")) {
            needed += p.comp->size_bytes;
        }
        needed += p.comp->size_bytes;  // handler's staged copy
        if (!p.comp->script_url.empty()) needed += p.comp->script_size_bytes;
    }
    const std::uintmax_t available = free_space(paths_.downloads);
    if (available < needed) {
        throw make_failure(FailureClass::Transient, "NO_SPACE",
                           "not enough space in " + paths_.downloads.string() + " (need " + mb(needed) + ", have " +
                               mb(available) + ")");
    }

    say();
    say("--- fetching and verifying " + std::to_string(plan.size()) + " file(s) (size + sha256) ---");
    LiveStatus& live = LiveStatus::get();
    for (const auto& p : plan) {
        if (abort_requested()) throw abort_failure("download");
        const Component& c = *p.comp;
        const fs::path dest = paths_.downloads / c.file_name;
        std::error_code ec;
        if (fs::is_regular_file(dest, ec)) {
            // R10: a file kept from an earlier attempt (or from before a power
            // loss) is used only if it still matches size + sha256.
            if (file_matches(dest, c.size_bytes, c.sha256)) {
                say("  artifact cached, SHA ok — skipping download: " + c.file_name);
                ota_step(c.name, "verify", "OK kept file, sha256");
                live.label(c.name, "DOWNLOADED");
                continue;
            }
            ota_step(c.name, "verify", "FAILED SHA256 MISMATCH: downloading again");
            fs::remove(dest, ec);
        }
        live.label(c.name, "DOWNLOADING");
        live.print_pipeline();
        const double t0 = mono_seconds();
        try {
        if (local_dir_) {
            const fs::path src = *local_dir_ / c.file_name;
            if (!fs::is_regular_file(src, ec)) {
                throw DownloadError(c.file_name + " not found in " + local_dir_->string(), FailureClass::ReleaseFatal,
                                    "FILE_NOT_FOUND", 404);
            }
            say("  copy " + src.string());
            Failure f = verify_file(src, c.size_bytes, c.sha256, c.name);
            if (!f.empty()) throw f;
            copy_file_atomic(src, dest);
        } else {
            download_with_retry(c.file_name, c.url, dest, c.size_bytes, true, c.name);
        }
        } catch (const DownloadError& e) {
            ota_step(c.name, "download", std::string("FAILED ") + class_name(e.cls) + " " + e.code, mono_seconds() - t0);
            throw;
        } catch (const Failure& f) {
            ota_step(c.name, "download", "FAILED " + std::string(class_name(f.cls)) + " " + f.code, mono_seconds() - t0);
            throw;
        }
        ota_step(c.name, "download", "OK", mono_seconds() - t0);
        const double t1 = mono_seconds();
        Failure f = verify_file(dest, c.size_bytes, c.sha256, c.name);
        if (!f.empty()) {
            ota_step(c.name, "verify", "FAILED " + std::string(class_name(f.cls)) + " " + f.code, mono_seconds() - t1);
            fs::remove(dest, ec);
            throw f;
        }
        ota_step(c.name, "verify", "OK sha256", mono_seconds() - t1);
        say("  " + c.file_name + " verified");
        live.label(c.name, "DOWNLOADED");
    }
    live.print_pipeline();
    return true;
}

// HC-5: each handler's "check" step, after the downloads and BEFORE anything
// is staged: tools present, target reachable, image acceptable.
bool Updater::run_checks(const std::vector<Planned>& plan) {
    for (const auto& p : plan) {
        const Component& c = *p.comp;
        HandlerTarget t;
        t.component = c.name;
        t.handler = c.handler;
        t.from_version = p.current_version;
        t.to_version = c.version;
        t.release_id = manifest_.release_id;
        if (!c.script_url.empty()) {
            t.script = h_.downloaded_script(c.handler, c.script_sha256).string();
            t.script_sha256 = c.script_sha256;
        }
        if (!h_.has_check(t)) {
            if (p.irreversible && plan.size() == 1) {
                warn("[" + c.name + "] WARNING: irreversible component without a \"check\" step -- nothing validates it "
                     "before the point of no return (RB-3)");
            }
            continue;
        }
        const fs::path file = paths_.downloads / c.file_name;
        const std::string& sha = c.sha256;
        const int max_attempts = cfg_.max_attempts_for("check");
        for (int attempt = 1;; ++attempt) {
            t.attempt = attempt;
            LiveStatus::get().label(c.name, "CHECKING #" + std::to_string(attempt));
            const StepResult r = h_.check(t, file, sha);
            if (r.ok()) {
                ota_step(c.name, "check", "OK", r.duration_s);
                LiveStatus::get().label(c.name, "CHECKED");
                break;
            }
            ota_step(c.name, "check",
                     "FAILED " + std::string(class_name(r.failure.cls)) + " " + r.failure.code + " attempt " +
                         std::to_string(attempt) + "/" + std::to_string(max_attempts),
                     r.duration_s);
            warn("[" + c.name + "] check FAILED: " + r.failure.summary());
            if (!step_retry_safe("check", r.failure, r.return_code) || attempt >= max_attempts || interrupted()) throw r.failure;
            if (!backoff_wait(attempt + 1, max_attempts, c.name + " check", r.failure.code)) throw r.failure;
        }
    }
    return true;
}

int Updater::apply(const std::optional<std::string>& url_override, const std::optional<fs::path>& local_dir) {
    if (auto existing = load_state(paths_.state_file)) {
        warn("error: an update is already in progress:");
        print_state(*existing);
        warn("finish it with --commit, undo it with --rollback (or reboot if it is AWAITING_REBOOT)");
        return kExitBusy;
    }
    std::string manifest_text;
    std::optional<std::string> sig_text;
    if (!fetch_manifest(url_override, local_dir, manifest_text, sig_text)) return kExitFailed;
    local_dir_ = local_dir;
    Outcome outcome;
    return run_release(manifest_text, sig_text, outcome);
}

// [SM-1] Pre-flight. Nothing on the device changes and no state file exists
// yet, so stopping anywhere here leaves the device untouched.
int Updater::run_release(const std::string& manifest_text, const std::optional<std::string>& sig_text, Outcome& outcome) {
    outcome = Outcome::RetryLater;
    release_retry_ = false;
    manifest_ = Manifest{};
    LiveStatus& live = LiveStatus::get();
    live.service("checking");
    live.flush(true);

    Sha256 digest;
    digest.update(manifest_text.data(), manifest_text.size());
    manifest_sha_ = digest.hex_digest();
    note_seen(manifest_sha_);  // start of this manifest's publish window (FC-9)

    if (props_.empty()) {
        return preflight_failed(make_failure(FailureClass::Transient, "NO_PROPS",
                                             "no device props found in " + cfg_.props_dir.string() +
                                                 " -- can't check compatibility"),
                                outcome);
    }
    if (!check_signature(manifest_text, sig_text)) {
        return preflight_failed(make_failure(FailureClass::ReleaseFatal, "SIGNATURE_INVALID", "manifest signature invalid"),
                                outcome);
    }
    try {
        manifest_ = parse_manifest(manifest_text, "manifest.json");
    } catch (const Fatal& e) {
        return preflight_failed(make_failure(FailureClass::ReleaseFatal, "MANIFEST_INVALID", e.what()), outcome);
    }

    // Replay/downgrade protection and the failed-release memory (releases.json).
    const ReleaseHistory history = load_release_history(paths_.releases);
    const bool replay_ok = allow_replay();
    if (manifest_.sequence < history.highest_sequence && replay_ok) {
        say("sequence " + std::to_string(manifest_.sequence) + " < highest " + std::to_string(history.highest_sequence) +
            ": accepted (\"allow_manifest_replay\", debug build)");
    } else if (manifest_.sequence < history.highest_sequence) {
        outcome = Outcome::Refused;
        const Failure f = make_failure(FailureClass::ReleaseFatal, "SEQUENCE_REPLAY",
                                       "sequence " + std::to_string(manifest_.sequence) + " is lower than " +
                                           std::to_string(history.highest_sequence) + ", already accepted (an old manifest replayed?)");
        live.failure(f);
        warn("MANIFEST REFUSED, nothing was flashed: " + f.summary());
        return kExitFailed;
    }
    if (const FailedRelease* failed = history.find_failed(manifest_sha_)) {
        if (service_ && replay_ok) {
            say("note: this manifest failed at " + failed->at + " (" + failed->reason +
                ") -- evaluated again (\"allow_manifest_replay\", debug build)");
        } else if (service_) {
            outcome = Outcome::Refused;
            warn("release " + failed->release_id + " (sequence " + std::to_string(failed->sequence) + ") failed at " +
                 failed->at + " (" + (failed->code.empty() ? "" : failed->code + ": ") + failed->reason +
                 ") -- not retried automatically; publish a new manifest or run `nexrev_update --retry`");
            return kExitFailed;
        }
        say("note: this manifest failed at " + failed->at + " (" + failed->reason + ") -- trying again as requested");
    }
    write_file_atomic(paths_.manifest, manifest_text);
    if (sig_text) write_file_atomic(paths_.manifest_sig, *sig_text);

    // R12: what the session summary needs, also if it ends in pre-flight.
    const InstalledVersions before = installed();
    // D27: release id, sequence, and what the device has (the "previous" release).
    say("Manifest fetched: " + manifest_.release_id + ", sequence " + std::to_string(manifest_.sequence) +
        " (previous: " + release_label(before.release_id, before.sequence) + ")");
    say("release      : " + manifest_.release_id + (manifest_.release_date.empty() ? "" : " (" + manifest_.release_date + ")") +
        ", sequence " + std::to_string(manifest_.sequence));
    if (!manifest_.notes.empty()) say("notes        : " + manifest_.notes);
    say("device       : " + describe_props(props_) + "  (" + cfg_.props_dir.string() + ")");
    say();

    session_ = OtaResult{};
    session_.from_release = before.release_id;
    session_.to_release = manifest_.release_id;
    session_t0_ = mono_seconds();

    say("--- compatibility ---");
    std::vector<const Component*> applicable;
    std::vector<std::pair<std::string, std::string>> others;  // for the pipeline (and the summary)
    for (const auto& c : manifest_.components) {
        std::string why;
#ifdef NEXREV_DEBUG_BUILD
        // Development switch "skip_components" (empty by default).
        if (std::find(cfg_.skip_components.begin(), cfg_.skip_components.end(), c.name) != cfg_.skip_components.end()) {
            say("[" + c.name + "] SKIPPED (\"skip_components\" in " + cfg_.config_path.string() + ")");
            others.emplace_back(c.name, "skipped (skip_components)");
            continue;
        }
#endif
        if (!c.enabled) {  // D20
            say("[" + c.name + "] skipped: disabled in the manifest");
            others.emplace_back(c.name, "disabled in manifest");
        } else if (is_compatible(c.compatibility, props_, why)) {
            say("[" + c.name + "] applicable");
            applicable.push_back(&c);
        } else {
            say("[" + c.name + "] skipped: " + why);
            others.emplace_back(c.name, why);
        }
    }
    say();

    // R9: nothing in the manifest is meant for this device.
    if (applicable.empty()) {
        outcome = Outcome::NothingToDo;
        for (const auto& [n, note] : others) session_.components.push_back({n, "", "", "skipped", note});
        warn("REJECTED: not compatible with this device -- nothing downloaded or installed (" + describe_props(props_) + ")");
        record_seen(manifest_.release_id, manifest_.sequence, "rejected");
        print_summary(session_, "REJECTED");
        live.service("idle");
        live.clear_release();
        live.flush(true);
        return kExitOk;
    }

    say("--- comparing installed versions (" + paths_.installed.string() + ") ---");
    std::vector<Planned> plan;
    for (const Component* c : applicable) {
        const auto it = before.components.find(c->name);
        if (it == before.components.end()) {
            say("[" + c->name + "] selected: (none recorded) → " + c->version);
            plan.push_back({c, ""});
            continue;
        }
        const std::string& installed_v = it->second;
        if (installed_v == c->version) {
            say("[" + c->name + "] skipped: already at " + installed_v);
            others.emplace_back(c->name, "already at " + installed_v);
        } else {
            say("[" + c->name + "] selected: " + installed_v + " → " + c->version);
            plan.push_back({c, installed_v});
        }
    }
    for (const auto& p : plan) session_.components.push_back({p.comp->name, p.current_version, p.comp->version, "failed", ""});
    for (const auto& [n, note] : others) session_.components.push_back(skipped_entry(n, note));
    if (plan.empty()) {
        record_finished(manifest_.sequence);
        outcome = Outcome::NothingToDo;
        live.service("idle");
        live.clear_release();
        live.flush(true);
        say();
        if (before.release_id == manifest_.release_id && before.sequence == manifest_.sequence) {
            say("manifest seq " + std::to_string(manifest_.sequence) + " = installed seq " + std::to_string(before.sequence) +
                ": no action");
        } else {
            // D23: the device meets this release for its hardware: record it.
            record_release(manifest_.release_id, manifest_.sequence);
            say("release " + manifest_.release_id + " (seq " + std::to_string(manifest_.sequence) +
                ") recorded: nothing to install, every applicable component already matches");
        }
        record_seen(manifest_.release_id, manifest_.sequence, "nothing to do");
        say("Nothing to do -- every applicable component already matches release " + manifest_.release_id + ".");
        return kExitOk;
    }

    say();
    say("OTA: " + (before.release_id.empty() ? std::string("(none recorded)") : before.release_id) + " → " +
        manifest_.release_id);
    // Handler of the update: the script from the manifest (downloaded first,
    // small), else the one installed under <handler_dir>.
    live.release(manifest_.release_id, manifest_.sequence);
    live.phase("PRE-FLIGHT");
    {
        std::vector<PipeItem> items;
        for (const auto& p : plan) items.push_back({p.comp->name, p.current_version, p.comp->version, "WAITING", true});
        for (const auto& [n, note] : others) items.push_back({n, "", "", note, false});
        live.pipeline(items);
    }
    live.print_pipeline("release " + manifest_.release_id + " (seq " + std::to_string(manifest_.sequence) +
                        ") | pre-flight | " + std::to_string(plan.size()) + " component(s) to update");

    try {
        for (const auto& p : plan) {
            if (p.comp->script_url.empty()) {
                const auto missing = h_.missing_scripts(p.comp->handler, true);
                if (!missing.empty()) {
                    throw make_failure(FailureClass::ReleaseFatal, "HANDLER_MISSING", "missing " + join(missing, ", "),
                                       p.comp->name);
                }
            }
        }
        say();
        say("--- step handlers ---");
        fetch_handlers(plan);
        if (abort_requested()) throw abort_failure("pre-flight");

        // Capabilities (HC-4): limits, rollback ability. Irreversible
        // components (rollback "before_apply_only" / "none", or listed in
        // "irreversible_components") are applied last [SM-5b].
        for (auto& p : plan) {
            HandlerTarget t;
            t.component = p.comp->name;
            t.handler = p.comp->handler;
            t.from_version = p.current_version;
            t.to_version = p.comp->version;
            t.release_id = manifest_.release_id;
            if (!p.comp->script_url.empty()) {
                t.script = h_.downloaded_script(p.comp->handler, p.comp->script_sha256).string();
                t.script_sha256 = p.comp->script_sha256;
            }
            const Capabilities caps = h_.query_capabilities(t);
            const bool listed = std::find(cfg_.irreversible_components.begin(), cfg_.irreversible_components.end(),
                                          p.comp->name) != cfg_.irreversible_components.end();
            p.irreversible = listed || caps.irreversible();
            say("[" + p.comp->name + "] handler " + p.comp->handler + ": " +
                (caps.known ? "contract v" + std::to_string(caps.contract) + ", rollback " + caps.rollback +
                                  (caps.check ? ", check step" : "") + (caps.progress ? ", progress" : "")
                            : std::string("contract v1 (no capabilities step), defaults")) +
                (p.irreversible ? " -- IRREVERSIBLE once applied: applied last" : ""));
        }
    } catch (const Failure& f) {
        return preflight_failed(f, outcome);
    } catch (const DownloadError& e) {
        return preflight_failed(make_failure(e.cls, e.code, e.what()), outcome);
    }

    // Order (decision D1): reversible non-reboot components (manifest order),
    // then reversible rebootRequired ones, then irreversible ones -- applied
    // only after everything else is applied and verified.
    std::stable_partition(plan.begin(), plan.end(), [](const Planned& p) { return !p.irreversible; });
    std::stable_partition(plan.begin(), plan.end(),
                          [](const Planned& p) { return !p.irreversible && !p.comp->reboot_required; });

    try {
        fetch_firmware(plan);
        if (abort_requested()) throw abort_failure("pre-flight");
        run_checks(plan);
        if (abort_requested()) throw abort_failure("pre-flight");
        // D27 / D25: every file verified and kept. A reboot from here on
        // (or during the hold) loses nothing: nothing is staged yet.
        const int hold = cfg_.hold_after_download_s;
        ota_state("DOWNLOADED", "all files verified and kept" +
                                    (hold > 0 ? " -- installing in " + std::to_string(hold) + " s (hold_after_download_s)"
                                              : std::string()));
        for (int i = 0; i < hold; ++i) {
            if (abort_requested()) throw abort_failure("hold after download");
            if (interrupted() || !sleep_interruptible(1)) {
                throw make_failure(FailureClass::Transient, "INTERRUPTED", "stopped during the hold after download");
            }
        }
        if (abort_requested()) throw abort_failure("pre-flight");
    } catch (const Failure& f) {
        return preflight_failed(f, outcome);
    } catch (const DownloadError& e) {
        return preflight_failed(make_failure(e.cls, e.code, e.what()), outcome);
    } catch (const Fatal& e) {
        return preflight_failed(make_failure(FailureClass::Transient, "NO_SPACE", e.what()), outcome);
    }

    State st;
    st.release_id = manifest_.release_id;
    st.sequence = manifest_.sequence;
    st.manifest_sha256 = manifest_sha_;
    st.started_at = utc_now();
    st.phase = Phase::Staging;
    st.recorded_versions = before.components;
    st.others = others;
    st.from_release = before.release_id;
    st.started_unix = unix_now();
    for (const auto& p : plan) {
        CompState cs;
        cs.component = p.comp->name;
        cs.handler = p.comp->handler;
        if (!p.comp->script_url.empty()) {
            cs.handler_script = h_.downloaded_script(p.comp->handler, p.comp->script_sha256).string();
            cs.handler_url = p.comp->script_url;
            cs.handler_size = p.comp->script_size_bytes;
            cs.handler_sha256 = p.comp->script_sha256;
        }
        cs.from_version = p.current_version;
        cs.to_version = p.comp->version;
        cs.file = (paths_.downloads / p.comp->file_name).string();
        cs.sha256 = p.comp->sha256;
        cs.size_bytes = p.comp->size_bytes;
        cs.reboot_required = p.comp->reboot_required;
        cs.capabilities = h_.capabilities(p.comp->handler).to_json_text();
        cs.irreversible = p.irreversible;
        st.components.push_back(cs);
    }
    h_.prune_logs(st.release_id);
    save_state(paths_.state_file, st);  // from here on, --boot-check can recover
    outcome = Outcome::Started;
    live.service("updating");
    return stage_and_activate(st);
}

// ------------------------------------------------- [SM-2] / [SM-3] staging, activating

int Updater::stage_and_activate(State& st) {
    say();
    ota_state("INSTALLING", st.release_id + ", sequence " + std::to_string(st.sequence));
    say("--- [STAGING] installing " + std::to_string(st.components.size()) +
        " component(s) -- images copied into place, nothing activated yet ---");
    for (auto& cs : st.components) {
        if (interrupted()) {
            return unwind(st, make_failure(FailureClass::Transient, "INTERRUPTED", "stopped by a signal during staging"), false);
        }
        if (abort_requested()) return unwind(st, abort_failure("staging"), false);
        say("[" + cs.component + "] " + (cs.from_version.empty() ? std::string("(none recorded)") : cs.from_version) + " → " +
            cs.to_version);
        const StepResult r =
            run_step(st, cs, "install", [&](const HandlerTarget& t) { return h_.install(t, cs.file, cs.sha256); });
        if (!r.ok()) return unwind(st, r.failure, false);
        cs.status = CompStatus::Staged;
        cs.last_error.clear();
        save_state(paths_.state_file, st);
    }

    st.phase = Phase::Activating;
    save_state(paths_.state_file, st);
    say();
    say("--- [ACTIVATING] applying the reversible component(s) ---");
    for (auto& cs : st.components) {
        if (cs.irreversible) continue;  // applied last [SM-5b]
        if (interrupted()) {
            return unwind(st, make_failure(FailureClass::Transient, "INTERRUPTED", "stopped by a signal during activation"),
                          false);
        }
        if (abort_requested()) return unwind(st, abort_failure("activation"), false);
        const StepResult r = run_step(st, cs, "apply", [&](const HandlerTarget& t) { return h_.apply(t); });
        if (!r.ok()) return unwind(st, r.failure, false);
        cs.status = CompStatus::Activated;
        cs.last_error.clear();
        save_state(paths_.state_file, st);
    }

    // A component that claims success must now report the new version
    // (rebootRequired ones only after the reboot).
    for (const auto& cs : st.components) {
        if (cs.status == CompStatus::Activated && !cs.reboot_required && skip_verify(cfg_, cs.component)) {
            say("[" + cs.component + "] get_version skipped (\"skip_verify_components\"): trusting apply");
        }
    }
    {
        Failure f;
        if (!verify_active(st, f, false)) return unwind(st, f, false);
    }
    if (abort_requested()) return unwind(st, abort_failure("activation"), false);
    return after_activation(st, service_);
}

int Updater::after_activation(State& st, bool automatic) {
    const bool needs_reboot = std::any_of(st.components.begin(), st.components.end(), [](const CompState& c) {
        return c.reboot_required && !c.booted_new && c.status == CompStatus::Activated;
    });
    ota_state("INSTALLED", "every component applied" + std::string(needs_reboot ? "" : " and running the new version"));
    if (needs_reboot) {
        // [SM-4] The rebootRequired component(s) take effect on the next boot.
        st.phase = Phase::AwaitingReboot;
        save_state(paths_.state_file, st);
        ota_state("REBOOT_PENDING", "one reboot for every rebootRequired component");
        show_pipeline(st, "reboot required");
        say();
        say("=== REBOOT REQUIRED ===");
        say("The component(s) are applied (not committed). Reboot the device: after the reboot,");
        say("--boot-check (nexrev-boot-check.service) verifies the new rootfs came up and then");
        say(cfg_.health_check.empty() ? "waits for a manual --commit or --rollback."
                                      : "the update service runs the health check and commits.");
        if (std::any_of(st.components.begin(), st.components.end(), [](const CompState& c) { return c.irreversible; })) {
            say("Irreversible component(s) are applied only after that health check passes.");
        }
        return kExitOk;
    }
    // [SM-5] Everything (reversible) runs the new version; health check / manual commit.
    st.phase = Phase::AwaitingCommit;
    st.boot_check_attempts = 0;
    save_state(paths_.state_file, st);
    show_pipeline(st);
    if (!cfg_.health_check.empty()) return health_then_commit(st, automatic);
    say();
    say("=== AWAITING COMMIT (manual mode: no health_check configured) ===");
    say("All reversible component(s) run the new version, uncommitted.");
    if (std::any_of(st.components.begin(), st.components.end(), [](const CompState& c) { return c.irreversible; })) {
        say("`--commit` first applies the irreversible component(s) (point of no return), verifies them, then commits.");
    }
    say("Check the device, then run `nexrev_update --commit`, or `nexrev_update --rollback` to undo.");
    return kExitOk;
}

// ------------------------------------------------- [SM-5] awaiting commit

// Every activated component must still report its new version; an MCU that
// reset and reverted on its own (MCUboot test boot) means the set is mixed.
bool Updater::verify_active(State& st, Failure& failure, bool include_irreversible) {
    for (auto& cs : st.components) {
        if (cs.status != CompStatus::Activated && cs.status != CompStatus::Committed) continue;
        if (cs.kept_new || (cs.irreversible && !include_irreversible)) continue;
        if (cs.reboot_required && !cs.booted_new) continue;
        if (skip_verify(cfg_, cs.component)) {  // development switch: trusted after apply
            record_installed(cs.component, cs.to_version);
            continue;
        }
        std::string v;
        const StepResult r =
            run_step(st, cs, "get_version", [&](const HandlerTarget& t) { return h_.get_version(t, v); });
        if (!r.ok()) {
            failure = r.failure;
            failure.message = cs.component + " get_version failed: " + r.detail;
            return false;
        }
        if (v != cs.to_version) {
            failure = make_failure(FailureClass::ReleaseFatal, "VERIFY_FAILED",
                                   cs.component + " reports " + quote(v) + " instead of " + quote(cs.to_version) +
                                       " (did it reset and revert on its own?)",
                                   cs.component, "get_version");
            st.last_failure = failure;
            return false;
        }
        record_installed(cs.component, cs.to_version);  // R5: verified on the device
    }
    return true;
}

bool Updater::run_health_loop(State& st, Failure& failure) {
    std::vector<std::string> names;
    for (const auto& cs : st.components) names.push_back(cs.component);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(cfg_.health_check_timeout_s);
    say();
    say("--- health check: " + cfg_.health_check.string() + " (up to " + std::to_string(cfg_.health_check_timeout_s) +
        "s) ---");
    LiveStatus::get().message("health check");
    for (int attempt = 1;; ++attempt) {
        const auto left = std::chrono::duration_cast<std::chrono::seconds>(deadline - std::chrono::steady_clock::now()).count();
        const int timeout = static_cast<int>(std::max<long long>(1, std::min<long long>(left, h_.timeout_for("health_check"))));
        const StepResult r = h_.health_check(cfg_.health_check, timeout, st.release_id, names, attempt);
        StepTiming t;
        t.step = "health_check";
        t.attempt = attempt;
        t.started_at = r.started_at;
        t.ended_at = r.ended_at;
        t.duration_s = r.duration_s;
        t.exit_code = r.return_code;
        t.result = r.ok() ? "ok" : "HEALTH_FAILED";
        st.timings.push_back(t);
        ota_step("", "health_check", r.ok() ? "OK attempt " + std::to_string(attempt) : "FAILED attempt " + std::to_string(attempt),
                 r.duration_s);
        if (r.ok()) {
            say("health check passed (attempt " + std::to_string(attempt) + ")");
            save_state(paths_.state_file, st);
            return true;
        }
        failure = r.failure;
        if (r.missing_script) return false;
        say("health check attempt " + std::to_string(attempt) + " failed: " + r.detail);
        if (std::chrono::steady_clock::now() + std::chrono::seconds(cfg_.health_check_interval_s) >= deadline || interrupted()) {
            failure.message = "health check failed: " + r.detail;
            return false;
        }
        sleep_interruptible(cfg_.health_check_interval_s);
    }
}

static bool any_irreversible_pending(const State& st) {
    return std::any_of(st.components.begin(), st.components.end(),
                       [](const CompState& c) { return c.irreversible && c.status == CompStatus::Staged; });
}

int Updater::health_then_commit(State& st, bool automatic) {
    Failure f;
    if (abort_requested()) return unwind(st, abort_failure("awaiting commit"), automatic);
    if (!verify_active(st, f)) return unwind(st, f, automatic);
    if (abort_requested()) return unwind(st, abort_failure("verification"), automatic);
    if (!run_health_loop(st, f)) return unwind(st, f, automatic);
    if (abort_requested()) return unwind(st, abort_failure("health check"), automatic);
    if (any_irreversible_pending(st)) return activate_irreversible(st, automatic);
    return do_commit(st);
}

// [SM-5b] The point of no return: every reversible component is applied,
// (rebooted,) verified and healthy. Now the components that can't be rolled
// back once applied (e.g. nrf91_app: MCUboot downgrade prevention). A failure
// from here on is PARTIAL_IRREVERSIBLE (decision D2: the reversible
// components are rolled back, the irreversible one keeps its new version).
int Updater::activate_irreversible(State& st, bool automatic) {
    st.phase = Phase::ActivatingIrreversible;
    save_state(paths_.state_file, st);
    say();
    say("--- [ACTIVATING_IRREVERSIBLE] point of no return: applying the component(s) that can't be rolled back ---");
    for (auto& cs : st.components) {
        if (!cs.irreversible || cs.status != CompStatus::Staged) continue;
        if (interrupted()) {
            return unwind(st, make_failure(FailureClass::Transient, "INTERRUPTED", "stopped by a signal before the point of no return"),
                          automatic);
        }
        if (abort_requested()) return unwind(st, abort_failure("before the irreversible component(s)"), automatic);
        say("[" + cs.component + "] " + (cs.from_version.empty() ? std::string("(none recorded)") : cs.from_version) + " → " +
            cs.to_version + " (irreversible)");
        const StepResult r = run_step(st, cs, "apply", [&](const HandlerTarget& t) { return h_.apply(t); });
        if (!r.ok()) return unwind(st, r.failure, automatic);
        cs.status = CompStatus::Activated;
        cs.last_error.clear();
        save_state(paths_.state_file, st);
    }
    Failure f;
    if (!verify_active(st, f)) return unwind(st, f, automatic);
    if (!cfg_.health_check.empty() && !run_health_loop(st, f)) return unwind(st, f, automatic);
    return do_commit(st);
}

// ------------------------------------------------- [SM-6] committing

int Updater::do_commit(State& st) {
    st.phase = Phase::Committing;
    save_state(paths_.state_file, st);
    say();
    say("--- [COMMITTING] " + st.release_id + " ---");
    std::vector<std::string> failed;
    for (auto& cs : st.components) {
        if (cs.status == CompStatus::Committed) continue;
        StepResult r;
        if (skip_verify(cfg_, cs.component)) {  // development switch: no commit step (it queries the modem)
            say("[" + cs.component + "] commit step skipped (\"skip_verify_components\")");
        } else {
            r = run_step(st, cs, "commit", [&](const HandlerTarget& t) { return h_.commit(t); });
        }
        if (r.ok()) {
            cs.status = CompStatus::Committed;
            cs.last_error.clear();
        } else {
            cs.last_error = r.detail;
            failed.push_back(cs.component);
        }
        save_state(paths_.state_file, st);
    }
    show_pipeline(st, failed.empty() ? "release done" : "commit incomplete");
    if (!failed.empty()) {
        warn("\nCOMMIT INCOMPLETE: " + join(failed, ", ") + " not committed (after retries).");
        warn("Committing is forward-only (committed components can't be rolled back): fix the cause and");
        warn("re-run `nexrev_update --commit`; --boot-check also retries on the next boot.");
        return kExitRecoveryFailed;
    }
    keep_handler_scripts(st, true);
    for (const auto& cs : st.components) record_installed(cs.component, cs.to_version);
    record_release(st.release_id, st.sequence);
    st.last_failure = Failure{};
    write_last_update(st, "committed");
    record_finished(st.sequence);
    {
        ReleaseHistory h = load_release_history(paths_.releases);
        h.consecutive_fatal = 0;  // circuit breaker: a good release resets the count
        h.interrupted.erase(st.manifest_sha256);
        try {
            save_release_history(paths_.releases, h);
        } catch (const Fatal&) {
        }
    }
    remove_state(paths_.state_file);
    clean_downloads();
    say("\nAll " + std::to_string(st.components.size()) + " component(s) committed -- release " + st.release_id +
        " is installed.");
    ota_state("COMMITTED", st.release_id + ", sequence " + std::to_string(st.sequence));
    {
        OtaResult r = summary_from_state(st);
        print_summary(r, "COMMITTED");
    }
    LiveStatus& live = LiveStatus::get();
    live.failure(Failure{});
    live.service("idle");
    live.phase("");
    live.flush(true);
    return kExitOk;
}

// End of an update. committed: the handler scripts from the manifest become
// the handlers' current.sh (get_version outside an update). Either way the
// downloaded copies are no longer needed.
void Updater::keep_handler_scripts(const State& st, bool committed) {
    for (const auto& cs : st.components) {
        if (cs.handler_script.empty()) continue;
        if (committed || cs.kept_new) {
            try {
                h_.cache_script(cs.handler, cs.handler_script);
            } catch (const std::exception& e) {
                warn("WARNING: could not keep the handler script of " + cs.component + " (" + e.what() +
                     "): get_version falls back to the installed handler");
            }
        }
    }
    for (const auto& cs : st.components) {
        if (!cs.handler_script.empty()) h_.prune_scripts(cs.handler, {});
    }
}

// ------------------------------------------------- [SM-7] rolling back

// Undo every component, in reverse order:
//   irreversible and applied                       -> NOT rolled back: kept new (PARTIAL_IRREVERSIBLE)
//   activated (or apply/rollback was in progress)  -> rollback
//   staged    (or install/abort was in progress)   -> abort
//   pending / already undone                       -> nothing
// A failed rollback leaves that component's status unchanged so a retry
// (--rollback, or the next --boot-check) repeats it.
//
// `why` decides what happens to the release (FC-2):
//   TRANSIENT (incl. INTERRUPTED)  not marked failed; verified downloads kept
//                                  -- the service tries again later
//   RELEASE_FATAL / DEVICE_FATAL   marked failed (circuit breaker count),
//                                  downloads removed
int Updater::unwind(State& st, Failure why, bool automatic) {
    automatic = automatic || service_;
    if (why.time.empty()) why.time = utc_now();
    const bool resuming = st.phase == Phase::RollingBack || st.phase == Phase::RecoveryFailed;
    if (!resuming || st.last_failure.empty()) st.last_failure = why;
    if (st.reason.empty() || !resuming) st.reason = why.message;
    const Failure cause = st.last_failure;
    warn("\n*** ROLLING BACK release " + st.release_id + ": " + cause.summary() + " ***");
    ota_state("ROLLING_BACK", cause.code);
    st.phase = Phase::RollingBack;
    save_state(paths_.state_file, st);
    LiveStatus::get().failure(cause);

    bool any_failed = false;
    bool any_kept = false;
    bool reboot_needed = false;
    Failure device_failure;
    for (auto it = st.components.rbegin(); it != st.components.rend(); ++it) {
        CompState& cs = *it;
        const bool in_progress = st.current_component == cs.component;
        const std::string step = in_progress ? st.current_step : "";

        if (cs.kept_new || (cs.irreversible && cs.status == CompStatus::Activated && step != "apply")) {
            // Applied and impossible to roll back: keep it, say so (D2 a).
            if (!cs.kept_new) {
                cs.kept_new = true;
                warn("[" + cs.component + "] IRREVERSIBLE: stays on " + quote(cs.to_version) + " (can't be rolled back)");
            }
            any_kept = true;
            save_state(paths_.state_file, st);
            continue;
        }
        if (cs.status == CompStatus::Activated || step == "apply" || step == "rollback" ||
            (step == "get_version" && cs.status == CompStatus::Activated)) {
            say("[" + cs.component + "] rollback via " + cs.handler + " to " + quote(cs.from_version) + " ...");
            const StepResult r =
                run_step(st, cs, "rollback", [&](const HandlerTarget& t) { return h_.rollback(t); });
            if (r.ok()) {
                cs.status = CompStatus::RolledBack;
                cs.last_error.clear();
                if (cs.reboot_required && cs.booted_new) reboot_needed = true;
                record_installed(cs.component, cs.from_version);  // R5: back on the old version
            } else if (cs.irreversible && r.failure.code == "ROLLBACK_IMPOSSIBLE") {
                // The interrupted / failed apply did change the target after all.
                cs.kept_new = true;
                any_kept = true;
                cs.last_error = r.detail;
                warn("[" + cs.component + "] IRREVERSIBLE: the handler can't roll it back -- left as it is");
            } else {
                cs.last_error = r.detail;
                any_failed = true;
                device_failure = r.failure;
                warn("[" + cs.component + "] ROLLBACK FAILED: " + r.failure.summary());
            }
            end_step(st);
            save_state(paths_.state_file, st);
        } else if (cs.status == CompStatus::Staged || step == "install" || step == "abort") {
            const StepResult r = run_step(st, cs, "abort", [&](const HandlerTarget& t) { return h_.abort(t); });
            if (!r.ok()) {
                // The staged image is not active: the device still runs the old version.
                cs.last_error = "abort: " + r.detail;
                warn("[" + cs.component + "] abort failed (" + r.detail + ") -- staged image left in place, not active");
            }
            cs.status = CompStatus::Aborted;
            end_step(st);
            save_state(paths_.state_file, st);
        }
    }

    for (const auto& cs : st.components) {
        if (cs.kept_new) record_installed(cs.component, cs.to_version);  // really runs its new version
    }
    // R13: aborted by the user (the flag, or a step that failed while it was set).
    const bool aborted = cause.code == "ABORTED_BY_USER" || abort_requested();
    if (aborted) {
        warn("OTA ABORTED by user (" + paths_.abort_flag.string() + ")");
        clear_abort();
    }

    LiveStatus& live = LiveStatus::get();
    if (any_failed || (any_kept && automatic)) {
        // [SM-8] DEVICE_FATAL: stop all automatic actions; keep the evidence.
        st.last_failure = any_failed ? device_failure
                                     : make_failure(FailureClass::DeviceFatal, "PARTIAL_IRREVERSIBLE",
                                                    "an irreversible component was applied and something failed after it: " +
                                                        cause.summary());
        st.phase = Phase::RecoveryFailed;
        save_state(paths_.state_file, st);
        write_last_update(st, any_failed ? "recovery_failed" : "partial_irreversible");
        record_finished(st.sequence);
        mark_failed(st, st.last_failure, true);
        show_pipeline(st, "RECOVERY FAILED");
        live.service("recovery_failed");
        live.failure(st.last_failure);
        live.flush(true);
        {
            OtaResult r = summary_from_state(st);
            print_summary(r, "RECOVERY FAILED (" + st.last_failure.code + ")");
        }
        warn("\n!!! RECOVERY FAILED -- " + std::string(class_name(st.last_failure.cls)) + " " + st.last_failure.code +
             ": the device runs a MIX of old and new versions. !!!");
        for (const auto& cs : st.components) {
            warn("    " + cs.component + ": " +
                 (cs.kept_new ? "NEW " + cs.to_version + " (kept, irreversible)"
                  : cs.status == CompStatus::RolledBack || cs.status == CompStatus::Aborted
                      ? "old " + cs.from_version
                      : std::string(status_name(cs.status)) + " -- check it"));
        }
        warn("State kept in " + paths_.state_file.string() + "; see `nexrev_update --status`.");
        warn(any_failed ? "Fix the cause, then retry with `nexrev_update --rollback`."
                        : "Once checked, `nexrev_update --rollback` acknowledges it and ends the update.");
        return kExitRecoveryFailed;
    }

    // Clean (or, after a manual --rollback, partial but acknowledged) end.
    const bool fatal = !aborted && (cause.cls == FailureClass::ReleaseFatal || cause.cls == FailureClass::DeviceFatal);
    write_last_update(st, aborted ? "aborted" : any_kept ? "partial_irreversible" : "rolled_back");
    record_finished(st.sequence);
    if (fatal) mark_failed(st, cause, true);
    // An aborted release is not retried automatically: remembered (without
    // counting for the circuit breaker) until the manifest changes or --retry.
    if (aborted) mark_failed(st, make_failure(FailureClass::Transient, "ABORTED_BY_USER", "aborted by the user"), false);
    keep_handler_scripts(st, false);
    remove_state(paths_.state_file);
    // Verified downloads are kept after a RELEASE_FATAL failure too: a --retry
    // (or a manifest replay) of the same release reuses them only if they still
    // match size + sha256 (R10), instead of fetching them again -- minutes per
    // MB over LTE. They go with the next commit, or when the next download plan
    // does not need them (prune_downloads).
    if (!fatal && !aborted) {
        release_retry_ = true;  // TRANSIENT: the service tries this release again (backoff)
    }
    show_pipeline(st, aborted ? "aborted" : any_kept ? "partially rolled back" : "rolled back");
    ota_state("ROLLED_BACK", any_kept ? "except the irreversible component(s) already applied" : "");
    {
        OtaResult r = summary_from_state(st);
        print_summary(r, aborted ? "ABORTED" : "ROLLED BACK");
    }
    live.service("idle");
    live.phase("");
    live.flush(true);
    warn("\nRelease " + st.release_id + (any_kept ? " was rolled back EXCEPT its irreversible component(s)."
                                                  : " was rolled back -- the device is back on its previous versions."));
    if (aborted) {
        warn("Aborted: the release is not retried automatically -- publish a new manifest or run `nexrev_update --retry`.");
    } else if (fatal) {
        warn("Failure " + cause.code + " (" + class_name(cause.cls) + "): the release is marked failed and not retried "
             "automatically.");
    } else {
        warn("Failure " + cause.code + " is TRANSIENT: the release is NOT marked failed; verified downloads are kept and "
             "the update service tries again later.");
    }
    if (reboot_needed) {
        if (automatic && !cfg_.reboot_command.empty()) {
            warn("Rebooting to return to the previous rootfs: " + cfg_.reboot_command);
            ProcessOptions opts;
            opts.timeout_seconds = 60;
            try {
                run_process({"/bin/sh", "-c", cfg_.reboot_command}, opts);
            } catch (const std::exception& e) {
                warn(std::string("reboot command failed: ") + e.what());
            }
        } else {
            warn("REBOOT REQUIRED to return to the previous rootfs.");
        }
    }
    return kExitFailed;
}

// ------------------------------------------------- commands

int Updater::commit() {
    auto st = load_state(paths_.state_file);
    if (!st) {
        say("Nothing pending commit.");
        return kExitOk;
    }
    print_state(*st);
    switch (st->phase) {
        case Phase::Committing:
            return do_commit(*st);
        case Phase::AwaitingCommit: {
            if (st->user_paused) {
                say("--commit: ends the pause for user_input");
                st->user_paused = false;
                st->user_pauses_off = true;
                save_state(paths_.state_file, *st);
            }
            Failure f;
            if (!verify_active(*st, f)) return unwind(*st, f, false);
            // A manual commit is the human's health check. Irreversible
            // components are applied now, verified, then everything commits.
            if (any_irreversible_pending(*st)) return activate_irreversible(*st, false);
            return do_commit(*st);
        }
        case Phase::AwaitingReboot:
            warn("error: reboot first -- the rootfs update takes effect on the next boot, and --boot-check verifies it");
            return kExitBusy;
        default:
            warn(std::string("error: can't commit in phase ") + phase_name(st->phase) + " -- use --rollback");
            return kExitBusy;
    }
}

int Updater::rollback() {
    auto st = load_state(paths_.state_file);
    if (!st) {
        say("No update in progress -- nothing to roll back.");
        return kExitOk;
    }
    print_state(*st);
    if (st->phase == Phase::Committing) {
        warn("error: committing has already started and is forward-only -- run --commit to finish it");
        return kExitBusy;
    }
    // Manual rollback: the release is marked failed (a human decided).
    return unwind(*st, make_failure(FailureClass::ReleaseFatal, "MANUAL_ROLLBACK", "manual rollback requested"), false);
}

// [SM-9] Runs early in every boot (nexrev-boot-check.service).
int Updater::boot_check() {
    std::optional<State> loaded;
    try {
        loaded = load_state(paths_.state_file);
    } catch (const Fatal& e) {
        warn("!!! " + make_failure(FailureClass::DeviceFatal, "STATE_CORRUPT", e.what()).summary() +
             " -- nothing done; keep the file for analysis, fix or remove it by hand !!!");
        return kExitRecoveryFailed;
    }
    if (!loaded) return kExitOk;  // normal boot: no update in progress
    State& st = *loaded;

    say("=== boot check: release " + st.release_id + ", phase " + phase_name(st.phase) + " ===");
    if (st.phase == Phase::RecoveryFailed) {
        warn("a previous recovery failed (" + st.last_failure.code +
             ") -- manual intervention needed (see --status, retry with --rollback)");
        return kExitRecoveryFailed;
    }
    ++st.boot_check_attempts;
    save_state(paths_.state_file, st);
    if (st.boot_check_attempts > cfg_.boot_check_max_attempts) {
        st.phase = Phase::RecoveryFailed;
        st.last_failure = make_failure(FailureClass::DeviceFatal, "RECOVERY_LOOP",
                                       "boot check gave up after " + std::to_string(cfg_.boot_check_max_attempts) +
                                           " attempts");
        st.reason += " (boot check gave up after " + std::to_string(cfg_.boot_check_max_attempts) + " attempts)";
        save_state(paths_.state_file, st);
        write_last_update(st, "recovery_failed");
        warn("RECOVERY FAILED: " + st.last_failure.summary() + " -- manual intervention needed");
        return kExitRecoveryFailed;
    }

    switch (st.phase) {
        case Phase::Staging:
        case Phase::Activating:
        case Phase::ActivatingIrreversible:
        case Phase::RollingBack:
        case Phase::Committing:
            return recover_interrupted(st);
        case Phase::AwaitingReboot: {
            for (auto& cs : st.components) {
                if (!cs.reboot_required || cs.status != CompStatus::Activated) continue;
                if (skip_verify(cfg_, cs.component)) {  // development switch: trusted after apply
                    cs.booted_new = true;
                    record_installed(cs.component, cs.to_version);
                    continue;
                }
                std::string v;
                const StepResult r =
                    run_step(st, cs, "get_version", [&](const HandlerTarget& t) { return h_.get_version(t, v); });
                if (!r.ok()) return unwind(st, r.failure, true);
                if (v != cs.to_version) {
                    return unwind(st,
                                  make_failure(FailureClass::ReleaseFatal, "BOOT_FAILED",
                                               cs.component + " is still on " + quote(v) +
                                                   " after the reboot -- the new image did not boot (bootloader fell back)",
                                               cs.component, "get_version"),
                                  true);
                }
                cs.booted_new = true;
                record_installed(cs.component, cs.to_version);  // R5: verified after the reboot
            }
            say("new rootfs booted");
            st.phase = Phase::AwaitingCommit;
            save_state(paths_.state_file, st);
            // R4: the user may want to confirm before the update goes on.
            if (!user_gate(st)) {
                show_pipeline(st, "waiting for user_input");
                return kExitOk;
            }
            [[fallthrough]];
        }
        case Phase::AwaitingCommit: {
            Failure f;
            if (!verify_active(st, f)) return unwind(st, f, true);
            st.boot_check_attempts = 0;
            save_state(paths_.state_file, st);
            show_pipeline(st);
            say(cfg_.health_check.empty() ? "components on their new versions -- waiting for a manual --commit / --rollback"
                                          : "components on their new versions -- the update service runs the health check");
            return kExitOk;
        }
        case Phase::RecoveryFailed:
            break;
    }
    return kExitRecoveryFailed;
}

// A state file in STAGING / ACTIVATING / ACTIVATING_IRREVERSIBLE /
// ROLLING_BACK / COMMITTING with no updater running: the run that wrote it
// died (power loss, crash, kill). An abrupt end while touching the device
// is TRANSIENT (undo, keep the downloads, try again) -- but only
// retry.max_attempts times for the same manifest.
int Updater::recover_interrupted(State& st) {
    switch (st.phase) {
        case Phase::Staging:
        case Phase::Activating:
        case Phase::ActivatingIrreversible: {
            ReleaseHistory h = load_release_history(paths_.releases);
            const int n = ++h.interrupted[st.manifest_sha256];
            if (!h.seen.count(st.manifest_sha256)) h.seen[st.manifest_sha256] = unix_now();
            try {
                save_release_history(paths_.releases, h);
            } catch (const Fatal&) {
            }
            const std::string where = std::string(phase_name(st.phase)) +
                                      (st.current_step.empty() ? "" : ", in " + st.current_component + " " + st.current_step +
                                                                          " attempt " + std::to_string(st.current_attempt));
            Failure f = n >= cfg_.retry.max_attempts
                            ? make_failure(FailureClass::ReleaseFatal, "INTERRUPTED_REPEATEDLY",
                                           "update was cut short " + std::to_string(n) + " times (power loss or crash), last during " + where)
                            : make_failure(FailureClass::Transient, "INTERRUPTED_POWER_LOSS",
                                           "update was cut short during " + where + " (power loss or crash; " +
                                               std::to_string(n) + "/" + std::to_string(cfg_.retry.max_attempts) + ")");
            return unwind(st, f, true);
        }
        case Phase::RollingBack:
            return unwind(st, st.last_failure.empty() ? make_failure(FailureClass::Transient, "INTERRUPTED", "resuming an interrupted rollback")
                                                      : st.last_failure,
                          true);
        case Phase::Committing:
            return do_commit(st);
        default:
            return kExitOk;
    }
}

int Updater::retry() {
    ReleaseHistory h = load_release_history(paths_.releases);
    if (h.failed.empty() && !h.paused) {
        say("No failed releases recorded -- nothing to clear.");
        return kExitOk;
    }
    for (const auto& f : h.failed) {
        say("cleared: " + f.release_id + " (sequence " + std::to_string(f.sequence) + ", failed " + f.at +
            (f.code.empty() ? "" : ", " + f.code) + ")");
    }
    if (h.paused) say("circuit breaker reset: automatic updates resume (" + h.paused_reason + ")");
    h.failed.clear();
    h.paused = false;
    h.consecutive_fatal = 0;
    h.interrupted.clear();
    save_release_history(paths_.releases, h);
    say("The update service will try these releases again at its next check.");
    return kExitOk;
}

int Updater::resume() {
    ReleaseHistory h = load_release_history(paths_.releases);
    if (!h.paused) {
        say("Automatic updates are not paused.");
        return kExitOk;
    }
    say("circuit breaker reset: automatic updates resume (was: " + h.paused_reason + ")");
    h.paused = false;
    h.consecutive_fatal = 0;
    save_release_history(paths_.releases, h);
    return kExitOk;
}

// ------------------------------------------------- service mode

// R3: the poll interval, from <state_dir>/poll_interval (10..900 s); the
// config's poll_interval_s when the file is missing. Re-read every second
// while idle; returns true when it changed (then the manifest is checked
// right away).
// R3 / D17 / D21: <state_dir>/poll_interval -- seconds (10..900), or -1 =
// updates paused. Anything else is rejected and the current value kept (at
// start: the config default). True when the effective setting changed (the
// caller then checks right away).
bool Updater::reload_interval() {
    constexpr int kMin = 10, kMax = 900;
    const auto text = read_file_opt(paths_.poll_interval);
    const std::string sig = text ? "=" + *text : std::string("(missing)");
    if (sig == interval_sig_) return false;
    const bool first = interval_sig_.empty();
    interval_sig_ = sig;
    const int old_value = interval_s_;
    const bool old_paused = paused_;
    if (first) interval_s_ = cfg_.poll_interval_s;
    if (!text) {
        interval_s_ = cfg_.poll_interval_s;
        paused_ = false;
    } else {
        const std::string v = strip(*text);
        const bool digits = !v.empty() && v.size() <= 9 && std::all_of(v.begin(), v.end(), [](unsigned char c) { return std::isdigit(c); });
        const int n = digits ? std::stoi(v) : 0;
        if (v == "-1") {
            paused_ = true;
        } else if (digits && n >= kMin && n <= kMax) {
            interval_s_ = n;
            paused_ = false;
        } else {
            warn("poll_interval " + quote(v) + " rejected (allowed " + std::to_string(kMin) + ".." + std::to_string(kMax) +
                 " or -1): keeping " + (paused_ ? std::string("updates paused") : std::to_string(interval_s_) + " s"));
            return false;
        }
    }
    if (paused_ && (first || !old_paused)) {
        say("updates paused (poll_interval -1): no manifest checks until it changes");
        return !first;
    }
    if (first) return false;
    if (old_paused && !paused_) {
        say("updates resumed: poll interval " + std::to_string(interval_s_) + " s, checking now");
        return true;
    }
    if (paused_ || old_value == interval_s_) return false;
    say("poll interval changed " + std::to_string(old_value) + " → " + std::to_string(interval_s_) + " s, next check in " +
        std::to_string(interval_s_) + " s" + (text ? "" : " (" + paths_.poll_interval.string() + " removed: default)"));
    return true;
}

// D24: the device props changed (e.g. hw_model switched on a dev board):
// an unchanged manifest is evaluated again.
void Updater::reload_props() {
    if (cfg_.props_dir.empty()) return;
    std::vector<std::string> warnings;
    const Props now = load_props(cfg_.props_dir, cfg_.prop_overrides, warnings);
    if (now == props_) return;
    say("device props changed: " + describe_props(props_) + " → " + describe_props(now) + " -- the manifest is evaluated again");
    props_ = now;
    h_.set_props(now);
    force_eval_ = true;
}

int Updater::daemon(int jitter_s) {
    service_ = true;
    reload_interval();
    LiveStatus& live = LiveStatus::get();
    live.service("idle");
    say(std::string("=== nexrev_update service") + (kDebugBuild ? " (DEBUG build)" : "") + ": checking " +
        (cfg_.url.empty() ? std::string("(no url configured!)") : cfg_.url) + " every " + std::to_string(interval_s_) +
        "s (" + paths_.poll_interval.string() + ")" + (jitter_s > 0 ? " +/-" + std::to_string(jitter_s) + "s" : "") +
        ", reboot_policy " + cfg_.reboot_policy + ", commit " + (cfg_.health_check.empty() ? "manual" : "via health check") +
        " ===");
    say("    retries: " + std::to_string(cfg_.retry.max_attempts) + " attempts per step (backoff " +
        std::to_string(cfg_.retry.base_s) + "s..." + std::to_string(cfg_.retry.cap_s) + "s), release retry up to " +
        std::to_string(cfg_.retry.release_retry_cap_s) + "s, publish window " + std::to_string(cfg_.retry.publish_window_s) +
        "s, circuit breaker " + std::to_string(cfg_.retry.circuit_breaker_releases) + " releases; live status " +
        LiveStatus::get().file().string());
    say("    user files: " + paths_.poll_interval.string() + ", " + paths_.check_now.string() + ", " +
        paths_.user_input.string() + ", " + paths_.abort_flag.string() + "; installed versions: " + paths_.installed.string() +
        "; device props: " + cfg_.props_dir.string());
    if (paused_) say("updates paused (poll_interval -1): no manifest checks until it changes");
    try {
        if (const auto st = load_state(paths_.state_file)) {
            say(std::string("resuming at state=") + ota_state_name(st->phase) + " (" + phase_name(st->phase) + ", release " +
                st->release_id + ")");
        }
    } catch (const Fatal&) {
    }
    live.ready();
    live.flush(true);
    // Initial random delay: devices that power up together don't all check at once.
    if (jitter_s > 0 && !sleep_interruptible(std::uniform_int_distribution<int>(0, jitter_s)(rng()))) return kExitOk;
    while (!interrupted()) {
        daemon_cycle();
        if (interrupted()) break;
        int wait = interval_s_;
        if (jitter_s > 0) wait += std::uniform_int_distribution<int>(-jitter_s, jitter_s)(rng());
        wait = std::max(1, wait);
        live.next_check_in(wait);
        live.flush(true);
        // Wait in 1 s steps: a new poll_interval (R3) or an abort flag (R13)
        // is acted upon right away.
        for (int i = 0; i < wait && !interrupted(); ++i) {
            if (!sleep_interruptible(1)) break;
            if (reload_interval()) break;
            if (exists_quiet(paths_.check_now)) break;  // D18
            if (abort_requested()) {
                std::optional<State> st;
                try {
                    st = load_state(paths_.state_file);
                } catch (const Fatal&) {
                }
                // An update waiting for a reboot / commit / the user: the next
                // cycle aborts it. Otherwise (e.g. RECOVERY_FAILED) leave it.
                if (st && (st->phase == Phase::AwaitingReboot || st->phase == Phase::AwaitingCommit)) break;
                if (st) continue;
                say("abort flag set while idle: cleared");
                clear_abort();
            }
        }
    }
    say("nexrev_update service stopping");
    live.service("stopped");
    live.flush(true);
    LiveStatus::notify("STOPPING=1");
    return kExitOk;
}

void Updater::note(const std::string& message, bool is_error) {
    if (message == last_note_) return;
    last_note_ = message;
    if (is_error) warn(message);
    else say(message);
}

// One check. Holds the lock only for its duration, so --status, --commit,
// --rollback (and a manual update) work while the service runs.
void Updater::daemon_cycle() {
    FileLock lock;
    if (!lock.try_lock(paths_.lock_file, "pid " + std::to_string(::getpid()) + ": nexrev_update --daemon")) {
        note("another nexrev_update is busy (" + lock_holder(paths_.lock_file) + ") -- skipping checks until it is done");
        return;
    }
    std::optional<State> st;
    try {
        st = load_state(paths_.state_file);
    } catch (const Fatal& e) {
        // DEVICE_FATAL STATE_CORRUPT: no automatic action; keep the file as evidence.
        const Failure f = make_failure(FailureClass::DeviceFatal, "STATE_CORRUPT", e.what());
        LiveStatus::get().service("recovery_failed");
        LiveStatus::get().failure(f);
        LiveStatus::get().flush(true);
        note("!!! " + f.summary() + " -- automatic updates stopped; fix or remove the file by hand !!!", true);
        return;
    }
    // D18: check_now -- one check now, also while paused; not during an update.
    bool check_now = false;
    if (exists_quiet(paths_.check_now)) {
        std::error_code ec;
        fs::remove(paths_.check_now, ec);
        if (st) {
            say(std::string("check_now ignored: an update is in progress (") + phase_name(st->phase) + ")");
        } else {
            say("check_now: checking the manifest now");
            check_now = true;
            force_eval_ = true;
        }
    }
    try {
        if (st) {
            handle_in_progress(*st);
        } else if (paused_ && !check_now) {
            LiveStatus::get().service("paused");
            LiveStatus::get().flush(true);
        } else {
            reload_props();
            poll_once();
        }
    } catch (const Fatal& e) {
        note(e.what(), true);
    } catch (const std::exception& e) {
        note(std::string("error: ") + e.what(), true);
    }
}

// An update is in progress: move it forward instead of looking for a new one.
void Updater::handle_in_progress(State& st) {
    LiveStatus& live = LiveStatus::get();
    pipeline_from_state(st);
    // R13: abort while waiting for the reboot / the commit.
    if ((st.phase == Phase::AwaitingReboot || st.phase == Phase::AwaitingCommit) && abort_requested()) {
        last_note_.clear();
        live.service("updating");
        unwind(st, abort_failure(std::string(phase_name(st.phase)) + (st.user_paused ? " (paused for user_input)" : "")), true);
        return;
    }
    switch (st.phase) {
        case Phase::AwaitingReboot:
            live.service("waiting");
            // Reboot policy. A maintenance window, or a "can_reboot" veto by the
            // application, would be checked here before rebooting.
            if (cfg_.reboot_policy == "never") {
                note("release " + st.release_id + " is AWAITING_REBOOT -- reboot_policy \"never\": waiting for a manual reboot");
            } else if (cfg_.reboot_command.empty()) {
                note("release " + st.release_id + " is AWAITING_REBOOT but no \"reboot_command\" is configured -- "
                     "waiting for a manual reboot", true);
            } else if (!reboot_requested_) {
                reboot_requested_ = true;
                last_note_.clear();
                say("release " + st.release_id + " is AWAITING_REBOOT -- rebooting now (reboot_policy \"immediate\"): " +
                    cfg_.reboot_command);
                ProcessOptions opts;
                opts.timeout_seconds = 60;
                ProcessResult r;
                try {
                    r = run_process({"/bin/sh", "-c", cfg_.reboot_command}, opts);
                } catch (const std::exception& e) {
                    r.returncode = -1;
                    r.err = e.what();
                }
                if (r.returncode != 0) {
                    warn("reboot command failed (exit " + std::to_string(r.returncode) + ") " + strip(r.err) +
                         " -- waiting for a manual reboot");
                }
            } else {
                note("release " + st.release_id + " is AWAITING_REBOOT -- reboot already requested, waiting");
            }
            live.flush(true);
            return;
        case Phase::AwaitingCommit:
            // R4: paused after the reboot (the boot check started the pause)
            // until user_input says go on, or the time limit. Checked every
            // second; an abort ends the pause.
            if (st.user_paused) {
                last_note_.clear();
                live.service("waiting");
                while (!user_gate(st)) {
                    if (abort_requested()) {
                        live.service("updating");
                        unwind(st, abort_failure("the pause for user_input"), true);
                        return;
                    }
                    const long long left = cfg_.user_input_timeout_s - (unix_now() - st.user_wait_since);
                    live.message("waiting for user_input (" + std::to_string(std::max(0LL, left) / 60) + " min left)");
                    live.flush(false);
                    if (!sleep_interruptible(1)) return;
                }
            }
            if (cfg_.health_check.empty()) {
                live.service("waiting");
                live.flush(true);
                note("release " + st.release_id + " is AWAITING_COMMIT (manual mode) -- waiting for --commit or --rollback");
                return;
            }
            last_note_.clear();
            live.service("updating");
            health_then_commit(st, true);
            return;
        case Phase::RecoveryFailed:
            live.service("recovery_failed");
            live.failure(st.last_failure);
            live.flush(true);
            note("release " + st.release_id + " is in RECOVERY_FAILED (" + st.last_failure.code +
                 ") -- manual intervention needed (see --status)", true);
            return;
        default:
            last_note_.clear();
            live.service("updating");
            say("found an interrupted update (" + std::string(phase_name(st.phase)) + ") -- recovering");
            recover_interrupted(st);
            return;
    }
}

// FC-6: after a TRANSIENT failure the same release (or the manifest fetch)
// is tried again after interval * 2^(k-1), capped, +/- 20 %. A new manifest
// resets k.
void Updater::schedule_release_retry(const std::string& key, const std::string& why) {
    if (key != backoff_key_) {
        backoff_key_ = key;
        backoff_k_ = 0;
    }
    ++backoff_k_;
    const double base = interval_s_ * std::pow(2.0, std::min(backoff_k_ - 1, 20));
    const int wait = jittered(std::min<double>(cfg_.retry.release_retry_cap_s, base));
    retry_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(wait);
    say("(TRANSIENT failure #" + std::to_string(backoff_k_) + (key == "fetch" ? " fetching the manifest" : "") + ": " + why +
        " -- next attempt in about " + std::to_string(wait) + "s; nothing was marked failed)");
    LiveStatus::get().next_check_in(wait);
    LiveStatus::get().service("waiting");
    LiveStatus::get().flush(true);
}

void Updater::reset_release_retry() {
    backoff_key_.clear();
    backoff_k_ = 0;
    retry_at_ = std::chrono::steady_clock::time_point::max();
}

// Check the manifest URL; act only if it changed.
void Updater::poll_once() {
    LiveStatus& live = LiveStatus::get();
    if (cfg_.url.empty()) {
        note("error: no \"url\" configured in " + cfg_.config_path.string() + " -- nothing to check", true);
        return;
    }
    // FC-8 / FC-10: paused by the circuit breaker -> no automatic action.
    {
        const ReleaseHistory h = load_release_history(paths_.releases);
        if (h.paused) {
            live.service("paused");
            live.flush(true);
            note("automatic updates are PAUSED (circuit breaker: " + h.paused_reason +
                 ") -- `nexrev_update --resume` or `--retry` to continue", true);
            return;
        }
    }
    const auto urls = split_manifest_url(cfg_.url);
    const fs::path incoming = paths_.downloads / "incoming";
    fs::create_directories(incoming);
    const auto now = std::chrono::steady_clock::now();

    // `nexrev_update --retry` (another process) cleared the failed mark of the
    // manifest we last acted on: forget it, so it is evaluated again.
    if (!evaluated_sha_.empty()) {
        const bool failed_now = load_release_history(paths_.releases).find_failed(evaluated_sha_) != nullptr;
        if (evaluated_was_failed_ && !failed_now) {
            say("failed-release mark cleared (--retry) -- checking the manifest again");
            evaluated_sha_.clear();
            etag_url_.clear();
            etag_.clear();
            last_modified_.clear();
            reset_release_retry();
        }
        evaluated_was_failed_ = failed_now;
    }
    // Manifest fetch failing (server down / 404 / 503): don't even ask before
    // the backoff has passed.
    if (backoff_key_ == "fetch" && now < retry_at_) return;

    live.service("checking");
    live.flush(true);
    DownloadOptions opts;
    opts.quiet = true;
    opts.stall_timeout_seconds = cfg_.download_stall_timeout_s;
    opts.max_bytes = kMaxManifestBytes;
    opts.ca_bundle = cfg_.ca_bundle;
    opts.on_tick = [] { LiveStatus::get().tick(); };
    const bool forced = force_eval_;  // D24: check_now / props changed
    force_eval_ = false;
    if (etag_url_ == urls.first && !forced) {
        opts.if_none_match = etag_;
        opts.if_modified_since = last_modified_;
    }
    DownloadResult got;
    try {
        got = download(urls.first, incoming / "manifest.json", opts);
    } catch (const DownloadError& e) {
        // Always TRANSIENT for the manifest itself (D5: a 404 may be a server
        // mid-publish or temporarily removed): back off and try again.
        const Failure f = make_failure(FailureClass::Transient, e.code == "FILE_NOT_FOUND" ? "MANIFEST_NOT_FOUND" : e.code,
                                       e.what(), "", "download");
        live.failure(f);
        warn("manifest check failed: " + f.summary());
        schedule_release_retry("fetch", f.code);
        return;
    }
    if (backoff_key_ == "fetch") reset_release_retry();
    if (got.not_modified) {  // HTTP 304: nothing changed on the server
        live.service("idle");
        return;
    }

    const std::string text = read_file(incoming / "manifest.json");
    Sha256 digest;
    digest.update(text.data(), text.size());
    const std::string sha = digest.hex_digest();
    // Same content as last time (server without ETag support, or the
    // backoff after a TRANSIENT failure has not passed yet).
    if (sha == evaluated_sha_ && now < retry_at_ && !forced) {
        live.service(backoff_key_ == sha ? "waiting" : "idle");
        return;
    }
    if (!backoff_key_.empty() && backoff_key_ != sha) {
        say("new manifest -- retry backoff reset");
        reset_release_retry();
    }

    std::optional<std::string> sig;
    if (cfg_.require_signature) {
        opts.max_bytes = kMaxSignatureBytes;
        opts.if_none_match.clear();
        opts.if_modified_since.clear();
        try {
            download(urls.first + ".sig", incoming / "manifest.json.sig", opts);
            sig = read_file(incoming / "manifest.json.sig");
        } catch (const DownloadError& e) {
            // Signature not published yet (or cached): TRANSIENT, re-download
            // the manifest too at the next attempt.
            manifest_sha_ = sha;
            note_seen(sha);
            Failure f = make_failure(window_class(), e.code, std::string("manifest signature: ") + e.what(), "", "download");
            live.failure(f);
            warn("manifest signature download failed: " + f.summary());
            evaluated_sha_ = sha;
            etag_url_.clear();
            if (f.cls == FailureClass::Transient) {
                schedule_release_retry(sha, f.code);
            } else {
                mark_failed_preflight(f);
                retry_at_ = std::chrono::steady_clock::time_point::max();
            }
            return;
        }
    }

    // R2: the device's and the server's release, once after start; later
    // only a change is logged.
    {
        std::string label = "(unparsable manifest)";
        std::string id;
        try {
            const Manifest m = parse_manifest(text, "manifest.json");
            id = m.release_id;
            label = m.release_id + " (seq " + std::to_string(m.sequence) + ")";
        } catch (const Fatal&) {
        }
        // D27: the first check's "Manifest fetched" line (run_release) says
        // what the device and the server have; after that a change is named.
        if (!first_check_logged_) {
            first_check_logged_ = true;
        } else if (label != last_server_release_) {
            const std::string old_id = last_server_release_.substr(0, last_server_release_.find(" (seq "));
            const bool same_id = !id.empty() && old_id == id;
            say("Manifest change detected: " + (same_id ? last_server_release_ : old_id) + " → " + (same_id ? label : id.empty() ? label : id));
        }
        last_server_release_ = label;
    }

    last_note_.clear();
    say();
    say("=== " + utc_now() + ": new manifest at " + urls.first + " ===");
    local_dir_.reset();
    Outcome outcome;
    run_release(text, sig, outcome);

    evaluated_sha_ = sha;
    if (outcome == Outcome::RetryLater || release_retry_) {
        // Nothing marked failed: look at it again later, with a fresh
        // (unconditional) download of the manifest -- a corrected one is
        // picked up (FC-9).
        etag_url_.clear();
        etag_.clear();
        last_modified_.clear();
        schedule_release_retry(sha, LiveStatus::get().pipeline_line().empty() ? "pre-flight" : "update undone");
        return;
    }
    reset_release_retry();
    etag_url_ = urls.first;
    etag_ = got.etag;
    last_modified_ = got.last_modified;
    if (outcome == Outcome::Started) {
        if (auto st = load_state(paths_.state_file)) handle_in_progress(*st);
    }
    evaluated_was_failed_ = load_release_history(paths_.releases).find_failed(sha) != nullptr;
    if (!load_state(paths_.state_file)) {
        live.service("idle");
        live.flush(true);
    }
}

// nexrev_update --health-check: run the health check of an update awaiting
// commit by hand (the update service does this by itself).
int Updater::health_check() {
    auto st = load_state(paths_.state_file);
    if (!st || st->phase != Phase::AwaitingCommit) {
        say(st ? std::string("phase ") + phase_name(st->phase) + " -- nothing for the health check to do"
               : "No update awaiting commit.");
        return kExitOk;
    }
    if (cfg_.health_check.empty()) {
        say("No health_check configured (manual mode) -- run --commit or --rollback.");
        return kExitOk;
    }
    return health_then_commit(*st, true);
}

// ------------------------------------------------- --status / --follow

namespace {

std::string mtime_utc(const fs::path& p) {
    struct stat sb {};
    if (::stat(p.c_str(), &sb) != 0) return "";
    std::tm tm{};
    gmtime_r(&sb.st_mtime, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string jstr(const Json& j, const char* k) {
    const Json* v = j.find(k);
    if (!v) return "";
    if (v->is_string()) return v->as_string();
    if (v->is_number()) return std::to_string(static_cast<long long>(v->as_number()));
    return "";
}

}  // namespace

int Updater::versions() {
    const InstalledVersions iv = installed();
    say("releaseId : " + (iv.release_id.empty() ? std::string("(none recorded)")
                                                : iv.release_id + " (seq " +
                                                      (iv.sequence ? std::to_string(iv.sequence) : std::string("unknown")) + ")"));
    // D26: components the current release (the cached manifest) doesn't manage on this device.
    std::optional<Manifest> m;
    if (const auto text = read_file_opt(paths_.manifest)) {
        try {
            m = parse_manifest(*text, paths_.manifest.string());
        } catch (const Fatal&) {
        }
    }
    if (iv.components.empty()) say("components: (none recorded)");
    std::size_t width = 0;
    for (const auto& [component, version] : iv.components) width = std::max(width, component.size());
    for (const auto& entry : iv.components) {
        const std::string& component = entry.first;
        const std::string& version = entry.second;
        std::string note;
        if (m) {
            const auto it = std::find_if(m->components.begin(), m->components.end(),
                                         [&](const Component& c) { return c.name == component; });
            std::string why;
            if (it == m->components.end()) note = "(not in release " + m->release_id + ")";
            else if (!it->enabled) note = "(disabled in the release)";
            else if (!is_compatible(it->compatibility, props_, why)) note = "(not in this release for this device: " + why + ")";
        }
        say("  " + component + std::string(width - component.size() + 2, ' ') + version + (note.empty() ? "" : "   " + note));
    }
    say("updated   : " + (iv.updated_at.empty() ? std::string("-") : iv.updated_at) + "  (" + paths_.installed.string() + ")");
    return kExitOk;
}

int Updater::status(bool can_query_handlers, bool live_query) {
    say(std::string("build        : ") + (kDebugBuild ? "DEBUG" : "production"));
    say("config       : " + cfg_.config_path.string() + (cfg_.config_found ? "" : " (not found, defaults)"));
    say("server url   : " + (cfg_.url.empty() ? std::string("(not set)") : cfg_.url));
    say("handlers     : " + cfg_.handler_dir.string());
    say("state dir    : " + cfg_.state_dir.string() + "  (step logs: " + paths_.logs.string() + ")");
    say("device props : " + cfg_.props_dir.string());
    {
        const InstalledVersions iv = installed();
        say("installed    : " + describe_installed(iv) + " (" + release_label(iv.release_id, iv.sequence) + "; " +
            paths_.installed.string() + ")");
    }
    say("               " + describe_props(props_));
    say(std::string("signature    : ") + (cfg_.require_signature ? "required" : "NOT CHECKED (debug)") +
        ", sha256 of downloads: always checked");
    say("commit mode  : " + (cfg_.health_check.empty() ? std::string("manual (no health_check)")
                                                       : "automatic via " + cfg_.health_check.string()));
    say("service      : poll interval " + [&] {
        const auto t = read_file_opt(paths_.poll_interval);
        if (!t) return std::to_string(cfg_.poll_interval_s) + " s (default; " + paths_.poll_interval.string() + " not set)";
        const std::string v = strip(*t);
        if (v == "-1") return std::string("-- checks: PAUSED (poll_interval -1)");
        const bool digits = !v.empty() && v.size() <= 9 && std::all_of(v.begin(), v.end(), [](unsigned char c) { return std::isdigit(c); });
        if (digits && std::stoi(v) >= 10 && std::stoi(v) <= 900) return v + " s (" + paths_.poll_interval.string() + ")";
        return "-- " + paths_.poll_interval.string() + " holds " + quote(v) +
               ": INVALID (10..900 or -1), the service keeps its previous setting";
    }() + ", poll_jitter_s " +
        std::to_string(cfg_.poll_jitter_s) + ", reboot_policy " + cfg_.reboot_policy +
        (cfg_.reboot_command.empty() ? " (no reboot_command)" : " (" + cfg_.reboot_command + ")"));
    if (!cfg_.irreversible_components.empty()) say("irreversible : " + join(cfg_.irreversible_components, ", ") + " (applied last)");

    // Live status of a running updater (never calls a handler, never locks).
    const fs::path live_file = cfg_.run_dir / "status.json";
    if (const auto text = read_file_opt(live_file)) {
        try {
            const Json j = Json::parse(*text);
            const long long pid = std::atoll(jstr(j, "pid").c_str());
            const bool alive = pid > 0 && ::kill(static_cast<pid_t>(pid), 0) == 0;
            say();
            say("--- live (" + live_file.string() + ", " + jstr(j, "updatedAt") + (alive ? "" : ", writer not running") + ") ---");
            say("  service  : " + jstr(j, "service") + "  " + jstr(j, "summary"));
            if (!jstr(j, "pipeline").empty()) say("  pipeline : " + jstr(j, "pipeline"));
            if (!jstr(j, "step").empty()) {
                say("  step     : " + jstr(j, "component") + " " + jstr(j, "step") + " #" + jstr(j, "attempt") + ", " +
                    jstr(j, "stepElapsedS") + "s (stall limit " + jstr(j, "stallTimeoutS") + "s, total " +
                    jstr(j, "totalTimeoutS") + "s), last output " + jstr(j, "lastOutputAt"));
                if (!jstr(j, "stepLog").empty()) say("  step log : " + jstr(j, "stepLog"));
            }
            if (const Json* f = j.find("lastFailure"); f && f->is_object()) say("  failure  : " + Failure::from_json(*f).summary());
            if (!jstr(j, "nextCheckAt").empty()) say("  next     : " + jstr(j, "nextCheckAt"));
        } catch (const JsonError&) {
            say("  (" + live_file.string() + " unreadable)");
        }
    }
    say();

    std::optional<State> st;
    try {
        st = load_state(paths_.state_file);
    } catch (const Fatal& e) {
        say("--- update state: " + make_failure(FailureClass::DeviceFatal, "STATE_CORRUPT", e.what()).summary() + " ---");
    }
    if (st) {
        say("--- update in progress ---");
        print_state(*st);
        pipeline_from_state(*st);
        say("  pipeline  : " + LiveStatus::get().pipeline_line());
    } else {
        say("--- no update in progress (IDLE) ---");
    }
    const ReleaseHistory history = load_release_history(paths_.releases);
    say();
    say("--- release history ---");
    say("  highest accepted sequence: " +
        (history.highest_sequence ? std::to_string(history.highest_sequence) : std::string("(none yet)")));
    if (history.paused) say("  PAUSED (circuit breaker) since " + history.paused_at + ": " + history.paused_reason + " -- --resume");
    for (const auto& f : history.failed) {
        say("  FAILED " + f.release_id + " (sequence " + std::to_string(f.sequence) + ") at " + f.at +
            (f.code.empty() ? "" : " [" + f.code + "]") + " -- not retried automatically (--retry clears)\n      reason: " +
            f.reason);
    }
    if (const auto text = read_file_opt(paths_.last_update)) {
        try {
            const Json last = Json::parse(*text);
            say();
            if (const Json* seen = last.find("lastSeen"); seen && seen->is_object()) {  // D23
                say("--- last release seen ---");
                say("  " + jstr(*seen, "releaseId") + " (seq " + jstr(*seen, "sequence") + "): " + jstr(*seen, "result") + " at " +
                    jstr(*seen, "at"));
            }
            if (!jstr(last, "result").empty()) {
            say("--- last update ---");
            say("  " + jstr(last, "releaseId") + ": " + jstr(last, "result") + " at " + jstr(last, "finishedAt"));
            if (!jstr(last, "reason").empty()) say("  reason : " + jstr(last, "reason"));
            if (const Json* f = last.find("failure"); f && f->is_object()) say("  failure: " + Failure::from_json(*f).summary());
            if (const Json* steps = last.find("steps"); steps && steps->is_array() && steps->size() > 0) {
                say("  steps  :");
                for (std::size_t i = 0; i < steps->size(); ++i) {
                    const Json& s = steps->at(i);
                    const Json* d = s.find("durationS");
                    char dur[32];
                    std::snprintf(dur, sizeof dur, "%.1fs", d && d->is_number() ? d->as_number() : 0.0);
                    say("    " + (jstr(s, "component").empty() ? std::string("-") : jstr(s, "component")) + " " +
                        jstr(s, "step") + " #" + jstr(s, "attempt") + "  " + dur + "  " + jstr(s, "outcome"));
                }
            }
            }  // a real update recorded
        } catch (const JsonError&) {
            say("  (last_update.json unreadable)");
        }
    }

    const auto text = read_file_opt(paths_.manifest);
    if (!text) return kExitOk;
    Manifest m;
    try {
        m = parse_manifest(*text, paths_.manifest.string());
    } catch (const Fatal&) {
        return kExitOk;
    }
    say();
    say("--- components of the last downloaded manifest (" + m.release_id + ") ---");
    for (const auto& c : m.components) {
        std::string why;
        if (!is_compatible(c.compatibility, props_, why)) {
            say("  " + c.name + ": not applicable to this device");
            continue;
        }
        // RB-6: the recorded (cached) version, with its time; only --live asks the handler.
        const auto v = recorded_version(c.name);
        const std::string when = v ? " (recorded " + mtime_utc(paths_.installed) + ")" : "";
        if (!v) {
            say("  " + c.name + ": no installed version recorded, target " + quote(c.version) + "  UPDATE AVAILABLE (first update)");
        } else {
            say("  " + c.name + ": installed " + quote(*v) + when + ", target " + quote(c.version) +
                (*v == c.version ? "  up to date" : "  UPDATE AVAILABLE"));
        }
        if (live_query) {
            if (!can_query_handlers || st) {
                say("      live: not queried (an update is in progress or another nexrev_update is busy)");
                continue;
            }
            HandlerTarget t;
            t.component = c.name;
            t.handler = c.handler;
            t.from_version = v.value_or("");
            t.to_version = c.version;
            t.release_id = "_status";
            std::string running;
            const StepResult r = h_.get_version(t, running);
            say("      live: " + (r.ok() ? "running " + quote(running) : "get_version failed: " + r.detail));
        }
    }
    return kExitOk;
}

int Updater::follow() {
    const fs::path live_file = cfg_.run_dir / "status.json";
    say("following " + live_file.string() + " (Ctrl-C to stop)");
    std::string last_summary, last_pipeline, last_log, last_failure_text;
    std::uintmax_t log_pos = 0;
    bool seen_busy = false;
    for (;;) {
        if (interrupted()) return kExitOk;
        std::string service;
        if (const auto text = read_file_opt(live_file)) {
            try {
                const Json j = Json::parse(*text);
                service = jstr(j, "service");
                const std::string pipeline = jstr(j, "pipeline");
                if (!pipeline.empty() && pipeline != last_pipeline) say("[pipeline] " + pipeline);
                last_pipeline = pipeline;
                const std::string summary = service + ": " + jstr(j, "summary");
                if (summary != last_summary) say("[status] " + summary);
                last_summary = summary;
                if (const Json* f = j.find("lastFailure"); f && f->is_object()) {
                    const std::string ft = Failure::from_json(*f).summary();
                    if (ft != last_failure_text) say("[failure] " + ft);
                    last_failure_text = ft;
                }
                // Handler output: tail the current step log.
                const std::string log = jstr(j, "stepLog");
                if (log != last_log) {
                    last_log = log;
                    log_pos = 0;
                }
                if (!log.empty()) {
                    if (std::FILE* f = std::fopen(log.c_str(), "r")) {
                        std::fseek(f, static_cast<long>(log_pos), SEEK_SET);
                        char buf[4096];
                        while (std::fgets(buf, sizeof buf, f)) std::fputs(buf, stdout);
                        log_pos = static_cast<std::uintmax_t>(std::ftell(f));
                        std::fclose(f);
                        std::fflush(stdout);
                    }
                }
            } catch (const JsonError&) {
            }
        }
        const bool busy = service == "updating" || service == "checking";
        if (busy) seen_busy = true;
        if (seen_busy && !busy && !service.empty()) {
            say("[status] update ended: " + service);
            return kExitOk;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}

// ------------------------------------------------- --run-step (EX-10)

int Updater::run_step_manually(const std::string& component, const std::string& step, const std::vector<std::string>& args,
                               bool force) {
    static const std::set<std::string> known = {"get_version", "capabilities", "check", "install",
                                                "abort",       "apply",        "rollback", "commit"};
    static const std::set<std::string> changes_target = {"install", "abort", "apply", "rollback", "commit"};
    if (!known.count(step)) {
        warn("error: unknown step '" + step + "' (one of: get_version capabilities check install abort apply rollback commit)");
        return kExitUsage;
    }
    if (changes_target.count(step) && !force) {
        warn("error: '" + step + "' changes the target -- refused without --force (state.json is never touched by --run-step)");
        return kExitUsage;
    }
    const auto text = read_file_opt(paths_.manifest);
    if (!text) {
        warn("error: no downloaded manifest (" + paths_.manifest.string() + ") to look up " + component);
        return kExitFailed;
    }
    Manifest m;
    try {
        m = parse_manifest(*text, paths_.manifest.string());
    } catch (const Fatal& e) {
        warn(e.what());
        return kExitFailed;
    }
    const auto it = std::find_if(m.components.begin(), m.components.end(), [&](const Component& c) { return c.name == component; });
    if (it == m.components.end()) {
        warn("error: " + component + " is not in the last downloaded manifest (" + m.release_id + ")");
        return kExitFailed;
    }
    HandlerTarget t;
    t.component = component;
    t.handler = it->handler;
    t.from_version = recorded_version(component).value_or("");
    t.to_version = it->version;
    t.release_id = "_manual";
    if (!it->script_url.empty()) {
        const fs::path dl = h_.downloaded_script(it->handler, it->script_sha256);
        std::error_code ec;
        if (fs::is_regular_file(dl, ec)) {
            t.script = dl.string();
            t.script_sha256 = it->script_sha256;
        }
    }
    if (step != "capabilities") h_.query_capabilities(t);
    say("--- run-step " + component + " " + step + " via " + (t.script.empty() ? "handler " + t.handler : t.script) +
        " (timeout " + std::to_string(h_.timeout_for(t.handler, step)) + "s, stall " +
        std::to_string(h_.stall_timeout_for(t.handler, step)) + "s) ---");
    std::vector<std::string> a = args;
    const fs::path file = paths_.downloads / it->file_name;
    if ((step == "check" || step == "install") && a.empty()) a = {file.string(), it->sha256};
    StepResult r;
    std::string out;
    if (step == "get_version") {
        r = h_.get_version(t, out);
        if (r.ok()) say("version: " + quote(out));
    } else if (step == "capabilities") {
        const Capabilities c = h_.query_capabilities(t);
        say(c.known ? "capabilities: " + c.to_json_text() : std::string("no capabilities (contract v1 defaults)"));
        return kExitOk;
    } else if (step == "check") {
        r = h_.check(t, a.size() > 0 ? fs::path(a[0]) : file, a.size() > 1 ? a[1] : it->sha256);
    } else if (step == "install") {
        r = h_.install(t, a.size() > 0 ? fs::path(a[0]) : file, a.size() > 1 ? a[1] : it->sha256);
    } else if (step == "abort") {
        r = h_.abort(t);
    } else if (step == "apply") {
        r = h_.apply(t);
    } else if (step == "commit") {
        r = h_.commit(t);
    } else if (step == "rollback") {
        r = h_.rollback(t);
    }
    say("--- " + std::string(r.ok() ? "ok" : "FAILED") + ", exit " + std::to_string(r.return_code) + ", " +
        fmt_s(r.duration_s) + (r.ok() ? "" : ": " + r.failure.summary()) + " ---");
    if (!r.log_file.empty()) say("step log: " + r.log_file);
    return r.ok() ? kExitOk : kExitFailed;
}

// ------------------------------------------------- --check-manifest (SV-4)

int Updater::check_manifest(const std::string& where, std::uint64_t min_sequence) {
    std::error_code ec;
    const bool is_dir = fs::is_directory(where, ec);
    const fs::path work = fs::temp_directory_path() / ("nexrev-check." + std::to_string(::getpid()));
    fs::create_directories(work, ec);
    int problems = 0;
    auto problem = [&](const std::string& s) {
        ++problems;
        warn("  PROBLEM: " + s);
    };
    // A URL inside a local tree: the longest tail of its path that exists under `where`.
    auto local_for = [&](const std::string& url) -> fs::path {
        std::string path = url;
        const auto scheme = path.find("://");
        if (scheme != std::string::npos) path = path.substr(path.find('/', scheme + 3) + 1);
        while (!path.empty()) {
            if (fs::is_regular_file(fs::path(where) / path, ec)) return fs::path(where) / path;
            const auto slash = path.find('/');
            if (slash == std::string::npos) break;
            path = path.substr(slash + 1);
        }
        return {};
    };
    std::string text;
    try {
        if (is_dir) {
            text = read_file(fs::path(where) / "manifest.json");
        } else {
            const auto urls = split_manifest_url(where);
            DownloadOptions o;
            o.quiet = true;
            o.max_bytes = kMaxManifestBytes;
            o.ca_bundle = cfg_.ca_bundle;
            download(urls.first, work / "manifest.json", o);
            text = read_file(work / "manifest.json");
        }
    } catch (const std::exception& e) {
        warn(std::string("cannot load the manifest: ") + e.what());
        fs::remove_all(work, ec);
        return kExitFailed;
    }
    Manifest m;
    try {
        m = parse_manifest(text, where);
    } catch (const Fatal& e) {
        warn(std::string("MANIFEST INVALID: ") + e.what());
        fs::remove_all(work, ec);
        return kExitFailed;
    }
    say("manifest " + m.release_id + ", sequence " + std::to_string(m.sequence) + ", " + std::to_string(m.components.size()) +
        " component(s)");
    if (min_sequence > 0 && m.sequence <= min_sequence) {
        problem("sequence " + std::to_string(m.sequence) + " is not higher than the previous " + std::to_string(min_sequence));
    }
    auto check_file = [&](const std::string& label, const std::string& url, std::uint64_t size, const std::string& sha) {
        fs::path file;
        if (is_dir) {
            file = local_for(url);
            if (file.empty()) {
                problem(label + ": " + url + " not found under " + where);
                return;
            }
        } else {
            file = work / "file";
            try {
                DownloadOptions o;
                o.quiet = true;
                o.max_bytes = size + 1;
                o.ca_bundle = cfg_.ca_bundle;
                fs::remove(file, ec);
                download(url, file, o);
            } catch (const DownloadError& e) {
                problem(label + ": " + e.code + " " + e.what());
                return;
            }
        }
        const Failure f = verify_file(file, size, sha, "");
        if (!f.empty()) problem(label + ": " + f.code + " " + f.message);
        else say("  ok  " + label + " (" + std::to_string(size) + " bytes, sha256 matches)");
    };
    for (const auto& c : m.components) {
        // The version directory may leave out a leading "v" (v2.0.2 -> 2.0.2/).
        const std::string bare = c.version.size() > 1 && c.version[0] == 'v' ? c.version.substr(1) : c.version;
        if (c.url.find("/firmware/") != std::string::npos && c.url.find("/" + c.version + "/") == std::string::npos &&
            c.url.find("/" + bare + "/") == std::string::npos) {
            problem(c.name + ": firmware url " + c.url + " is not in a directory named after its version " + quote(c.version) +
                    " (publish rule: firmware/<component>/<version>/<file>)");
        }
        check_file(c.name + " firmware", c.url, c.size_bytes, c.sha256);
        if (!c.script_url.empty()) {
            if (c.script_url.find("/step_handlers/") != std::string::npos &&
                c.script_url.find("/step_handlers/" + c.handler + "/") == std::string::npos) {
                problem(c.name + ": handler url " + c.script_url + " is not under step_handlers/" + c.handler + "/<version>/");
            }
            check_file(c.name + " handler " + c.handler, c.script_url, c.script_size_bytes, c.script_sha256);
        }
    }
    fs::remove_all(work, ec);
    if (problems) {
        warn(std::to_string(problems) + " problem(s) -- do NOT publish this manifest");
        return kExitFailed;
    }
    say("all files reachable and matching -- OK to publish");
    return kExitOk;
}

}  // namespace nexrev
