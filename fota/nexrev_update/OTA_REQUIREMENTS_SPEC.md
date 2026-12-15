# OTA Updater: Requirements R1–R13 (agreed spec)

Status: **agreed, not implemented yet**. Written on 2026-12-04, from the
requirements list R1–R13 and the decisions made while discussing it. This file
describes *what to build*. Nothing in the code has been changed yet.

Base: `nexrev-update` source as of commit `5d4c87d` (copied from
`purushs-linux-machine:~/cargt-nexrev/sources/meta-cargt-nexrev/recipes-cargt/nexrev-update`).
It already contains the robustness work in `ROBUSTNESS_SPEC.md`, and this spec
builds on top of it.

Board facts used below:
- **Rootfs:** `/` (including `/etc`) is A55 rootfs slot A or B, so it is replaced
  by an A55 update.
- **Shared partition:** `/data` (`/dev/mmcblk0p6`) is shared by both slots.
- **State dir:** the updater's state dir is already `/data/nexrev` (`NEXREV_STATE_DIR` in the recipe).
- **Current versions:** the board runs A55 `0.3.8`, M33 `1.0.3`, nRF91 `v2.0.2`
  (= `manifest.json` sequence 23, releaseId `nexrev-fleet-2026.12.5`).

---

## Decisions at a glance

| # | Topic | Decision |
|---|---|---|
| D1 | `rollbackAllowed` | **Dropped.** Not read from the manifest. Whether a component can be rolled back comes from its step handler's `capabilities` (`"rollback": "full"` / `"before_apply_only"` / `"none"`). |
| D2 | Failure handling | **Whole release.** If any component fails, every component of the release that can be undone is undone. The existing logic stays. |
| D3 | nRF91 | Still applied **last**. Not undone once applied (MCUboot downgrade prevention). `rollbackAllowed` for nRF91: not applicable (D1). |
| D4 | `needsRollbackImage` | **Removed** (manifest field, handler flag, `<state>/rollback/`, `store_rollback_images`, `check_rollback_image`). Each handler owns its backup. |
| D5 | `--rollback` | **Debug builds only.** Production has no manual rollback path. |
| D6 | Failure after reboot | **Kept as is.** Boot-check fallback and health-check failure still roll back the release. |
| D7 | R1 manifest replay | **Debug builds only:** a config switch ignores the sequence check and the failed-manifest memory. Production keeps both. |
| D8 | User files location | `/data/nexrev/` (interval, `user_input`, `abort`, installed versions). `/etc/nexrev/` keeps image defaults only. |
| D9 | SHA-256 of firmware files | **Always checked**, debug and production. `verify_sha256` config key removed. |
| D10 | Compatibility | Per-component skip stays. If **no** component is compatible: `REJECTED: not compatible with this device`. Properties: `hw_model`, `hw_rev`, `has_coprocessor`. |
| D11 | Reboot + user input | `reboot_policy` unchanged. After the reboot, pause per `user_input`. **Maximum pause 1 h**, then **continue** (no rollback). |
| D12 | Poll interval | `/data/nexrev/poll_interval`, watched. `--interval` **removed**, `--jitter` kept. |
| D13 | Step logging | Real step names, prefix `[OTA-STEP]`. |
| D14 | Abort | Finish the **current step**, then roll back. |
| D15 | Installed versions | A component is written **when it verifies**, and written back on rollback. `releaseId` is written at commit. |
| D16 | R8 test pair | Existing releases `nexrev-fleet-2026.12.4` (M33 1.0.2) → `nexrev-fleet-2026.12.5` (M33 1.0.3). |
| D17–D29 | V2 FOTA demo runbook | See [Demo runbook changes](#demo-runbook-changes-d17d29) at the end. These **supersede** parts of R2, R3 and R5. |

---

## R1. Manifest versions on the server

- **What the device reads:** only `fota/current/manifest.json` (and its `.sig`). Nothing changes here.
- **Older and test manifests:** they sit next to it as `manifest_<releaseId>.json`, and the
  device never reads them. To activate one, copy it to `manifest.json`.
- **Debug builds** (D7): new config key `"allow_manifest_replay"`.
  - It is `true` in the dev config (`files/dev/nexrev_update.json`), and its default is `false`.
  - When `true`, the updater:
    - does **not** refuse a manifest whose `sequence` is lower than the highest accepted
      one, and logs `sequence N < highest M: accepted ("allow_manifest_replay", debug build)`;
    - does **not** skip a manifest that failed before (the failed-manifest memory is ignored).
  - The signature isn't an issue: the dev config has `"require_signature": false`.
- **Production builds:** the key is refused, like the other debug-only keys, and
  `SEQUENCE_REPLAY` and the failed-manifest memory stay as they are.
- **Server layout** for R8 and R9 (files the device never fetches):
  ```
  fota/current/manifest.json                            active
  fota/current/manifest_nexrev-fleet-2026.12.4.json     M33 1.0.2
  fota/current/manifest_nexrev-fleet-2026.12.5.json     M33 1.0.3
  fota/current/manifest_neg_hw_model.json
  fota/current/manifest_neg_hw_rev.json
  fota/current/manifest_neg_has_coprocessor.json
  ```

## R2. Logging the version comparison

> Wording superseded by D27 (runbook log lines); the events logged are unchanged.

- **First check after start:** logs once:
  ```
  Device release: <device releaseId or "(none recorded)">, server release: <server releaseId> (sequence N)
  ```
  The device releaseId comes from `installed.json` (R5).
- **Later polls:**
  - nothing is logged while the manifest is unchanged (same sha256, or HTTP 304);
  - when it changes: `Manifest change detected: <old releaseId> → <new releaseId>`.
    If the releaseId is unchanged but the content changed, the line shows the
    sequence too: `<id> (seq 22) → <id> (seq 23)`.
- **During an update:**
  - header `OTA: <from releaseId> → <to releaseId>`;
  - before each component: `[<component>] <from version> → <to version>`;
  - unchanged components: `[<component>] <version>: no change, skipped`.
- **Existing pipeline lines** (`a (STATE) => b (STATE)`) are kept.

## R3. Poll interval

> Superseded in part: `-1` pauses checks (D17); invalid values are rejected, not clamped (D21).

- **File:** `/data/nexrev/poll_interval`. It contains a number of seconds (whitespace and
  a trailing newline are ignored).
- **Default:** when the file is missing, the interval is `poll_interval_s` from
  `/etc/nexrev/nexrev_update.json`, which defaults to 60.
- **Validation:**
  - **Limits:** minimum 10 s, maximum 900 s.
  - **Out of range:** the value is clamped to the nearest limit and a warning is logged:
    `poll_interval 5 out of range 10..900: using 10`.
  - **Not a number:** the interval falls back to 60 s and a warning is logged:
    `poll_interval "abc" is not a number: using 60`.
- **Watching:**
  - **Check:** the service checks the file's mtime, size and content once a second while idle.
  - **On change:** it logs `poll interval: 60 → 300 s`, applies the new value and checks the manifest **right away**.
  - **Deleting the file:** this is a change, and the interval goes back to the default.
  - **During an update:** the change is noted and applied when the update ends. It doesn't interrupt the update.
- **Command line:**
  - **`--interval`:** removed (from `main.cpp` and the usage text). `/etc/default/nexrev-update` drops it.
  - **`--jitter S`:** kept, with default 0.
- **Interaction with backoff:** the backoff after a failed release (`interval × 2^(k−1)`, capped at 1 h)
  uses the current interval.

## R4. Reboot and user confirmation

- **`reboot_policy`:** unchanged (`immediate` reboots with `reboot_command`, `never` waits
  for a manual reboot). All reboot-required components of a release are applied, then
  there is **one** reboot. Today that is A55 only.
- **After the reboot:**
  - **Boot check:** the updater runs the existing boot check (right slot, right version).
  - **Pause decision:** it then reads `/data/nexrev/user_input`:

  | Value in file | Action |
  |---|---|
  | missing or empty | treated as `disabled`: continue |
  | `enabled` | write `waiting`, pause |
  | `waiting` | stay paused |
  | user writes `enabled` or `continue` | resume; the next reboot in this session pauses again |
  | user writes `disabled` | resume; no more pauses in this session |
  | `disabled` | continue without pausing |
  | anything else | warning, treated as `waiting` |

- **While paused:**
  - **What happens:** the session state is saved (phase `AWAITING_USER`, start time); the
    pipeline, `--status` and `/run/nexrev/status.json` show `waiting for user_input (NN min left)`;
    the file is checked once a second.
  - **Time limit:** at most **1 h**, set by config `user_input_timeout_s` (default 3600). Then the updater logs
    `user_input: no answer after 60 min: continuing` and **continues**. It does not roll back.
  - **"Continue"** means: verify, health check, commit, then the irreversible component (nRF91).
  - **A power cycle during the pause:** if the bootloader falls back to the old slot, the existing boot check
    treats it as a failed boot (D6). If not, the pause continues with the time already used counted.
  - **Abort during the pause** (R13): it is honoured, and switching A55 back means another reboot
    (`reboot_policy`).
- **"Session":** one OTA run, from its start to its R12 summary. The `disabled`
  choice lasts only for that session. The file itself is not reset by the updater,
  except `enabled` → `waiting`.

## R5. Installed versions on the device

- **File:** `/data/nexrev/installed.json`. It replaces `/etc/nexrev/props/<component>_version`.
  ```json
  { "releaseId": "nexrev-fleet-2026.12.5",
    "components": { "a55_rootfs": "0.3.8", "m33_fw": "1.0.3", "nrf91_app": "v2.0.2" },
    "updatedAt": "2026-12-04T10:15:00Z" }
  ```
  - **How it is written:** atomically and durably (`write_file_atomic`).
- **Updates (D15):**
  - **When verified:** a component is written as soon as it verifies on the device:
    - the handler's `get_version` returns the target after `apply`;
    - for reboot-required components, after the reboot.
  - **On rollback:** a rolled-back component is written back to its old version.
  - **`releaseId`:** written only when the whole release is committed.
- **Migration:**
  - **When:** on first start, if `installed.json` is missing.
  - **What:** the existing `<versions_dir>/<component>_version` files are imported.
  - **`releaseId`:** taken from `last_update.json` if it exists, otherwise `(unknown)`.
- **Compatibility props:** they stay in `/etc/nexrev/props/` (hardware facts that ship with the image).
- **Viewing:**
  - **New command:** `nexrev_update --versions` prints the list (no lock needed).
  - **Existing command:** `--status` also shows it.
- **Telemetry hook:**
  - **What:** `void reportInstalledVersions(const InstalledVersions&)`, an empty stub in a
    new `telemetry.cpp`.
  - **When it is called:** every time the file changes.

## R6. Automatic rollback

- **No `rollbackAllowed` (D1).** Rollback ability comes from the handler's
  `capabilities.rollback`:

  | Component | Handler | `rollback` | Backup |
  |---|---|---|---|
  | `a55_rootfs` | `nx_fw_a55` | `full` until commit | A/B slots: the old slot is left untouched |
  | `m33_fw` | `nx_fw_m33` | `full` until commit | `apply` keeps `/data/firmware/m33/previous.elf` |
  | `nrf91_app` | `nx_fw_nrf91` | `before_apply_only` | none possible (MCUboot downgrade prevention) |

- **Backups** are made by the handlers (D4): M33 during `apply`, A55 through its slots.
  The updater's own rollback-image mechanism is removed. Free space is not checked
  for backups.
- **On failure (D2):**
  - **What is undone:** the existing logic undoes every component of the release that can be
    undone. That means reversible components that were applied, and staged-but-not-applied
    components (aborted).
  - **nRF91:** applied last, so it is applied only when everything else has succeeded. If something
    fails after it, it stays on the new version, with `RECOVERY_FAILED PARTIAL_IRREVERSIBLE` as today.
  - **R5:** updated to match (rolled-back components are written back).
- **After the reboot (D6):** unchanged. A failed boot or failed health check rolls back
  the release.
- **Manual rollback (D5):** `--rollback` exists only in debug builds. Production builds
  reject it as an unknown option and the usage text doesn't list it.

## R7. Logging each step-handler step

- **Format:** one line per step at its end, with the fixed prefix `[OTA-STEP]` (D13):
  ```
  [OTA-STEP] <component> | <step> | <result> (<duration>)[ <class> <code>][ attempt n/N]
  ```
  Examples:
  ```
  [OTA-STEP] m33_fw | download | OK (3.1 s)
  [OTA-STEP] m33_fw | verify | OK sha256 (0.2 s)
  [OTA-STEP] m33_fw | apply | OK (4.2 s)
  [OTA-STEP] a55_rootfs | download | FAILED (12.0 s) TRANSIENT NETWORK attempt 2/4
  ```
- **Steps (real names):**

  | Step | Who runs it |
  |---|---|
  | `download` | updater |
  | `verify` | updater: size + sha256 |
  | `check` | handler |
  | `install` | handler |
  | `apply` | handler |
  | `verify_version` | updater: `get_version` == target |
  | `health_check` | updater |
  | `commit` | handler |
  | `rollback`, `abort` | handler, when they run |

- **Where:** the journal and stdout.
- **Not affected:** pipeline lines, handler output lines and `--follow` keep their current format.

## R8. M33-only update test

- **Manifests:** the two existing releases (D16), copied from git history to
  `fota/current/`:

  | File | releaseId | seq | A55 | nRF91 | M33 |
  |---|---|---|---|---|---|
  | `manifest_nexrev-fleet-2026.12.4.json` | `nexrev-fleet-2026.12.4` | 22 | 0.3.8 | v2.0.2 | **1.0.2** |
  | `manifest_nexrev-fleet-2026.12.5.json` | `nexrev-fleet-2026.12.5` | 23 | 0.3.8 | v2.0.2 | **1.0.3** |

- **Procedure** (debug build, `allow_manifest_replay: true`):
  1. **Start point:** copy `manifest_nexrev-fleet-2026.12.4.json` to `manifest.json`.
     The board goes M33 1.0.3 → 1.0.2. M33 has no downgrade protection.
  2. **Test:** copy `manifest_nexrev-fleet-2026.12.5.json` to `manifest.json`.
- **Done when**, for step 2:
  - the log shows `OTA: nexrev-fleet-2026.12.4 → nexrev-fleet-2026.12.5`;
  - it shows `[m33_fw] 1.0.2 → 1.0.3`;
  - it shows `[a55_rootfs] 0.3.8: no change, skipped` and `[nrf91_app] v2.0.2: no change, skipped`;
  - only M33's steps run (`[OTA-STEP] m33_fw | …`), with no reboot;
  - `installed.json` shows M33 1.0.3 and releaseId `nexrev-fleet-2026.12.5`;
  - the R12 summary says M33 `updated` and the others `skipped`.

## R9. Negative compatibility tests

- **Compatibility properties** (D10): `hw_model`, `hw_rev`, `has_coprocessor` (files in
  `/etc/nexrev/props/`). The board has `nexrev_tri_card_full`, `2`, `true`.
- **Behaviour:**
  - **Per component:** a component that doesn't match is skipped, logged with the field, the
    expected and the actual value (as today: `hw_model must be "x", device has "y"`).
  - **No component matches:** the updater logs
    `REJECTED: not compatible with this device` and the R12 summary. Nothing is
    downloaded or installed. `installed.json` is unchanged, and so is the device.
  - **Outcome:** it is recorded like "nothing to do": the same manifest is not evaluated again until it changes.
- **Test manifests:** each is a copy of sequence 23, with every component's compatibility changed
  on one field only:

  | File | Change in every component |
  |---|---|
  | `manifest_neg_hw_model.json` | `"hw_model": "nexrev_tri_card_neg"` |
  | `manifest_neg_hw_rev.json` | `"hw_model": "nexrev_tri_card_full", "hw_rev": "99"` |
  | `manifest_neg_has_coprocessor.json` | `"hw_model": "nexrev_tri_card_full", "has_coprocessor": "false"` |

- **Done when**, for each file:
  - the log names the field with its expected and actual value;
  - the log shows `REJECTED`;
  - nothing is downloaded or installed, and `installed.json` and the device are unchanged.

## R10. Power loss after download

- **Behaviour:** largely in place today (downloads kept in `/data/nexrev/downloads`, `file_matches`
  before downloading). With D9 the checksum is always checked:
  - **After a restart:** each kept firmware file is checked against `sizeBytes` + `sha256`
    from the manifest.
    - **Match:** logs `<file> already present and verified: not downloaded again`, and the
      session continues from the next step.
    - **No match:** the file is deleted and that component is downloaded again (`[OTA-STEP]
      <comp> | verify | FAILED SHA256 MISMATCH: downloading again`).
  - **Interrupted session after download** (staged or applied): the existing
    interrupted-update recovery rolls it back, then the release is retried and the kept
    files are re-verified as above.
- **Done when:**
  - **Power cut after the download:** the restart logs "already present and verified" and doesn't
    download that file again.
  - **Corrupted file:** after a byte of the kept file is corrupted, the restart downloads it again.

## R11. Power loss during download, resuming with Range

- **Server check:** done 2026-12-04. GitHub raw
  (`raw.githubusercontent.com`) answers a Range request with **HTTP 206** and an `ETag`.
- **Existing implementation**, kept:
  - **Partial file:** `<file>.part` + `<file>.part.etag`.
  - **Resume request:** `Range: bytes=<size>-` + `If-Range: <etag>`.
- **Responses:**
  - **206:** continues from the saved byte offset. Logs `resuming at N bytes (Range request)`.
  - **200** (server ignored the Range, or the ETag changed): the partial file is thrown away and
    the download starts over. **Logged** as `server sent the whole file (HTTP 200):
    partial download discarded, starting over`. Check that this line exists, and add it if it is missing.
  - **416:** the part is discarded and the download starts over (as today).
- **The finished file:** always checked against size + sha256 (D9). On a mismatch it is deleted and
  downloaded again (retry limits as in `ROBUSTNESS_SPEC.md`).
- **Done when:**
  - **Interrupted large download** (e.g. the A55 image, by killing the service or cutting the
    network): the next run logs a 206 resume and the finished file verifies.
  - **Server returns 200** (fault injection in `examples/test_http_server.py`): the log line
    above appears and the file verifies.

## R12. Summary at the end

At the end of **every** OTA session (committed, failed/rolled back, aborted, rejected
by R9), the updater logs:
```
===== OTA SUMMARY =====
release : nexrev-fleet-2026.12.4 → nexrev-fleet-2026.12.5
result  : COMMITTED | ROLLED BACK | ABORTED | REJECTED | RECOVERY FAILED (<code>)
component    from     to       result
a55_rootfs   0.3.8    0.3.8    skipped
nrf91_app    v2.0.2   v2.0.2   skipped
m33_fw       1.0.2    1.0.3    updated
installed: a55_rootfs 0.3.8, m33_fw 1.0.3, nrf91_app v2.0.2 (releaseId nexrev-fleet-2026.12.5)
duration: 1 min 12 s
=======================
```
- **Per-component results:**
  - `updated`
  - `skipped` (no change, or not compatible: reason shown)
  - `failed`
  - `rolled back`
  - `aborted` (staged, never applied)
  - `updated (irreversible)` (nRF91 kept after a later failure)
- **Telemetry hook:** `void reportOtaResult(const OtaResult&)`, an empty stub in `telemetry.cpp`,
  called with the same data.
- **Replaces** the existing timing summary at the end. Timings move into the per-step
  `[OTA-STEP]` lines.

## R13. Abort switch

- **No interruption by manifest changes:** a manifest change during an update doesn't interrupt it.
  This is already the case (the updater holds a lock), and it stays so.
- **Flag file:** `/data/nexrev/abort`. Its existence is the flag, so its content is ignored.
- **When it is checked:**
  - between steps;
  - between retry attempts;
  - every second during the R4 pause;
  - during backoff waits.
- **When it is set (D14):**
  1. The **current step finishes**. It is not killed.
  2. Everything already done in this session that can be rolled back is rolled back.
     This is the same path as a failure (D2), with failure code `ABORTED_BY_USER`:
     - staged components are aborted;
     - applied reversible components are rolled back;
     - A55 after the reboot is switched back to the old slot (that needs a reboot per
       `reboot_policy`, and the summary is logged after that reboot);
     - an applied nRF91 stays, and is reported as `updated (irreversible)`.
  3. Logs `OTA ABORTED by user (/data/nexrev/abort)` + the R12 summary (result `ABORTED`).
  4. Deletes the flag.
  5. Returns to normal manifest checks.
- **The aborted manifest:**
  - **Not marked failed:** it is not marked failed and it is not retried automatically.
  - **Next attempt:** the service waits for a manifest change (the same as "nothing to do"). `--retry` or a
    new manifest starts it again.
- **A flag set while idle:** it is deleted with a log line (`abort flag set while idle: cleared`).

---

## Removed / changed interfaces (summary)

| Item | Change |
|---|---|
| Manifest `stepHandler.needsRollbackImage`, handler `NEEDS_ROLLBACK_IMAGE`, `<state>/rollback/` | removed (D4) |
| Config `verify_sha256` | removed: sha256 always checked (D9) |
| Config `versions_dir`, files `/etc/nexrev/props/<comp>_version` | replaced by `/data/nexrev/installed.json` (R5) |
| CLI `--interval` | removed (R3) |
| CLI `--rollback` | debug builds only (D5) |
| CLI `--versions` | new (R5) |
| Config `allow_manifest_replay` | new, debug only (R1) |
| Config `user_input_timeout_s` | new, default 3600 (R4) |
| Files `/data/nexrev/{poll_interval,user_input,abort,installed.json}` | new |
| `telemetry.cpp`: `reportInstalledVersions()`, `reportOtaResult()` | new empty stubs |
| `/etc/default/nexrev-update` | `NEXREV_UPDATE_ARGS="--jitter 0"` |

Docs to update with the code: `docs/README.md`, `docs/STATE_MACHINE.md` (new
phase `AWAITING_USER`, abort path), `docs/HANDLERS.md` (no rollback image), and
`examples/devtest.sh` (tests for R2–R13).

---

## Demo runbook changes (D17–D29)

Agreed on 2026-12-04 while reviewing *V2 FOTA Demo Plan — Draft for Team Review*
(Purush, 2026-12-02). Anything needing Azure IoT Hub / the device twin is **out of
scope**; the twin's role is played by `nexrev_update --versions`,
`/data/nexrev/last_update.json` and the log.

| # | Topic | Decision |
|---|---|---|
| D17 | "No updates" | `poll_interval` = **`-1`** pauses manifest checks. |
| D18 | Check now | New trigger file `/data/nexrev/check_now`. Works **while paused**. |
| D19 | Installed sequence | `installed.json` records `sequence` with `releaseId`. |
| D20 | Disabling a component | Manifest component field `"enabled": false`. |
| D21 | Invalid interval | **Rejected**, old value kept (replaces R3's clamping). |
| D22 | Device props (debug) | Default `/data/nexrev/props`, seeded from `/etc/nexrev/props`. |
| D23 | Nothing-to-do release | Recorded as installed; "seen" recorded separately. |
| D24 | Re-evaluation | `check_now` and a props change re-evaluate an unchanged manifest. |
| D25 | Scene 7 window | Debug-only `hold_after_download_s`. |
| D26 | `--versions` | Components the current release doesn't manage get a note. |
| D27 | Log wording | Runbook wording, plus `[OTA-STATE]` lines. |
| D28 | Demo tooling | `tools/make_manifest.py`, `demo/demo.sh` (guided, waits for input), `demo/throttle.sh` (run separately). |
| D29 | Not changed | `user_input` pause (R4) and abort (R13): demo prep removes the files; offered as optional scenes. |

### D17. `poll_interval -1`: updates paused
- **Effect:** no manifest is fetched while the file holds `-1`.
- **Logs:**
  - when the pause starts, and at service start: `updates paused (poll_interval -1): no manifest checks until it changes`;
  - when it ends: `updates resumed: poll interval 30 s, checking now`, and a check runs immediately.
- **A running update** (staging, waiting for reboot or commit, after-reboot checks) is **not** affected and finishes. Only new checks stop. R13's abort is the way to stop an update.
- **Persistence:** the file is in `/data`, so the pause survives a reboot.
- **Visibility:** `--status` and the live status show `checks: PAUSED (poll_interval -1)`.

### D18. `/data/nexrev/check_now`
- **Pickup:** the daemon notices the file within 1 s, logs `check_now: checking the manifest now`, deletes it, and runs one check.
- **Re-evaluation:** the check always re-evaluates the manifest (D24): no `If-None-Match`, and the "already evaluated" shortcut is skipped.
- **While paused (D17):** works as a one-off check; the pause stays.
- **During a running update:** ignored and deleted: `check_now ignored: an update is in progress (<phase>)`.

### D19. Installed sequence
- **What is stored:** `installed.json` gets `"sequence"`, written together with `releaseId` at commit (and for D23).
- **Existing devices:** if `installed.json` has no sequence but its `releaseId` matches the cached last manifest (`<state>/manifest.json`), the sequence is taken from it. Otherwise it is unknown until the next commit.
- **Shown in:** `--versions`, the summary and the log lines in D27.

### D20. `"enabled": false`
- **Field:** optional, on each component, true or false (anything else rejects the manifest), default `true`.
- **Effect of `false`:** the component is skipped **before** the compatibility check (`[c] skipped: disabled in the manifest`). Nothing is downloaded for it, not its firmware and not its step handler. The summary shows `skipped (disabled in manifest)`.
- **Validation:** the rest of the block is still validated.
- **No compatibility shim:** nothing is deployed yet, so no `_full1` / `_mini1` workaround is kept.

### D21. Invalid poll_interval: rejected
- **Valid values:** `-1`, or an integer from 10 to 900.
- **Anything else:** the value is rejected and the previous interval kept: `poll_interval '1' rejected (allowed 10..900 or -1): keeping 30 s`. That covers not a number, `0`, negatives other than −1, and out of range.
- **Warning:** logged once per distinct bad content.
- **At service start with an invalid file:** the config default (`poll_interval_s`) is used.

### D22. Device props in `/data` (debug builds)
- **Default:** in debug builds `props_dir` defaults to `/data/nexrev/props`.
- **Seeding:** if that directory doesn't exist, it is created from `/etc/nexrev/props`, logged as `device props copied from /etc/nexrev/props to /data/nexrev/props`.
- **Why:** an A55 slot change no longer resets `hw_model`.
- **Visibility:** the startup line and `--status` show the props directory.
- **Production:** unchanged (U-Boot device tree).

### D23. Recording releases with nothing to install
- **Nothing to do** (at least one component applies, and every applicable one already matches): `releaseId` and `sequence` are written to `installed.json`, logged as `release <id> (seq N) recorded: nothing to install, every applicable component already matches`.
- **REJECTED** (no component applies): not recorded as installed.
- **Always:** `last_update.json` gets `"lastSeen": {"releaseId", "sequence", "result", "at"}`.

### D24. Re-evaluating an unchanged manifest
- **Triggers:** an unchanged manifest (HTTP 304 or same sha256) is evaluated again when
  - `check_now` was used (D18), or
  - the device props changed since the last evaluation: a fingerprint of the props is kept in memory and compared at each poll.

### D25. `hold_after_download_s` (debug builds only)
- **Config key:** default 0 (off); production refuses it.
- **When > 0:** after every file is verified and before staging, the updater logs
  `[OTA-STATE] DOWNLOADED: all files verified and kept -- installing in N s (hold_after_download_s)` and waits.
- **During the wait:** an abort is honoured, and a reboot or power cut loses nothing (nothing staged yet).
- **Dev config:** `files/dev/nexrev_update.json` sets 20.

### D26. `--versions` notes
- **Components in `installed.json` that the cached current release doesn't manage for this device** get a note: `(not in this release for this device: <reason>)` or `(disabled in the release)`. Data is unchanged.

### D27. Log wording (runbook)
| Event | Line |
|---|---|
| Manifest fetched | `Manifest fetched: <id>, sequence N (previous: <installed id>, sequence M)` |
| Same as installed | `manifest seq N = installed seq N: no action` |
| Component | `[c] applicable` / `[c] selected: X → Y` / `[c] selected: (none recorded) → Y` |
| Skips | `[c] skipped: already at X`, `[c] skipped: disabled in the manifest`, `[c] skipped: hw_model mismatch (device=<v>, release needs <a> or <b>)`; the same form for `hw_rev` / `has_coprocessor` |
| Interval | `poll interval changed 60 → 30 s, next check in 30 s` |
| Download resume | `resuming download at offset N of M bytes (HTTP Range request)` |
| Cached file | `artifact cached, SHA ok — skipping download: <file>` |
| States | `[OTA-STATE] DOWNLOADED`, `INSTALLING`, `INSTALLED`, `REBOOT_PENDING`, `COMMITTED`, `ROLLING_BACK`, `ROLLED_BACK` (log names; the `state.json` phases are unchanged) |
| After a restart | `resuming at state=<OTA-STATE name>` |

These lines replace the R2 wording (`will update`, `no change, skipped`, `not compatible with this device`). `[OTA-STEP]` (R7) and the summary (R12) are unchanged, apart from the summary's skip reasons using the same words.

### D28. Demo tooling
- **`tools/make_manifest.py`:** builds the next manifest from the previous one. It changes only `sequence`, `releaseId`, `releaseDate`, `notes` and the named components, computes `sizeBytes` and `sha256` from the files, and signs on the build machine (the key never leaves it).
- **Demo manifests:**

  | ID | Seq | Release | Change |
  |---|---|---|---|
  | M1 | 24 | nexrev-fleet-2026.12.6 | m33_fw 1.0.4; nrf91 `enabled:false` with its real `hw_model`s |
  | M2 | 25 | nexrev-fleet-2026.12.7 | m33_fw 1.0.5, `nexrev_comms_card` only (placeholder) |
  | M3 | 26 | nexrev-fleet-2026.12.8 | a55_rootfs 0.3.9; m33_fw 1.0.5 for all three models |
  | M4 | 27 | nexrev-fleet-2026.12.9 | a55_rootfs 0.4.0 |
  | M5 | 28 | nexrev-fleet-2026.12.10 | a55_rootfs 0.4.1 |

- **After scene 5:** the board is switched back to Tri-card before M3 (option A).
- **A55 delta:** the current single `.zck` path is kept. Each A55 scene publishes its manifest together with that release's `.zck`, never while an A55 install is running. Per-version delta paths come later.
- **Build order:** the A55 images are built **after** the updater changes, because they contain the updater.
- **`demo/demo.sh`** (Mac, ssh + git):
  - runs the scenes in order; before each action it waits for Enter / `s` / `r` / `q`, then checks the expected log lines (✔/✘ with a timeout);
  - prompts for the manual steps (scene 7 reboot, scene 8 power cut, the presenter scenes);
  - options `--reset`, `--from <scene>`, `--dry-run`, plus a log file.
- **`demo/throttle.sh on [kbit]|off|status`:**
  - ingress policing on `eth1` for GitHub's IPv4 and IPv6 ranges, 400 kbit/s by default (tested: 3.1 MB in 65.8 s);
  - the presenter runs it in a second terminal;
  - `demo.sh` only checks it is active or gone, and waits for Enter.
