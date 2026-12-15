#pragma once
// R5: the installed versions on the device, <state_dir>/installed.json
// (on /data, so an A/B rootfs switch keeps it):
//
//   { "releaseId": "nexrev-fleet-2026.12.5", "sequence": 23,
//     "components": { "a55_rootfs": "0.3.8", "m33_fw": "1.0.3" },
//     "updatedAt": "2026-12-04T10:15:00Z" }
//
// A component is written as soon as its new version is verified on the
// device, and written back if it is rolled back; releaseId only when a whole
// release is committed (or found to need nothing, D23), with its sequence
// (D19). It decides what needs an update.

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

namespace nexrev {

struct InstalledVersions {
    std::string release_id;                         // "" = none recorded yet
    std::uint64_t sequence = 0;                     // 0 = not known
    std::map<std::string, std::string> components;  // component -> version
    std::string updated_at;
};

// Missing file: imports the older <versions_dir>/<component>_version files
// (and the releaseId of last_update.json) once and writes installed.json.
// A corrupt file is treated as empty (with a warning).
InstalledVersions load_installed(const std::filesystem::path& file, const std::filesystem::path& versions_dir,
                                 const std::filesystem::path& last_update);
// Atomic + durable. Throws Fatal.
void save_installed(const std::filesystem::path& file, InstalledVersions& iv);
// "a55_rootfs 0.3.8, m33_fw 1.0.3"
std::string describe_installed(const InstalledVersions& iv);

}  // namespace nexrev
