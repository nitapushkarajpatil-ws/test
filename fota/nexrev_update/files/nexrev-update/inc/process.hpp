#pragma once
// Runs a child process without going through a shell string. Used by
// step_handler.cpp (handler scripts, health check) and for the configured
// reboot command.
//
// What the child gets:
//   * its own process group (a limit kills everything it started; Ctrl-C at
//     the terminal doesn't interrupt a half-finished flash)
//   * stdin = /dev/null (handlers must never prompt)
//   * stdout and stderr = pipes, read LINE BY LINE as they arrive
//   * optionally fd 3 = the progress channel (write end of a pipe), see
//     docs/HANDLERS.md ("Progress"); NEXREV_PROGRESS_FD=3 is set by the caller
//
// Limits (all on the monotonic clock: NTP jumping the wall clock after boot
// never triggers or delays them):
//   * total timeout  -- hard upper limit for the whole run
//   * stall timeout  -- maximum time WITHOUT any sign of life: no stdout or
//                       stderr line and no progress-fd line. A slow step that
//                       keeps printing or reporting is never stopped by it.
// When a limit is hit: SIGTERM to the whole process group, `kill_grace_s`
// seconds to clean up (output is still read and passed on meanwhile), then
// SIGKILL to the group.

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace nexrev {

enum class Stream { Out, Err, Progress };

struct ProcessOptions {
    // "KEY=VALUE" entries added to (and overriding) the inherited environment.
    std::vector<std::string> extra_env;
    int timeout_seconds = 60;        // total limit
    int stall_timeout_seconds = 0;   // 0 = no stall detection
    int kill_grace_seconds = 15;     // SIGTERM -> SIGKILL
    bool progress_fd = false;        // give the child fd 3 (progress channel)
    // Every complete line (without '\n'), as it arrives. A partial last line
    // is delivered when the child ends.
    std::function<void(Stream, const std::string& line)> on_line;
    // Called about every 200 ms while the child runs (live status, watchdog).
    std::function<void()> on_tick;
};

struct ProcessResult {
    int returncode = 0;        // exit status, or -signal if it died from a signal
    bool timed_out = false;    // total limit hit (we sent SIGTERM / SIGKILL)
    bool stalled = false;      // stall limit hit (we sent SIGTERM / SIGKILL)
    int kill_signal = 0;       // the signal that ended it when we stopped it: SIGTERM or SIGKILL
    bool leftovers_killed = false;  // processes of its group were still running after it exited
    double duration_s = 0;
    std::string out;           // stdout (first 64 KiB)
    std::string err;           // stderr (first 64 KiB)
};

// argv[0] must be an absolute path. Throws std::runtime_error only if the
// child can't be started.
ProcessResult run_process(const std::vector<std::string>& argv, const ProcessOptions& options);

// Monotonic seconds since an arbitrary point (for durations in logs).
double mono_seconds();

}  // namespace nexrev
