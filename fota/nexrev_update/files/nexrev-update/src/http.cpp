#include "http.hpp"

#include "fsutil.hpp"
#include "log.hpp"
#include "process.hpp"
#include "util.hpp"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <system_error>

#include <curl/curl.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace nexrev {

namespace {

struct CurlGlobal {
    CurlGlobal() { curl_global_init(CURL_GLOBAL_DEFAULT); }
    ~CurlGlobal() { curl_global_cleanup(); }
};

struct Transfer {
    CURL* handle = nullptr;
    std::FILE* file = nullptr;
    const DownloadOptions* opts = nullptr;
    curl_off_t done = 0;        // bytes in the part file (including a resumed start)
    curl_off_t resume_from = 0;
    curl_off_t total = -1;      // -1: not looked up yet, 0: unknown
    curl_off_t max_bytes = 0;
    long status = 0;            // HTTP status of the final response
    int next_report = 10;
    bool quiet = false;
    bool write_failed = false;
    bool too_big = false;
    bool restarted = false;     // resume asked, server sent the whole file
    double last_tick = 0;
    std::string etag;
    std::string last_modified;
};

std::size_t on_data(char* data, std::size_t size, std::size_t count, void* userdata) {
    auto* t = static_cast<Transfer*>(userdata);
    const std::size_t len = size * count;
    if (t->resume_from > 0 && t->status == 200 && !t->restarted) {
        // If-Range did not match (file changed on the server) or no range
        // support: the server sends the whole file -- start the part over.
        t->restarted = true;
        if (!t->quiet) {
            say("    server sent the whole file (HTTP 200): partial download (" +
                std::to_string(static_cast<long long>(t->resume_from)) + " bytes) discarded, starting over");
        }
        if (::ftruncate(::fileno(t->file), 0) != 0 || std::fseek(t->file, 0, SEEK_SET) != 0) {
            t->write_failed = true;
            return 0;
        }
        t->done = 0;
        t->resume_from = 0;
    }
    if (t->max_bytes > 0 && t->done + static_cast<curl_off_t>(len) > t->max_bytes) {
        t->too_big = true;
        return 0;  // makes curl abort the transfer
    }
    if (std::fwrite(data, 1, len, t->file) != len) {
        t->write_failed = true;
        return 0;
    }
    t->done += static_cast<curl_off_t>(len);
    if (t->total < 0) {
        curl_off_t length = -1;
        const bool known = curl_easy_getinfo(t->handle, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length) == CURLE_OK;
        t->total = known && length > 0 ? length + t->resume_from : t->max_bytes;  // fall back to the manifest's sizeBytes
    }
    if (t->opts->on_progress) {
        t->opts->on_progress(static_cast<std::uint64_t>(t->done), static_cast<std::uint64_t>(t->total > 0 ? t->total : 0));
    }
    if (t->total > 0 && !t->quiet) {
        const long long pct = static_cast<long long>(t->done * 100 / t->total);
        if (pct >= t->next_report) {
            say("    " + std::to_string(pct) + "% (" + std::to_string(static_cast<long long>(t->done)) + "/" +
                std::to_string(static_cast<long long>(t->total)) + " bytes)");
            while (t->next_report <= pct) t->next_report += 10;
        }
    }
    return len;
}

int on_xfer(void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* t = static_cast<Transfer*>(userdata);
    const double now = mono_seconds();
    if (t->opts->on_tick && now - t->last_tick >= 1.0) {
        t->last_tick = now;
        t->opts->on_tick();
    }
    return 0;
}

// Collects status, ETag and Last-Modified of the final response (headers of
// earlier responses in a redirect chain are discarded at each status line).
std::size_t on_header(char* data, std::size_t size, std::size_t count, void* userdata) {
    auto* t = static_cast<Transfer*>(userdata);
    const std::size_t len = size * count;
    const std::string line(data, len);
    if (starts_with(line, "HTTP/")) {
        t->etag.clear();
        t->last_modified.clear();
        const auto sp = line.find(' ');
        t->status = sp == std::string::npos ? 0 : std::atol(line.c_str() + sp + 1);
        return len;
    }
    const auto colon = line.find(':');
    if (colon == std::string::npos) return len;
    std::string name = line.substr(0, colon);
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::string value = strip(line.substr(colon + 1));
    if (name == "etag") t->etag = value;
    if (name == "last-modified") t->last_modified = value;
    return len;
}

void classify_curl(CURLcode rc, const Transfer& t, FailureClass& cls, std::string& code) {
    const FailureClass T = FailureClass::Transient, R = FailureClass::ReleaseFatal;
    cls = T;
    if (t.too_big || rc == CURLE_FILESIZE_EXCEEDED) {
        code = "SIZE_MISMATCH";
        cls = R;  // the caller applies the publish window
        return;
    }
    if (t.write_failed) {
        code = "NO_SPACE";
        return;
    }
    if (rc == CURLE_HTTP_RETURNED_ERROR) {
        const long s = t.status;
        code = s == 404 ? "FILE_NOT_FOUND" : "HTTP_" + std::to_string(s);
        cls = (s == 404 || s == 408 || s == 429 || s == 500 || s == 502 || s == 503 || s == 504) ? T : R;
        return;
    }
    switch (rc) {
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_RESOLVE_PROXY: code = "NET_DNS"; return;
        case CURLE_COULDNT_CONNECT: code = "NET_CONNECT"; return;
        case CURLE_OPERATION_TIMEDOUT: code = t.done > t.resume_from || t.status ? "DOWNLOAD_STALLED" : "NET_TIMEOUT"; return;
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:  // also: clock not set yet right after boot
            code = "NET_TLS";
            return;
        case CURLE_RECV_ERROR:
        case CURLE_SEND_ERROR:
        case CURLE_PARTIAL_FILE:
        case CURLE_GOT_NOTHING:
        case CURLE_HTTP2:
        case CURLE_HTTP2_STREAM: code = "NET_INTERRUPTED"; return;
        case CURLE_WRITE_ERROR: code = "NO_SPACE"; return;
        default:
            code = "UNCLASSIFIED";
            cls = R;
    }
}

}  // namespace

DownloadResult download(const std::string& url, const fs::path& dest, const DownloadOptions& options) {
    static CurlGlobal curl_global;

    fs::path tmp = dest;
    tmp += ".part";
    fs::path etag_file = tmp;
    etag_file += ".etag";
    if (!options.quiet) say("  GET " + url);

    Transfer t;
    t.opts = &options;
    t.max_bytes = static_cast<curl_off_t>(options.max_bytes);
    t.quiet = options.quiet;
    t.last_tick = mono_seconds();

    // Resume a previous partial download of the same file?
    std::error_code ec;
    std::string resume_etag;
    if (options.resume) {
        const auto saved = read_file_opt(etag_file);
        const auto part_size = fs::exists(tmp, ec) ? fs::file_size(tmp, ec) : 0;
        if (saved && !strip(*saved).empty() && part_size > 0 && !ec &&
            (options.max_bytes == 0 || part_size < options.max_bytes)) {
            resume_etag = strip(*saved);
            t.resume_from = static_cast<curl_off_t>(part_size);
        }
    }
    if (t.resume_from == 0) {
        fs::remove(etag_file, ec);
    }
    t.done = t.resume_from;
    t.file = std::fopen(tmp.c_str(), t.resume_from > 0 ? "ab" : "wb");
    if (!t.file) {
        throw DownloadError("download failed for " + url + ": cannot write " + tmp.string() + ": " + std::strerror(errno),
                            FailureClass::Transient, "NO_SPACE", 0);
    }
    if (t.resume_from > 0 && !options.quiet) {
        // D27 wording; the total is the manifest's sizeBytes (max_bytes) when known.
        say("    resuming download at offset " + std::to_string(static_cast<long long>(t.resume_from)) +
            (t.max_bytes > 0 ? " of " + std::to_string(static_cast<long long>(t.max_bytes)) + " bytes" : std::string(" bytes")) +
            " (HTTP Range request)");
    }
    t.handle = curl_easy_init();
    if (!t.handle) {
        std::fclose(t.file);
        throw DownloadError("download failed for " + url + ": curl_easy_init failed", FailureClass::Transient,
                            "NET_INTERRUPTED", 0);
    }

    char errbuf[CURL_ERROR_SIZE] = "";
    curl_slist* headers = nullptr;
    if (!options.if_none_match.empty()) headers = curl_slist_append(headers, ("If-None-Match: " + options.if_none_match).c_str());
    if (!options.if_modified_since.empty()) {
        headers = curl_slist_append(headers, ("If-Modified-Since: " + options.if_modified_since).c_str());
    }
    if (t.resume_from > 0) headers = curl_slist_append(headers, ("If-Range: " + resume_etag).c_str());

    curl_easy_setopt(t.handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(t.handle, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(t.handle, CURLOPT_WRITEDATA, &t);
    curl_easy_setopt(t.handle, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(t.handle, CURLOPT_HEADERDATA, &t);
    curl_easy_setopt(t.handle, CURLOPT_XFERINFOFUNCTION, on_xfer);
    curl_easy_setopt(t.handle, CURLOPT_XFERINFODATA, &t);
    curl_easy_setopt(t.handle, CURLOPT_NOPROGRESS, 0L);
    if (headers) curl_easy_setopt(t.handle, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(t.handle, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(t.handle, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(t.handle, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(t.handle, CURLOPT_FAILONERROR, 1L);  // HTTP 4xx/5xx is an error
    curl_easy_setopt(t.handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(t.handle, CURLOPT_USERAGENT, "nexrev-update");
    curl_easy_setopt(t.handle, CURLOPT_CONNECTTIMEOUT, options.stall_timeout_seconds);
    curl_easy_setopt(t.handle, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(t.handle, CURLOPT_LOW_SPEED_TIME, options.stall_timeout_seconds);
    curl_easy_setopt(t.handle, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(t.handle, CURLOPT_SSL_VERIFYHOST, 2L);
    if (t.resume_from > 0) curl_easy_setopt(t.handle, CURLOPT_RESUME_FROM_LARGE, t.resume_from);
    if (!options.ca_bundle.empty()) curl_easy_setopt(t.handle, CURLOPT_CAINFO, options.ca_bundle.c_str());
    if (options.max_bytes > 0 && t.resume_from == 0) {
        // Refuses up front if the server announces a bigger Content-Length.
        curl_easy_setopt(t.handle, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(options.max_bytes));
    }
    // URLs come from a downloaded manifest: never allow file://, ftp://, etc.
#if LIBCURL_VERSION_NUM >= 0x075500  // 7.85.0
    curl_easy_setopt(t.handle, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(t.handle, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(t.handle, CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(t.handle, CURLOPT_REDIR_PROTOCOLS, static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif

    const CURLcode rc = curl_easy_perform(t.handle);
    long status = 0;
    curl_easy_getinfo(t.handle, CURLINFO_RESPONSE_CODE, &status);
    if (status) t.status = status;
    curl_easy_cleanup(t.handle);
    curl_slist_free_all(headers);
    const bool closed_ok = std::fclose(t.file) == 0;

    DownloadResult result;
    result.etag = t.etag;
    result.last_modified = t.last_modified;

    if (rc == CURLE_OK && status == 304) {
        fs::remove(tmp, ec);
        fs::remove(etag_file, ec);
        result.not_modified = true;
        return result;
    }
    // 416: the part is not a prefix of the current file (or already whole) --
    // drop it and fetch everything again.
    if (t.resume_from > 0 && (status == 416 || rc == CURLE_RANGE_ERROR)) {
        if (!options.quiet) {
            say(status == 416 ? "    server refused the Range request (HTTP 416): partial download (" +
                                    std::to_string(static_cast<long long>(t.resume_from)) + " bytes) discarded, starting over"
                              : "    server sent the whole file (HTTP " + std::to_string(status) + "): partial download (" +
                                    std::to_string(static_cast<long long>(t.resume_from)) + " bytes) discarded, starting over");
        }
        fs::remove(tmp, ec);
        fs::remove(etag_file, ec);
        DownloadOptions again = options;
        again.resume = false;
        return download(url, dest, again);
    }
    if (rc != CURLE_OK || t.write_failed || !closed_ok) {
        std::string why;
        FailureClass cls;
        std::string code;
        classify_curl(rc, t, cls, code);
        if (t.too_big || rc == CURLE_FILESIZE_EXCEEDED) {
            why = "larger than the " + std::to_string(options.max_bytes) + " bytes the manifest declares";
        } else if (t.write_failed) {
            why = "writing " + tmp.string() + " failed";
        } else if (rc != CURLE_OK) {
            why = errbuf[0] ? errbuf : curl_easy_strerror(rc);
        } else {
            why = "closing " + tmp.string() + " failed";
            code = "NO_SPACE";
            cls = FailureClass::Transient;
        }
        // Keep a resumable part (we know its ETag, it got somewhere, and the
        // failure was not "the file is wrong").
        const bool keep = options.resume && cls == FailureClass::Transient && !t.etag.empty() && t.done > 0 &&
                          code != "NO_SPACE";
        if (keep) {
            try {
                write_file_atomic(etag_file, t.etag + "\n");
            } catch (const std::exception&) {
                fs::remove(tmp, ec);
            }
        } else {
            fs::remove(tmp, ec);
            fs::remove(etag_file, ec);
        }
        throw DownloadError("download failed for " + url + ": " + why + (keep ? " (partial download kept, resumes)" : ""),
                            cls, code, t.status);
    }

    fs::rename(tmp, dest, ec);
    if (ec) {
        fs::remove(tmp, ec);
        throw DownloadError("download failed for " + url + ": cannot rename to " + dest.string(), FailureClass::Transient,
                            "NO_SPACE", 0);
    }
    fs::remove(etag_file, ec);
    result.bytes = static_cast<std::uint64_t>(t.done);
    result.resumed_from = static_cast<std::uint64_t>(t.resume_from);
    if (!options.quiet) {
        say("  saved " + dest.string() + " (" + std::to_string(static_cast<long long>(t.done)) + " bytes" +
            (t.resume_from > 0 ? ", resumed" : "") + ")");
    }
    return result;
}

}  // namespace nexrev
