#pragma once

#include "errors.hpp"
#include "failure.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace nexrev {

struct DownloadOptions {
    long stall_timeout_seconds = 30;  // abort only if no data arrives for this long
    std::uint64_t max_bytes = 0;      // abort as soon as the file grows past this (0 = no limit)
    std::string ca_bundle;            // HTTPS CA file; empty = system default store
    bool quiet = false;               // no "GET" / progress / "saved" lines (service polling)
    // Conditional GET: if the server says the file is unchanged (HTTP 304),
    // nothing is downloaded and dest is left alone.
    std::string if_none_match;        // ETag from a previous download
    std::string if_modified_since;    // Last-Modified from a previous download
    // Resumable download (large firmware over a slow link): after a failure
    // the <dest>.part file is KEPT (with its ETag in <dest>.part.etag), and the
    // next call continues from its size with an HTTP Range request -- only if
    // the server still has the same file (If-Range: <ETag>); otherwise it
    // starts over. The part file is never used as the complete file.
    bool resume = false;
    // Progress (bytes so far, total or 0 if unknown) and a periodic tick
    // (~every second, also while no data arrives) for live status / watchdog.
    std::function<void(std::uint64_t done, std::uint64_t total)> on_progress;
    std::function<void()> on_tick;
};

struct DownloadResult {
    bool not_modified = false;  // HTTP 304: dest untouched
    std::string etag;           // validators for the next conditional GET
    std::string last_modified;
    std::uint64_t bytes = 0;
    std::uint64_t resumed_from = 0;  // > 0: continued a previous partial download
};

// A failed download, classified (failure.hpp, table in docs/STATE_MACHINE.md):
//   NET_DNS / NET_CONNECT / NET_TIMEOUT / NET_TLS / NET_INTERRUPTED  TRANSIENT
//   DOWNLOAD_STALLED (no bytes for stall_timeout_seconds)            TRANSIENT
//   HTTP_408/429/500/502/503/504                                    TRANSIENT
//   FILE_NOT_FOUND (HTTP 404) -- the caller decides (manifest / publish window)
//   SIZE_MISMATCH (bigger than declared) -- publish window, like HASH_MISMATCH
//   NO_SPACE (writing failed)                                       TRANSIENT
//   other HTTP 4xx, other errors                                    RELEASE_FATAL
struct DownloadError : ComponentError {
    DownloadError(const std::string& what, FailureClass c, std::string code_, long http)
        : ComponentError(what), cls(c), code(std::move(code_)), http_status(http) {}
    FailureClass cls;
    std::string code;
    long http_status;
};

// GET url into dest, via a <dest>.part file so an interrupted download never
// leaves a truncated file under the real name. Prints progress every 10%
// unless quiet. Only http:// and https:// are allowed; HTTPS certificates
// are always verified. Throws DownloadError on any failure.
DownloadResult download(const std::string& url, const std::filesystem::path& dest, const DownloadOptions& options);

}  // namespace nexrev
