#include "config.hpp"

#include "errors.hpp"
#include "fsutil.hpp"
#include "json.hpp"

#include <algorithm>
#include <system_error>

namespace fs = std::filesystem;

namespace nexrev {

namespace {

std::string get_string(const Json& obj, const char* key, const fs::path& path) {
    const Json* v = obj.find(key);
    if (!v || v->is_null()) return "";
    if (!v->is_string()) throw Fatal("error: " + path.string() + ": \"" + key + "\" must be a string");
    return v->as_string();
}

bool get_bool(const Json& obj, const char* key, bool fallback, const fs::path& path) {
    const Json* v = obj.find(key);
    if (!v || v->is_null()) return fallback;
    if (!v->is_bool()) throw Fatal("error: " + path.string() + ": \"" + key + "\" must be true or false");
    return v->as_bool();
}

std::vector<std::string> get_names(const Json& obj, const char* key, const fs::path& path) {
    std::vector<std::string> out;
    const Json* v = obj.find(key);
    if (!v || v->is_null()) return out;
    const std::string err = "error: " + path.string() + ": \"" + key + "\" must be a list of names";
    if (!v->is_array()) throw Fatal(err);
    for (std::size_t i = 0; i < v->size(); ++i) {
        if (!v->at(i).is_string()) throw Fatal(err);
        out.push_back(v->at(i).as_string());
    }
    return out;
}

int get_int(const Json& obj, const char* key, int fallback, const fs::path& path) {
    const Json* v = obj.find(key);
    if (!v || v->is_null()) return fallback;
    if (!v->is_number() || v->as_number() < 0 || v->as_number() > 86400 * 7) {
        throw Fatal("error: " + path.string() + ": \"" + key + "\" must be a number of seconds");
    }
    return static_cast<int>(v->as_number());
}

}  // namespace

Paths::Paths(const fs::path& dir)
    : state_dir(dir),
      state_file(dir / "state.json"),
      last_update(dir / "last_update.json"),
      releases(dir / "releases.json"),
      log_file(dir / "update.log"),
      lock_file(dir / "lock"),
      daemon_lock(dir / "daemon.lock"),
      manifest(dir / "manifest.json"),
      manifest_sig(dir / "manifest.json.sig"),
      downloads(dir / "downloads"),
      handler_state(dir / "handlers"),
      handler_scripts(dir / "handler_scripts"),
      logs(dir / "logs"),
      poll_interval(dir / "poll_interval"),
      user_input(dir / "user_input"),
      abort_flag(dir / "abort"),
      check_now(dir / "check_now"),
      installed(dir / "installed.json") {}

Config load_config(const fs::path& path) {
    Config cfg;
    cfg.config_path = path;
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        cfg.warnings.push_back("warning: config file " + path.string() + " not found -- using defaults");
#ifdef NEXREV_DEBUG_BUILD
        cfg.props_seed_dir = cfg.props_dir;  // D22
        cfg.props_dir = cfg.state_dir / "props";
#endif
        return cfg;
    }
    cfg.config_found = true;
    Json raw;
    try {
        raw = Json::parse(read_file(path));
    } catch (const JsonError& e) {
        throw Fatal("error: " + path.string() + " is not valid JSON: " + e.what());
    }
    if (!raw.is_object()) throw Fatal("error: " + path.string() + " is not a JSON object");

    cfg.url = get_string(raw, "url", path);
    cfg.ca_bundle = get_string(raw, "ca_bundle", path);
    cfg.health_check = get_string(raw, "health_check", path);
    cfg.health_check_timeout_s = get_int(raw, "health_check_timeout_s", cfg.health_check_timeout_s, path);
    cfg.health_check_interval_s = get_int(raw, "health_check_interval_s", cfg.health_check_interval_s, path);
    cfg.boot_check_max_attempts = get_int(raw, "boot_check_max_attempts", cfg.boot_check_max_attempts, path);
    cfg.reboot_command = get_string(raw, "reboot_command", path);
    cfg.poll_interval_s = get_int(raw, "poll_interval_s", cfg.poll_interval_s, path);
    cfg.poll_jitter_s = get_int(raw, "poll_jitter_s", cfg.poll_jitter_s, path);
    if (cfg.poll_interval_s < 1) throw Fatal("error: " + path.string() + ": \"poll_interval_s\" must be at least 1");
    if (auto v = get_string(raw, "reboot_policy", path); !v.empty()) cfg.reboot_policy = v;
    cfg.user_input_timeout_s = get_int(raw, "user_input_timeout_s", cfg.user_input_timeout_s, path);
    if (cfg.reboot_policy != "immediate" && cfg.reboot_policy != "never") {
        throw Fatal("error: " + path.string() + ": \"reboot_policy\" must be \"immediate\" or \"never\"");
    }

    for (auto [key, map] : {std::pair<const char*, std::map<std::string, int>*>{"timeouts", &cfg.timeouts},
                            {"stall_timeouts", &cfg.stall_timeouts}}) {
        const Json* t = raw.find(key);
        if (!t || t->is_null()) continue;
        if (!t->is_object()) throw Fatal("error: " + path.string() + ": \"" + key + "\" must be an object");
        for (const auto& step : t->keys()) (*map)[step] = get_int(*t, step.c_str(), 0, path);
    }
    cfg.kill_grace_s = get_int(raw, "kill_grace_s", cfg.kill_grace_s, path);
    cfg.download_stall_timeout_s = std::max(1, get_int(raw, "download_stall_timeout_s", cfg.download_stall_timeout_s, path));
    cfg.debug_handlers = get_bool(raw, "debug_handlers", cfg.debug_handlers, path);
    cfg.irreversible_components = get_names(raw, "irreversible_components", path);

    if (const Json* r = raw.find("retry"); r && !r->is_null()) {
        if (!r->is_object()) throw Fatal("error: " + path.string() + ": \"retry\" must be an object");
        auto& R = cfg.retry;
        R.base_s = get_int(*r, "base_s", R.base_s, path);
        R.cap_s = get_int(*r, "cap_s", R.cap_s, path);
        R.max_attempts = std::max(1, get_int(*r, "max_attempts", R.max_attempts, path));
        R.release_retry_cap_s = get_int(*r, "release_retry_cap_s", R.release_retry_cap_s, path);
        R.publish_window_s = get_int(*r, "publish_window_s", R.publish_window_s, path);
        R.circuit_breaker_releases = get_int(*r, "circuit_breaker_releases", R.circuit_breaker_releases, path);
        if (const Json* m = r->find("max_attempts_per_step"); m && m->is_object()) {
            for (const auto& step : m->keys()) R.max_attempts_per_step[step] = std::max(1, get_int(*m, step.c_str(), 1, path));
        }
    }
    if (const Json* l = raw.find("step_logs"); l && !l->is_null()) {
        if (!l->is_object()) throw Fatal("error: " + path.string() + ": \"step_logs\" must be an object");
        cfg.step_logs_keep_releases = std::max(1, get_int(*l, "keep_releases", cfg.step_logs_keep_releases, path));
        cfg.step_logs_max_total_mib = std::max(1, get_int(*l, "max_total_mib", cfg.step_logs_max_total_mib, path));
    }

    // No longer used: the sha256 of every download is always checked.
    if (raw.find("verify_sha256")) {
        cfg.warnings.push_back("warning: \"verify_sha256\" in " + path.string() +
                               " is no longer used -- the sha256 of every download is always checked");
    }

    // Settings only a debug build may change.
    const char* debug_only[] = {"props_dir",       "versions_dir",    "handler_dir",   "state_dir",
                                "require_signature", "manifest_pubkey", "run_dir",
                                "skip_components",   "skip_verify_components", "allow_manifest_replay",
                                "hold_after_download_s"};
#ifdef NEXREV_DEBUG_BUILD
    if (auto v = get_string(raw, "props_dir", path); !v.empty()) cfg.props_dir = v;
    cfg.hold_after_download_s = std::max(0, get_int(raw, "hold_after_download_s", 0, path));
    if (auto v = get_string(raw, "versions_dir", path); !v.empty()) cfg.versions_dir = v;
    if (auto v = get_string(raw, "handler_dir", path); !v.empty()) cfg.handler_dir = v;
    if (auto v = get_string(raw, "state_dir", path); !v.empty()) cfg.state_dir = v;
    if (auto v = get_string(raw, "manifest_pubkey", path); !v.empty()) cfg.pubkey_file = v;
    if (const Json* v = raw.find("run_dir"); v && v->is_string()) cfg.run_dir = v->as_string();  // "" = no status file
    if (const Json* v = raw.find("require_signature"); v && !v->is_null()) {
        if (!v->is_bool()) throw Fatal("error: " + path.string() + ": \"require_signature\" must be true or false");
        cfg.require_signature = v->as_bool();
    }
    // Development switches, off (empty) by default: see Config::skip_components.
    cfg.skip_components = get_names(raw, "skip_components", path);
    cfg.skip_verify_components = get_names(raw, "skip_verify_components", path);
    cfg.allow_manifest_replay = get_bool(raw, "allow_manifest_replay", cfg.allow_manifest_replay, path);
    // D22: editable props on /data, shared by both A/B slots.
    if (get_string(raw, "props_dir", path).empty()) {
        cfg.props_seed_dir = cfg.props_dir;
        cfg.props_dir = cfg.state_dir / "props";
    }
    (void)debug_only;
#else
    for (const char* key : debug_only) {
        if (raw.find(key)) {
            cfg.warnings.push_back(std::string("warning: \"") + key + "\" in " + path.string() +
                                   " is ignored by the production build");
        }
    }
#endif
    return cfg;
}

}  // namespace nexrev
