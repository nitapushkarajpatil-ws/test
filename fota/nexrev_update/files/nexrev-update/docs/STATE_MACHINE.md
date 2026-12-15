# Update state machine

`nexrev_update` updates the components of a release **all-or-nothing**: either
every component on the update list ends up on its new version and is committed,
or every one of them is returned to the version it had before. Any failure,
power loss, crash or failed boot in between is recovered by `--boot-check` on
the next boot. The one unavoidable exception -- a component that can't be
rolled back once applied (nRF91 app) -- is applied **last**, see [SM-5b].

Every failure is **classified** (below, "Failures and retries"), and only the
class decides what happens: retry the step, undo and try the release again
later, undo and give up on the release, or stop and wait for a human.

Code: `src/updater.cpp` (transitions are marked `[SM-n]`, matching the sections
below), `inc/state.hpp` (the state file).

## Overview

```
                  (no state file = IDLE)
                           |
        nexrev_update      |  [SM-1] pre-flight: nothing on the device changes
                           v
                       STAGING  ------ failure ------+
                           |  install every component |
                           v                          |
                      ACTIVATING ----- failure -------+
                           |  apply every component   |
              +------------+-------------+            |
   a rebootRequired        |             | otherwise  |
   component               v             v            |
                   AWAITING_REBOOT   AWAITING_COMMIT --+-- health check fails /
                           |              ^      |    |   an MCU reverted /
                 reboot +  |              |      |    |   --rollback
              --boot-check +--------------+      |    |
                 (new rootfs booted)             |    v
                           |                     | ROLLING_BACK --- a rollback ---> RECOVERY_FAILED
         old rootfs came up (bootloader fell     |    |              step failed       (manual
         back) -------------------------------------->|                                 --rollback)
                                                 |    v
                        health check passes /    |  IDLE  (last_update.json: rolled_back)
                        --commit                 v
                              irreversible components staged?
                                 yes |                \ no
                                     v                 |
                       ACTIVATING_IRREVERSIBLE [SM-5b] |   failure -> ROLLING_BACK: reversible ones
                         apply, verify, health check   |   rolled back, irreversible kept ->
                                     |                 |   RECOVERY_FAILED (PARTIAL_IRREVERSIBLE)
                                     v                 v
                                            COMMITTING  (forward only)
                                                 |
                                                 v
                                               IDLE   (last_update.json: committed)
```

## The state file

`<state_dir>/state.json` (default `/var/lib/nexrev/state.json`) exists only
while an update is in progress. It must be on a **persistent data partition**,
not on the rootfs: after an A/B rootfs switch, the other rootfs must still see it.

It is rewritten atomically (`.tmp` + fsync + rename) **before every handler
step** (write-ahead) and after it. `current.step` / `current.component` name the
step that was about to run, so after a power cut the boot check knows which
step may have half-run.

```json
{
  "format": 1,
  "phase": "ACTIVATING",
  "releaseId": "nexrev-fleet-2026.11.0",
  "sequence": 42,
  "manifestSha256": "...",
  "startedAt": "2026-11-22T10:00:00Z",
  "updatedAt": "2026-11-22T10:01:12Z",
  "reason": "",
  "bootCheckAttempts": 0,
  "current": { "component": "nrf91_modem", "step": "apply", "attempt": 2 },
  "lastFailure": { "class": "TRANSIENT", "code": "HANDLER_TEMPFAIL", "component": "nrf91_modem",
                   "step": "apply", "attempt": 1, "message": "...", "time": "..." },
  "timings": [ { "component": "nrf91_app", "step": "install", "attempt": 1, "startedAt": "...",
                 "endedAt": "...", "durationS": 2.1, "exitCode": 0, "result": "ok" } ],
  "otherComponents": { "a55_rootfs": "up to date 0.3.7" },
  "components": [
    { "component": "nrf91_app", "stepHandler": "mcuboot_swap",
      "handlerScript": "/var/lib/nexrev/handler_scripts/mcuboot_swap/<sha256>.sh",
      "fromVersion": "v2.2.7-9-gold0000", "toVersion": "v2.2.8-14-gabc1234",
      "status": "activated", "file": "/var/lib/nexrev/downloads/tricard-app-....hex",
      "sha256": "...", "sizeBytes": 1750856, "rebootRequired": false,
      "bootedNew": false, "lastError": "",
      "handlerUrl": "...", "handlerSizeBytes": 6867, "handlerSha256": "...",
      "capabilities": "{...}", "irreversible": false, "keptNew": false }
  ]
}
```

`handlerScript` is present only when the manifest supplied the step handler: the
verified script every step of this component runs (see HANDLERS.md).

Per-component `status`: `pending` -> `staged` -> `activated` -> `committed`,
or `aborted` / `rolled_back`. A failed step **leaves the status unchanged** and
sets `lastError`, so retrying simply repeats that step.

`format` is only bumped for incompatible changes. After a failed rootfs update
the **old** updater (on the old rootfs) reads what the new one wrote: new fields
are optional, and ACTIVATING_IRREVERSIBLE is only ever left through
ROLLING_BACK / RECOVERY_FAILED, which old updaters know.

`current.attempt` survives a power loss: a step retried after a reboot
continues counting. `lastFailure` is the failure record (FC-1); it is also
copied to `last_update.json` and shown by `--status`.

## Phases

### [SM-1] Pre-flight (no state file yet)
Nothing on the device changes; stopping anywhere leaves it untouched.
1. Refuse if an update is already in progress (exit 4).
2. Download `manifest.json` (+ `manifest.json.sig`), verify the Ed25519
   signature, validate the manifest.
3. Drop components whose `compatibility` doesn't match the device props.
4. Read each remaining component's installed version from
   `<state_dir>/installed.json` (no handler runs). Components whose
   version differs from the manifest, or has none recorded (first update), form
   the update list. An empty list means "nothing to do" (exit 0).
5. Check that every handler has its scripts.
6. Download the step handler scripts the manifest supplies (verified), and ask
   every handler for its `capabilities`.
7. Order: reversible components first (manifest order), then reversible
   `rebootRequired` ones, then **irreversible** ones (handler `capabilities`
   `"rollback": "before_apply_only"`/`"none"`, or `"irreversible_components"`).
8. Check free space (images, a staged copy each, handler scripts, step logs),
   then download every image (verified images kept from an earlier attempt are
   reused; a partial download resumes) and verify size and sha256.
9. Run every handler's `check` step (if it has one): nothing staged yet.
10. Write `state.json` in `STAGING`, with every `*_version` file recorded in
   `recordedVersions` (written back at commit, see [SM-6]).

A pre-flight failure touches nothing; its class decides (TRANSIENT: try again
later with backoff; RELEASE_FATAL: release marked failed).

### [SM-2] STAGING
`install.sh` for every component: images go into place, **nothing is
activated**. Failure -> ROLLING_BACK (in practice `abort.sh` for those staged).

### [SM-3] ACTIVATING
`apply.sh` for every **reversible** component, in order. Failure -> ROLLING_BACK.
Afterwards every non-`rebootRequired` component must report its new version via
`get_version`, or the update is rolled back (`VERIFY_FAILED`).

### [SM-4] AWAITING_REBOOT
At least one `rebootRequired` component (the A55 rootfs) was applied: it takes
effect on the next boot. Nothing else happens until the device reboots.
`--commit` is refused; `--rollback` is allowed (switches the slot back).

### [SM-5] AWAITING_COMMIT
Every component runs its new version, **uncommitted**.
* With `"health_check"` configured: the health check runs (right away, or
  after a reboot by the update service), retried every
  `health_check_interval_s` for up to `health_check_timeout_s`. Pass -> COMMITTING.
  Fail -> ROLLING_BACK.
* Without: waits for a manual `--commit` or `--rollback`.

Before committing, every component's `get_version` is checked again. If one no
longer reports its new version (an MCU reset, and MCUboot reverted it), the set
is mixed -> ROLLING_BACK.

With irreversible components staged, a passed health check (or a manual
`--commit`) leads to [SM-5b] instead of COMMITTING.

**Pause for the user (R4).** After the reboot of an update, the boot check reads
`<state_dir>/user_input`. `enabled` (or `continue`) pauses the update: the file
is set to `waiting`, and `state.json` stays in AWAITING_COMMIT with
`"userPaused": true` (a flag, not a phase of its own, so the updater of the
other rootfs slot can still read the state after a bootloader fallback). The
service checks the file every second: `continue` / `enabled` go on, `disabled`
goes on without further pauses this session, after `user_input_timeout_s`
(3600) it goes on by itself -- never a rollback. A manual `--commit` also ends
the pause.

**Abort (R13).** `<state_dir>/abort` is checked between steps, between retry
attempts, during backoff waits, during the pause and while AWAITING_REBOOT /
AWAITING_COMMIT. The running step finishes, then ROLLING_BACK with
`ABORTED_BY_USER`: everything that can be rolled back is (an applied
irreversible component stays, as for any failure). The summary says `ABORTED`,
the flag is deleted, and the release is remembered as not to be retried
automatically (without counting for the circuit breaker) until the manifest
changes or `--retry`.

### [SM-5b] ACTIVATING_IRREVERSIBLE -- the point of no return
Every reversible component is applied, (rebooted,) verified and healthy. Only
now `apply` runs for the irreversible components (nRF91 app: MCUboot downgrade
prevention), then `get_version` verifies them and the health check runs again.
All good -> COMMITTING.

A failure before this phase undoes everything cleanly -- the irreversible
component was never applied. A failure in or after it (decision D2, "roll
back the rest"): ROLLING_BACK undoes the reversible components; an
irreversible component whose `apply` completed is **kept on its new version**
(`keptNew`, its `_version` file is updated), and the update ends in
RECOVERY_FAILED with code `PARTIAL_IRREVERSIBLE`, naming what is new and what
is old. A manual `--rollback` then acknowledges it and ends the update. (If its
`apply` failed, its `rollback` runs: exit 0 = nothing changed, clean; exit 80 =
kept.)

### [SM-6] COMMITTING
`commit.sh` for every component not yet committed. **Forward only**: once one
component is committed it can't be rolled back, so an interrupted or failed
commit is *completed* (retry `--commit`, or the next `--boot-check`), never
undone. After the last commit:
* `installed.json` gets the release's `releaseId` (each component's version was
  already written when it was verified; a rolled-back one is written back)
* the `===== OTA SUMMARY =====` is logged (also after a rollback, an abort, a
  rejection, a pre-flight failure)
* `last_update.json` is written (`committed`)
* `state.json` and `downloads/` are removed -> IDLE

### [SM-7] ROLLING_BACK
All components in **reverse** order:

| component status | action |
|---|---|
| irreversible and `activated` | nothing: kept on its new version (`keptNew`, [SM-5b]) |
| `activated` (or `apply`/`rollback` was in progress) | `rollback.sh` (the handler restores its own backup) |
| `staged` (or `install`/`abort` was in progress) | `abort.sh` (failure only logged: a staged image is not active) |
| `pending`, `aborted`, `rolled_back` | nothing |

All succeed -> `last_update.json` (`rolled_back`), state removed -> IDLE, exit 1.
What happens to the release depends on the class of the failure that caused
the rollback: TRANSIENT (including a power loss) -> **not** marked failed, the
verified downloads stay in `downloads/` and the service tries again later;
RELEASE_FATAL -> marked failed in `releases.json`; the verified downloads stay
too, so a `--retry` of the same release reuses them (after the same size +
sha256 check) instead of downloading them again.
If the rolled-back rootfs was already running (`bootedNew`), a reboot is needed
to get back to the old one. In an automatic run (boot check / update service)
the configured `reboot_command` runs; otherwise a message says so.
Any rollback step fails -> RECOVERY_FAILED.

### [SM-8] RECOVERY_FAILED
The device may run a mix of old and new versions. Nothing is retried
automatically (no boot loops). See `--status`, fix the cause, then run
`--rollback` (retries the components still not rolled back). Exit 3.

### [SM-9] Boot check (`--boot-check`, every boot)
Started by `nexrev-boot-check.service` early in boot, before the services that
use the MCUs. It never needs to know *why* the device rebooted, only which phase
the update is in:

| phase at boot | meaning | action |
|---|---|---|
| no state file | normal boot | exit 0 at once, no output |
| `STAGING`, `ACTIVATING`, `ACTIVATING_IRREVERSIBLE` | interrupted (power loss, crash, watchdog) | ROLLING_BACK as TRANSIENT `INTERRUPTED_POWER_LOSS` (downloads kept, tried again); the 4th time for the same manifest RELEASE_FATAL `INTERRUPTED_REPEATEDLY` |
| `ROLLING_BACK` | an interrupted rollback | continue ROLLING_BACK |
| `AWAITING_REBOOT` | the planned reboot after a rootfs update | `get_version` of each `rebootRequired` component: new version -> `bootedNew`, AWAITING_COMMIT (and the checks below); old version -> the bootloader fell back -> ROLLING_BACK |
| `AWAITING_COMMIT` | waiting for health check or manual commit | every component still on its new version? yes: wait (the update service takes over); no: ROLLING_BACK |
| `COMMITTING` | an interrupted commit | continue COMMITTING |
| `RECOVERY_FAILED` | | report, exit 3, touch nothing |

`bootCheckAttempts` counts boot checks for the same update. After
`boot_check_max_attempts` (default 3), for example a rollback that keeps crashing
the device, it gives up into RECOVERY_FAILED (`RECOVERY_LOOP`) instead of looping.
An unreadable `state.json` is DEVICE_FATAL `STATE_CORRUPT`: nothing is done
automatically, the file is kept as evidence.

## Failures and retries

### Classes

| class | meaning | what happens |
|---|---|---|
| **TRANSIENT** | the environment failed (network, busy target, timeout of a retry-safe step); the release may still succeed | the step is retried **in place** with backoff; when its attempts are used up the release is undone **without** marking it failed, downloads are kept, and the service tries it again later (release backoff) |
| **RELEASE_FATAL** | this release can never succeed on this device | undone, marked failed (by manifest sha256), not retried until a new manifest or `--retry` |
| **DEVICE_FATAL** | the device may be in a mixed or unknown state | RECOVERY_FAILED: no automatic action at all; a human continues |

Every failure produces a **failure record** `{class, code, component, step,
attempt, message, time}`: logged, kept in `state.json`, copied to
`last_update.json` (and `releases.json` for failed releases), shown by
`--status` and in `/run/nexrev/status.json`. Code paths never decide "retry
or not" themselves -- the class does (`src/failure.cpp`).

### Classification

| situation | class | code |
|---|---|---|
| DNS, connect, TLS, connection reset / interrupted | TRANSIENT | `NET_DNS`, `NET_CONNECT`, `NET_TLS`, `NET_TIMEOUT`, `NET_INTERRUPTED` |
| HTTP 408, 429, 500, 502, 503, 504 | TRANSIENT | `HTTP_<code>` |
| HTTP 404 for the manifest | TRANSIENT (always: the server may be mid-publish) | `MANIFEST_NOT_FOUND` |
| HTTP 404 for a firmware / handler file | TRANSIENT inside the publish window, then RELEASE_FATAL | `FILE_NOT_FOUND` |
| no data for `download_stall_timeout_s` | TRANSIENT (the download resumes) | `DOWNLOAD_STALLED` |
| size / sha256 mismatch of a downloaded file | publish window, then RELEASE_FATAL | `SIZE_MISMATCH`, `HASH_MISMATCH` |
| manifest invalid / signature invalid | publish window, then RELEASE_FATAL | `MANIFEST_INVALID`, `SIGNATURE_INVALID` |
| manifest `sequence` lower than accepted | refused (nothing to undo) | `SEQUENCE_REPLAY` |
| not enough space / write error | TRANSIENT | `NO_SPACE` |
| handler exit 75 / 69 / 76 | TRANSIENT (76 from `apply`: RELEASE_FATAL) | `HANDLER_TEMPFAIL`, `HANDLER_UNAVAILABLE`, `HANDLER_PROTOCOL` |
| handler exit 65 | RELEASE_FATAL | `HANDLER_IMAGE_REJECTED` |
| handler exit 64 / 70 / 126 / 127, script missing | RELEASE_FATAL | `HANDLER_BUG` |
| handler exit 80 from `rollback` | DEVICE_FATAL | `ROLLBACK_IMPOSSIBLE` |
| `get_version` timeout / stall | TRANSIENT | `VERSION_TIMEOUT` |
| `install` / `abort` / `commit` / `check` / `rollback` timeout or stall | TRANSIENT | `STEP_TIMEOUT` / `STEP_STALLED` |
| `apply` timeout or stall | RELEASE_FATAL (state unknown: roll back) | `STEP_TIMEOUT` / `STEP_STALLED` |
| downloaded handler changed on disk | TRANSIENT (downloaded again, never run) | `HANDLER_CHANGED` |
| `rollback` still failing after its retries | DEVICE_FATAL | `ROLLBACK_FAILED` |
| `get_version` doesn't report the target after `apply` | RELEASE_FATAL | `VERIFY_FAILED` |
| new rootfs didn't boot (bootloader fell back) | RELEASE_FATAL | `BOOT_FAILED` |
| health check fails for `health_check_timeout_s` | RELEASE_FATAL | `HEALTH_FAILED` |
| irreversible component applied, then a failure | DEVICE_FATAL | `PARTIAL_IRREVERSIBLE` |
| power loss / crash while touching the device | TRANSIENT; the 4th time for one manifest RELEASE_FATAL | `INTERRUPTED_POWER_LOSS`, `INTERRUPTED_REPEATEDLY` |
| `state.json` unreadable | DEVICE_FATAL | `STATE_CORRUPT` |
| boot check gave up | DEVICE_FATAL | `RECOVERY_LOOP` |
| service stopped (SIGTERM) | not a release failure: the step finishes, rollback, not marked failed | `INTERRUPTED` |
| `--rollback` by hand | RELEASE_FATAL (a human decided) | `MANUAL_ROLLBACK` |
| anything else (e.g. handler exit 1) | RELEASE_FATAL, logged so it can be classified | `UNCLASSIFIED` |

### Step retries (in place)

A TRANSIENT failure of a retry-safe operation is repeated without undoing
anything: downloads, `get_version`, `check`, `install`, `abort`, `commit`,
`rollback` (handlers make them idempotent), and `apply` **only** if the handler
exited 75 (it promises the target was not changed). Attempt *n* waits
`min(cap_s, base_s * 2^(n-2))` +/- 20 %: 5 s, 10 s, 20 s ... (`"retry"`
in the config). `max_attempts` (4) per step, `max_attempts_per_step` to
change it for one step. Each retry is logged: `[retry] nrf91_app apply:
attempt 2/4 after 10s: HANDLER_TEMPFAIL`.

### Release retries (service)

When a release ends TRANSIENT (pre-flight, or undone after the step retries),
the service tries the **same** manifest again after `interval * 2^(k-1)`
(k = consecutive TRANSIENT failures), at most `release_retry_cap_s` (1 h),
+/- 20 %, each time with a fresh (unconditional) download of the manifest, so a
corrected manifest is picked up. A new manifest resets k. The same backoff
applies when the manifest itself can't be fetched.

### Publish window

`HASH_MISMATCH`, `SIZE_MISMATCH`, `FILE_NOT_FOUND`, `MANIFEST_INVALID` and
`SIGNATURE_INVALID` are TRANSIENT for `publish_window_s` (30 min) after the
manifest (its sha256) was first seen, and RELEASE_FATAL afterwards: a manifest
and its files may be published in separate commits, and GitHub raw caches for
5 minutes, so a device can briefly see a new manifest with old files.

### Circuit breaker

`circuit_breaker_releases` (3) releases in a row that end RELEASE_FATAL (or
DEVICE_FATAL) **after the device was touched** pause the service: `PAUSED` in
`--status`, no automatic update until `nexrev_update --resume` (or `--retry`,
which also forgets the failed releases). A committed release resets the count.
No retries ever run while PAUSED or RECOVERY_FAILED.

## Service mode (`--daemon`)

The update service drives the same state machine; it adds only the decision
*when* to start an update and *who* moves a waiting one on:

| situation at a check | what the service does |
|---|---|
| no update in progress | conditional GET of the manifest; unchanged: nothing. Changed: [SM-1] with it |
| `AWAITING_REBOOT` | `reboot_policy`: `immediate` runs `reboot_command` (once per service run); `never` waits |
| `AWAITING_COMMIT` | health check -> [SM-6] or [SM-7]; manual mode: waits for `--commit` / `--rollback` |
| `STAGING` / `ACTIVATING` / `ACTIVATING_IRREVERSIBLE` / `ROLLING_BACK` / `COMMITTING` | a run died without the boot check noticing: recover like [SM-9] |
| a TRANSIENT failure before | the same manifest again after the release backoff ("Failures and retries") |
| PAUSED (circuit breaker) | nothing until `--resume` / `--retry` |
| `RECOVERY_FAILED` | report once, touch nothing |

`releases.json` (next to `state.json`) holds what must survive restarts:

| field | meaning |
|---|---|
| `highestSequence` | highest manifest `sequence` accepted; lower ones are refused (replay / downgrade protection). Recorded when a release is finished: nothing to do, committed, or rolled back. |
| `failed[]` | manifests (sha256, releaseId, sequence, time, reason, code) that ended RELEASE_FATAL or DEVICE_FATAL (also in pre-flight), including a manual `--rollback`. The service never retries them; `--retry` clears the list. TRANSIENT failures (and stopping the service) are not recorded. |
| `seen{}` | when each manifest sha256 was first seen: the start of its publish window |
| `interrupted{}` | per manifest: updates cut short by a power loss / crash |
| `consecutiveFatal`, `paused` | circuit breaker |

## Hardware assumption: i.MX93 reboot vs. MCU resets
An update that includes the A55 rootfs keeps the nRF components **activated but
uncommitted across the i.MX93 reboot**. If rebooting the i.MX93 also resets
the nRF91/nRF52 (shared reset line, power cycle), MCUboot reverts their
unconfirmed images during that reboot. The boot check then sees mixed versions
and rolls the whole release back, so such a release can never succeed.
Either keep the MCUs running across an i.MX93 reboot, or release the rootfs
separately from MCU images on that hardware.

## Files under the state directory

| path | content | lifetime |
|---|---|---|
| `state.json` | update in progress | while updating |
| `releases.json` | highest accepted `sequence`, failed releases (see "Service mode") | kept |
| `last_update.json` | result of the last update (`committed` / `rolled_back` / `recovery_failed` / `partial_irreversible`), versions, reason, failure record, every step with its duration | kept |
| `update.log` (`.1`) | every run, including handler output and boot checks; rotated at 1 MiB | kept |
| `manifest.json(.sig)` | last verified manifest (used by `--status`) | kept |
| `downloads/` | verified images of the update in progress (and `.part` + `.part.etag` of an interrupted download) | kept after a failed attempt (TRANSIENT or RELEASE_FATAL) and reused only if size + sha256 still match; removed after a commit, or when the next download plan does not need them |
| `logs/<releaseId>/` | per-step logs `<component>.<step>.<attempt>.log` (HANDLERS.md) | last 5 releases, max 20 MiB |
| `installed.json` | releaseId + installed version per component (R5) | kept |
| `poll_interval`, `user_input`, `abort` | written by the user (README.md, "Update service") | `abort` deleted once handled |
| `handlers/<handler>/` | scratch space of each handler (`NEXREV_STATE_DIR`) | kept |
| `lock` | one operation at a time (holder pid + command inside) | kept |
| `daemon.lock` | one update service (holder pid + command inside) | kept |

Outside the state directory: `/run/nexrev/status.json` (tmpfs), the live
status -- see README.md ("Watching an update").
