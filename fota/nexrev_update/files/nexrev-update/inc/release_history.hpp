#pragma once
// releases.json: what the device remembers about releases between runs.
//
//   highestSequence  highest manifest "sequence" accepted. A manifest with a
//                    LOWER sequence is refused: an attacker (or a stale mirror)
//                    can't replay an older, validly signed manifest to push
//                    the device back to old firmware. Recorded only once a
//                    release is finished: nothing to do, committed, or rolled back.
//   failed           manifests (by sha256) that ended RELEASE_FATAL (or
//                    DEVICE_FATAL). The service never retries them by
//                    itself; `nexrev_update --retry` clears the list.
//   seen             when each manifest (sha256) was first seen: the start of
//                    its publish window (FC-9), survives restarts.
//   interrupted      per manifest: how often an update of it was cut short by
//                    a power loss / crash. After retry.max_attempts the
//                    release counts as failed (INTERRUPTED_REPEATEDLY).
//   consecutiveFatal releases in a row that failed after touching the
//                    device; at retry.circuit_breaker_releases the service
//                    PAUSES (circuit breaker, FC-8) until --retry / --resume.
//
// See docs/STATE_MACHINE.md ("Service mode").

#include <cstdint>
#include <filesystem>
#include <string>
#include <map>
#include <vector>

namespace nexrev {

struct FailedRelease {
    std::string manifest_sha256;
    std::string release_id;
    std::uint64_t sequence = 0;
    std::string at;
    std::string reason;
    std::string code;   // failure code (FC-1)
};

struct ReleaseHistory {
    std::uint64_t highest_sequence = 0;  // 0 = none accepted yet
    std::vector<FailedRelease> failed;   // newest last, at most kMaxFailed
    std::map<std::string, long long> seen;        // manifest sha256 -> first seen (unix time)
    std::map<std::string, int> interrupted;       // manifest sha256 -> interrupted attempts
    int consecutive_fatal = 0;
    bool paused = false;
    std::string paused_reason;
    std::string paused_at;

    static constexpr std::size_t kMaxFailed = 20;
    static constexpr std::size_t kMaxSeen = 20;
    const FailedRelease* find_failed(const std::string& manifest_sha256) const;
};

ReleaseHistory load_release_history(const std::filesystem::path& path);  // missing/corrupt -> empty
void save_release_history(const std::filesystem::path& path, const ReleaseHistory& history);

}  // namespace nexrev
