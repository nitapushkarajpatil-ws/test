#include "manifest.hpp"

#include "errors.hpp"
#include "util.hpp"

#include <cmath>
#include <set>

namespace nexrev {

namespace {

std::string opt_string(const Json& obj, const char* key, const std::string& where) {
    const Json* v = obj.find(key);
    if (!v || v->is_null()) return "";
    if (!v->is_string()) throw Fatal(where + ": \"" + key + "\" must be a string");
    return v->as_string();
}

std::string req_string(const Json& obj, const char* key, const std::string& where) {
    const std::string v = opt_string(obj, key, where);
    if (v.empty()) throw Fatal(where + ": \"" + key + "\" is missing or empty");
    return v;
}

bool is_hex64(std::string& s) {
    if (s.size() != 64) return false;
    for (char& c : s) {
        if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

// Local file name = last path segment of the URL (query/fragment dropped).
std::string file_name_from_url(const std::string& url) {
    std::string path = url.substr(0, url.find_first_of("?#"));
    const auto scheme = path.find("://");
    if (scheme == std::string::npos) return "";
    path = path.substr(scheme + 3);
    const auto slash = path.rfind('/');
    if (slash == std::string::npos) return "";  // only a host, no path
    return path.substr(slash + 1);
}

bool is_safe_file_name(const std::string& s) {
    if (!is_safe_name(s)) return false;
    return s != "manifest.json" && s != "manifest.json.sig" && !ends_with(s, ".part") && !ends_with(s, ".tmp");
}

std::string req_url(const Json& obj, const std::string& where) {
    std::string url = req_string(obj, "url", where);
    if (!starts_with(url, "http://") && !starts_with(url, "https://")) {
        throw Fatal(where + ": \"url\" must start with http:// or https://");
    }
    return url;
}

std::string req_sha256(const Json& obj, const std::string& where) {
    std::string sha = req_string(obj, "sha256", where);
    if (!is_hex64(sha)) throw Fatal(where + ": \"sha256\" must be 64 hex characters, got " + quote(sha));
    return sha;
}

std::uint64_t req_size(const Json& obj, const std::string& where, double max) {
    const Json* size = obj.find("sizeBytes");
    if (!size || !size->is_number() || size->as_number() < 1 || size->as_number() > max ||
        std::floor(size->as_number()) != size->as_number()) {
        throw Fatal(where + ": \"sizeBytes\" must be a positive whole number" +
                    (max < 1e15 ? " up to " + std::to_string(static_cast<long long>(max)) : std::string()));
    }
    return static_cast<std::uint64_t>(size->as_number());
}

}  // namespace

Manifest parse_manifest(const std::string& text, const std::string& source) {
    Json raw;
    try {
        raw = Json::parse(text);
    } catch (const JsonError& e) {
        throw Fatal(source + " is not valid JSON: " + e.what());
    }
    const Json* release = raw.find("release");
    if (!release || !release->is_object()) throw Fatal(source + ": \"release\" object is missing");

    Manifest m;
    const std::string rwhere = source + ": release";
    m.release_id = req_string(*release, "releaseId", rwhere);
    const Json* seq = release->find("sequence");
    if (!seq || !seq->is_number() || seq->as_number() < 1 || seq->as_number() > 9007199254740992.0 ||
        std::floor(seq->as_number()) != seq->as_number()) {
        throw Fatal(rwhere + ": \"sequence\" must be a whole number >= 1");
    }
    m.sequence = static_cast<std::uint64_t>(seq->as_number());
    m.release_date = opt_string(*release, "releaseDate", rwhere);
    m.notes = opt_string(*release, "notes", rwhere);

    const Json* comps = release->find("components");
    if (!comps || !comps->is_array()) throw Fatal(rwhere + ": \"components\" array is missing");

    std::set<std::string> names, files;
    for (std::size_t i = 0; i < comps->size(); ++i) {
        const Json& c = comps->at(i);
        std::string where = rwhere + ".components[" + std::to_string(i) + "]";
        if (!c.is_object()) throw Fatal(where + " is not an object");

        Component comp;
        comp.name = req_string(c, "component", where);
        where += " (" + comp.name + ")";
        if (!is_safe_name(comp.name)) throw Fatal(where + ": \"component\" may only use letters, digits, '_', '-', '.'");
        if (!names.insert(comp.name).second) throw Fatal(where + ": duplicate component");

        comp.provider = opt_string(c, "provider", where);
        comp.display_name = opt_string(c, "name", where);
        comp.version = req_string(c, "version", where);

        const Json* compat = c.find("compatibility");
        if (!compat || !compat->is_array() || compat->size() == 0) {
            throw Fatal(where + ": \"compatibility\" must be a non-empty array");
        }
        for (std::size_t k = 0; k < compat->size(); ++k) {
            if (!compat->at(k).is_object()) throw Fatal(where + ": compatibility[" + std::to_string(k) + "] is not an object");
        }
        comp.compatibility = *compat;

        const std::string fw = where + ".firmware";
        const Json* file = c.find("firmware");
        if (!file || !file->is_object()) throw Fatal(where + ": \"firmware\" object is missing");
        comp.url = req_url(*file, fw);
        comp.sha256 = req_sha256(*file, fw);
        comp.size_bytes = req_size(*file, fw, 9007199254740992.0);
        comp.file_name = file_name_from_url(comp.url);
        if (!is_safe_file_name(comp.file_name)) {
            throw Fatal(fw + ": cannot use " + quote(comp.file_name) +
                        " from the url as a local file name (letters, digits, '_', '-', '.' only)");
        }
        if (!files.insert(comp.file_name).second) throw Fatal(fw + ": file name " + quote(comp.file_name) + " is used twice");

        const std::string sw = where + ".stepHandler";
        const Json* sh = c.find("stepHandler");
        if (!sh || !sh->is_object()) throw Fatal(where + ": \"stepHandler\" object is missing");
        comp.handler = req_string(*sh, "name", sw);
        if (!is_safe_name(comp.handler)) throw Fatal(sw + ": \"name\" may only use letters, digits, '_', '-', '.'");
        const bool has_url = sh->find("url") && !sh->find("url")->is_null();
        const bool has_sha = sh->find("sha256") && !sh->find("sha256")->is_null();
        const bool has_size = sh->find("sizeBytes") && !sh->find("sizeBytes")->is_null();
        if (has_url || has_sha || has_size) {
            if (!(has_url && has_sha && has_size)) {
                throw Fatal(sw + ": \"url\", \"sha256\" and \"sizeBytes\" go together (all three, or none to use the installed handler)");
            }
            comp.script_url = req_url(*sh, sw);
            comp.script_sha256 = req_sha256(*sh, sw);
            comp.script_size_bytes = req_size(*sh, sw, 16.0 * 1024 * 1024);
            comp.script_file_name = file_name_from_url(comp.script_url);
            if (!is_safe_file_name(comp.script_file_name)) {
                throw Fatal(sw + ": cannot use " + quote(comp.script_file_name) +
                            " from the url as a local file name (letters, digits, '_', '-', '.' only)");
            }
        }
        // "needsRollbackImage" (older manifests) is ignored: handlers keep their own backups.

        if (const Json* rr = c.find("rebootRequired"); rr && !rr->is_null()) {
            if (!rr->is_bool()) throw Fatal(where + ": \"rebootRequired\" must be true or false");
            comp.reboot_required = rr->as_bool();
        }
        if (const Json* en = c.find("enabled"); en && !en->is_null()) {
            if (!en->is_bool()) throw Fatal(where + ": \"enabled\" must be true or false");
            comp.enabled = en->as_bool();
        }
        m.components.push_back(std::move(comp));
    }
    return m;
}

}  // namespace nexrev
