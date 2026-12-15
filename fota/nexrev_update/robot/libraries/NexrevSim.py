"""NexrevSim: Robot Framework library that runs nexrev_update on this machine.

Runs the DEBUG build in a temporary workspace with the fake step handlers
(files/nexrev-update/examples/step_handlers) and, for the service tests, the
fault-injecting test HTTP server (examples/test_http_server.py). Nothing
outside the workspace is touched; no board is needed.

Workspace layout (as in examples/devtest.sh):
    state/      the updater's state dir (installed.json, last_update.json, update.log, ...)
    state/handlers/<handler>/<component>.running   what the fake device "runs"
    handlers/   step handlers          props/   device props
    release/    the release built by Make Release     www/   the HTTP server root
"""

import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from robot.api import logger
from robot.api.deco import keyword, library

REPO = Path(__file__).resolve().parents[2]
SRC = REPO / "files" / "nexrev-update"

# component -> (fake handler, file name pattern, compatibility, rebootRequired)
COMPONENTS = {
    "nrf91_app": ("fake_mcuboot", "tricard-app-{v}.hex",
                  [{"hw_model": "nexrev_tri_card_full", "hw_rev": "2"},
                   {"hw_model": "nexrev_tri_card_mini", "hw_rev": "1"}], False),
    "nrf91_modem": ("fake_modem_full", "mfw_nrf9160_{v}.zip",
                    [{"hw_model": "nexrev_tri_card_full"}, {"hw_model": "nexrev_tri_card_mini"},
                     {"hw_model": "nexrev_comms"}], False),
    "nrf52_coproc": ("fake_mcuboot", "ble-coproc-{v}.bin",
                     [{"hw_model": "nexrev_tri_card_full", "has_coprocessor": True}], False),
    "a55_rootfs": ("fake_ab", "nexus-rootfs-{v}.img",
                   [{"hw_model": "nexrev_tri_card_full"}, {"hw_model": "nexrev_tri_card_mini"}], True),
}
NAMES = {"nrf91_app": "tricard-app", "nrf91_modem": "nrf9160-modem",
         "nrf52_coproc": "ble-coproc", "a55_rootfs": "nexus-rootfs"}
ORDER = ["nrf91_app", "nrf91_modem", "nrf52_coproc", "a55_rootfs"]


def _value(v):
    """A Robot string as JSON when it parses (2 -> 2, true -> True), else as is."""
    if not isinstance(v, str):
        return v
    try:
        return json.loads(v)
    except ValueError:
        return v


@library(scope="SUITE", auto_keywords=False)
class NexrevSim:

    def __init__(self, binary=None, openssl=None):
        self.bin = Path(binary or os.environ.get("NEXREV_BIN") or SRC / "build-debug" / "nexrev_update")
        self.openssl = openssl or os.environ.get("OPENSSL", "openssl")
        self.w = None
        self.env = {}
        self.out = ""
        self.rc = None
        self.http = None
        self.port = None
        self.daemon = None
        self.daemon_out = None
        self.threads = []

    # ------------------------------------------------------------ workspace
    @property
    def state(self):
        return self.w / "state"

    @property
    def props(self):
        return self.w / "props"

    @property
    def rel(self):
        return self.w / "release"

    @property
    def cfg(self):
        return self.w / "nexrev_update.json"

    @keyword
    def create_workspace(self):
        """New temporary workspace: handlers, Tri-card props, a release key pair."""
        if not os.access(self.bin, os.X_OK):
            raise AssertionError(f"nexrev_update not found at {self.bin}: build it with "
                                 "cmake -B build-debug -DNEXREV_DEBUG_BUILD=ON, or set NEXREV_BIN")
        self.w = Path(tempfile.mkdtemp(prefix="nexrev-robot."))
        shutil.copytree(SRC / "examples" / "step_handlers", self.w / "handlers")
        self.props.mkdir()
        for k, v in {"hw_model": "nexrev_tri_card_full", "hw_rev": "2", "has_coprocessor": "true"}.items():
            (self.props / k).write_text(v + "\n")
        self._sh([str(SRC / "tools" / "sign_manifest.sh"), "genkey",
                  str(self.w / "release.key"), str(self.w / "release.pub")],
                 "key generation failed (OpenSSL 3 needed: set OPENSSL=...)")
        logger.info(f"workspace: {self.w}")

    @keyword
    def remove_workspace(self):
        """Stop the service and the server, delete the workspace (KEEP_WORKSPACE=1 keeps it)."""
        if self.daemon:
            self.stop_service()
        self.stop_test_server()
        if self.w and not os.environ.get("KEEP_WORKSPACE"):
            shutil.rmtree(self.w, ignore_errors=True)
        elif self.w:
            logger.console(f"\nworkspace kept: {self.w}")

    @keyword
    def reset_device(self, app, modem, coproc, a55):
        """Factory state: these versions running and confirmed, installed.json from them,
        no update state, default props, no extra environment."""
        shutil.rmtree(self.state, ignore_errors=True)
        for comp, ver in zip(ORDER, (app, modem, coproc, a55)):
            d = self.state / "handlers" / COMPONENTS[comp][0]
            d.mkdir(parents=True, exist_ok=True)
            (d / f"{comp}.running").write_text(ver + "\n")
            (d / f"{comp}.confirmed").write_text(ver + "\n")
        (self.state / "installed.json").write_text(json.dumps({
            "releaseId": "nexrev-fleet-factory",
            "components": dict(zip(ORDER, (app, modem, coproc, a55))),
            "updatedAt": "2026-01-01T00:00:00Z"}, indent=2) + "\n")
        for k, v in {"hw_model": "nexrev_tri_card_full", "hw_rev": "2", "has_coprocessor": "true"}.items():
            (self.props / k).write_text(v + "\n")
        self.env = {}

    @keyword
    def write_config(self, health_check=False, url=None, reboot_command="", reboot_policy="immediate", **extra):
        """Write the updater config. ``health_check=True`` uses examples/health_check.sh.
        Extra ``key=value`` pairs are added (values parsed as JSON: 2, true, {...})."""
        hc = str(SRC / "examples" / "health_check.sh") if _value(health_check) is True else ""
        cfg = {
            "url": url or "http://127.0.0.1:9/unused",
            "reboot_command": reboot_command,
            "reboot_policy": reboot_policy,
            "health_check": hc,
            "health_check_timeout_s": 3,
            "health_check_interval_s": 1,
            "boot_check_max_attempts": 3,
            "props_dir": str(self.props),
            "versions_dir": str(self.props),
            "handler_dir": str(self.w / "handlers"),
            "state_dir": str(self.state),
            "manifest_pubkey": str(self.w / "release.pub"),
            "require_signature": True,
            "run_dir": str(self.w / "run"),
            "poll_interval_s": 1,
            "kill_grace_s": 2,
            "retry": {"base_s": 1, "cap_s": 2},
        }
        for k, v in extra.items():
            v = _value(v)
            if isinstance(v, dict) and isinstance(cfg.get(k), dict):
                cfg[k].update(v)
            else:
                cfg[k] = v
        self.cfg.write_text(json.dumps(cfg, indent=2) + "\n")
        logger.info(self.cfg.read_text())

    # -------------------------------------------------------------- releases
    @keyword
    def make_release(self, app, modem, coproc, a55=None, sequence=1, base_url="https://example.invalid/fw"):
        """Build images and a signed manifest in the workspace's release/ dir.
        A55 is included only when ``a55`` is given."""
        shutil.rmtree(self.rel, ignore_errors=True)
        self.rel.mkdir()
        comps = []
        for comp, ver in zip(ORDER, (app, modem, coproc, a55)):
            if not ver:
                continue
            handler, pattern, compat, reboot = COMPONENTS[comp]
            name = pattern.format(v=ver)
            f = self.rel / name
            f.write_bytes(f"{comp} image {ver}\n".encode() + os.urandom(2000))
            comps.append({
                "component": comp, "provider": "nexrev", "name": NAMES[comp], "version": ver,
                "compatibility": compat,
                "firmware": {"url": f"{base_url}/{name}", "sha256": self._sha(f), "sizeBytes": f.stat().st_size},
                "stepHandler": {"name": handler}, "rebootRequired": reboot})
        seq = int(sequence)
        self._write_manifest({"release": {
            "releaseId": f"nexrev-fleet-test-{seq}", "sequence": seq, "releaseDate": "2026-11-01",
            "notes": "robot release", "components": comps}})
        return str(self.rel)

    @keyword
    def set_release_field(self, component, key, value):
        """Change one field of a component in the release manifest and sign it again
        (value parsed as JSON: false, "no", 3)."""
        m = json.loads((self.rel / "manifest.json").read_text())
        for c in m["release"]["components"]:
            if c["component"] == component:
                c[key] = _value(value)
                break
        else:
            raise AssertionError(f"no component {component} in the release")
        self._write_manifest(m)

    @keyword
    def tamper_with_release_manifest(self):
        """Change the manifest after it was signed."""
        p = self.rel / "manifest.json"
        p.write_text(p.read_text().replace("robot release", "tampered"))

    @keyword
    def corrupt_release_file(self, component):
        """Append bytes to a component's image in release/ (its sha256 and size no longer match)."""
        f = self._image(self.rel, component)
        with open(f, "ab") as fh:
            fh.write(b"corrupt\n")

    @keyword
    def put_corrupted_copy_in_download_cache(self, component):
        """A kept download of the component's image with one byte changed."""
        d = self.state / "downloads"
        d.mkdir(parents=True, exist_ok=True)
        dst = d / self._image(self.rel, component).name
        data = bytearray(self._image(self.rel, component).read_bytes())
        data[20] = ord("X")
        dst.write_bytes(bytes(data))

    @keyword
    def put_copy_in_download_cache(self, component):
        d = self.state / "downloads"
        d.mkdir(parents=True, exist_ok=True)
        shutil.copy(self._image(self.rel, component), d)

    @keyword
    def downloaded_files(self):
        """Names in the download cache (without the incoming dir)."""
        d = self.state / "downloads"
        return sorted(p.name for p in d.iterdir() if p.name != "incoming") if d.exists() else []

    # ------------------------------------------------------------- one-shot
    @keyword
    def set_updater_environment(self, **env):
        """Environment for the next runs and services, e.g. NEXREV_FAKE_HEALTH_FAIL=1.
        Cleared by Reset Device."""
        self.env.update(env)

    @keyword
    def clear_updater_environment(self):
        self.env = {}

    @keyword
    def run_updater(self, *args):
        """Run ``nexrev_update --config <cfg> ARGS``. Returns the exit code; the output
        is kept for the Output keywords. Arguments like hw_model=x are passed as they are."""
        cmd = [str(self.bin), "--config", str(self.cfg), *args]
        p = subprocess.run(cmd, capture_output=True, text=True, env={**os.environ, **self.env}, timeout=300)
        self.rc, self.out = p.returncode, p.stdout + p.stderr
        logger.info("$ " + " ".join(cmd[3:]) + f"\n(exit {self.rc})\n" + self.out)
        return self.rc

    @keyword
    def run_update_from_release(self, *args):
        """Run a one-shot update from the release dir (``--local release/ ARGS``)."""
        return self.run_updater("--local", str(self.rel), *args)

    @keyword
    def exit_code_should_be(self, expected):
        if self.rc != int(expected):
            raise AssertionError(f"exit code {self.rc}, expected {expected}\n{self.out}")

    @keyword
    def output_should_contain(self, *texts):
        for t in texts:
            if t not in self.out:
                raise AssertionError(f"output lacks '{t}'")

    @keyword
    def output_should_not_contain(self, *texts):
        for t in texts:
            if t in self.out:
                raise AssertionError(f"output has '{t}'")

    @keyword
    def output_should_match(self, *patterns):
        """Each pattern (a regular expression) must match somewhere in the output."""
        for p in patterns:
            if not re.search(p, self.out, re.M):
                raise AssertionError(f"output has no match for /{p}/")

    @keyword
    def get_output(self):
        return self.out

    @keyword
    def update_log_should_contain(self, *texts):
        log = self._read(self.state / "update.log")
        for t in texts:
            if t not in log:
                raise AssertionError(f"update.log lacks '{t}'")

    @keyword
    def update_log_should_not_match(self, pattern):
        m = re.search(pattern, self._read(self.state / "update.log"), re.M)
        if m:
            raise AssertionError(f"update.log has /{pattern}/: {m.group(0)}")

    # ----------------------------------------------------------- device state
    @keyword
    def get_phase(self):
        """Update phase from state.json, IDLE when there is no update in progress."""
        s = self.state / "state.json"
        return json.loads(s.read_text()).get("phase", "?") if s.exists() else "IDLE"

    @keyword
    def phase_should_be(self, expected):
        got = self.get_phase()
        if got != expected:
            raise AssertionError(f"phase {got}, expected {expected}")

    @keyword
    def running_version(self, component):
        f = self.state / "handlers" / COMPONENTS[component][0] / f"{component}.running"
        return f.read_text().strip() if f.exists() else ""

    @keyword
    def device_should_run(self, app, modem, coproc, a55):
        """What the fake device runs: app, modem, coproc, A55 rootfs."""
        got = [self.running_version(c) for c in ORDER]
        if got != [app, modem, coproc, a55]:
            raise AssertionError(f"device runs {' '.join(got)}, expected {app} {modem} {coproc} {a55}")

    @keyword
    def recorded_version_should_be(self, component, expected):
        got = self._installed().get("components", {}).get(component)
        if got != expected:
            raise AssertionError(f"installed.json {component} = {got}, expected {expected}")

    @keyword
    def recorded_release_should_be(self, release_id, sequence=None):
        d = self._installed()
        if d.get("releaseId") != release_id:
            raise AssertionError(f"installed.json releaseId = {d.get('releaseId')}, expected {release_id}")
        if sequence is not None and d.get("sequence") != int(sequence):
            raise AssertionError(f"installed.json sequence = {d.get('sequence')}, expected {sequence}")

    @keyword
    def get_last_update(self):
        """last_update.json as a dictionary ({} if there is none)."""
        f = self.state / "last_update.json"
        return json.loads(f.read_text()) if f.exists() else {}

    @keyword
    def last_result_should_be(self, expected):
        got = self.get_last_update().get("result")
        if got != expected:
            raise AssertionError(f"last_update.json result = {got}, expected {expected}")

    @keyword
    def staged_images_should_be_gone(self):
        left = list((self.state / "handlers").glob("*/*.staged"))
        if left:
            raise AssertionError(f"staged images left: {[str(p) for p in left]}")

    @keyword
    def state_file_should_exist(self, name):
        if not (self.state / name).exists():
            raise AssertionError(f"{name} not in the state dir")

    @keyword
    def state_file_should_not_exist(self, name):
        if (self.state / name).exists():
            raise AssertionError(f"{name} still in the state dir")

    @keyword
    def read_state_file(self, name):
        return self._read(self.state / name).strip()

    # ---------------------------------------------------- fault injection
    @keyword
    def inject_handler_fault(self, handler, hook, parameters=""):
        """A fake handler test hook, e.g. ``fake_mcuboot  FAIL.install.nrf52_coproc``,
        ``fake_mcuboot  EXIT.install.nrf52_coproc  75 2``. See examples/step_handlers/fake_impl.sh."""
        d = self.state / "handlers" / handler
        d.mkdir(parents=True, exist_ok=True)
        (d / hook).write_text(parameters + "\n" if parameters else "")

    @keyword
    def remove_handler_fault(self, handler, hook):
        (self.state / "handlers" / handler / hook).unlink(missing_ok=True)

    @keyword
    def handler_step_count(self, handler, step, component):
        """How often the fake handler ran STEP for COMPONENT (its calls.log)."""
        log = self._read(self.state / "handlers" / handler / "calls.log")
        return sum(1 for line in log.splitlines() if line.startswith(f"{step} {component} "))

    @keyword
    def simulate_reboot(self, boots="ok"):
        """i.MX93 reboot: ``ok`` boots the slot fake_ab switched to; ``fail`` = the
        bootloader falls back to the old slot."""
        for n in (self.state / "handlers" / "fake_ab").glob("*.next"):
            if boots == "ok":
                n.rename(n.with_suffix(".running"))
            else:
                n.unlink()

    @keyword
    def simulate_mcu_reset(self, handler, component):
        """MCU reset before commit: MCUboot reverts to the confirmed image."""
        d = self.state / "handlers" / handler
        shutil.copy(d / f"{component}.confirmed", d / f"{component}.running")

    # ---------------------------------------------------- runtime controls
    @keyword
    def set_device_prop(self, key, value):
        (self.props / key).write_text(f"{value}\n")

    @keyword
    def set_poll_interval(self, value):
        self.state.mkdir(parents=True, exist_ok=True)
        (self.state / "poll_interval").write_text(f"{value}\n")

    @keyword
    def request_check_now(self):
        (self.state / "check_now").touch()

    @keyword
    def request_abort(self):
        (self.state / "abort").touch()

    @keyword
    def request_abort_after(self, seconds):
        """Touch the abort flag SECONDS from now (in the background)."""
        self._in_background(lambda: (time.sleep(float(seconds)), self.request_abort()))

    @keyword
    def request_abort_when_step_starts(self, handler, step, component, timeout=30):
        """Touch the abort flag as soon as the fake handler starts STEP for COMPONENT
        (in the background; nothing happens if it doesn't start within TIMEOUT)."""
        def run():
            end = time.monotonic() + float(timeout)
            while time.monotonic() < end:
                if self.handler_step_count(handler, step, component) > 0:
                    self.request_abort()
                    return
                time.sleep(0.05)
        self._in_background(run)

    @keyword
    def wait_for_background_actions(self):
        for t in self.threads:
            t.join(60)
        self.threads = []

    # ------------------------------------------------------ test server
    @keyword
    def start_test_server(self):
        """examples/test_http_server.py on a free local port, serving www/. Returns the channel URL."""
        www = self.w / "www"
        (www / "channel").mkdir(parents=True, exist_ok=True)
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        self.http_log = open(self.w / "http.log", "w")
        self.http = subprocess.Popen([sys.executable, str(SRC / "examples" / "test_http_server.py"), str(www), str(self.port)],
                                     stdout=subprocess.DEVNULL, stderr=self.http_log)
        url = f"http://127.0.0.1:{self.port}/channel/manifest.json"
        for _ in range(50):
            try:
                socket.create_connection(("127.0.0.1", self.port), 0.2).close()
                return url
            except OSError:
                time.sleep(0.1)
        raise AssertionError("test HTTP server did not start")

    @keyword
    def stop_test_server(self):
        if self.http:
            self.http.terminate()
            self.http.wait(10)
            self.http = None
            self.http_log.close()

    @keyword
    def publish_release(self, sequence, app, modem, coproc, a55=None):
        """Build release SEQUENCE and make it the channel's manifest (signature first)."""
        seq = int(sequence)
        base = f"http://127.0.0.1:{self.port}/releases/{seq}"
        self.make_release(app, modem, coproc, a55, seq, base)
        www = self.w / "www"
        dst = www / "releases" / str(seq)
        dst.mkdir(parents=True, exist_ok=True)
        for f in self.rel.iterdir():
            shutil.copy(f, dst)
        ch = www / "channel"
        shutil.copy(self.rel / "manifest.json.sig", ch / "manifest.json.sig.new")
        shutil.copy(self.rel / "manifest.json", ch / "manifest.json.new")
        os.replace(ch / "manifest.json.sig.new", ch / "manifest.json.sig")
        os.replace(ch / "manifest.json.new", ch / "manifest.json")

    @keyword
    def set_server_faults(self, faults):
        """Fault injection for the test server, JSON (see examples/test_http_server.py), e.g.
        {"/channel/manifest.json": {"status": 503, "times": 3}}."""
        json.loads(faults)
        (self.w / "www" / "_faults.json").write_text(faults)

    @keyword
    def server_log_should_contain(self, text):
        log = self._read(self.w / "http.log")
        if text not in log:
            raise AssertionError(f"server log lacks '{text}'\n{log}")

    # ---------------------------------------------------------- service
    @keyword
    def start_service(self):
        """``nexrev_update --daemon`` in the background."""
        self.daemon_out = open(self.w / "daemon.txt", "w")
        self.daemon = subprocess.Popen([str(self.bin), "--config", str(self.cfg), "--daemon"],
                                       stdout=self.daemon_out, stderr=subprocess.STDOUT,
                                       env={**os.environ, **self.env})

    @keyword
    def stop_service(self):
        """SIGTERM the service; returns its exit code. Its output becomes the current output."""
        self.daemon.send_signal(signal.SIGTERM)
        try:
            rc = self.daemon.wait(30)
        except subprocess.TimeoutExpired:
            self.daemon.kill()
            rc = self.daemon.wait()
        self.daemon = None
        self.daemon_out.close()
        self.rc, self.out = rc, self._read(self.w / "daemon.txt")
        logger.info(f"service output (exit {rc}):\n{self.out}")
        return rc

    def _service_out(self):
        return self._read(self.w / "daemon.txt")

    @keyword
    def wait_until_service_output_contains(self, text, timeout=30):
        self._wait(lambda: text in self._service_out(), timeout, f"service output has no '{text}'")

    @keyword
    def wait_until_service_output_matches(self, pattern, timeout=30):
        self._wait(lambda: re.search(pattern, self._service_out(), re.M), timeout,
                   f"service output has no match for /{pattern}/")

    @keyword
    def service_output_should_not_contain(self, text):
        if text in self._service_out():
            raise AssertionError(f"service output has '{text}'")

    @keyword
    def count_in_service_output(self, text):
        return self._service_out().count(text)

    @keyword
    def wait_until_last_result_is(self, result, timeout=30):
        self._wait(lambda: self.get_last_update().get("result") == result, timeout,
                   f"last_update.json result never became {result}")

    @keyword
    def wait_until_phase_is(self, phase, timeout=30):
        self._wait(lambda: self.get_phase() == phase, timeout, f"phase never became {phase}")

    @keyword
    def wait_until_workspace_file_exists(self, name, timeout=30):
        self._wait(lambda: (self.w / name).exists(), timeout, f"{name} never appeared")

    @keyword
    def workspace_path(self, name=""):
        return str(self.w / name)

    # ---------------------------------------------------------- helpers
    def _write_manifest(self, m):
        (self.rel / "manifest.json").write_text(json.dumps(m, indent=2) + "\n")
        self._sh([str(SRC / "tools" / "sign_manifest.sh"), "sign", str(self.w / "release.key"),
                  str(self.rel / "manifest.json")], "signing failed")

    def _image(self, d, component):
        pattern = COMPONENTS[component][1].replace("{v}", "*")
        found = sorted(Path(d).glob(pattern))
        if not found:
            raise AssertionError(f"no {component} image in {d}")
        return found[0]

    def _installed(self):
        f = self.state / "installed.json"
        return json.loads(f.read_text()) if f.exists() else {}

    @staticmethod
    def _read(p):
        try:
            return Path(p).read_text(errors="replace")
        except FileNotFoundError:
            return ""

    @staticmethod
    def _sha(f):
        import hashlib
        return hashlib.sha256(Path(f).read_bytes()).hexdigest()

    def _sh(self, cmd, msg):
        p = subprocess.run(cmd, capture_output=True, text=True, env={**os.environ, "OPENSSL": self.openssl})
        if p.returncode:
            raise AssertionError(f"{msg}\n{p.stdout}{p.stderr}")

    @staticmethod
    def _wait(cond, timeout, msg):
        end = time.monotonic() + float(timeout)
        while time.monotonic() < end:
            if cond():
                return
            time.sleep(0.1)
        raise AssertionError(f"{msg} within {timeout} s")

    def _in_background(self, fn):
        t = threading.Thread(target=fn, daemon=True)
        t.start()
        self.threads.append(t)
