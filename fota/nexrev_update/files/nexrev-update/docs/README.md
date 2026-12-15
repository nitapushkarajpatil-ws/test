# nexrev_update

Updater for the Nexus V2 i.MX93 (A55 rootfs) and the MCUs around it (nRF9160
application and modem, nRF52 coprocessor, ...). It reads a **signed release
manifest**, works out which components this device needs, and updates them
**all-or-nothing**: if any step fails, every component goes back to its
previous version. Power loss and failed boots are recovered on the next boot.

It normally runs as a **service** (`nexrev-update.service`) that checks the
release channel every minute and updates the device by itself when a new
release applies to it. The same binary also does one-shot runs by hand.

* [STATE_MACHINE.md](STATE_MACHINE.md): phases, recovery, files on the device
* [HANDLERS.md](HANDLERS.md): the step handler script contract (v2: exit codes, progress, capabilities)

## How an update works

1. Download `manifest.json` and `manifest.json.sig`; verify the Ed25519 signature.
2. Read the device props (`hw_model`, `hw_rev`, ...) and skip components whose
   `compatibility` doesn't match.
3. Read each remaining component's installed version from
   `/etc/nexrev/props/<component>_version`. The ones that differ from the
   manifest, or have no version recorded (first update), form the update list.
4. Download every file and check its size and sha256, ask each handler for its
   `capabilities` and run its `check` step. Only then is the device touched.
5. `install` all, `apply` all reversible ones (the rootfs last, effective on next boot).
6. Health check (automatic) or a person (`--commit`); then `apply` the
   irreversible ones (nRF91 app), verify, health check again; then `commit` all.

Failures are classified (TRANSIENT / RELEASE_FATAL / DEVICE_FATAL) and
retried or not accordingly; every step is logged line by line, timed, and
stopped if it hangs. See [STATE_MACHINE.md](STATE_MACHINE.md) ("Failures and
retries") and [HANDLERS.md](HANDLERS.md).

## Build

Dependencies: CMake 3.16+, a C++17 compiler, libcurl, OpenSSL libcrypto 1.1.1+.

```sh
# production: the release public key(s) are built in (required)
cmake -S cpp -B cpp/build -DCMAKE_BUILD_TYPE=Release -DNEXREV_MANIFEST_PUBKEYS="keys/release.pub"
cmake --build cpp/build

# debug build for development boards
cmake -S cpp -B cpp/build-debug -DNEXREV_DEBUG_BUILD=ON
cmake --build cpp/build-debug
cpp/examples/devtest.sh            # end-to-end test with fake handlers
```

On macOS add `-DOPENSSL_ROOT_DIR=$(brew --prefix openssl@3)`. For Yocto, add
`curl openssl` to `DEPENDS` and use the CMake cache variables below.

| CMake variable | default | |
|---|---|---|
| `NEXREV_DEBUG_BUILD` | `OFF` | debug build (see below) |
| `NEXREV_MANIFEST_PUBKEYS` | | `;`-separated PEM public keys built in; required unless debug |
| `NEXREV_CONFIG_PATH` | `/etc/nexrev/nexrev_update.json` | default config file |
| `NEXREV_HANDLER_DIR` | `/usr/lib/nexrev/step_handlers` | step handlers |
| `NEXREV_STATE_DIR` | `/var/lib/nexrev` | state, logs, downloads: **persistent data partition** |
| `NEXREV_PROPS_DIR` | production `/proc/device-tree/chosen/nexrev`, debug `/etc/nexrev/props` | device props |
| `NEXREV_PUBKEY_FILE` | `/etc/nexrev/manifest_pubkey.pem` | debug build: key file |

### Production vs. debug build

| | production (default) | debug (`-DNEXREV_DEBUG_BUILD=ON`) |
|---|---|---|
| device props | `/proc/device-tree/chosen/nexrev` (set by U-Boot) | `/etc/nexrev/props`, editable; `--prop key=value` per run |
| handler / state / props dirs | fixed in the binary | may be set in the config (`handler_dir`, `state_dir`, `props_dir`) |
| manifest signature | always required | `"require_signature": false` allowed (prints a warning) |
| public key | built in | key file `manifest_pubkey` (plus any built-in) |

The build type is printed by `--status` and at the start of every run.

## Device props

One file per prop; the file name is the key, the content is the value. Trailing
whitespace and NUL bytes are ignored, so device tree properties work as they are.

```sh
# development board (debug build): survives reboots, edit at any time
mkdir -p /etc/nexrev/props
echo nexrev_tri_card_full > /etc/nexrev/props/hw_model
echo 2                    > /etc/nexrev/props/hw_rev
echo true                 > /etc/nexrev/props/has_coprocessor
```

Production: U-Boot adds the same properties under `/chosen/nexrev` in the device
tree (from EEPROM/OTP). Matching rules: [device_props.hpp](../inc/device_props.hpp).

## Update service

```
nexrev_update --daemon [--jitter SECONDS]
```

Started by `nexrev-update.service`; options come from `/etc/default/nexrev-update`
(`NEXREV_UPDATE_ARGS="--jitter 0"`).

Files the user / operator writes, in the state directory (`/data/nexrev/` on the
board, shared by both A/B rootfs slots):

| file | meaning |
|---|---|
| `poll_interval` | seconds between manifest checks, 10..900, or `-1` = **updates paused** (no manifest checks; an update already running still finishes). Anything else is rejected with a warning and the current value kept (at start: the config's `poll_interval_s`). Missing: `poll_interval_s` (60). Watched: a change is applied and the manifest checked right away (after the update in progress, if any). `--interval` is no longer used (ignored with a warning). |
| `check_now` | exists = check the manifest now (within 1 s), also while paused; the manifest is evaluated even if unchanged. Deleted when picked up; ignored (and deleted) during an update. |
| `user_input` | after the reboot of an update: `enabled` -> the updater writes `waiting` and pauses; `continue` / `enabled` -> go on (the next reboot pauses again); `disabled` -> go on, no more pauses this session; missing / empty = `disabled`. At most `user_input_timeout_s` (3600), then it goes on by itself. Nothing is rolled back by the time limit. |
| `props/` | debug builds: the device props (`hw_model`, `hw_rev`, `has_coprocessor`), one file each. Created from `/etc/nexrev/props` the first time; on `/data`, so an A55 slot change keeps them. The service notices a change and evaluates the manifest again. |
| `abort` | exists = abort: the running step finishes, everything done so far that can be rolled back is rolled back, the summary is logged with result `ABORTED`, the flag is deleted. The release is then not retried until the manifest changes (or `--retry`). Set while idle: deleted with a log line. |

Logging (R2/R7/R12, wording D27 from the demo runbook):
- each evaluated manifest: `Manifest fetched: <id>, sequence N (previous: <installed id>, sequence M)`;
  a new one on the server: `Manifest change detected: <old> → <new>`;
- per component: `[c] applicable`, `[c] selected: X → Y`, `[c] skipped: already at X`,
  `[c] skipped: disabled in the manifest`, `[c] skipped: hw_model mismatch (device=…, release needs … or …)`
  (same form for `hw_rev` / `has_coprocessor`); nothing to do for a release already installed:
  `manifest seq N = installed seq N: no action`;
- `OTA: <from> → <to>`, a `[<component>] <from> → <to>` line per component, an
  `[OTA-STEP] <component> | <step> | <result> (<duration>)` line per step
  (download, verify, check, install, apply, verify_version, health_check, commit, rollback, abort);
- `[OTA-STATE] DOWNLOADED / INSTALLING / INSTALLED / REBOOT_PENDING / COMMITTED / ROLLING_BACK / ROLLED_BACK`
  as each is reached (log names only; `state.json` keeps its phases); a service started with an update in
  progress logs `resuming at state=<name>`;
- downloads: `resuming download at offset N of M bytes (HTTP Range request)`,
  `artifact cached, SHA ok — skipping download: <file>`;
- an `===== OTA SUMMARY =====` block at the end of every session (committed, rolled back, aborted,
  rejected, failed in pre-flight).

A release with nothing to install for this device (every applicable component already at its
version) is recorded in `installed.json` with its sequence; `last_update.json` keeps the last
release seen (`lastSeen`) whatever came of it.

Every check:
1. **Conditional GET** of the channel's `manifest.json` (`If-None-Match` /
   `If-Modified-Since`). "Not modified" means nothing else happens: no output, no flash writes.
2. Changed: fetch `manifest.json.sig` and verify it, refuse a **lower
   `sequence`** than already accepted, and skip a manifest that was **rolled back
   before** (see below).
3. Check compatibility and versions; if anything is out of date, do the normal
   all-or-nothing update. The health check and commit run inside the service.
4. An update already in progress is moved on instead:
   * `AWAITING_REBOOT`: apply `reboot_policy`. `immediate` (default) runs
     `reboot_command` right away; `never` waits for a manual reboot.
   * `AWAITING_COMMIT`: run the health check, then commit or roll back. In manual
     mode (no `health_check`) it waits for `--commit` / `--rollback`.
   * an interrupted run: finish or undo it, like `--boot-check`.

**Failed releases.** A release that ended RELEASE_FATAL (image rejected, health
check failed, a wrong hash beyond the publish window, ...) is recorded (by
manifest sha256) in `releases.json` and **never retried automatically**: publish
a new manifest, or run `nexrev_update --retry` to clear the mark. TRANSIENT
failures (server unreachable, busy target, interrupted download, power loss
during an update) are **not** marked: the service tries the same release
again with growing waits (interval, 2x, 4x ... at most 1 h), reusing what it
already downloaded. Three failed releases in a row pause the service
(circuit breaker) until `--resume`.

**Jitter** adds a random +/- spread to every wait, plus a random delay before
the first check after start, so devices that power up together don't all hit
the server at the same second. Keep it at 0 for a few development boards; use it
for a fleet.

**Interval:** 60 s is fine for development. For a fleet on GitHub raw use
900-3600 s: raw files are cached for about 5 minutes anyway, and GitHub
rate-limits per IP address, which matters for many devices behind one NAT.

The service holds the lock only while it works, so `--status`, `--commit`,
`--rollback` and `--retry` can be run at any time. On SIGTERM it finishes the
running step, rolls back an update in progress (not counted as a failed
release), and exits.

## Watching an update

| how | what |
|---|---|
| `nexrev_update --follow` | live, over SSH / serial: the pipeline, the status line and the output of the running step, until the update ends |
| `nexrev_update --status` | live status (step, attempt, elapsed, limits, last output, step log), update state, failure record, release history, last update with every step's duration, recorded versions with their time. `--live` also asks the handlers (`get_version`) |
| `systemctl status nexrev-update` | one line, e.g. `nrf91_app apply 63% upload (01:14)` (`Type=notify`) |
| `journalctl -u nexrev-update` | everything; handler lines as `[nrf91_app apply#2] ...`, filterable by `NEXREV_COMPONENT=` / `NEXREV_STEP=` |
| `/run/nexrev/status.json` | the live status as JSON (tmpfs), replaced atomically at most once a second |
| `/data/nexrev/logs/<releaseId>/<component>.<step>.<attempt>.log` | everything one step printed, with timestamps, environment, limits, exit / signal and duration |

The **pipeline** line is printed before every step and at every change:

```
[pipeline] release nexrev-fleet-2026.11.10 (seq 17) | phase STAGING
[pipeline] a55_rootfs 0.3.6->0.3.7 (INSTALLING #1) => nrf91_app v2.0.1->v2.0.2 (DOWNLOADED, applied last)
```

Component states, in order: `WAITING`, `DOWNLOADING n%`, `DOWNLOADED`,
`CHECKING`, `INSTALLING #n`, `STAGED`, `APPLYING #n`, `APPLIED`
(`reboot pending`), `BOOTED`, `VERIFYING #n`, `COMMITTING #n`, `COMMITTED`;
on the way back `ROLLBACK #n`, `ROLLED BACK`, `ABORTED`, `KEPT NEW`
(irreversible). Components not in the update are listed as `up to date` /
`not applicable`. `#n` is the attempt.

## Single instance

Two `flock()` locks in the state directory make sure nothing runs twice:

| lock | held by | effect |
|---|---|---|
| `daemon.lock` | the update service, for its whole lifetime | a second `--daemon` exits at once: `the nexrev_update service is already running (pid N: ...)`, exit 4 |
| `lock` | every command, and the service during each check / update | a second operation exits at once: `another nexrev_update is busy (pid N: ...)`, exit 4 |

So there is at most one service, and at most one process driving the handlers.
`--status` never waits: while busy it shows the stored state and skips the live
`get_version` queries. Between checks the service holds only `daemon.lock`, so
`--commit`, `--rollback`, `--retry` work while it is idle.

Each lock file contains the pid and command line of its holder, for those messages.
`flock()` locks are released by the kernel however the process ends (exit, crash,
`kill -9`, power loss), so a lock is never left behind. That's why this uses
`flock()` and not a PID file or a POSIX named semaphore, which survive a crash and
need guesswork to detect as stale. Handler scripts don't inherit the locks
(`O_CLOEXEC`), so a process a script leaves behind can't block the updater.

## Commands

```
nexrev_update --daemon [--jitter S]       the update service (nexrev-update.service)
nexrev_update [--url URL | --local DIR]   one update now (URL default: config "url")
nexrev_update --commit                    commit an update awaiting commit (manual mode)
nexrev_update --rollback                  undo the update in progress (debug builds only)
nexrev_update --versions                  installed versions + releaseId (installed.json)
nexrev_update --boot-check                every boot (nexrev-boot-check.service)
nexrev_update --health-check              health check + commit by hand (the service does it itself)
nexrev_update --retry                     forget failed releases (and end a circuit-breaker pause)
nexrev_update --resume                    end a circuit-breaker pause only
nexrev_update --status [--live]           live status, update state, failure, history, versions
nexrev_update --follow                    watch the running update live (pipeline + handler output)
nexrev_update --run-step COMP STEP [ARGS] [--force]
                                          one handler step exactly as during an update
nexrev_update --check-manifest DIR|URL [--min-sequence N]
                                          publish check before pushing a server tree
common: --config PATH, --debug-handlers; debug build: --prop KEY=VALUE
```

A one-shot run refuses a lower `sequence` too, but does try a release marked
failed (a person asked for it).

`--url` takes the manifest URL (`.../manifest.json`) or its directory;
`.sig` is fetched from the same place. `--local DIR` uses
`DIR/manifest.json`, `DIR/manifest.json.sig` and the image files in `DIR`, named
after the last part of their URL. This is useful for USB sticks and testing.

| exit code | meaning |
|---|---|
| 0 | done, nothing to do, or waiting for reboot / commit |
| 1 | update failed and was rolled back cleanly (device on its previous versions) |
| 2 | bad command line |
| 3 | recovery failed (device may be mixed, see `--status`) or commit incomplete |
| 4 | busy: another run in progress, or the command doesn't fit the current phase |

## Config: `/etc/nexrev/nexrev_update.json`

Example: [examples/nexrev_update.json](../examples/nexrev_update.json).

| key | default | |
|---|---|---|
| `url` | | manifest URL or directory (`http://` or `https://`) |
| `ca_bundle` | system store | CA file for HTTPS (the device clock must be correct) |
| `health_check` | empty = manual mode | health check script; set = commit/rollback automatically |
| `health_check_timeout_s` | 300 | keep retrying the health check this long |
| `health_check_interval_s` | 15 | pause between attempts |
| `boot_check_max_attempts` | 3 | boot checks per update before giving up (RECOVERY_FAILED) |
| `reboot_command` | empty | how the device reboots, e.g. `systemctl reboot`: used by the service for `reboot_policy` `immediate`, and after an automatic rollback that needs a reboot |
| `reboot_policy` | `immediate` | service, `AWAITING_REBOOT`: `immediate` = reboot right away, `never` = wait for a manual reboot |
| `poll_interval_s` | 60 | service: seconds between checks when `<state_dir>/poll_interval` is missing |
| `user_input_timeout_s` | 3600 | longest pause for `user_input` after a reboot, then the update goes on |
| `hold_after_download_s` | 0 | debug builds only: wait this long after every file is verified, before installing (`[OTA-STATE] DOWNLOADED ... installing in N s`) |
| `poll_jitter_s` | 0 | service: random +/- seconds per check (`--jitter` wins) |
| `timeouts` | see HANDLERS.md | total limit per step, seconds (wins over the handler's `capabilities`) |
| `stall_timeouts` | see HANDLERS.md | max seconds per step without output / progress |
| `kill_grace_s` | 15 | SIGTERM -> SIGKILL when a step hits a limit |
| `download_stall_timeout_s` | 30 | a download with no data this long is interrupted (and resumed) |
| `retry` | `{"base_s": 5, "cap_s": 120, "max_attempts": 4, "release_retry_cap_s": 3600, "publish_window_s": 1800, "circuit_breaker_releases": 3}` | see STATE_MACHINE.md ("Failures and retries"); also `"max_attempts_per_step": {"install": 6}` |
| `irreversible_components` | `[]` | components that can't be rolled back once applied (e.g. `["nrf91_app"]`): applied last. Handlers can declare it themselves (`capabilities`) |
| `step_logs` | `{"keep_releases": 5, "max_total_mib": 20}` | per-step log files |
| `debug_handlers` | false | `NEXREV_DEBUG=1` for handlers |
| debug build only: `props_dir`, `handler_dir`, `state_dir`, `run_dir`, `require_signature`, `manifest_pubkey` | | ignored (with a warning) by production builds |
| debug build only: `allow_manifest_replay` | false | accept a lower `sequence` and evaluate failed manifests again, so any `manifest_<releaseId>.json` copied to `manifest.json` is applied (the dev config sets it). Production: never. |
| `verify_sha256` | removed | the sha256 of every download is always checked; the key is ignored with a warning |
| debug build only: `skip_components`, `skip_verify_components` | `[]` | development switches: leave components out / trust `apply` without `get_version` and `commit` |

## Manifest

```json
{
  "release": {
    "releaseId": "nexrev-fleet-2026.11.0",
    "sequence": 42,
    "releaseDate": "2026-11-01",
    "notes": "Q4 security rollup + schedule override fixes",
    "components": [
      {
        "component": "nrf91_app",
        "provider": "nexrev",
        "name": "tricard-app",
        "version": "v2.2.8-14-gabc1234",
        "compatibility": [
          { "hw_model": "nexrev_tri_card_full", "hw_rev": "2" },
          { "hw_model": "nexrev_tri_card_mini", "hw_rev": "1" }
        ],
        "firmware": {
          "url": "https://fw.example.com/fota/current/firmware/nrf91_app/v2.2.8-14-gabc1234/tricard-app-v2.2.8-14-gabc1234.hex",
          "sha256": "<64 hex characters>",
          "sizeBytes": 1750856
        },
        "stepHandler": { "name": "mcuboot_swap" }
      },
      {
        "component": "a55_rootfs",
        "version": "0.3.3",
        "compatibility": [ { "hw_model": "nexrev_tri_card_full" } ],
        "firmware": {
          "url": "https://fw.example.com/fota/current/firmware/a55_rootfs/0.3.3/nexus-rootfs-0.3.3.swu",
          "sha256": "<64 hex characters>",
          "sizeBytes": 3175936
        },
        "stepHandler": {
          "name": "nx_fw_a55",
          "url": "https://fw.example.com/fota/current/step_handlers/nx_fw_a55/1.0.0/nx_fw_a55.sh",
          "sha256": "<64 hex characters>",
          "sizeBytes": 9688
        },
        "rebootRequired": true
      }
    ]
  }
}
```

* Required: `releaseId`, `sequence` (whole number >= 1, **raise it with every
  publish**: devices refuse a lower one than they have accepted, so an old,
  validly signed manifest can't be replayed to downgrade them); per component `component`, `version`,
  `compatibility` (non-empty), `firmware.url`, `firmware.sha256` (a real 64-hex
  hash, no placeholders), `firmware.sizeBytes` (exact), `stepHandler.name`.
* `stepHandler.url` / `.sha256` / `.sizeBytes` (all three or none): the handler
  is downloaded from the server as one script, only when the component is
  updated, and runs every step of that update. Without them the handler
  installed in the image (`/usr/lib/nexrev/step_handlers/<name>/`) is used.
  See [HANDLERS.md](HANDLERS.md#step-handlers-from-the-server).
  (`stepHandler.needsRollbackImage` of older manifests is ignored.)
* `rebootRequired: true` means the component is applied last and takes effect on
  the next i.MX93 boot.
* A manifest may list any subset of components; only the listed ones are considered.
* Component order is the apply order (`rebootRequired` ones moved last);
  rollback runs in reverse.

### Server layout: channels and immutable releases

Devices poll **one fixed URL per channel**; the version is inside the file, never
in the name they poll:

```
fota/
├── current/                                     <- devices poll current/manifest.json
│   ├── manifest.json  (+ .sig)
│   ├── firmware/<component>/<version>/<image>
│   │       e.g. firmware/a55_rootfs/0.3.3/nexus-rootfs-0.3.3.swu
│   └── step_handlers/<handler>/<handler version>/<handler>.sh
│           e.g. step_handlers/nx_fw_a55/1.0.0/nx_fw_a55.sh
└── releases/<releaseId>/                        <- immutable archive, same layout
    ├── manifest.json  (+ .sig)
    ├── firmware/<component>/<version>/<image>
    └── step_handlers/<handler>/<handler version>/<handler>.sh
```

* Firmware and step handlers live in **versioned folders** and are never
  overwritten: a new image or handler version gets a new folder. A device in
  the middle of an update (or rolling back after a reboot) keeps finding the
  exact files its manifest named, even after `current/manifest.json` changed.
* The manifest's URLs point into `current/`. Archive every release into
  `releases/<releaseId>/` with the same layout (a copy of what `current/`
  served for it).
* **Publish** = add the new `firmware/` and `step_handlers/` files to
  `current/` first, then `manifest.json.sig`, then `manifest.json`; if a device
  still catches the two out of sync, it just retries shortly after.
* **Fleet rollback** = publish a manifest listing the older versions with a
  *higher* `sequence`; devices install whatever differs.

### Signing

```sh
cpp/tools/sign_manifest.sh genkey release.key release.pub   # once; keep release.key secret
cpp/tools/sign_manifest.sh sign release.key manifest.json   # -> manifest.json.sig
```

Publish both files side by side, for example in a GitHub repo:
`https://raw.githubusercontent.com/<org>/<repo>/main/fota/current/manifest.json(.sig)`.
Any edit after signing (even whitespace) invalidates the signature. To rotate
keys, ship a rootfs with both keys built in
(`-DNEXREV_MANIFEST_PUBKEYS="old.pub;new.pub"`) before signing with the new one.

## Installed versions

The updater keeps the installed versions in `<state_dir>/installed.json`
(`/data/nexrev/installed.json`, shared by both A/B rootfs slots):

```json
{ "releaseId": "nexrev-fleet-2026.12.5",
  "components": { "a55_rootfs": "0.3.8", "m33_fw": "1.0.3", "nrf91_app": "v2.0.2" },
  "updatedAt": "2026-12-04T10:15:00Z" }
```

* **Deciding what to update** uses only this file, never a handler: a component
  is updated when its entry differs from the manifest's `version`.
* **No entry = first update** of that component: it is updated whatever is running.
* **Written when verified**: a component's entry changes as soon as its new version
  is verified on the device (`get_version` after `apply`; for a rebootRequired
  component after the reboot), and goes back to the old version if it is rolled
  back. `releaseId` changes only when the whole release is committed.
* **View it**: `nexrev_update --versions` (also in `--status`).
* **Telemetry**: `reportInstalledVersions()` / `reportOtaResult()` in
  `src/telemetry.cpp` are called but empty (to be connected).
* **Migration**: if `installed.json` is missing, the older
  `<versions_dir>/<component>_version` files (`/etc/nexrev/props`) are imported once.
* The handler's `get_version` still **verifies** an update in progress: after
  `apply`, after the reboot into a new rootfs (bootloader fallback) and before
  the commit (an MCU that reverted on its own).

## Installing on the device

| file | where |
|---|---|
| `nexrev_update` | `/usr/sbin/` |
| config | `/etc/nexrev/nexrev_update.json` |
| health check | `/etc/nexrev/health_check` (if used) |
| step handlers | `/usr/lib/nexrev/step_handlers/<handler>/` |
| systemd units | `systemd/nexrev-boot-check.service`, `systemd/nexrev-update.service` (enable both) |
| service options | `/etc/default/nexrev-update` (example: `examples/nexrev-update.default`) |
| state | `/data/nexrev/` (`NEXREV_STATE_DIR` in the recipe) on the persistent data partition: `installed.json`, the user files `poll_interval` / `user_input` / `abort`; `handler_scripts/<handler>/` holds step handlers downloaded from the server. Backups for rollback are kept by the handlers themselves |

Add your services that use the nRF91/nRF52 with
`After=nexrev-boot-check.service`, so they never start in the middle of a recovery.
