#pragma once
// The update state machine. See docs/STATE_MACHINE.md -- each phase
// transition in updater.cpp is marked with the matching section, e.g. [SM-3].

#include "config.hpp"
#include "device_props.hpp"
#include "failure.hpp"
#include "installed.hpp"
#include "live_status.hpp"
#include "manifest.hpp"
#include "state.hpp"
#include "step_handler.hpp"
#include "telemetry.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace nexrev {

// Exit codes (also listed in docs/README.md).
constexpr int kExitOk = 0;              // done / nothing to do / waiting for reboot or commit
constexpr int kExitFailed = 1;          // update failed and was rolled back cleanly
constexpr int kExitUsage = 2;           // bad command line
constexpr int kExitRecoveryFailed = 3;  // rollback or commit step failed: device may be mixed
constexpr int kExitBusy = 4;            // another run in progress / wrong phase for this command

// Set by the SIGINT/SIGTERM handler. Checked between steps: the running step
// always finishes, then the update is rolled back. The service exits.
bool interrupted();

class Updater {
public:
    Updater(const Config& config, const Props& props, StepHandlers& handlers);

    // One-shot commands (the caller holds the lock).
    int apply(const std::optional<std::string>& url_override, const std::optional<std::filesystem::path>& local_dir);
    int commit();
    int rollback();
    int boot_check();
    int health_check();
    int retry();
    int resume();
    int status(bool can_query_handlers, bool live);
    // --versions: installed.json (R5).
    int versions();
    // --follow: live status and handler output until the update ends (Ctrl-C stops).
    int follow();
    // --run-step <component> <step> [args]: one handler step, like during an update.
    int run_step_manually(const std::string& component, const std::string& step, const std::vector<std::string>& args,
                          bool force);
    // --check-manifest <dir-or-url>: publish check (SV-4), host or device.
    int check_manifest(const std::string& where, std::uint64_t min_sequence);

    // Service mode: check the manifest URL every interval_s (+/- jitter_s)
    // until SIGTERM/SIGINT. Takes the lock only while working.
    int daemon(int jitter_s);

private:
    struct Planned {
        const Component* comp;
        std::string current_version;
        bool irreversible = false;
    };
    // How far run_release() got -- the service decides from this whether to
    // look at the same manifest again.
    enum class Outcome {
        RetryLater,   // TRANSIENT failure (pre-flight, or undone after touching): try again with backoff
        Refused,      // lower sequence / previously failed / RELEASE_FATAL: don't retry this manifest
        NothingToDo,  // up to date / nothing applicable
        Started,      // the state machine ran (committed, waiting, or rolled back)
    };

    // ---- pre-flight -----------------------------------------------------
    bool fetch_manifest(const std::optional<std::string>& url_override, const std::optional<std::filesystem::path>& local_dir,
                        std::string& manifest_text, std::optional<std::string>& sig_text);
    bool check_signature(const std::string& manifest_text, const std::optional<std::string>& sig_text);
    int run_release(const std::string& manifest_text, const std::optional<std::string>& sig_text, Outcome& outcome);
    bool fetch_handlers(const std::vector<Planned>& plan);
    bool fetch_firmware(const std::vector<Planned>& plan);
    bool run_checks(const std::vector<Planned>& plan);
    // Pre-flight failure: classify (publish window), record, report. Returns kExitFailed.
    int preflight_failed(Failure f, Outcome& outcome);
    // HASH_MISMATCH / FILE_NOT_FOUND / MANIFEST_INVALID / SIZE_MISMATCH /
    // SIGNATURE_INVALID: TRANSIENT inside the publish window, then RELEASE_FATAL.
    FailureClass window_class() const;
    // Download with in-place retries (FC-4); throws DownloadError when done trying.
    void download_with_retry(const std::string& what, const std::string& url, const std::filesystem::path& dest,
                             std::uint64_t max_bytes, bool resume, const std::string& component);

    // ---- the state machine ---------------------------------------------
    int stage_and_activate(State& st);
    int after_activation(State& st, bool automatic);
    int health_then_commit(State& st, bool automatic);
    int activate_irreversible(State& st, bool automatic);
    bool run_health_loop(State& st, Failure& failure);
    bool verify_active(State& st, Failure& failure, bool include_irreversible = true);
    int do_commit(State& st);
    int unwind(State& st, Failure why, bool automatic);
    int recover_interrupted(State& st);

    // One handler step with write-ahead, retries + backoff, timing, pipeline.
    StepResult run_step(State& st, CompState& cs, const std::string& step,
                        const std::function<StepResult(const HandlerTarget&)>& fn);
    bool refetch_handler(CompState& cs);
    // Sleeps the backoff for retry `attempt` (the one about to run, >= 2).
    // False if interrupted (SIGTERM) meanwhile.
    bool backoff_wait(int attempt, int max_attempts, const std::string& what, const std::string& reason);

    // ---- service mode ---------------------------------------------------
    void daemon_cycle();
    void poll_once();
    void handle_in_progress(State& st);
    void note(const std::string& message, bool is_error = false);  // print only when it changes
    bool reload_interval();
    void schedule_release_retry(const std::string& key, const std::string& why);
    void reset_release_retry();

    // ---- bookkeeping ----------------------------------------------------
    void record_finished(std::uint64_t sequence);
    void mark_failed(const State& st, const Failure& f, bool touched);
    void mark_failed_preflight(const Failure& f);
    void note_seen(const std::string& manifest_sha);
    void begin_step(State& st, const CompState& cs, const std::string& step, int attempt);
    void end_step(State& st);
    HandlerTarget target(const State& st, const CompState& cs, int attempt = 1) const;
    void keep_handler_scripts(const State& st, bool committed);
    InstalledVersions installed() const;
    std::optional<std::string> recorded_version(const std::string& component) const;
    std::map<std::string, std::string> recorded_versions() const;
    void record_installed(const std::string& component, const std::string& version);
    void record_release(const std::string& release_id, std::uint64_t sequence);
    void record_seen(const std::string& release_id, std::uint64_t sequence, const std::string& result);
    static std::string release_label(const std::string& id, std::uint64_t sequence);  // "<id>, sequence N"
    // D27: "[OTA-STATE] <NAME>: <detail>" (log names, the state.json phases are unchanged).
    static void ota_state(const std::string& name, const std::string& detail = "");
    static const char* ota_state_name(Phase phase);
    void write_last_update(const State& st, const std::string& result);
    void clean_downloads();
    void prune_downloads(const std::vector<Planned>& plan);
    void print_state(const State& st);

    // ---- R12 summary, R13 abort, R1 replay -------------------------------
    void print_summary(OtaResult& r, const std::string& result);
    OtaResult summary_from_state(const State& st) const;
    static OtaResult::Component skipped_entry(const std::string& name, const std::string& note);
    bool abort_requested() const;
    void clear_abort();
    Failure abort_failure(const std::string& where) const;
    bool allow_replay() const;
    // R4: the pause after a reboot. False: stay paused (checked again later).
    bool user_gate(State& st);

    // ---- pipeline -------------------------------------------------------
    void pipeline_from_state(const State& st);
    std::string comp_label(const CompState& cs) const;
    void show_pipeline(const State& st, const std::string& note = "");

    const Config& cfg_;
    Props props_;
    StepHandlers& h_;
    Paths paths_;
    Manifest manifest_;
    std::string manifest_sha_;                        // sha256 of the manifest being evaluated
    std::optional<std::filesystem::path> local_dir_;  // --local: files come from here
    bool release_retry_ = false;                      // the last release ended TRANSIENT: retry later

    // Service mode, in memory only (a restart simply re-checks once).
    bool service_ = false;
    std::string etag_url_, etag_, last_modified_;     // conditional GET validators
    std::string evaluated_sha_;                       // last manifest acted upon
    std::chrono::steady_clock::time_point retry_at_;  // release-level backoff: next attempt
    std::string backoff_key_;                         // what the backoff is for ("fetch" or a manifest sha256)
    int backoff_k_ = 0;                               // consecutive TRANSIENT failures of backoff_key_
    bool evaluated_was_failed_ = false;               // that manifest is marked failed
    int interval_s_ = 60;
    bool reboot_requested_ = false;
    std::string last_note_;
    OtaResult session_;        // R12: the session being run (pre-flight part)
    double session_t0_ = 0;
    // R2 / R3: service bookkeeping.
    bool first_check_logged_ = false;
    std::string last_server_release_;  // "<releaseId> (seq N)" of the last manifest seen
    std::string interval_sig_;         // content of the poll_interval file last applied
    bool paused_ = false;              // D17: poll_interval -1
    bool force_eval_ = false;          // D24: evaluate the manifest even if unchanged
    void reload_props();
};

}  // namespace nexrev
