#pragma once
// Build mode and configuration.
//
// Two builds, chosen at compile time (CMake: -DNEXREV_DEBUG_BUILD=ON/OFF):
//
//   PRODUCTION (default)                  DEBUG (NEXREV_DEBUG_BUILD)
//   ------------------------------------  ----------------------------------------
//   props:  /proc/device-tree/chosen/     props:  <state_dir>/props (editable, on
//           nexrev (from U-Boot)                  /data: kept across A/B slots; created
//                                                 from /etc/nexrev/props, D22),
//                                                 plus --prop key=value overrides
//   handler/state dirs fixed in binary    "handler_dir"/"state_dir"/"props_dir"
//                                         may be set in the config file
//   manifest signature always required    "require_signature": false allowed
//   public keys built into the binary     key file "manifest_pubkey" (+ built-in)
//
// Every path below can be changed at compile time (CMake cache variables).

#include <filesystem>
#include <map>
#include <string>
#include <vector>

#ifndef NEXREV_CONFIG_PATH
#define NEXREV_CONFIG_PATH "/etc/nexrev/nexrev_update.json"
#endif
#ifndef NEXREV_HANDLER_DIR
#define NEXREV_HANDLER_DIR "/usr/lib/nexrev/step_handlers"
#endif
#ifndef NEXREV_STATE_DIR
#define NEXREV_STATE_DIR "/var/lib/nexrev"
#endif
// Installed version of each component, one file per component:
// <versions_dir>/<component>_version holds e.g. "0.3.4". Written by the
// updater after a commit; read to decide what needs an update (a missing
// file = nothing recorded = first update of that component).
#ifndef NEXREV_VERSIONS_DIR
#define NEXREV_VERSIONS_DIR "/etc/nexrev/props"
#endif

// Live status (tmpfs): <run_dir>/status.json. See live_status.hpp.
#ifndef NEXREV_RUN_DIR
#define NEXREV_RUN_DIR "/run/nexrev"
#endif

#ifdef NEXREV_DEBUG_BUILD
#ifndef NEXREV_PROPS_DIR
#define NEXREV_PROPS_DIR "/etc/nexrev/props"
#endif
#ifndef NEXREV_PUBKEY_FILE
#define NEXREV_PUBKEY_FILE "/etc/nexrev/manifest_pubkey.pem"
#endif
#else
#ifndef NEXREV_PROPS_DIR
#define NEXREV_PROPS_DIR "/proc/device-tree/chosen/nexrev"
#endif
#endif

#ifdef NEXREV_DEBUG_BUILD
#define NEXREV_IS_DEBUG_BUILD true
#else
#define NEXREV_IS_DEBUG_BUILD false
#endif

namespace nexrev {

constexpr bool kDebugBuild = NEXREV_IS_DEBUG_BUILD;

struct Config {
    std::filesystem::path config_path;
    bool config_found = false;

    std::string url;        // manifest URL (…/manifest.json) or the directory holding it
    std::string ca_bundle;  // HTTPS CA file; empty = system default

    // Health check script; empty = manual mode (--commit / --rollback by hand).
    std::filesystem::path health_check;
    int health_check_timeout_s = 300;   // keep retrying for this long
    int health_check_interval_s = 15;   // pause between attempts

    int boot_check_max_attempts = 3;    // give up (RECOVERY_FAILED) after this many boot checks
    // Run after an *automatic* rollback that needs a reboot to return to the
    // previous rootfs (e.g. "systemctl reboot"); empty = only print a message.
    std::string reboot_command;

    std::map<std::string, int> timeouts;  // per step, seconds (see step_handler.cpp)
    // Stall limit per step: max seconds WITHOUT any output or progress line.
    // config > handler "capabilities" > built-in default (step_handler.cpp).
    std::map<std::string, int> stall_timeouts;
    int kill_grace_s = 15;  // SIGTERM -> SIGKILL when a step hits a limit
    int download_stall_timeout_s = 30;  // a download with no data for this long is interrupted (and resumed)

    // Retries (docs/STATE_MACHINE.md, "Failures and retries").
    struct Retry {
        int base_s = 5;                 // step retry: wait min(cap, base * 2^(n-1)) +/- 20 %
        int cap_s = 120;
        int max_attempts = 4;           // per step, including the first run
        std::map<std::string, int> max_attempts_per_step;  // e.g. {"install": 6}
        int release_retry_cap_s = 3600; // service: retry of a release after TRANSIENT failures
        int publish_window_s = 1800;    // HASH_MISMATCH / FILE_NOT_FOUND / MANIFEST_INVALID are
                                        // TRANSIENT this long after a manifest is first seen
        int circuit_breaker_releases = 3;  // pause after N releases in a row failed after touching the device
    } retry;
    int max_attempts_for(const std::string& step) const {
        const auto it = retry.max_attempts_per_step.find(step);
        return it != retry.max_attempts_per_step.end() ? it->second : retry.max_attempts;
    }

    bool debug_handlers = false;     // NEXREV_DEBUG=1 for handlers (set -x etc.)
    int step_logs_keep_releases = 5; // <state_dir>/logs/<releaseId>/ directories kept
    int step_logs_max_total_mib = 20;

    // Components whose step cannot be undone once "apply" completed (e.g.
    // nrf91_app: MCUboot downgrade prevention). Also declared by a handler's
    // "capabilities" ("rollback": "before_apply_only" | "none"). They are
    // applied LAST: after every other component is applied, (rebooted,)
    // verified and health-checked. See docs/STATE_MACHINE.md.
    std::vector<std::string> irreversible_components;

    std::filesystem::path run_dir = NEXREV_RUN_DIR;  // live status (debug builds: configurable)

    // Service mode (--daemon). The interval is read from <state_dir>/poll_interval
    // (R3: 10..900 s, watched); poll_interval_s is the default when that file
    // is missing. --jitter on the command line wins over poll_jitter_s.
    int poll_interval_s = 60;  // how often the manifest URL is checked
    int poll_jitter_s = 0;     // random +/- spread per check (and initial delay), 0 = off
    // What the service does when an update is AWAITING_REBOOT:
    //   "immediate"  run reboot_command right away (default)
    //   "never"      wait for a manual reboot
    // (a "window" policy / app veto would be added in Updater::handle_in_progress)
    std::string reboot_policy = "immediate";
    // R4: after the reboot of an update, <state_dir>/user_input may pause it;
    // after this long without an answer the update continues.
    int user_input_timeout_s = 3600;

    // D25 (debug builds only, 0 = off): wait this long after every file is
    // downloaded and verified, before anything is installed.
    int hold_after_download_s = 0;

    // Effective paths (fixed in production, configurable in debug builds).
    // Debug builds: props_dir defaults to <state_dir>/props, created from
    // props_seed_dir (NEXREV_PROPS_DIR) when missing (D22).
    std::filesystem::path props_dir = NEXREV_PROPS_DIR;
    std::filesystem::path props_seed_dir;  // debug: where a missing props_dir is copied from
    std::filesystem::path versions_dir = NEXREV_VERSIONS_DIR;
    std::filesystem::path handler_dir = NEXREV_HANDLER_DIR;
    std::filesystem::path state_dir = NEXREV_STATE_DIR;

    bool require_signature = true;  // always true in production builds
#ifdef NEXREV_DEBUG_BUILD
    std::filesystem::path pubkey_file = NEXREV_PUBKEY_FILE;
    // Development switch, empty by default: manifest components to leave
    // out, as if not applicable to this device ("skip_components": ["a55_rootfs"]).
    std::vector<std::string> skip_components;
    // Development switch, empty by default: components whose handler is trusted after a
    // successful apply: no get_version and no commit step is run for them
    // (nrf91: those talk AT to the modem and restart the cellular stack).
    std::vector<std::string> skip_verify_components;
    // R1, development switch (default false): accept a manifest with a lower
    // sequence than already accepted, and evaluate manifests that failed
    // before again -- so any manifest_<releaseId>.json copied to manifest.json
    // on the server is applied.
    bool allow_manifest_replay = false;
#endif
    std::map<std::string, std::string> prop_overrides;  // --prop (debug builds only)

    std::vector<std::string> warnings;  // printed once logging is set up
};

// Missing file: defaults + a warning. Invalid JSON or values: throws Fatal.
Config load_config(const std::filesystem::path& path);

// Everything the updater keeps on the persistent data partition.
struct Paths {
    explicit Paths(const std::filesystem::path& state_dir);
    std::filesystem::path state_dir;
    std::filesystem::path state_file;     // state.json        -- update in progress
    std::filesystem::path last_update;    // last_update.json  -- result of the last update
    std::filesystem::path releases;       // releases.json     -- highest sequence, failed releases
    std::filesystem::path log_file;       // update.log
    std::filesystem::path lock_file;      // lock         -- one operation at a time
    std::filesystem::path daemon_lock;    // daemon.lock  -- one update service
    std::filesystem::path manifest;       // manifest.json(.sig) -- last verified manifest
    std::filesystem::path manifest_sig;
    std::filesystem::path downloads;      // downloads/        -- verified images of the update
    std::filesystem::path handler_state;  // handlers/<handler>/   -- scratch space per handler
    std::filesystem::path handler_scripts;  // handler_scripts/<handler>/ -- handler scripts from the manifest
    std::filesystem::path logs;           // logs/<releaseId>/<component>.<step>.<attempt>.log -- per-step logs
    // Written by the user / operator (R3, R4, R13), on /data so an A/B rootfs
    // switch keeps them:
    std::filesystem::path poll_interval;  // poll_interval -- seconds between manifest checks
    std::filesystem::path user_input;     // user_input    -- enabled | waiting | continue | disabled
    std::filesystem::path abort_flag;     // abort         -- exists: abort the update in progress
    std::filesystem::path check_now;      // check_now     -- exists: check the manifest now (D18)
    std::filesystem::path installed;      // installed.json -- releaseId + installed version per component (R5)
};

}  // namespace nexrev
