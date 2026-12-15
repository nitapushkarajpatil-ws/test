#include "installed.hpp"

#include "errors.hpp"
#include "fsutil.hpp"
#include "json.hpp"
#include "log.hpp"
#include "util.hpp"

#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace nexrev {

namespace {

constexpr const char* kVersionSuffix = "_version";

InstalledVersions migrate(const fs::path& versions_dir, const fs::path& last_update) {
    InstalledVersions iv;
    std::error_code ec;
    const std::string suffix = kVersionSuffix;
    for (fs::directory_iterator it(versions_dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (!ends_with(name, suffix) || name.size() == suffix.size()) continue;
        const std::string component = name.substr(0, name.size() - suffix.size());
        if (!is_safe_name(component)) continue;
        const auto text = read_file_opt(it->path());
        if (!text) continue;
        const std::string v = strip(*text);
        if (!v.empty()) iv.components[component] = v;
    }
    if (const auto text = read_file_opt(last_update)) {
        try {
            const Json j = Json::parse(*text);
            const Json* id = j.find("releaseId");
            const Json* result = j.find("result");
            if (id && id->is_string() && result && result->is_string() && result->as_string() == "committed") {
                iv.release_id = id->as_string();
            }
        } catch (const JsonError&) {
        }
    }
    return iv;
}

}  // namespace

InstalledVersions load_installed(const fs::path& file, const fs::path& versions_dir, const fs::path& last_update) {
    const auto text = read_file_opt(file);
    if (!text) {
        InstalledVersions iv = migrate(versions_dir, last_update);
        if (!iv.components.empty()) {
            try {
                save_installed(file, iv);
                say("installed versions imported from " + versions_dir.string() + "/<component>_version into " +
                    file.string() + ": " + describe_installed(iv));
            } catch (const Fatal& e) {
                warn(std::string("warning: ") + e.what());
            }
        }
        return iv;
    }
    InstalledVersions iv;
    try {
        const Json j = Json::parse(*text);
        if (const Json* id = j.find("releaseId"); id && id->is_string()) iv.release_id = id->as_string();
        if (const Json* sq = j.find("sequence"); sq && sq->is_number() && sq->as_number() > 0) {
            iv.sequence = static_cast<std::uint64_t>(sq->as_number());
        }
        if (const Json* at = j.find("updatedAt"); at && at->is_string()) iv.updated_at = at->as_string();
        if (const Json* c = j.find("components"); c && c->is_object()) {
            for (const auto& key : c->keys()) {
                const Json* v = c->find(key);
                if (v && v->is_string() && !v->as_string().empty()) iv.components[key] = v->as_string();
            }
        }
    } catch (const JsonError& e) {
        warn("warning: " + file.string() + " is corrupt (" + e.what() + ") -- treated as empty");
    }
    return iv;
}

void save_installed(const fs::path& file, InstalledVersions& iv) {
    iv.updated_at = utc_now();
    Json j = Json::object();
    j["releaseId"] = iv.release_id;
    if (iv.sequence > 0) j["sequence"] = static_cast<long long>(iv.sequence);
    Json c = Json::object();
    for (const auto& [component, version] : iv.components) c[component] = version;
    j["components"] = c;
    j["updatedAt"] = iv.updated_at;
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    write_file_atomic(file, j.dump(2) + "\n");
}

std::string describe_installed(const InstalledVersions& iv) {
    std::vector<std::string> parts;
    for (const auto& [component, version] : iv.components) parts.push_back(component + " " + version);
    return parts.empty() ? "(none recorded)" : join(parts, ", ");
}

}  // namespace nexrev
