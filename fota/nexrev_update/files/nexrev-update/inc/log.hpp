#pragma once
// All updater output goes through these functions, so it reaches both the
// terminal and <state_dir>/update.log (each log line timestamped, UTC).
// Until log_open() succeeds, output goes to the terminal only.

#include <cstddef>
#include <filesystem>
#include <string>

namespace nexrev {

void log_open(const std::filesystem::path& file);

void say(const std::string& line = "");   // stdout + log
void warn(const std::string& line);       // stderr + log
void log_only(const std::string& line);   // log only

// Raw output of a step handler script: split into lines, each written to the
// log prefixed with `tag`. Call log_output_flush(tag) once the script exits.
void log_output(const std::string& tag, const char* data, std::size_t len);
void log_output_flush(const std::string& tag);

std::string utc_now();  // e.g. 2026-11-22T10:15:00Z

// One line of handler output (or a progress message), written immediately:
//   * the systemd journal: with libsystemd and stdout connected to the
//     journal, a structured entry (NEXREV_RELEASE, NEXREV_COMPONENT,
//     NEXREV_STEP, NEXREV_ATTEMPT; PRIORITY 6 stdout / 4 stderr);
//     otherwise the text line "[<component> <step>#<attempt>] <line>" on
//     stdout / stderr (which systemd puts in the journal as well);
//   * update.log, with the same prefix.
struct LineContext {
    std::string release;
    std::string component;  // "" for the health check
    std::string step;
    int attempt = 1;
    std::string prefix() const;  // "[nrf91_app apply#2]"
};
void log_handler_line(const LineContext& ctx, bool is_stderr, const std::string& line);

}  // namespace nexrev
