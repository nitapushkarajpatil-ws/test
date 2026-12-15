#pragma once
// Device identity ("props") and manifest compatibility matching.
//
// Props are read from a directory with one file per property, the way Linux
// exposes device tree properties: the file name is the key, the content is
// the value (trailing NUL bytes and whitespace removed).
//
//   /proc/device-tree/chosen/nexrev/hw_model         -> nexrev_tri_card_full
//   /proc/device-tree/chosen/nexrev/hw_rev           -> 2
//   /proc/device-tree/chosen/nexrev/has_coprocessor  -> true
//
// Matching a component's "compatibility" list:
//   - the component applies if ANY entry matches;
//   - an entry matches if ALL its keys match the device's props;
//   - a key the entry doesn't mention is not checked (any value is fine);
//   - a key the device doesn't have never matches (fail safe);
//   - JSON string  == prop text exactly; JSON true/false == "true"/"false";
//     JSON number  == prop parsed as a number.

#include "json.hpp"

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace nexrev {

using Props = std::map<std::string, std::string>;

// Reads every regular file in dir (missing dir -> empty, with a warning),
// then applies overrides (debug --prop) on top.
Props load_props(const std::filesystem::path& dir, const Props& overrides, std::vector<std::string>& warnings);

// compatibility: the manifest's array. On false, `why` explains the mismatch.
bool is_compatible(const Json& compatibility, const Props& props, std::string& why);

std::string describe_props(const Props& props);  // "hw_model=..., hw_rev=..."

}  // namespace nexrev
