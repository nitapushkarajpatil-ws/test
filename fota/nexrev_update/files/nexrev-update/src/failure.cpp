#include "failure.hpp"

#include "json.hpp"
#include "log.hpp"

#include <csignal>

namespace nexrev {

const char* class_name(FailureClass c) {
    switch (c) {
        case FailureClass::None: return "";
        case FailureClass::Transient: return "TRANSIENT";
        case FailureClass::ReleaseFatal: return "RELEASE_FATAL";
        case FailureClass::DeviceFatal: return "DEVICE_FATAL";
    }
    return "";
}

FailureClass class_from_name(const std::string& name) {
    if (name == "TRANSIENT") return FailureClass::Transient;
    if (name == "RELEASE_FATAL") return FailureClass::ReleaseFatal;
    if (name == "DEVICE_FATAL") return FailureClass::DeviceFatal;
    return FailureClass::None;
}

std::string Failure::summary() const {
    std::string where;
    if (!component.empty() || !step.empty()) {
        where = " [" + component + (component.empty() || step.empty() ? "" : " ") + step +
                (attempt > 0 ? " #" + std::to_string(attempt) : "") + "]";
    }
    return std::string(class_name(cls)) + " " + code + where + ": " + message;
}

Json Failure::to_json() const {
    Json j = Json::object();
    j["class"] = class_name(cls);
    j["code"] = code;
    j["component"] = component;
    j["step"] = step;
    j["attempt"] = attempt;
    j["message"] = message;
    j["time"] = time;
    return j;
}

Failure Failure::from_json(const Json& j) {
    Failure f;
    if (!j.is_object()) return f;
    auto s = [&](const char* k) {
        const Json* v = j.find(k);
        return v && v->is_string() ? v->as_string() : std::string();
    };
    f.cls = class_from_name(s("class"));
    f.code = s("code");
    f.component = s("component");
    f.step = s("step");
    if (const Json* a = j.find("attempt"); a && a->is_number()) f.attempt = static_cast<int>(a->as_number());
    f.message = s("message");
    f.time = s("time");
    return f;
}

Failure make_failure(FailureClass cls, const std::string& code, const std::string& message, const std::string& component,
                     const std::string& step, int attempt) {
    Failure f;
    f.cls = cls;
    f.code = code;
    f.message = message;
    f.component = component;
    f.step = step;
    f.attempt = attempt;
    f.time = utc_now();
    return f;
}

Failure classify_step(const std::string& step, const StepEnd& end) {
    const FailureClass T = FailureClass::Transient, R = FailureClass::ReleaseFatal, D = FailureClass::DeviceFatal;
    Failure f;
    f.time = utc_now();
    auto set = [&](FailureClass c, const char* code) {
        f.cls = c;
        f.code = code;
    };
    if (end.missing) {
        set(R, "HANDLER_BUG");
        return f;
    }
    if (end.timed_out || end.stalled) {
        const char* code = end.stalled ? "STEP_STALLED" : "STEP_TIMEOUT";
        if (step == "get_version") set(T, "VERSION_TIMEOUT");
        else if (step == "install" || step == "abort" || step == "commit" || step == "check" || step == "rollback") set(T, code);
        else set(R, code);  // apply (and anything else): target state unknown -> roll back
        return f;
    }
    switch (end.exit_code) {
        case kExUsage:
        case kExSoftware:
        case 126:
        case 127: set(R, "HANDLER_BUG"); break;
        case kExDataErr: set(R, "HANDLER_IMAGE_REJECTED"); break;
        case kExUnavailable: set(T, "HANDLER_UNAVAILABLE"); break;
        case kExTempFail: set(T, "HANDLER_TEMPFAIL"); break;
        case kExProtocol:
            // apply: the transfer may have changed the target -> no retry, roll back.
            if (step == "apply") set(R, "HANDLER_PROTOCOL");
            else set(T, "HANDLER_PROTOCOL");
            break;
        case kExIrreversible:
            if (step == "rollback") set(D, "ROLLBACK_IMPOSSIBLE");
            else set(R, "UNCLASSIFIED");
            break;
        default:
            if (end.exit_code < 0) {
                // Killed by a signal we did not send (OOM killer, someone's kill -9).
                set(step == "apply" ? R : T, "HANDLER_KILLED");
            } else {
                set(R, "UNCLASSIFIED");
            }
    }
    return f;
}

bool step_retry_safe(const std::string& step, const Failure& f, int exit_code) {
    if (f.cls != FailureClass::Transient) return false;
    if (step == "apply") return exit_code == kExTempFail;
    return true;  // downloads, get_version, check, install, abort, commit, rollback (HC-2: idempotent)
}

}  // namespace nexrev
