#pragma once
// Live status of the updater -- docs/README.md ("Watching an update").
//
//   /run/nexrev/status.json   (tmpfs: never written to flash)
//       replaced atomically whenever something changes, at most once per
//       second while a step runs; always valid JSON. Read by --status and
//       --follow, or by anything else on the device.
//   systemd                   STATUS=<one line> (systemctl status), READY=1,
//                             WATCHDOG=1 -- plain sd_notify protocol, no
//                             libsystemd needed; no-op outside systemd.
//   the pipeline line         printed to the log before every step and at
//                             every change of the update list:
//
//   [pipeline] a55_rootfs 0.3.4->0.3.5 (INSTALLING #1) => nrf91_app v2.0.1->v2.0.2 (DOWNLOADED)

#include "failure.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace nexrev {

struct PipeItem {
    std::string component;
    std::string from;     // installed version ("" = none recorded)
    std::string to;       // target version
    std::string label;    // e.g. "DOWNLOADED", "INSTALLING #2", "up to date"
    bool in_update = true;  // false: listed for information (up to date / not applicable)
};

class LiveStatus {
public:
    static LiveStatus& get();

    void set_run_dir(const std::filesystem::path& dir);   // "" = no status file
    std::filesystem::path file() const { return file_; }

    // service: idle | checking | updating | waiting | paused | recovery_failed
    void service(const std::string& s);
    void release(const std::string& id, std::uint64_t sequence);
    void phase(const std::string& p);
    void clear_release();

    // A handler step (or download) started / ended.
    void step_begin(const std::string& component, const std::string& step, int attempt, int stall_s, int total_s,
                    const std::string& log_file);
    void step_end();
    void output_seen();                                     // a line of output: lastOutputAt
    void progress(int percent, const std::string& sub_phase, const std::string& message);
    void message(const std::string& m);
    void failure(const Failure& f);
    void next_check_in(int seconds);                        // < 0: unknown

    // Pipeline.
    void pipeline(std::vector<PipeItem> items);
    void label(const std::string& component, const std::string& label);
    std::string pipeline_line() const;  // "a (X) => b (Y)"
    void print_pipeline(const std::string& header = "");    // to the log

    // Write status.json now (force) or if a second has passed; send STATUS=
    // to systemd when the one-line summary changed; feed the watchdog.
    void flush(bool force = true);
    void tick() { flush(false); }

    // systemd notify (sd_notify protocol over $NOTIFY_SOCKET). No-op if unset.
    static void notify(const std::string& text);
    void ready();

private:
    LiveStatus() = default;
    std::string one_line() const;
    void watchdog();

    std::filesystem::path file_;
    std::string service_ = "idle";
    std::string release_id_;
    std::uint64_t sequence_ = 0;
    std::string phase_;
    std::string component_, step_, step_log_;
    int attempt_ = 0, stall_s_ = 0, total_s_ = 0;
    std::string step_started_at_, last_output_at_;
    double step_started_mono_ = 0;
    int progress_ = -1;
    std::string sub_phase_, message_;
    Failure last_failure_;
    std::string next_check_at_;
    std::vector<PipeItem> pipeline_;
    double last_write_mono_ = 0;
    double last_watchdog_mono_ = 0;
    std::string last_notified_;
    bool dirty_ = true;
};

}  // namespace nexrev
