#pragma once
// ============================================================================
//  STEP HANDLER INTERFACE -- the only place the updater runs handler scripts.
//  Full contract for script authors: docs/HANDLERS.md
// ============================================================================
//
// A step handler is a directory of shell scripts, one per step:
//
//   <handler_dir>/<stepHandler>/get_version.sh   required
//   <handler_dir>/<stepHandler>/install.sh       required to update
//   <handler_dir>/<stepHandler>/apply.sh         required to update
//   <handler_dir>/<stepHandler>/rollback.sh      required to update
//   <handler_dir>/<stepHandler>/commit.sh        required to update
//   <handler_dir>/<stepHandler>/abort.sh         optional (missing = nothing to undo)
//   <handler_dir>/<stepHandler>/capabilities.sh  optional (contract v2)
//   <handler_dir>/<stepHandler>/check.sh         optional (contract v2, pre-flight)
//
// Or one script for every step, the step passed as its first argument:
//
//   <handler_dir>/<stepHandler>/handler.sh       run as: handler.sh <step> <component> [args...]
//
// When handler.sh exists it is used for every step and any <step>.sh is
// ignored. It must then implement all steps (abort: exit 0 or 3 if nothing).
//
// Handler scripts from the manifest ("stepHandler" url/sha256/sizeBytes): verified
// into <state_dir>/handler_scripts/<handler>/<sha256>.sh only for components
// that are updated, then passed in HandlerTarget::script and used for every
// step of that update. Re-checked against its sha256 right before EVERY run
// (it lives on writable storage); a changed script is never executed. After a
// commit it is kept as <state_dir>/handler_scripts/<handler>/current.sh:
// when <handler_dir> has no script for the handler, current.sh answers
// get_version outside an update.
//
// Each step is run like system("/bin/sh <script> <component> [args...]") --
// but safely: no shell command string is built (manifest values can't inject
// commands), with a total timeout AND a stall timeout, its output read line by
// line into the journal, update.log and a per-step log file
// (<state_dir>/logs/<releaseId>/<component>.<step>.<attempt>.log), a
// progress channel on fd 3, and the result classified (failure.hpp).
//
// Backups for rollback are the handler's own business (A/B slots, a kept
// previous image, ...): the updater keeps no images for rollback.

#include "config.hpp"
#include "device_props.hpp"
#include "failure.hpp"

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace nexrev {

// Which component a step is for. Passed to scripts as arguments/environment.
struct HandlerTarget {
    std::string component;     // e.g. nrf91_app
    std::string handler;       // e.g. mcuboot_swap
    std::string from_version;  // installed before the update ("" if unknown yet)
    std::string to_version;    // manifest target version
    std::string release_id;
    std::string script;        // handler script from the manifest; "" = installed handler
    std::string script_sha256; // its expected sha256 (re-checked before every run)
    int attempt = 1;           // attempt number of this step (logs, NEXREV_ATTEMPT)
};

struct StepResult {
    int return_code = 0;        // the script's exit code (-signal if it died from a signal)
    bool timed_out = false;     // total timeout hit
    bool stalled = false;       // stall timeout hit (no output / progress)
    bool missing_script = false;
    bool script_changed = false;  // downloaded handler no longer matches its sha256: not run
    int kill_signal = 0;        // SIGTERM / SIGKILL when we stopped it
    double duration_s = 0;
    std::string started_at, ended_at;  // UTC
    std::string log_file;       // per-step log
    std::string detail;         // human readable reason when !ok()
    Failure failure;            // classification when !ok()
    bool ok() const { return !timed_out && !stalled && !missing_script && !script_changed && return_code == 0; }
};

// What a handler says about itself (`<handler> capabilities`, contract v2).
// A handler without the step keeps the v1 defaults.
struct Capabilities {
    bool known = false;               // the step existed and printed valid JSON
    int contract = 1;
    std::string rollback = "full";    // full | before_apply_only | none
    bool progress = false;
    bool check = false;               // implements the "check" step
    std::map<std::string, int> timeouts;
    std::map<std::string, int> stall_timeouts;
    bool irreversible() const { return rollback == "before_apply_only" || rollback == "none"; }
    std::string to_json_text() const;
    static Capabilities from_json_text(const std::string& text);  // "" or invalid -> defaults
};

class StepHandlers {
public:
    // Exit code a script may use for "not supported / nothing to do".
    // Accepted only from abort.sh; for every other step it is a failure.
    static constexpr int kNotSupported = 3;
    // Single-script handler: <handler>/handler.sh <step> <component> [args...]
    static constexpr const char* kSingleScript = "handler.sh";

    StepHandlers(const Config& cfg, const Paths& paths, Props props);
    void set_props(Props props) { props_ = std::move(props); }  // D24: props re-read by the service

    // Pre-flight: scripts missing for `handler` ("get_version.sh", ...).
    // for_update=false checks only what's needed to read the version.
    std::vector<std::string> missing_scripts(const std::string& handler, bool for_update) const;
    std::filesystem::path handler_path(const std::string& handler) const;
    // Where a handler script from the manifest is stored / cached after commit.
    std::filesystem::path downloaded_script(const std::string& handler, const std::string& sha256) const;
    std::filesystem::path cached_script(const std::string& handler) const;
    // After a commit: keep `script` as the handler's current.sh. Throws Fatal.
    void cache_script(const std::string& handler, const std::filesystem::path& script) const;
    // Delete downloaded scripts of `handler` except current.sh and `keep`.
    void prune_scripts(const std::string& handler, const std::vector<std::string>& keep) const;

    // Capabilities: queried in pre-flight, remembered per handler (and in
    // state.json, so the boot check after a reboot knows them too).
    Capabilities query_capabilities(const HandlerTarget& t);
    void set_capabilities(const std::string& handler, const Capabilities& caps) { caps_[handler] = caps; }
    const Capabilities& capabilities(const std::string& handler) const;
    // True if the handler has a "check" step (check.sh, or capabilities "check": true).
    bool has_check(const HandlerTarget& t) const;

    // ---- the steps -------------------------------------------------------
    // get_version.sh <component>                     stdout: version, "" = none
    StepResult get_version(const HandlerTarget& t, std::string& version);
    // check.sh <component> <file> <sha256>           pre-flight, changes nothing
    StepResult check(const HandlerTarget& t, const std::filesystem::path& file, const std::string& sha256);
    // install.sh <component> <file> <sha256>         stage, don't activate
    StepResult install(const HandlerTarget& t, const std::filesystem::path& file, const std::string& sha256);
    // abort.sh <component>                           discard what install staged
    StepResult abort(const HandlerTarget& t);
    // apply.sh <component>                           activate the staged image
    StepResult apply(const HandlerTarget& t);
    // rollback.sh <component>                        back to from_version
    StepResult rollback(const HandlerTarget& t);
    // commit.sh <component>                          make the new version permanent
    StepResult commit(const HandlerTarget& t);

    // The configured health check script (not a per-handler step):
    // /bin/sh <script>, exit 0 = healthy.
    StepResult health_check(const std::filesystem::path& script, int timeout_s, const std::string& release_id,
                            const std::vector<std::string>& components, int attempt);

    // Effective limits: config > handler capabilities > built-in default.
    int timeout_for(const std::string& handler, const std::string& step) const;
    int stall_timeout_for(const std::string& handler, const std::string& step) const;
    int timeout_for(const std::string& step) const { return timeout_for("", step); }

    // Remove old per-step logs: keep the newest `keep` release directories
    // (plus `current`), and stay under the size cap.
    void prune_logs(const std::string& current_release) const;

    // --run-step: show output on the terminal as it comes (not only the journal).
    void set_echo(bool echo) { echo_ = echo; }

private:
    StepResult run_script(const HandlerTarget& t, const std::string& step, const std::vector<std::string>& args,
                          bool capture_stdout, std::string* stdout_text);
    // The single script for every step when no script is given in the target:
    // <handler_dir>/<handler>/handler.sh, else (no per-step get_version.sh
    // either) the cached current.sh. Empty = per-step <step>.sh scripts.
    std::filesystem::path single_script(const std::string& handler) const;
    std::vector<std::string> environment(const HandlerTarget* t, const std::string& release_id) const;

    const Config& cfg_;
    std::filesystem::path handler_dir_;
    std::filesystem::path scripts_root_;
    std::filesystem::path scratch_root_;
    std::filesystem::path logs_root_;
    Props props_;
    std::map<std::string, Capabilities> caps_;
    bool echo_ = false;
};

}  // namespace nexrev
