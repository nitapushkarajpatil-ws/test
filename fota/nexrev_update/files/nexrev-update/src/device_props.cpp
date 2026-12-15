#include "device_props.hpp"

#include "fsutil.hpp"
#include "util.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <system_error>

namespace fs = std::filesystem;

namespace nexrev {

namespace {

std::string clean_value(std::string v) {
    const auto nul = v.find('\0');  // device tree strings are NUL-terminated
    if (nul != std::string::npos) v.resize(nul);
    return strip(v);
}

bool value_matches(const Json& want, const std::string& have, std::string& expected_text) {
    switch (want.type()) {
        case Json::Type::String:
            expected_text = quote(want.as_string());
            return have == want.as_string();
        case Json::Type::Bool:
            expected_text = want.as_bool() ? "true" : "false";
            return have == expected_text;
        case Json::Type::Number: {
            expected_text = want.dump();
            char* end = nullptr;
            const double d = std::strtod(have.c_str(), &end);
            return !have.empty() && end && *end == '\0' && d == want.as_number();
        }
        default:
            expected_text = want.dump() + " (unsupported value type)";
            return false;
    }
}

// The first key of an entry that doesn't match: key, the device's value
// ("" + no_prop when it has none) and what the entry wants.
struct Mismatch {
    std::string key, have, want;
    bool no_prop = false;
    bool bad_entry = false;
};

bool entry_matches(const Json& entry, const Props& props, Mismatch& m) {
    if (!entry.is_object()) {
        m.bad_entry = true;
        return false;
    }
    for (std::size_t i = 0; i < entry.size(); ++i) {
        const std::string& key = entry.keys()[i];
        const auto it = props.find(key);
        std::string expected;
        const bool ok = value_matches(entry.at(i), it == props.end() ? "" : it->second, expected);
        if (it == props.end() || !ok) {
            if (expected.size() >= 2 && expected.front() == '\'' && expected.back() == '\'') {
                expected = expected.substr(1, expected.size() - 2);
            }
            m.key = key;
            m.want = expected;
            m.no_prop = it == props.end();
            m.have = m.no_prop ? "" : it->second;
            return false;
        }
    }
    return true;
}

}  // namespace

Props load_props(const fs::path& dir, const Props& overrides, std::vector<std::string>& warnings) {
    Props props;
    std::error_code ec;
    if (fs::is_directory(dir, ec)) {
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            const std::string key = entry.path().filename().string();
            if (key.empty() || key[0] == '.' || !entry.is_regular_file(ec)) continue;
            try {
                props[key] = clean_value(read_file(entry.path()));
            } catch (const std::exception&) {
                warnings.push_back("warning: cannot read device prop " + entry.path().string());
            }
        }
    } else {
        warnings.push_back("warning: device props directory " + dir.string() + " not found");
    }
    for (const auto& [key, value] : overrides) props[key] = value;
    return props;
}

// D27 wording: "hw_model mismatch (device=nexrev_tri_card_full, release
// needs nexrev_tri_card_full1 or nexrev_tri_card_mini1)"; one such part per
// property that stopped an entry.
bool is_compatible(const Json& compatibility, const Props& props, std::string& why) {
    std::vector<std::string> keys;                       // in order of first appearance
    std::map<std::string, std::vector<std::string>> wants;
    std::map<std::string, std::string> haves;
    bool bad_entry = false;
    for (std::size_t i = 0; i < compatibility.size(); ++i) {
        Mismatch m;
        if (entry_matches(compatibility.at(i), props, m)) return true;
        if (m.bad_entry) {
            bad_entry = true;
            continue;
        }
        if (!wants.count(m.key)) keys.push_back(m.key);
        auto& w = wants[m.key];
        if (std::find(w.begin(), w.end(), m.want) == w.end()) w.push_back(m.want);
        haves[m.key] = m.no_prop ? "(no " + m.key + " prop)" : m.have;
    }
    std::vector<std::string> parts;
    for (const auto& k : keys) {
        parts.push_back(k + " mismatch (device=" + haves[k] + ", release needs " + join(wants[k], " or ") + ")");
    }
    if (bad_entry) parts.push_back("a compatibility entry is not an object");
    why = parts.empty() ? "no compatibility entries" : join(parts, "; ");
    return false;
}

std::string describe_props(const Props& props) {
    std::vector<std::string> parts;
    for (const auto& [key, value] : props) parts.push_back(key + "=" + value);
    return parts.empty() ? "(none)" : join(parts, ", ");
}

}  // namespace nexrev
