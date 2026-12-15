#include "release_history.hpp"

#include "fsutil.hpp"
#include "json.hpp"
#include "log.hpp"

#include <algorithm>

namespace fs = std::filesystem;

namespace nexrev {

namespace {

std::string str(const Json& obj, const char* key) {
    const Json* v = obj.find(key);
    return v && v->is_string() ? v->as_string() : "";
}

std::uint64_t num(const Json& obj, const char* key) {
    const Json* v = obj.find(key);
    return v && v->is_number() && v->as_number() > 0 ? static_cast<std::uint64_t>(v->as_number()) : 0;
}

}  // namespace

const FailedRelease* ReleaseHistory::find_failed(const std::string& manifest_sha256) const {
    for (const auto& f : failed) {
        if (f.manifest_sha256 == manifest_sha256) return &f;
    }
    return nullptr;
}

ReleaseHistory load_release_history(const fs::path& path) {
    ReleaseHistory h;
    const auto text = read_file_opt(path);
    if (!text) return h;
    Json raw;
    try {
        raw = Json::parse(*text);
    } catch (const JsonError& e) {
        warn("warning: " + path.string() + " is corrupt (" + e.what() + ") -- starting with an empty release history");
        return h;
    }
    h.highest_sequence = num(raw, "highestSequence");
    if (const Json* failed = raw.find("failed"); failed && failed->is_array()) {
        for (std::size_t i = 0; i < failed->size(); ++i) {
            const Json& f = failed->at(i);
            FailedRelease r{str(f, "manifestSha256"), str(f, "releaseId"), num(f, "sequence"), str(f, "at"), str(f, "reason"),
                            str(f, "code")};
            if (!r.manifest_sha256.empty()) h.failed.push_back(r);
        }
    }
    if (const Json* seen = raw.find("seen"); seen && seen->is_object()) {
        for (const auto& k : seen->keys()) h.seen[k] = static_cast<long long>(num(*seen, k.c_str()));
    }
    if (const Json* in = raw.find("interrupted"); in && in->is_object()) {
        for (const auto& k : in->keys()) h.interrupted[k] = static_cast<int>(num(*in, k.c_str()));
    }
    h.consecutive_fatal = static_cast<int>(num(raw, "consecutiveFatal"));
    if (const Json* p = raw.find("paused"); p && p->is_object()) {
        h.paused = true;
        h.paused_reason = str(*p, "reason");
        h.paused_at = str(*p, "at");
    }
    return h;
}

void save_release_history(const fs::path& path, const ReleaseHistory& h) {
    Json raw = Json::object();
    raw["highestSequence"] = static_cast<long long>(h.highest_sequence);
    Json failed = Json::array();
    const std::size_t first = h.failed.size() > ReleaseHistory::kMaxFailed ? h.failed.size() - ReleaseHistory::kMaxFailed : 0;
    for (std::size_t i = first; i < h.failed.size(); ++i) {
        const auto& f = h.failed[i];
        Json j = Json::object();
        j["manifestSha256"] = f.manifest_sha256;
        j["releaseId"] = f.release_id;
        j["sequence"] = static_cast<long long>(f.sequence);
        j["at"] = f.at;
        j["reason"] = f.reason;
        j["code"] = f.code;
        failed.push_back(j);
    }
    raw["failed"] = failed;
    // seen: keep the newest kMaxSeen
    std::vector<std::pair<long long, std::string>> by_time;
    for (const auto& [sha, t] : h.seen) by_time.emplace_back(t, sha);
    std::sort(by_time.rbegin(), by_time.rend());
    Json seen = Json::object();
    for (std::size_t i = 0; i < by_time.size() && i < ReleaseHistory::kMaxSeen; ++i) seen[by_time[i].second] = by_time[i].first;
    raw["seen"] = seen;
    Json in = Json::object();
    for (const auto& [sha, n] : h.interrupted) {
        if (n > 0 && h.seen.count(sha)) in[sha] = n;
    }
    raw["interrupted"] = in;
    raw["consecutiveFatal"] = h.consecutive_fatal;
    if (h.paused) {
        Json p = Json::object();
        p["reason"] = h.paused_reason;
        p["at"] = h.paused_at;
        raw["paused"] = p;
    }
    write_file_atomic(path, raw.dump(2) + "\n");
}

}  // namespace nexrev
