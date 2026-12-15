#include "state.hpp"

#include "errors.hpp"
#include "fsutil.hpp"
#include "json.hpp"
#include "log.hpp"

#include <system_error>

namespace fs = std::filesystem;

namespace nexrev {

namespace {

const std::pair<Phase, const char*> kPhases[] = {
    {Phase::Staging, "STAGING"},
    {Phase::Activating, "ACTIVATING"},
    {Phase::AwaitingReboot, "AWAITING_REBOOT"},
    {Phase::AwaitingCommit, "AWAITING_COMMIT"},
    {Phase::Committing, "COMMITTING"},
    {Phase::ActivatingIrreversible, "ACTIVATING_IRREVERSIBLE"},
    {Phase::RollingBack, "ROLLING_BACK"},
    {Phase::RecoveryFailed, "RECOVERY_FAILED"},
};

const std::pair<CompStatus, const char*> kStatuses[] = {
    {CompStatus::Pending, "pending"},
    {CompStatus::Staged, "staged"},
    {CompStatus::Activated, "activated"},
    {CompStatus::Committed, "committed"},
    {CompStatus::Aborted, "aborted"},
    {CompStatus::RolledBack, "rolled_back"},
};

std::string str(const Json& obj, const char* key) {
    const Json* v = obj.find(key);
    return v && v->is_string() ? v->as_string() : "";
}

bool boolean(const Json& obj, const char* key) {
    const Json* v = obj.find(key);
    return v && v->is_bool() && v->as_bool();
}

double number(const Json& obj, const char* key) {
    const Json* v = obj.find(key);
    return v && v->is_number() ? v->as_number() : 0;
}

}  // namespace

const char* phase_name(Phase p) {
    for (const auto& [phase, name] : kPhases) {
        if (phase == p) return name;
    }
    return "?";
}

const char* status_name(CompStatus s) {
    for (const auto& [status, name] : kStatuses) {
        if (status == s) return name;
    }
    return "?";
}

std::optional<State> load_state(const fs::path& path) {
    const auto text = read_file_opt(path);
    if (!text) return std::nullopt;
    Json raw;
    try {
        raw = Json::parse(*text);
    } catch (const JsonError& e) {
        throw Fatal("error: " + path.string() + " is corrupt: " + e.what());
    }
    State s;
    s.format = static_cast<int>(number(raw, "format"));
    if (s.format < 1 || s.format > kStateFormat) {
        throw Fatal("error: " + path.string() + " has format " + std::to_string(s.format) +
                    ", this updater understands up to " + std::to_string(kStateFormat));
    }
    const std::string phase = str(raw, "phase");
    bool known = false;
    for (const auto& [p, name] : kPhases) {
        if (phase == name) {
            s.phase = p;
            known = true;
        }
    }
    if (!known) throw Fatal("error: " + path.string() + ": unknown phase " + phase);
    s.release_id = str(raw, "releaseId");
    s.sequence = static_cast<std::uint64_t>(number(raw, "sequence"));
    s.manifest_sha256 = str(raw, "manifestSha256");
    s.started_at = str(raw, "startedAt");
    s.updated_at = str(raw, "updatedAt");
    s.reason = str(raw, "reason");
    s.boot_check_attempts = static_cast<int>(number(raw, "bootCheckAttempts"));
    if (const Json* cur = raw.find("current"); cur && cur->is_object()) {
        s.current_component = str(*cur, "component");
        s.current_step = str(*cur, "step");
        s.current_attempt = static_cast<int>(number(*cur, "attempt"));
    }
    if (const Json* f = raw.find("lastFailure"); f && f->is_object()) s.last_failure = Failure::from_json(*f);
    if (const Json* t = raw.find("timings"); t && t->is_array()) {
        for (std::size_t i = 0; i < t->size(); ++i) {
            const Json& e = t->at(i);
            StepTiming st;
            st.component = str(e, "component");
            st.step = str(e, "step");
            st.attempt = static_cast<int>(number(e, "attempt"));
            st.started_at = str(e, "startedAt");
            st.ended_at = str(e, "endedAt");
            st.duration_s = number(e, "durationS");
            st.exit_code = static_cast<int>(number(e, "exitCode"));
            st.result = str(e, "result");
            s.timings.push_back(st);
        }
    }
    if (const Json* o = raw.find("otherComponents"); o && o->is_object()) {
        for (const auto& key : o->keys()) s.others.emplace_back(key, str(*o, key.c_str()));
    }
    if (const Json* rv = raw.find("recordedVersions"); rv && rv->is_object()) {
        for (const auto& key : rv->keys()) s.recorded_versions[key] = str(*rv, key.c_str());
    }
    s.from_release = str(raw, "fromRelease");
    s.started_unix = static_cast<long long>(number(raw, "startedUnix"));
    s.user_paused = boolean(raw, "userPaused");
    s.user_wait_since = static_cast<long long>(number(raw, "userWaitSince"));
    s.user_pauses_off = boolean(raw, "userPausesOff");
    if (const Json* comps = raw.find("components"); comps && comps->is_array()) {
        for (std::size_t i = 0; i < comps->size(); ++i) {
            const Json& c = comps->at(i);
            CompState cs;
            cs.component = str(c, "component");
            cs.handler = str(c, "stepHandler");
            cs.handler_script = str(c, "handlerScript");
            cs.from_version = str(c, "fromVersion");
            cs.to_version = str(c, "toVersion");
            cs.file = str(c, "file");
            cs.sha256 = str(c, "sha256");
            cs.size_bytes = static_cast<std::uint64_t>(number(c, "sizeBytes"));
            cs.reboot_required = boolean(c, "rebootRequired");
            cs.booted_new = boolean(c, "bootedNew");
            cs.handler_url = str(c, "handlerUrl");
            cs.handler_size = static_cast<std::uint64_t>(number(c, "handlerSizeBytes"));
            cs.handler_sha256 = str(c, "handlerSha256");
            cs.capabilities = str(c, "capabilities");
            cs.irreversible = boolean(c, "irreversible");
            cs.kept_new = boolean(c, "keptNew");
            cs.last_error = str(c, "lastError");
            const std::string st = str(c, "status");
            bool status_known = false;
            for (const auto& [value, name] : kStatuses) {
                if (st == name) {
                    cs.status = value;
                    status_known = true;
                }
            }
            if (!status_known || cs.component.empty() || cs.handler.empty()) {
                throw Fatal("error: " + path.string() + ": bad entry for component '" + cs.component + "'");
            }
            s.components.push_back(cs);
        }
    }
    return s;
}

void save_state(const fs::path& path, State& s) {
    s.updated_at = utc_now();
    Json raw = Json::object();
    raw["format"] = s.format;
    raw["phase"] = phase_name(s.phase);
    raw["releaseId"] = s.release_id;
    raw["sequence"] = static_cast<long long>(s.sequence);
    raw["manifestSha256"] = s.manifest_sha256;
    raw["startedAt"] = s.started_at;
    raw["updatedAt"] = s.updated_at;
    raw["reason"] = s.reason;
    raw["bootCheckAttempts"] = s.boot_check_attempts;
    Json cur = Json::object();
    cur["component"] = s.current_component;
    cur["step"] = s.current_step;
    cur["attempt"] = s.current_attempt;
    raw["current"] = cur;
    raw["lastFailure"] = s.last_failure.empty() ? Json() : s.last_failure.to_json();
    Json comps = Json::array();
    for (const auto& cs : s.components) {
        Json c = Json::object();
        c["component"] = cs.component;
        c["stepHandler"] = cs.handler;
        if (!cs.handler_script.empty()) c["handlerScript"] = cs.handler_script;
        c["fromVersion"] = cs.from_version;
        c["toVersion"] = cs.to_version;
        c["status"] = status_name(cs.status);
        c["file"] = cs.file;
        c["sha256"] = cs.sha256;
        c["sizeBytes"] = static_cast<long long>(cs.size_bytes);
        c["rebootRequired"] = cs.reboot_required;
        c["bootedNew"] = cs.booted_new;
        if (!cs.handler_url.empty()) {
            c["handlerUrl"] = cs.handler_url;
            c["handlerSizeBytes"] = static_cast<long long>(cs.handler_size);
            c["handlerSha256"] = cs.handler_sha256;
        }
        if (!cs.capabilities.empty()) c["capabilities"] = cs.capabilities;
        c["irreversible"] = cs.irreversible;
        c["keptNew"] = cs.kept_new;
        c["lastError"] = cs.last_error;
        comps.push_back(c);
    }
    raw["components"] = comps;
    Json rv = Json::object();
    for (const auto& [component, version] : s.recorded_versions) rv[component] = version;
    raw["recordedVersions"] = rv;
    Json t = Json::array();
    for (const auto& st : s.timings) {
        Json e = Json::object();
        e["component"] = st.component;
        e["step"] = st.step;
        e["attempt"] = st.attempt;
        e["startedAt"] = st.started_at;
        e["endedAt"] = st.ended_at;
        e["durationS"] = st.duration_s;
        e["exitCode"] = st.exit_code;
        e["result"] = st.result;
        t.push_back(e);
    }
    raw["timings"] = t;
    Json o = Json::object();
    for (const auto& [component, note] : s.others) o[component] = note;
    raw["otherComponents"] = o;
    raw["fromRelease"] = s.from_release;
    raw["startedUnix"] = s.started_unix;
    raw["userPaused"] = s.user_paused;
    raw["userWaitSince"] = s.user_wait_since;
    raw["userPausesOff"] = s.user_pauses_off;
    write_file_atomic(path, raw.dump(2) + "\n");
}

void remove_state(const fs::path& path) {
    std::error_code ec;
    fs::remove(path, ec);
}

}  // namespace nexrev
