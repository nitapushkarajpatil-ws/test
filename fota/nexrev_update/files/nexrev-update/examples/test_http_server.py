#!/usr/bin/env python3
"""Test HTTP server for examples/devtest.sh (robustness tests). NOT for production.

    test_http_server.py <root> <port>

Serves <root> like `python3 -m http.server`, plus what the updater relies on:
  * ETag / If-None-Match (304) and Range / If-Range (206) -- resumable downloads
  * fault injection, read from <root>/_faults.json at every request:
      { "/channel/manifest.json": {"status": 503, "times": 3},
        "/releases/9/big.bin":    {"stall_after": 4096, "stall_s": 30, "times": 1} }
    status       answer with this HTTP status instead of the file
    stall_after  send this many bytes of the body, then stop sending (connection
                 stays open for stall_s seconds) -- a stalled download
    times        how many requests the fault applies to (decremented; 0 = done)
  A key "<path>#range" ({"ignore_range": true, "times": 1}) applies only to
  requests WITH a Range header: the server then answers 200 with the whole
  file, as a server without Range support would.
Every request is logged to stderr: "<method> <path> <range or -> -> <status>".
"""
import hashlib
import http.server
import json
import os
import sys
import threading
import time

ROOT = os.path.abspath(sys.argv[1])
PORT = int(sys.argv[2])
LOCK = threading.Lock()


def take_fault(path):
    ctl = os.path.join(ROOT, "_faults.json")
    with LOCK:
        try:
            with open(ctl) as f:
                faults = json.load(f)
        except (OSError, ValueError):
            return None
        fault = faults.get(path)
        if not fault or fault.get("times", 1) <= 0:
            return None
        fault["times"] = fault.get("times", 1) - 1
        with open(ctl + ".tmp", "w") as f:
            json.dump(faults, f)
        os.replace(ctl + ".tmp", ctl)
        return dict(fault)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def note(self, status):
        sys.stderr.write("%s %s %s -> %d\n" % (self.command, self.path, self.headers.get("Range", "-"), status))
        sys.stderr.flush()

    def send_status(self, status):
        self.send_response(status)
        self.send_header("Content-Length", "0")
        self.end_headers()
        self.note(status)

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        fault = take_fault(path)
        if fault and "status" in fault:
            return self.send_status(int(fault["status"]))
        full = os.path.normpath(os.path.join(ROOT, path.lstrip("/")))
        if not full.startswith(ROOT) or not os.path.isfile(full):
            return self.send_status(404)
        with open(full, "rb") as f:
            data = f.read()
        etag = '"%s"' % hashlib.sha256(data).hexdigest()[:16]
        if self.headers.get("If-None-Match") == etag:
            self.send_response(304)
            self.send_header("ETag", etag)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return self.note(304)
        start = 0
        status = 200
        rng = self.headers.get("Range")
        if rng:
            rf = take_fault(path + "#range")
            if rf and rf.get("ignore_range"):
                rng = None
        if rng and rng.startswith("bytes=") and rng.endswith("-"):
            if_range = self.headers.get("If-Range")
            if if_range is None or if_range == etag:
                start = int(rng[6:-1])
                if start >= len(data):
                    return self.send_status(416)
                status = 206
        body = data[start:]
        self.send_response(status)
        self.send_header("ETag", etag)
        self.send_header("Content-Length", str(len(body)))
        if status == 206:
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, len(data) - 1, len(data)))
        self.end_headers()
        self.note(status)
        if fault and "stall_after" in fault:
            n = int(fault["stall_after"])
            self.wfile.write(body[:n])
            self.wfile.flush()
            time.sleep(float(fault.get("stall_s", 30)))
            self.close_connection = True
            return
        self.wfile.write(body)


http.server.ThreadingHTTPServer.daemon_threads = True
http.server.ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
