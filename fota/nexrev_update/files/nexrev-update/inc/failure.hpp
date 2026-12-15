#pragma once
// Failure classification -- docs/STATE_MACHINE.md ("Failures and retries").
//
// Every failure the updater sees is put into exactly one class, and only the
// class decides what happens next (no code path decides "retry or not" on
// its own):
//
//   TRANSIENT      the environment failed (network, busy target, timeout of a
//                  retry-safe step); the release may still succeed. Retried in
//                  place with backoff; when the attempts are used up the
//                  release is undone but NOT marked failed: the service tries
//                  it again later (release-level backoff).
//   RELEASE_FATAL  this release can never succeed on this device. Undone,
//                  marked failed (by manifest sha256), not retried until a
//                  new manifest or `--retry`.
//   DEVICE_FATAL   the device may be in a mixed / unknown state.
//                  RECOVERY_FAILED: no automatic action until a human acts.
//
// Anything not in the classification table is RELEASE_FATAL with code
// UNCLASSIFIED (conservative default; logged so it can be added later).

#include <string>

namespace nexrev {

class Json;

enum class FailureClass { None, Transient, ReleaseFatal, DeviceFatal };

const char* class_name(FailureClass c);
FailureClass class_from_name(const std::string& name);

// The failure record: logged, kept in state.json while an update runs,
// copied to last_update.json / releases.json and shown by --status.
struct Failure {
    FailureClass cls = FailureClass::None;
    std::string code;       // short, stable: NET_TIMEOUT, HASH_MISMATCH, HANDLER_TEMPFAIL ...
    std::string component;  // "" for release-wide failures (manifest, health check)
    std::string step;       // download, install, apply, health_check, ...
    int attempt = 0;
    std::string message;
    std::string time;       // UTC

    bool empty() const { return cls == FailureClass::None; }
    std::string summary() const;  // "RELEASE_FATAL HANDLER_IMAGE_REJECTED [a55_rootfs install #1]: ..."
    Json to_json() const;
    static Failure from_json(const Json& j);
};

Failure make_failure(FailureClass cls, const std::string& code, const std::string& message,
                     const std::string& component = "", const std::string& step = "", int attempt = 0);

// ---- handler exit codes (contract v2, docs/HANDLERS.md; BSD sysexits.h) ----
constexpr int kExNotSupported = 3;   // abort: nothing to undo
constexpr int kExUsage = 64;         // wrong arguments            -> RELEASE_FATAL HANDLER_BUG
constexpr int kExDataErr = 65;       // image / input rejected     -> RELEASE_FATAL HANDLER_IMAGE_REJECTED
constexpr int kExUnavailable = 69;   // target not reachable now   -> TRANSIENT HANDLER_UNAVAILABLE
constexpr int kExSoftware = 70;      // internal handler error     -> RELEASE_FATAL HANDLER_BUG
constexpr int kExTempFail = 75;      // temporary, target UNCHANGED -> TRANSIENT HANDLER_TEMPFAIL
constexpr int kExProtocol = 76;      // communication error        -> TRANSIENT HANDLER_PROTOCOL (not for apply)
constexpr int kExIrreversible = 80;  // rollback impossible        -> DEVICE_FATAL ROLLBACK_IMPOSSIBLE

// How a finished handler step ended, as far as classification cares.
struct StepEnd {
    int exit_code = 0;      // script exit code; -signal if killed
    bool timed_out = false; // total timeout hit
    bool stalled = false;   // stall timeout hit (no output / progress)
    bool missing = false;   // script not found / not startable
};

// Classifies a failed step (exit_code != 0 or killed). `step` is the step
// name (get_version, install, abort, apply, rollback, commit, check).
// The rollback-specific rule "fails after all retries -> DEVICE_FATAL" is
// applied by the caller once the attempts are used up.
Failure classify_step(const std::string& step, const StepEnd& end);

// True if a step that failed with `f` may be run again in place, without
// undoing anything (FC-4). apply: only when the handler itself said 75
// (EX_TEMPFAIL: the target was not changed).
bool step_retry_safe(const std::string& step, const Failure& f, int exit_code);

}  // namespace nexrev
