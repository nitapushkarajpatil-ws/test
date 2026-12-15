#pragma once
// Telemetry interface (R5, R12): empty for now, to be connected later (e.g. a
// report to the fleet server). Called by the updater; must not throw and must
// not block for long.

#include "installed.hpp"

#include <string>
#include <vector>

namespace nexrev {

// Result of one OTA session (R12).
struct OtaResult {
    std::string from_release;  // device releaseId when the session started ("" = none)
    std::string to_release;    // manifest releaseId
    std::string result;        // COMMITTED | ROLLED BACK | ABORTED | REJECTED | FAILED | RECOVERY FAILED (<code>)
    struct Component {
        std::string name, from_version, to_version;
        std::string result;  // updated | skipped | failed | rolled back | aborted | updated (irreversible)
        std::string note;    // e.g. why it was skipped
    };
    std::vector<Component> components;
    InstalledVersions installed;  // after the session
    double duration_s = 0;
};

// Every time installed.json changes.
void reportInstalledVersions(const InstalledVersions& installed);
// At the end of every OTA session, with the summary that was logged.
void reportOtaResult(const OtaResult& result);

}  // namespace nexrev
