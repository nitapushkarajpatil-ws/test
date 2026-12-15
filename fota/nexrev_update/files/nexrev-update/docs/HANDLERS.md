# Step handler contract

A **step handler** knows how to update one kind of component: MCUboot over SMP,
the nRF9160 modem, the A/B rootfs, and so on. The manifest names it per
component (`"stepHandler": { "name": "mcuboot_swap" }`), and can also ship it from
the server (see [below](#step-handlers-from-the-server)). The updater never talks to the
hardware itself; it only runs the handler's scripts and looks at their exit codes.

Code: `src/step_handler.cpp` is the only place scripts are run. Each step has a
small wrapper there with a comment describing what the script must do.
Working example: `examples/step_handlers/` (fake handlers used by `examples/devtest.sh`).

## Layout

```
<handler_dir>/                     production: /usr/lib/nexrev/step_handlers
├── mcuboot_swap/
│   ├── get_version.sh             required
│   ├── install.sh                 required to update
│   ├── apply.sh                   required to update
│   ├── rollback.sh                required to update
│   ├── commit.sh                  required to update
│   └── abort.sh                   optional
├── modem_dfu_full/
│   └── ...
├── mcumgr_uart_bridge/
│   └── ...
└── nx_fw_a55/
    └── handler.sh                 one script for every step (see below)
```

Instead of one script per step, a handler can ship a single `handler.sh` that
gets the step as its first argument. When `handler.sh` exists it is used for
every step and any `<step>.sh` is ignored, so it must implement all of them
(`abort`: exit 0, or 3 for "nothing to undo").

Handler and component names may use only `A-Z a-z 0-9 _ - .`.

## Step handlers from the server

The manifest can carry the handler itself, as one script hosted next to the
firmware:

```json
"stepHandler": {
  "name": "nx_fw_a55",
  "url": "https://.../fota/current/step_handlers/nx_fw_a55/1.0.0/nx_fw_a55.sh",
  "sha256": "<64 hex>",
  "sizeBytes": 9688
}
```

* The script follows the single-script contract: `<script> <step> <component> [args...]`.
* It is downloaded **only when the component is going to be updated**, together
  with the firmware, and checked against `sizeBytes` and `sha256` (covered by
  the manifest signature) before anything on the device changes. A mismatch
  stops the update in pre-flight.
* It is stored on the data partition as
  `<state_dir>/handler_scripts/<name>/<sha256>.sh`, recorded in `state.json`,
  and runs **every step of that update**: install, apply, the version checks,
  the boot check after the reboot, commit, and rollback/abort. A rollback
  after the reboot into a new rootfs therefore uses the same script that
  installed.
* After the commit it is kept as `<state_dir>/handler_scripts/<name>/current.sh`.

**Deciding what to update** doesn't run any handler: it compares the installed
version recorded in `<state_dir>/installed.json` with the manifest
(see README.md, "Installed versions"). A device needs no handler installed for
a component whose manifest entry brings its handler.

## How a script is run

```
/bin/sh <handler_dir>/<handler>/<step>.sh <component> [args...]
/bin/sh <handler_dir>/<handler>/handler.sh <step> <component> [args...]   # single-script handler
```

This works like `system()`, but no shell command string is ever built, so values
from the manifest can't inject commands. Scripts don't need the executable bit.
They run:
* with stdin from `/dev/null` -- never prompt;
* in their own process group. Ctrl-C at the terminal, or stopping the service,
  doesn't reach them: a running step always finishes, then the updater rolls back;
* with **every line of stdout and stderr** passed on immediately (not when the
  step ends) to the journal, `update.log` and a **per-step log file** (below);
* with **fd 3** open as the progress channel (below);
* with two limits (below): a **total timeout** and a **stall timeout**.

A downloaded handler script is checked against its sha256 again right before
**every** run; a changed script is never executed (it is downloaded again).

### Output, logs and timing

| where | what |
|---|---|
| journal | each line as `[<component> <step>#<attempt>] <line>`; with libsystemd also the fields `NEXREV_RELEASE`, `NEXREV_COMPONENT`, `NEXREV_STEP`, `NEXREV_ATTEMPT` (`journalctl -u nexrev-update NEXREV_COMPONENT=nrf91_app`), priority 6 for stdout, 4 for stderr |
| `<state_dir>/logs/<releaseId>/<component>.<step>.<attempt>.log` | everything of one step run, each line prefixed with the time since the step started and the wall-clock time: the command line, the script and its sha256, all `NEXREV_*` variables, the limits, every output / progress line, and at the end: exit code or signal, duration, and why it was stopped (`STEP_STALLED` / `STEP_TIMEOUT`, `SIGTERM` / `SIGKILL`). The last 5 releases are kept, at most 20 MiB (`"step_logs"`). |
| `last_update.json` | `steps`: every step run with start, end, duration, attempt, exit code, outcome |
| end of every update | `--- step timing ---`, e.g. `nrf91_app: install 2.1s, apply 84.3s, commit 1.2s` |

### Limits: total timeout and stall timeout

* **Total timeout**: the hard limit for the step.
* **Stall timeout**: the longest the step may go **without any sign of life** --
  no stdout/stderr line and no progress line. A step that is slow but keeps
  printing (or sends `HEARTBEAT`) is never stopped by it: slow is not stuck.

When a limit is hit the whole process group gets **SIGTERM**, then **SIGKILL**
after `kill_grace_s` (15 s). Output is still recorded during that time.
Limits use the monotonic clock (an NTP time jump never triggers one).

Which value counts: `nexrev_update.json` (`"timeouts"`, `"stall_timeouts"`) >
the handler's `capabilities` > the built-in default (table below). A handler
that waits internally (a lock, a slow device) must declare a total timeout
longer than that wait **and** print or send `HEARTBEAT` at least every
stall-timeout/2 seconds.

## Exit codes (contract v2)

The exit code is the result, and it tells the updater **what to do next**
(based on BSD `sysexits.h`):

| exit | meaning | the updater |
|---|---|---|
| 0 | success | continues |
| 3 | `abort` only: nothing to undo | continues |
| 64 | wrong arguments / unknown step (handler and updater don't match) | release failed (RELEASE_FATAL) |
| 65 | image / input rejected (bad image, version inside the image != manifest) | release failed |
| 69 | target not reachable right now | **retries the step** (TRANSIENT) |
| 70 | internal handler error (tool missing, ...) | release failed |
| 75 | temporary failure, **target unchanged**, safe to repeat | **retries the step**; the only code that retries `apply` |
| 76 | communication error with the target | retries the step -- except `apply` (the target may have changed): roll back |
| 80 | `rollback` impossible (e.g. MCUboot downgrade prevention) | RECOVERY_FAILED, no retry |
| anything else | unknown | release failed, code `UNCLASSIFIED` (use the codes above) |

A step killed by a limit: `get_version`, `install`, `abort`, `commit`,
`rollback` are retried; `apply` is not (the target's state is unknown: roll
back). `rollback` is retried on every failure except 80; if it still fails,
the device is RECOVERY_FAILED.

Retries happen **in place** (nothing is undone in between), up to 4 attempts
with growing waits (5 s, 10 s, 20 s... at most 120 s, +/- 20 %); see
STATE_MACHINE.md ("Failures and retries"). A handler with none of this keeps
working: its exit 1 is simply "release failed".

On failure, put the reason on the **last line of stderr**: it is quoted in the
failure record (`state.json`, `last_update.json`, `--status`).

## Steps

| step | arguments | must do | total / stall default |
|---|---|---|---|
| `capabilities` (optional) | `<component>` | Print one JSON object on stdout (below), exit 0. | 30 s / 30 s |
| `get_version` | `<component>` | Print the installed version on stdout: one line, nothing else; an empty line if nothing is installed. **Read-only.** | 30 s / 60 s |
| `check` (optional) | `<component> <file> <sha256>` | Pre-flight, after the download, **before anything is staged; change nothing**: tools present, target reachable, image readable, version inside the image == `$NEXREV_VERSION_TO`. | 300 s / 120 s |
| `install` | `<component> <file> <sha256>` | Copy the verified image into place (secondary slot, inactive A/B slot, staging area) **without activating it**. | 900 s / 120 s |
| `abort` (optional) | `<component>` | Discard what `install` staged. Must succeed even if nothing was staged. | 60 s / 60 s |
| `apply` | `<component>` | Activate: MCUboot *test* swap + MCU reset, modem flash, A/B slot switch. **Never reboot the i.MX93**; for `rebootRequired` components only prepare the next boot. | 600 s / 180 s |
| `rollback` | `<component>` | Go back to `$NEXREV_VERSION_FROM`, from the handler's own backup. | 900 s / 180 s |
| `commit` | `<component>` | Make the running new version permanent (MCUboot confirm, clear bootcount, ...). | 60 s / 60 s |

Order during an update: `capabilities` and `check` for every component
(pre-flight, after the downloads), then `install` for every component, then
`apply` for every reversible component, (reboot,) the health check, then
`apply` for every **irreversible** component and the health check again, then
`commit` for every component. On failure: `rollback` / `abort` in reverse
order. See [STATE_MACHINE.md](STATE_MACHINE.md).

### `capabilities`

```json
{ "contract": 2,
  "rollback": "full",
  "progress": true,
  "check": true,
  "timeouts":      { "get_version": 90, "apply": 300 },
  "stallTimeouts": { "apply": 120 } }
```

* `rollback`: `full` (default), `before_apply_only` (rollback works until
  `apply` completed, not after: nRF91 app), or `none`. The last two make the
  component **irreversible**: the updater applies it last, after everything else
  is applied, rebooted, verified and health-checked. (`"irreversible_components"`
  in `nexrev_update.json` does the same for a handler without `capabilities`.)
* `check`: the handler implements the `check` step.
* `timeouts` / `stallTimeouts`: the handler's own limits, seconds.

A handler without the step (unknown step -> any non-zero exit) gets the
defaults ("contract v1").

### Progress (fd 3)

The updater passes the write end of a pipe as **file descriptor 3** and sets
`NEXREV_PROGRESS_FD=3` (like `dpkg --status-fd`). One message per line:

```
PROGRESS <0-100> [text]     progress of this step in percent
PHASE <name> [text]         entering a named sub-phase (upload, swap, wait-lock, ...)
INFO <text>                 noteworthy event
HEARTBEAT                   "still alive" during a long, silent wait
```

Every line counts as a sign of life for the stall timeout. Progress shows in
`/run/nexrev/status.json`, `nexrev_update --status` / `--follow`,
`systemctl status nexrev-update` and the step log; phases, `INFO` and every 10 %
also in the journal. Unknown lines are ignored. Write nothing if
`NEXREV_PROGRESS_FD` is unset (older updater), and never fail because of it:

```sh
progress() {
    if [ -n "${NEXREV_PROGRESS_FD:-}" ]; then echo "$*" >&3 2>/dev/null || true; fi
}
progress "PHASE upload sending the image"
progress "PROGRESS 40"
```

## Environment

| variable | value |
|---|---|
| `NEXREV_COMPONENT` | component name (same as `$1` / `$2`) |
| `NEXREV_HANDLER` | handler name |
| `NEXREV_STEP` | the step |
| `NEXREV_ATTEMPT` | attempt number of this step (1, 2, ... on retries) |
| `NEXREV_VERSION_FROM` | version installed before this update (empty if none recorded) |
| `NEXREV_VERSION_TO` | manifest target version |
| `NEXREV_RELEASE_ID` | manifest `releaseId` |
| `NEXREV_STATE_DIR` | `<state_dir>/handlers/<handler>/`: the handler's own scratch directory, persistent across reboots |
| `NEXREV_PROP_<key>` | every device prop, e.g. `NEXREV_PROP_hw_model` (characters other than `A-Za-z0-9_` become `_`) |
| `NEXREV_PROGRESS_FD` | `3`: the progress channel |
| `NEXREV_STEP_LOG` | this run's step log file (read-only for the handler) |
| `NEXREV_DEBUG` | `1` when `"debug_handlers": true` or `--debug-handlers`: turn on `set -x` and extra output (it lands in the step log) |

## Rules every handler must follow

1. **Every step is safe to run twice** (idempotent). Retries and power cuts
   repeat steps that completed, half-completed or never ran: `install` twice =
   same result; `abort` with nothing staged = 0 (or 3); a second `commit` on a
   confirmed image = 0; `rollback` when nothing was applied = 0.
2. **`rollback` must work from any point**: after `install` only, after a
   half-finished `apply`, after `apply`, and, for the rootfs, after the reboot
   into the new slot (then it switches back for the next boot). If it truly
   can't (downgrade prevention): exit 80 and say why.
3. **`apply` exits 75 only if the target was NOT changed** (e.g. UART busy
   before the transfer started) -- that is the promise that makes a retry safe.
4. **`get_version` must be reliable.** It verifies an update in progress:
   whether the component runs its new version after `apply`, whether the new
   rootfs booted, whether an MCU reverted on its own. (Which components need an
   update is decided from the recorded versions, not from `get_version`.)
5. **Never reboot the i.MX93.** The updater decides when that is needed.
6. **Clean up on SIGTERM** (a limit was hit, or the service stops): trap it,
   stop what you started (child processes, serial port, temporary servers),
   exit within `kill_grace_s`. Leave **no background processes**: whatever
   is still running in the step's process group after it exits is stopped.
7. **Long waits must show life**: print, or send `HEARTBEAT`, at least every
   stall-timeout/2 seconds. Waiting for another tool's lock: `PHASE wait-lock`
   + heartbeats, and exit 75 if it isn't free in time.
8. **No interactive input** (stdin is `/dev/null`).
9. **Last line of stderr = the reason** on failure.

## Debugging a handler

* `nexrev_update --follow`: the pipeline, the live status and the running
  step's output as it happens (over SSH or the serial console).
* `nexrev_update --status`: the live status (step, attempt, elapsed time,
  limits, last output, step log path), the update state and the failure record.
* The step logs in `<state_dir>/logs/<releaseId>/` (`/data/nexrev/logs/` on the board).
* `nexrev_update --run-step <component> <step> [args] [--force]`: runs one step
  exactly as during an update (same script, environment, logs, limits), outside
  an update, output on the terminal. Steps that change the target (`install`,
  `abort`, `apply`, `rollback`, `commit`) need `--force`. Never touches `state.json`.
  The component is looked up in the last downloaded manifest.
* `--debug-handlers` (one run) or `"debug_handlers": true`: `NEXREV_DEBUG=1`.

## Backups for rollback

The handler keeps whatever it needs to roll back **itself**: the A55 handler
leaves the old A/B slot untouched, nx_fw_m33 keeps the running firmware as
`previous.elf` before `apply`, a full-image handler keeps a copy of the old
image before overwriting it. The updater stores no images for rollback (the
older `NEEDS_ROLLBACK_IMAGE` marker / `needsRollbackImage` are no longer used).
Whether a component can be rolled back at all comes from `capabilities`
(`"rollback": "full" | "before_apply_only" | "none"`).

## Example: `get_version.sh` for MCUboot over SMP

```sh
#!/bin/sh
# Prints the version of the image running in slot 0 (illustrative: adapt
# the tool, port and output parsing to your setup).
set -eu
smpmgr --port /dev/ttyNRF91 --timeout 5 image state-read 2>/dev/null \
    | awk '/slot=0/ { for (i = 1; i <= NF; i++) if ($i ~ /^version=/) { sub("version=", "", $i); print $i } }'
```

## The health check script

This is not part of a handler, but it uses the same mechanism: configured as
`"health_check": "/etc/nexrev/health_check"`, run as `/bin/sh <script>`, exit 0 =
healthy. It gets `NEXREV_RELEASE_ID`, `NEXREV_COMPONENTS` (space separated)
and `NEXREV_PROP_*`. Each attempt is limited by `timeouts.health_check`
(default 60 s). See `examples/health_check.sh`.

## Real handlers

### `nx_fw_a55`: A55 rootfs, A/B slots (`step_handlers/nx_fw_a55/`)

Installs the signed `.swu` of the image into the inactive slot through
`nx-fw-update` (meta-cargt-nexrev, `recipes-cargt/nx-fw-update`); see the
header of `handler.sh` (the single script for all steps) for what each step does to the U-Boot environment.

```json
{ "component": "a55_rootfs", "version": "<version in the .swu's sw-description>",
  "firmware": { "url": ".../fota/current/firmware/a55_rootfs/<version>/nexus-rootfs-<version>.swu", ... },
  "stepHandler": { "name": "nx_fw_a55",
                   "url": ".../fota/current/step_handlers/nx_fw_a55/1.0.0/nx_fw_a55.sh", ... },
  "rebootRequired": true, ... }
```

The image installs the same script as `/usr/lib/nexrev/step_handlers/nx_fw_a55/handler.sh`,
which answers `get_version` before an update; publish it on the server as
`step_handlers/nx_fw_a55/<version>/nx_fw_a55.sh`.

* `version` must equal the `.swu`'s sw-description version (the image's
  `SW_VER_STRING`, shown in `/etc/sw-versions` once it runs): `install` refuses
  the image otherwise, since after the reboot a different version would look
  like a bootloader fallback.
* Contract v2: `capabilities` (full rollback, `check`, progress, install
  2400 s / stall 600 s, the lock-waiting steps 900 s), `check` (tools, A/B boot,
  `.swu` header), exit codes 65 (image rejected), 70 (tool missing / not A/B),
  75 (nx-fw-update busy or its lock held longer than `NX_A55_BUSY_WAIT`, 600 s),
  `PHASE wait-lock` + `HEARTBEAT` every 10 s while waiting.
* Set `"timeouts": { "install": 2400 }` or more: a delta `.swu` makes
  `nx-fw-update download` index the running slot (~10 min on the i.MX93) before
  SWUpdate writes the new one. Delta images also need `NX_FW_DELTA_SOURCE_A55`
  in `/etc/default/nx-fw-update`.
* `nx-boot-commit` commits a slot that boots healthy on its own, possibly before
  the updater's health check. `rollback` still works then: it selects the old
  slot (untouched since the update started) for the next boot.
* Don't drop `a55_*.swu` files into `/data/firmware` on a device managed by the
  updater: `nx-fw-update` would install them itself, bypassing the signed manifest.

### `nx_fw_nrf91`: nRF9160 Serial Modem application (`step_handlers/nx_fw_nrf91/`)

Delivered **from the server only** (`fota/current/step_handlers/nx_fw_nrf91/<version>/nx_fw_nrf91.sh`);
`step_handlers/nx_fw_nrf91/handler.sh` here is its source, not installed by the recipe.
Updates the Click over its AT UART with the DFU kit (`nx-modem-dfu.sh`).

* **Irreversible once applied** (MCUboot downgrade prevention):
  `capabilities` says `"rollback": "before_apply_only"`, so it is applied last;
  `rollback` after a completed apply exits 80.
* `apply` exits 75 if the Click doesn't answer **before** the transfer (retried,
  nothing sent), 76 if the transfer fails (rolled back), 65 if MCUboot kept the
  old image. `PHASE upload` / `verify` and a `HEARTBEAT` every 15 s while the
  DFU tool runs (stall limit 240 s).
* `get_version` stops the cellular stack for a few seconds: the updater never
  runs it during a download (versions to update come from the recorded files).
