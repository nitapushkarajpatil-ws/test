#pragma once
// state.json: the update in progress. See docs/STATE_MACHINE.md.
//
// Written atomically BEFORE every handler step (write-ahead): current_step /
// current_component name the step about to run, so after a power cut the
// boot check knows exactly which step may have half-run. No state file means
// no update in progress (IDLE).

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "failure.hpp"

namespace nexrev {

// Bump only for incompatible changes: after a failed rootfs update, the OLD
// updater must still be able to read what the NEW one wrote. New fields are
// optional (an old reader ignores them). The phase ACTIVATING_IRREVERSIBLE
// only exists while the new rootfs runs (the new updater), and any failure
// leaves it through ROLLING_BACK / RECOVERY_FAILED, which old readers know.
constexpr int kStateFormat = 1;

enum class Phase {
    Staging,         // install: images copied into place, nothing active yet
    Activating,      // apply: components being switched to the new version (reversible ones)
    AwaitingReboot,  // all applied; a rebootRequired component takes effect on next boot
    AwaitingCommit,  // all running the new version; waiting for health check / --commit
    Committing,      // commit in progress -- forward only from here
    ActivatingIrreversible,  // after the others are applied, rebooted and health-checked:
                             // apply of components that can't be rolled back (point of no return)
    RollingBack,     // undoing (rollback / abort) in reverse order
    RecoveryFailed,  // a rollback step failed: manual intervention needed
};

// Per-component progress. A failed step leaves the status unchanged (and sets
// last_error), so retrying simply repeats that step.
enum class CompStatus { Pending, Staged, Activated, Committed, Aborted, RolledBack };

const char* phase_name(Phase p);
const char* status_name(CompStatus s);

// One handler step run (EX-3): kept in state.json, copied to last_update.json.
struct StepTiming {
    std::string component;  // "" for the health check
    std::string step;
    int attempt = 1;
    std::string started_at, ended_at;
    double duration_s = 0;
    int exit_code = 0;
    std::string result;     // "ok" or the failure code
};

struct CompState {
    std::string component;
    std::string handler;
    std::string handler_script;  // verified script from the manifest ("" = installed handler)
    std::string from_version;  // what get_version reported before the update
    std::string to_version;    // manifest version
    std::string file;          // verified image in downloads/
    std::string sha256;
    std::uint64_t size_bytes = 0;
    bool reboot_required = false;
    bool booted_new = false;   // reboot_required: boot check saw the new version running
    // Downloaded handler: where it came from, to fetch it again if the copy on
    // disk was changed (it is re-checked before every run).
    std::string handler_url;
    std::uint64_t handler_size = 0;
    std::string handler_sha256;
    std::string capabilities;  // the handler's "capabilities" JSON ("" = v1 defaults)
    bool irreversible = false; // can't be rolled back once applied: applied last
    bool kept_new = false;     // irreversible, applied, NOT rolled back (PARTIAL_IRREVERSIBLE)
    CompStatus status = CompStatus::Pending;
    std::string last_error;
};

struct State {
    int format = kStateFormat;
    Phase phase = Phase::Staging;
    std::string release_id;
    std::uint64_t sequence = 0;      // manifest "sequence"
    std::string manifest_sha256;     // identifies the manifest (failed-release memory)
    std::string started_at;
    std::string updated_at;
    std::string reason;          // why it is rolling back / failed
    int boot_check_attempts = 0;
    std::string current_component;  // step in progress (write-ahead), "" if none
    std::string current_step;
    int current_attempt = 0;        // attempt of that step (survives a power loss)
    Failure last_failure;           // the failure record (FC-1), empty if none
    std::vector<StepTiming> timings;  // every step run, in order (EX-3)
    // Components of the manifest NOT in the update (up to date, not
    // applicable), for the pipeline display: component -> note.
    std::vector<std::pair<std::string, std::string>> others;
    std::vector<CompState> components;  // in apply order
    // Every <component>_version file when the update started. Written back at
    // commit, so a rootfs slot switched to (its own /etc) has all of them.
    std::map<std::string, std::string> recorded_versions;
    std::string from_release;    // device releaseId when the update started (R2/R12), "" = none
    long long started_unix = 0;  // for the duration in the summary (R12)
    // R4: user confirmation after the reboot. Kept as flags of AWAITING_COMMIT
    // (not a phase of its own), so the updater of the other rootfs slot can
    // still read the state if the bootloader falls back meanwhile.
    bool user_paused = false;        // waiting for <state_dir>/user_input
    long long user_wait_since = 0;   // unix time the pause started
    bool user_pauses_off = false;    // "disabled" was chosen: no more pauses this session
};

// nullopt if there is no state file. Throws Fatal if it can't be understood.
std::optional<State> load_state(const std::filesystem::path& path);
void save_state(const std::filesystem::path& path, State& state);  // sets updated_at
void remove_state(const std::filesystem::path& path);

}  // namespace nexrev
