#include "telemetry.hpp"

namespace nexrev {

// Not connected yet (R5, R12): the place to send these to the fleet server.

void reportInstalledVersions(const InstalledVersions& installed) { (void)installed; }

void reportOtaResult(const OtaResult& result) { (void)result; }

}  // namespace nexrev
