"""NexrevTarget: Robot Framework library for nexrev_update on the real board.

Uses the ssh client (BatchMode, so keys/agent and ~/.ssh/config apply), like
demo/demo.sh: the target runs the updater service, the build machine holds the
manifest repo clone that is pushed to the update server. Settings come from
variables/target_vars.py (= demo/demo.conf, overridable from the environment).

Log checks read the target's update log after a mark (Mark Update Log), so a
test sees only the lines it caused. The log survives reboots and one rotation
(<log>.1) is handled.
"""

import json
import re
import shlex
import subprocess
import time

from robot.api import logger
from robot.api.deco import keyword, library
from robot.libraries.BuiltIn import BuiltIn

SSH = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8",
       "-o", "ServerAliveInterval=5", "-o", "ServerAliveCountMax=2"]

# demo.sh's publish step, run on the build machine: manifest_<id>.json becomes
# the live manifest.json (with its signature, and for an A55 release its zchunk
# delta source), committed and pushed.
PUBLISH_SCRIPT = r'''
set -e
REPO=$1 STORE=$2 ID=$3 SEQ=$4 A55=$5 ZCK=$6
cd ~/"$REPO"
git pull --ff-only -q
C=fota/current
m=$C/manifest_$ID.json
[ -f "$m" ] || { echo "missing $m: run demo/demo.sh --prepare-manifests"; exit 1; }
cp "$m" $C/manifest.json
if [ -f "$m.sig" ]; then cp "$m.sig" $C/manifest.json.sig; else rm -f $C/manifest.json.sig; fi
if [ -n "$A55" ]; then
    z=~/"$STORE"/zck-store/$A55/$ZCK
    [ -f "$z" ] || { echo "missing $z"; exit 1; }
    cp "$z" $C/delta/a55/$ZCK
fi
git add -A $C
if git diff --cached --quiet; then
    echo "already live: $ID"
else
    git commit -q -m "FOTA robot test: activate $ID (sequence $SEQ)"
    git push -q
    git log --oneline -1
fi
'''


@library(scope="SUITE", auto_keywords=False)
class NexrevTarget:

    def __init__(self):
        v = BuiltIn().get_variable_value
        self.target = v("${TARGET}")
        self.host = v("${HOST}")
        self.nx = v("${NX}")
        self.log_file = v("${LOGFILE_T}")
        self.props = v("${PROPS}")
        self.repo = v("${REPO}")
        self.store = v("${STORE}")
        self.zck = v("${ZCK_NAME}")
        self.manifest_url = v("${MANIFEST_URL}")
        self.mark = 0
        self.saved = {}

    # ---------------------------------------------------------------- ssh
    def _ssh(self, where, cmd, timeout, stdin=None):
        p = subprocess.run(SSH + [where, cmd], input=stdin, capture_output=True, text=True, timeout=float(timeout))
        return p.returncode, (p.stdout + p.stderr).rstrip("\n")

    @keyword
    def run_on_target(self, command, expected_rc=0, timeout=60):
        """Run COMMAND on the target, return its output. Fails if the exit code is not
        EXPECTED_RC (``any`` accepts every exit code)."""
        rc, out = self._ssh(self.target, command, timeout)
        logger.info(f"target# {command}\n(exit {rc})\n{out}")
        if str(expected_rc) != "any" and rc != int(expected_rc):
            raise AssertionError(f"target# {command}: exit {rc}, expected {expected_rc}\n{out}")
        return out

    @keyword
    def run_on_host(self, command, expected_rc=0, timeout=120):
        """Run COMMAND on the build machine, return its output."""
        rc, out = self._ssh(self.host, command, timeout)
        logger.info(f"host$ {command}\n(exit {rc})\n{out}")
        if str(expected_rc) != "any" and rc != int(expected_rc):
            raise AssertionError(f"host$ {command}: exit {rc}, expected {expected_rc}\n{out}")
        return out

    @keyword
    def target_should_be_reachable(self):
        rc, out = self._ssh(self.target, "true", 15)
        if rc:
            raise AssertionError(f"cannot ssh to {self.target} (exit {rc}): {out}")

    @keyword
    def host_should_be_reachable(self):
        rc, out = self._ssh(self.host, "true", 15)
        if rc:
            raise AssertionError(f"cannot ssh to {self.host} (exit {rc}): {out}")

    # ------------------------------------------------------- target files
    @keyword
    def read_target_file(self, path, default=None):
        """Content of PATH on the target (stripped); DEFAULT if it doesn't exist
        (fails when no default is given)."""
        rc, out = self._ssh(self.target, f"cat {shlex.quote(path)}", 30)
        if rc:
            if default is not None:
                return default
            raise AssertionError(f"cannot read {path} on the target: {out}")
        return out.strip()

    @keyword
    def read_target_json(self, path):
        return json.loads(self.read_target_file(path))

    @keyword
    def write_target_file(self, path, content):
        self.run_on_target(f"printf '%s\\n' {shlex.quote(str(content))} > {shlex.quote(path)}")

    @keyword
    def remove_target_file(self, path):
        self.run_on_target(f"rm -f {shlex.quote(path)}")

    # ---------------------------------------------------- runtime controls
    @keyword
    def save_runtime_controls(self):
        """Remember poll_interval and every device prop, for Restore Runtime Controls."""
        out = self.run_on_target(
            f"for f in {self.nx}/poll_interval {self.props}/*; do "
            f"[ -f \"$f\" ] && printf '%s\\t%s\\n' \"$f\" \"$(cat \"$f\")\"; done; true")
        self.saved = dict(line.split("\t", 1) for line in out.splitlines() if "\t" in line)
        self.saved.setdefault(f"{self.nx}/poll_interval", None)
        logger.info(f"saved: {self.saved}")

    @keyword
    def restore_runtime_controls(self):
        """Put poll_interval and the device props back as saved; remove props added since."""
        if not self.saved:
            return
        cmds = [f"rm -f {self.nx}/check_now"]
        for path, value in self.saved.items():
            if value is None:
                cmds.append(f"rm -f {shlex.quote(path)}")
            else:
                cmds.append(f"printf '%s\\n' {shlex.quote(value)} > {shlex.quote(path)}")
        keep = " ".join(shlex.quote(p) for p in self.saved if p.startswith(self.props + "/"))
        cmds.append(f"for f in {self.props}/*; do case \" {keep} \" in *\" $f \"*) ;; *) rm -f \"$f\" ;; esac; done")
        self.run_on_target("; ".join(cmds))

    @keyword
    def set_poll_interval(self, value):
        self.write_target_file(f"{self.nx}/poll_interval", value)

    @keyword
    def request_check_now(self):
        self.run_on_target(f"touch {self.nx}/check_now")

    @keyword
    def set_device_prop(self, key, value):
        self.write_target_file(f"{self.props}/{key}", value)

    @keyword
    def remove_device_prop(self, key):
        self.remove_target_file(f"{self.props}/{key}")

    @keyword
    def updater_should_be_idle(self):
        """No update in progress (no state.json), so a test may change settings."""
        rc, _ = self._ssh(self.target, f"test -e {self.nx}/state.json", 15)
        if rc == 0:
            raise AssertionError(f"an update is in progress on the target ({self.nx}/state.json exists)")

    # ------------------------------------------------------- the update log
    @keyword
    def mark_update_log(self):
        """Later log checks read only what is written after this point."""
        out = self.run_on_target(f"stat -c %s {self.log_file}", expected_rc="any")
        self.mark = int(out) if out.isdigit() else 0

    def _log_since(self):
        f, m = self.log_file, self.mark
        rc, out = self._ssh(self.target,
                            f"f={f}; s=$(stat -c %s $f); if [ $s -lt {m} ]; then tail -c +{m + 1} $f.1 2>/dev/null; "
                            f"cat $f; else tail -c +{m + 1} $f; fi", 30)
        return out if rc == 0 else None

    @keyword
    def wait_for_update_log_line(self, pattern, timeout=60):
        """Wait until a log line after the mark matches PATTERN (Python regex); returns
        the line. Keeps waiting while the target is unreachable (reboots)."""
        end = time.monotonic() + float(timeout)
        while True:
            text = self._log_since()
            if text is not None:
                for line in text.splitlines():
                    if re.search(pattern, line):
                        logger.info(f"log: {line}")
                        return line
            if time.monotonic() >= end:
                raise AssertionError(f"no update log line matching /{pattern}/ within {timeout} s\n"
                                     f"log since the mark:\n{text}")
            time.sleep(2)

    @keyword
    def update_log_should_not_show(self, pattern, seconds):
        """Watch for SECONDS: no log line after the mark may match PATTERN."""
        time.sleep(float(seconds))
        for line in (self._log_since() or "").splitlines():
            if re.search(pattern, line):
                raise AssertionError(f"unexpected log line: {line}")

    # ---------------------------------------------------------- reboots
    @keyword
    def get_boot_id(self):
        return self.read_target_file("/proc/sys/kernel/random/boot_id")

    @keyword
    def reboot_target_and_wait(self, timeout=600):
        """Reboot the target; wait until it is back on a new boot with the service active."""
        old = self.get_boot_id()
        self._ssh(self.target, "systemctl reboot", 15)
        end = time.monotonic() + float(timeout)
        while time.monotonic() < end:
            time.sleep(5)
            try:
                rc, b = self._ssh(self.target, "cat /proc/sys/kernel/random/boot_id; systemctl is-active nexrev-update", 15)
            except subprocess.TimeoutExpired:
                continue
            lines = b.split()
            if rc == 0 and len(lines) == 2 and lines[0] != old and lines[1] == "active":
                return
        raise AssertionError(f"target not back with the updater running within {timeout} s")

    # -------------------------------------------------------- publishing
    @keyword
    def publish_release(self, release_id, sequence, a55_version=""):
        """Make manifest_<RELEASE_ID>.json the live manifest on the update server (on the
        build machine: copy, commit, push), then wait until the target is served it."""
        args = " ".join(shlex.quote(str(a)) for a in (self.repo, self.store, release_id, sequence, a55_version, self.zck))
        p = subprocess.run(SSH + [self.host, f"bash -s -- {args}"], input=PUBLISH_SCRIPT,
                           capture_output=True, text=True, timeout=300)
        logger.info(f"publish {release_id} (seq {sequence}):\n{p.stdout}{p.stderr}")
        if p.returncode:
            raise AssertionError(f"publishing {release_id} failed:\n{p.stdout}{p.stderr}")

    @keyword
    def wait_until_server_serves(self, release_id, timeout=360):
        """Until the target fetches a manifest.json with this releaseId (GitHub's raw
        cache can take 5 minutes)."""
        end = time.monotonic() + float(timeout)
        cmd = (f"curl -fsS -H 'Cache-Control: no-cache' {shlex.quote(self.manifest_url)} "
               f"| grep -q '\"releaseId\": \"{release_id}\"'")
        while time.monotonic() < end:
            if self._ssh(self.target, cmd, 30)[0] == 0:
                return
            time.sleep(5)
        raise AssertionError(f"the server did not serve {release_id} within {timeout} s")

    @keyword
    def get_live_release_id(self):
        """releaseId of the manifest the server serves now (as the target fetches it)."""
        out = self.run_on_target(f"curl -fsS -H 'Cache-Control: no-cache' {shlex.quote(self.manifest_url)}")
        return json.loads(out)["release"]["releaseId"]
