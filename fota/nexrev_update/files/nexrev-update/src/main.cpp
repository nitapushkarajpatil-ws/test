// nexrev_update -- updater for the Nexus V2 i.MX93 (A55) and the MCUs around
// it (nRF9160 app + modem, nRF52 coprocessor, ...), driven by a signed
// release manifest. Production use; see docs/README.md.
//
//   nexrev_update --daemon [--jitter S]                  update service (systemd)
//   nexrev_update [--url URL | --local DIR]              one update, by hand
//   nexrev_update --commit | --rollback                  confirm / undo by hand (--rollback: debug builds)
//   nexrev_update --versions                             installed versions (installed.json)
//   nexrev_update --boot-check                           run at every boot (systemd)
//   nexrev_update --health-check                         health check + commit by hand
//   nexrev_update --retry | --resume                     forget failed releases / end a circuit-breaker pause
//   nexrev_update --status [--live] | --follow           show state / watch an update live
//   nexrev_update --run-step COMP STEP [ARGS] [--force]  one handler step by hand
//   nexrev_update --check-manifest DIR|URL               publish check of a server tree

#include "config.hpp"
#include "device_props.hpp"
#include "errors.hpp"
#include "fsutil.hpp"
#include "log.hpp"
#include "step_handler.hpp"
#include "live_status.hpp"
#include "updater.hpp"
#include "util.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <system_error>

#include <unistd.h>

namespace fs = std::filesystem;
using namespace nexrev;

extern "C" void nexrev_on_signal(int);

namespace {

const char* const USAGE =
    "usage: nexrev_update [--config PATH] --daemon [--jitter SECONDS]\n"
    "       nexrev_update [--config PATH] [--url URL | --local DIR]"
#ifdef NEXREV_DEBUG_BUILD
    " [--prop KEY=VALUE ...]"
#endif
    "\n"
    "       nexrev_update [--config PATH] --commit | --boot-check | --health-check | --retry | --resume\n"
#ifdef NEXREV_DEBUG_BUILD
    "       nexrev_update [--config PATH] --rollback\n"
#endif
    "       nexrev_update [--config PATH] --status [--live] | --follow | --versions\n"
    "       nexrev_update [--config PATH] --run-step COMPONENT STEP [ARGS...] [--force]\n"
    "       nexrev_update [--config PATH] --check-manifest DIR|URL [--min-sequence N]\n";

const char* const HELP =
    "\n"
    "Updates the components listed in a signed release manifest, all-or-nothing:\n"
    "if any component fails, every component is returned to its previous version.\n"
    "\n"
    "commands:\n"
    "  --daemon        update service: check the manifest URL every <state_dir>/poll_interval\n"
    "                  seconds (10..900, default: config poll_interval_s, 60; the file is\n"
    "                  watched) and update when it changes (stop with SIGTERM)\n"
    "  (none)          one update now: fetch the manifest, check signature, sequence and\n"
    "                  compatibility, compare versions, then stage, activate and (with a\n"
    "                  health check configured) commit the out-of-date components\n"
    "  --commit        confirm an update that is awaiting commit (manual mode)\n"
#ifdef NEXREV_DEBUG_BUILD
    "  --rollback      undo the update in progress (debug builds only)\n"
#endif
    "  --boot-check    finish or undo an interrupted update; run early at every boot\n"
    "  --health-check  run the configured health check, then commit or roll back\n"
    "  --retry         forget failed releases (and end a circuit-breaker pause)\n"
    "  --resume        end a circuit-breaker pause (failed releases stay failed)\n"
    "  --status        show build, live status, installed (recorded) versions, update state;\n"
    "                  never runs a handler unless --live is given\n"
    "  --versions      the installed versions and releaseId (<state_dir>/installed.json)\n"
    "  --follow        print the live status, pipeline and handler output of the running\n"
    "                  update as it happens, until it ends (Ctrl-C stops)\n"
    "  --run-step COMPONENT STEP [ARGS...]\n"
    "                  run one handler step exactly as during an update (environment, logs,\n"
    "                  limits), outside an update; steps that change the target need --force.\n"
    "                  Never touches state.json\n"
    "  --check-manifest DIR|URL\n"
    "                  publish check: every firmware / handler of the manifest is reachable and\n"
    "                  matches size + sha256, sits in its version directory; with\n"
    "                  --min-sequence N the sequence must be higher than N\n"
    "\n"
    "options:\n"
    "  --config PATH     config file (default " NEXREV_CONFIG_PATH ")\n"

    "  --jitter S        --daemon: random +/- S seconds per check (default: config poll_jitter_s, 0)\n"
    "  --url URL         manifest URL or directory, instead of the config's \"url\"\n"
    "  --local DIR       use DIR/manifest.json(.sig) and the image files in DIR\n"
    "  --live            --status: also ask each handler for the running version (get_version)\n"
    "  --debug-handlers  this run: NEXREV_DEBUG=1 for handlers (shell tracing into the step logs)\n"
#ifdef NEXREV_DEBUG_BUILD
    "  --prop K=V        override a device prop for this run (debug build only)\n"
#endif
    "  -h, --help        show this help\n"
    "\n"
    "exit codes: 0 ok, 1 update failed (rolled back), 2 usage, 3 recovery failed, 4 busy\n";

std::string command_line(int argc, char** argv) {
    std::string s = "nexrev_update";
    for (int i = 1; i < argc; ++i) s += std::string(" ") + argv[i];
    return s;
}

[[noreturn]] void usage_error(const std::string& message) {
    std::fprintf(stderr, "%snexrev_update: error: %s\n", USAGE, message.c_str());
    std::exit(kExitUsage);
}

enum class Command {
    Apply, Daemon, Commit, Rollback, BootCheck, HealthCheck, Retry, Resume, Status, Follow, RunStep, CheckManifest, Versions
};

struct Args {
    Command command = Command::Apply;
    bool command_set = false;
    std::optional<fs::path> config;
    std::optional<std::string> url;
    std::optional<fs::path> local_dir;
    std::optional<int> jitter;
    bool old_interval = false;  // --interval given: no longer used (R3)
    std::map<std::string, std::string> props;
    bool live = false;
    bool force = false;
    bool debug_handlers = false;
    std::string run_component, run_step;
    std::vector<std::string> run_args;
    std::string check_where;
    std::uint64_t min_sequence = 0;
};

int parse_seconds(const std::string& opt, const std::string& value, int minimum) {
    try {
        std::size_t used = 0;
        const int n = std::stoi(value, &used);
        if (used == value.size() && n >= minimum) return n;
    } catch (const std::exception&) {
    }
    usage_error(opt + " expects a whole number of seconds >= " + std::to_string(minimum) + ", got '" + value + "'");
}

Args parse_args(int argc, char** argv) {
    Args args;
    auto set_command = [&](Command c, const std::string& flag) {
        if (args.command_set) usage_error("only one command at a time (" + flag + ")");
        args.command = c;
        args.command_set = true;
    };
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&](const std::string& opt) -> std::string {
            if (a.size() > opt.size() && a.compare(0, opt.size() + 1, opt + "=") == 0) return a.substr(opt.size() + 1);
            if (i + 1 >= argc) usage_error("argument " + opt + ": expected a value");
            return argv[++i];
        };
        auto is = [&](const std::string& opt) { return a == opt || a.rfind(opt + "=", 0) == 0; };

        if (a == "-h" || a == "--help") {
            std::printf("%s%s", USAGE, HELP);
            std::exit(kExitOk);
        } else if (a == "--daemon") {
            set_command(Command::Daemon, a);
        } else if (a == "--commit") {
            set_command(Command::Commit, a);
#ifdef NEXREV_DEBUG_BUILD
        } else if (a == "--rollback") {  // no manual rollback in production (R6)
            set_command(Command::Rollback, a);
#endif
        } else if (a == "--versions") {
            set_command(Command::Versions, a);
        } else if (a == "--boot-check") {
            set_command(Command::BootCheck, a);
        } else if (a == "--health-check") {
            set_command(Command::HealthCheck, a);
        } else if (a == "--retry") {
            set_command(Command::Retry, a);
        } else if (a == "--resume") {
            set_command(Command::Resume, a);
        } else if (a == "--status") {
            set_command(Command::Status, a);
        } else if (a == "--follow") {
            set_command(Command::Follow, a);
        } else if (a == "--live") {
            args.live = true;
        } else if (a == "--force") {
            args.force = true;
        } else if (a == "--debug-handlers") {
            args.debug_handlers = true;
        } else if (a == "--run-step") {
            set_command(Command::RunStep, a);
            if (i + 2 >= argc) usage_error("--run-step expects COMPONENT STEP [ARGS...]");
            args.run_component = argv[++i];
            args.run_step = argv[++i];
            while (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) args.run_args.push_back(argv[++i]);
        } else if (is("--check-manifest")) {
            set_command(Command::CheckManifest, "--check-manifest");
            args.check_where = value("--check-manifest");
        } else if (is("--min-sequence")) {
            const std::string v = value("--min-sequence");
            try {
                args.min_sequence = std::stoull(v);
            } catch (const std::exception&) {
                usage_error("--min-sequence expects a number, got '" + v + "'");
            }
        } else if (is("--config")) {
            args.config = fs::path(value("--config"));
        } else if (is("--interval")) {
            // Removed (R3): the interval comes from <state_dir>/poll_interval. Still
            // accepted, ignored, so an old /etc/default/nexrev-update keeps working.
            (void)value("--interval");
            args.old_interval = true;
        } else if (is("--jitter")) {
            args.jitter = parse_seconds("--jitter", value("--jitter"), 0);
        } else if (is("--url")) {
            args.url = value("--url");
        } else if (is("--local")) {
            args.local_dir = fs::path(value("--local"));
#ifdef NEXREV_DEBUG_BUILD
        } else if (is("--prop")) {
            const std::string kv = value("--prop");
            const auto eq = kv.find('=');
            if (eq == std::string::npos || eq == 0) usage_error("--prop expects KEY=VALUE, got '" + kv + "'");
            args.props[kv.substr(0, eq)] = kv.substr(eq + 1);
#endif
        } else {
            usage_error("unrecognized argument: " + a);
        }
    }
    if ((args.url || args.local_dir) && args.command != Command::Apply) usage_error("--url / --local only apply to a one-shot update");
    if (args.url && args.local_dir) usage_error("use either --url or --local, not both");
    if (args.jitter && args.command != Command::Daemon) usage_error("--jitter needs --daemon");
    if (args.live && args.command != Command::Status) usage_error("--live goes with --status");
    if (args.force && args.command != Command::RunStep) usage_error("--force goes with --run-step");
    if (args.min_sequence && args.command != Command::CheckManifest) usage_error("--min-sequence goes with --check-manifest");
    return args;
}

int run(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const Args args = parse_args(argc, argv);

    Config cfg = load_config(args.config.value_or(fs::path(NEXREV_CONFIG_PATH)));
    cfg.prop_overrides = args.props;
    if (!kDebugBuild) {
        cfg.require_signature = true;  // can't be turned off in production
    }
    if (args.debug_handlers) cfg.debug_handlers = true;

    if (args.command == Command::CheckManifest) {
        // Host-side publish check: no state directory, no device.
        const Paths tmp_paths(fs::temp_directory_path() / "nexrev-check-state");
        StepHandlers none(cfg, tmp_paths, Props{});
        Updater checker(cfg, Props{}, none);
        return checker.check_manifest(args.check_where, args.min_sequence);
    }

    const Paths paths(cfg.state_dir);
    std::error_code ec;
    fs::create_directories(paths.state_dir, ec);
    if (ec) throw Fatal("error: cannot create state dir " + paths.state_dir.string() + ": " + ec.message());
    log_open(paths.log_file);
    for (const auto& w : cfg.warnings) warn(w);

    // D22 (debug builds): <state_dir>/props is created from the image's
    // props the first time, then kept across A/B slot changes.
    if (!cfg.props_seed_dir.empty() && !fs::exists(cfg.props_dir, ec) && fs::is_directory(cfg.props_seed_dir, ec)) {
        const fs::path tmp = cfg.props_dir.string() + ".new";
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp, ec);
        for (const auto& entry : fs::directory_iterator(cfg.props_seed_dir, ec)) {
            const std::string name = entry.path().filename().string();
            // Only the identity props: <component>_version files are installed.json's business.
            if (name.empty() || name[0] == '.' || ends_with(name, "_version") || !entry.is_regular_file(ec)) continue;
            fs::copy_file(entry.path(), tmp / name, fs::copy_options::overwrite_existing, ec);
        }
        fs::rename(tmp, cfg.props_dir, ec);
        if (ec) warn("warning: could not create " + cfg.props_dir.string() + " from " + cfg.props_seed_dir.string() + ": " + ec.message());
        else say("device props copied from " + cfg.props_seed_dir.string() + " to " + cfg.props_dir.string());
    }

    std::vector<std::string> prop_warnings;
    const Props props = load_props(cfg.props_dir, cfg.prop_overrides, prop_warnings);

    // Ctrl-C / SIGTERM never interrupt a running step: they are recorded,
    // the step finishes, and the update is rolled back between steps.
    struct sigaction sa {};
    sa.sa_handler = nexrev_on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    StepHandlers handlers(cfg, paths, props);
    Updater updater(cfg, props, handlers);
    // Live status (/run/nexrev/status.json) is written only by commands that
    // work on the device; --status / --follow only read it.
    auto enable_live_status = [&]() { LiveStatus::get().set_run_dir(cfg.run_dir); };

    const std::string me = "pid " + std::to_string(::getpid()) + ": " + command_line(argc, argv);

    if (args.command == Command::Daemon) {
        // Single instance: only one update service, ever. Held until exit; the
        // kernel releases it however the process ends.
        FileLock service_lock;
        if (!service_lock.try_lock(paths.daemon_lock, me + " (since " + utc_now() + ")")) {
            warn("error: the nexrev_update service is already running (" + lock_holder(paths.daemon_lock) + ")");
            return kExitBusy;
        }
        for (const auto& w : prop_warnings) warn(w);
        if (args.old_interval) {
            warn("warning: --interval is no longer used and was ignored: the poll interval is read from " +
                 paths.poll_interval.string() + " (10..900 s; default " + std::to_string(cfg.poll_interval_s) + " s)");
        }
        enable_live_status();
        return updater.daemon(args.jitter.value_or(cfg.poll_jitter_s));
    }

    // Single instance for operations: one command (or one service check) at a time.
    FileLock lock;
    if (args.command == Command::Follow) return updater.follow();
    if (args.command == Command::Versions) return updater.versions();
    const bool locked = lock.try_lock(paths.lock_file, args.command == Command::Status ? "" : me);
    if (args.command == Command::Status) return updater.status(locked, args.live);
    if (!locked) {
        warn("error: another nexrev_update is busy (" + lock_holder(paths.lock_file) + ") -- try again later");
        return kExitBusy;
    }
    if (args.command != Command::BootCheck) {  // normal boots stay quiet
        say(std::string("=== nexrev_update") + (kDebugBuild ? " (DEBUG build)" : "") + " ===");
        for (const auto& w : prop_warnings) warn(w);
        if (kDebugBuild && !cfg.prop_overrides.empty()) say("props override: " + describe_props(cfg.prop_overrides));
    }

    if (args.command != Command::Retry && args.command != Command::Resume) enable_live_status();
    switch (args.command) {
        case Command::Apply: return updater.apply(args.url, args.local_dir);
        case Command::Commit: return updater.commit();
        case Command::Rollback: return updater.rollback();
        case Command::BootCheck: return updater.boot_check();
        case Command::HealthCheck: return updater.health_check();
        case Command::Retry: return updater.retry();
        case Command::Resume: return updater.resume();
        case Command::RunStep: return updater.run_step_manually(args.run_component, args.run_step, args.run_args, args.force);
        case Command::Daemon:
        case Command::Status:
        case Command::Follow:
        case Command::Versions:
        case Command::CheckManifest: break;
    }
    return kExitOk;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const Fatal& e) {
        warn(e.what());
    } catch (const std::exception& e) {
        warn(std::string("error: ") + e.what());
    }
    return kExitRecoveryFailed;
}
