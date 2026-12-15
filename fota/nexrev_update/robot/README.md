# nexrev_update: Robot Framework tests

Two kinds of suites:

| Suite | Runs where | Needs | Changes |
|---|---|---|---|
| `tests/sim` | this machine | the debug build `files/nexrev-update/build-debug/nexrev_update`, OpenSSL 3+ | only a temp dir |
| `tests/target` | the board over ssh (+ build machine) | ssh keys for `TARGET` / `HOST` in `demo/demo.conf` | see tags below |

```sh
robot/run.sh setup                  # once: robot/.venv with requirements.txt
robot/run.sh sim                    # ~1.5 min, no board
robot/run.sh target                 # board: smoke + runtime controls
robot/run.sh dryrun                 # syntax/keyword check of everything, contacts nothing
```

Results go to `robot/results/<suite>/report.html` and `log.html`. Any robot option can be added,
e.g. `robot/run.sh sim --include service`, `robot/run.sh sim --test "*Abort*"`.

## Simulation suites (`tests/sim`)

`libraries/NexrevSim.py` runs the debug build in a temporary workspace with the fake step handlers
(`examples/step_handlers`: fake MCUboot, full-image modem, A/B rootfs) and, for the service tests, the
fault-injecting `examples/test_http_server.py`. Test releases are built and signed per test.
It covers the same ground as `examples/devtest.sh`, as readable test cases.

| File | Covers |
|---|---|
| `01_install_and_commit` | staging, activation, manual/automatic commit, rollback on failure, OTA summary |
| `02_compatibility` | hw_model / hw_rev / has_coprocessor targeting, `"enabled": false`, `--versions` notes |
| `03_rootfs_and_reboot` | A55 A/B update, boot check, failed boot, power loss while activating/committing |
| `04_integrity_and_sequence` | signature, sha256/size pinning, kept downloads, sequence replay, `allow_manifest_replay` |
| `05_abort_hold_and_retries` | abort flag (before, during install, after apply, during hold), `hold_after_download_s`, exit 75 / unknown codes |
| `06_service_and_runtime_controls` | `--daemon`: `poll_interval` (valid, invalid, -1 pause, resume), `check_now`, props change, failed release + `--retry`, reboot policy, HTTP 503 backoff, stalled download resume |

`KEEP_WORKSPACE=1` keeps the temp workspace for inspection; `NEXREV_BIN=...` tests another build.

**Known issue** (tag `known-issue`, reported as skipped, not failed): in the OTA summary table a
version longer than its 14-character column runs into the next column
(`v2.2.7-9-gold0000v2.2.7-9-gold0000skipped`).

## Board suites (`tests/target`)

`libraries/NexrevTarget.py` uses the `ssh` client (BatchMode), like `demo/demo.sh`. Settings are read
from `demo/demo.conf` by `variables/target_vars.py`, so both use the same board, build machine and
releases; override with the environment (`TARGET=root@10.0.0.5 robot/run.sh target`) or
`--variable TARGET:root@10.0.0.5`. Log checks read `/data/nexrev/update.log` after a mark, so each
check sees only what the test caused. Every suite first checks that the service runs and no update is
in progress.

| File | Tags | What it changes |
|---|---|---|
| `00_smoke` | `read-only` | nothing |
| `10_runtime_controls` | `modifies-settings` | `poll_interval`, `check_now`, a probe prop `robot_probe`; all put back afterwards |
| `20_release_flow` | `publish` `modifies-server` `modifies-device` | publishes M0, M1, M2 to the **live** manifest and installs M33 firmware (demo scenes 1, 4, 5) |
| `30_reboot` | `reboot` | reboots the board |

`run.sh target` excludes `publish` and `reboot`; name them to run them
(`--include publish` runs only that suite: Robot's `--include` selects). The release flow needs the
manifests from `demo/demo.sh --prepare-manifests` and leaves M2 live, as the demo does.

The A55 scenarios (demo scenes 6–8) are not in the board suites yet: they need A55 images built with
the new updater. They are covered in simulation (`03_rootfs_and_reboot`, service rootfs tests).

## Adding tests

- Sim: use the keywords of `NexrevSim` (`Fresh Device`, `Make Release`, `Run Update From Release`,
  `Inject Handler Fault`, `Start Service`, `Wait Until Service Output Contains`, ...). The fake
  handler hooks (`FAIL.`, `CRASH.`, `HANG.`, `EXIT.`, `SLOW.`, ...) are listed in
  `examples/step_handlers/fake_impl.sh`.
- Board: `Mark Update Log`, then act, then `Wait For Update Log Line  REGEX  TIMEOUT`. Use
  `Target Suite Setup Saving Controls` / `Target Suite Teardown` when a suite changes settings, and tag
  it by what it changes.
