#!/bin/bash
# End-to-end test of nexrev_update (DEBUG build) using the fake handlers.
# Everything happens in a temporary directory; nothing on the machine is touched.
#
#   cpp/examples/devtest.sh [path/to/nexrev_update]
#
# Env: OPENSSL=/path/to/openssl  (OpenSSL 3.x; macOS ships LibreSSL)
#      VERBOSE=1                 show the updater output of every run
#      KEEP=1                    keep the temp directory

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=${1:-$HERE/../build-debug/nexrev_update}
export OPENSSL=${OPENSSL:-openssl}
W=$(mktemp -d "${TMPDIR:-/tmp}/nexrev-devtest.XXXXXX")
[ -n "${KEEP:-}" ] && echo "work dir: $W" || trap 'rm -rf "$W"' EXIT

STATE=$W/state
HANDLERS=$W/handlers
PROPS=$W/props
REL=$W/release
CFG=$W/nexrev_update.json
PASS=0
FAIL=0

APP0=v2.2.7-9-gold0000   APP1=v2.2.8-14-gabc1234
MODEM0=1.3.6             MODEM1=1.3.7
COPROC0=v1.3.0           COPROC1=v1.4.0
A550=2025.01.0           A551=2026.11.0

# ------------------------------------------------------------------ helpers
title() { printf '\n\033[1m== %s\033[0m\n' "$*"; }
ok() { PASS=$((PASS + 1)); echo "  ok   $*"; }
bad() { FAIL=$((FAIL + 1)); echo "  FAIL $*"; [ -z "${VERBOSE:-}" ] && sed 's/^/       | /' "$W/out.txt"; }
check() { if [ "$1" = "$2" ]; then ok "$3 = $2"; else bad "$3: expected '$2', got '$1'"; fi; }
contains() { if grep -q -- "$1" "$W/out.txt"; then ok "output has '$1'"; else bad "output lacks '$1'"; fi; }

sha() { if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
size() { wc -c < "$1" | tr -d ' '; }

# run <args...>: the updater, output in $W/out.txt, exit code in $RC
run() {
    "$BIN" --config "$CFG" "$@" > "$W/out.txt" 2>&1
    RC=$?
    if [ -n "${VERBOSE:-}" ]; then sed 's/^/    | /' "$W/out.txt"; fi
}

version() { local f=$STATE/handlers/$1/$2.running; if [ -f "$f" ]; then cat "$f"; fi; }
phase() { if [ -f "$STATE/state.json" ]; then sed -n 's/.*"phase": "\([A-Z_]*\)".*/\1/p' "$STATE/state.json"; else echo IDLE; fi; }
last_result() { sed -n 's/^  "result": "\([a-z_]*\)".*/\1/p' "$STATE/last_update.json" 2>/dev/null; }
versions() { echo "$(version fake_mcuboot nrf91_app) $(version fake_modem_full nrf91_modem) $(version fake_mcuboot nrf52_coproc) $(version fake_ab a55_rootfs)"; }
OLD="$APP0 $MODEM0 $COPROC0 $A550"

seed() { mkdir -p "$STATE/handlers/$1"; echo "$3" > "$STATE/handlers/$1/$2.running"; echo "$3" > "$STATE/handlers/$1/$2.confirmed"; }
hook() { touch "$STATE/handlers/$1/$2"; }   # hook <handler> FAIL.<step>.<component>

# Installed versions as the updater records them (R5): $STATE/installed.json.
recorded() { sed -n "s/^ *\"$1\": \"\([^\"]*\)\".*/\1/p" "$STATE/installed.json" 2>/dev/null; }
recorded_release() { recorded releaseId; }
# setver <component> <version|"">: change one entry of installed.json ("" removes it).
setver() {
    python3 -I -c 'import json,sys
f,c,v=sys.argv[1:4]
d=json.load(open(f))
if v: d["components"][c]=v
else: d["components"].pop(c,None)
json.dump(d,open(f,"w"),indent=2)' "$STATE/installed.json" "$1" "$2"
}

# Factory state: old versions everywhere.

reset_device() {
    rm -rf "$STATE"
    rm -f "$PROPS"/*_version
    seed fake_mcuboot nrf91_app "$APP0"
    seed fake_modem_full nrf91_modem "$MODEM0"
    seed fake_mcuboot nrf52_coproc "$COPROC0"
    seed fake_ab a55_rootfs "$A550"
    cat > "$STATE/installed.json" <<EOF
{
  "releaseId": "nexrev-fleet-factory",
  "components": {
    "a55_rootfs": "$A550",
    "nrf52_coproc": "$COPROC0",
    "nrf91_app": "$APP0",
    "nrf91_modem": "$MODEM0"
  },
  "updatedAt": "2026-01-01T00:00:00Z"
}
EOF
}

# Simulated i.MX93 reboot: fake_ab boots the slot it was switched to (ok),
# or the bootloader falls back to the old one (fail).
sim_reboot() {
    for n in "$STATE"/handlers/fake_ab/*.next; do
        [ -f "$n" ] || continue
        if [ "$1" = ok ]; then mv "$n" "${n%.next}.running"; else rm -f "$n"; fi
    done
}
# Simulated MCU reset before commit: MCUboot reverts to the confirmed image.
sim_mcu_reset() { cp "$STATE/handlers/$1/$2.confirmed" "$STATE/handlers/$1/$2.running"; }

write_config() {  # write_config <health_check or ""> [<url>] [<reboot_command>] [<reboot_policy>]
    cat > "$CFG" <<EOF
{
  "url": "${2:-http://127.0.0.1:9/unused}",
  "reboot_command": "${3:-}",
  "reboot_policy": "${4:-immediate}",
  "health_check": "$1",
  "health_check_timeout_s": 3,
  "health_check_interval_s": 1,
  "boot_check_max_attempts": 3,
  "props_dir": "$PROPS",
  "versions_dir": "$PROPS",
  "handler_dir": "$HANDLERS",
  "state_dir": "$STATE",
  "manifest_pubkey": "$W/release.pub",
  "require_signature": true,
  "run_dir": "$W/run",
  "poll_interval_s": 1,
  "kill_grace_s": 2,
  "retry": {"base_s": 1, "cap_s": 2${RETRY_EXTRA:-}}${CFG_EXTRA:-}
}
EOF
}

# remote_handler <file>: a step handler script as the server hosts it (one
# script for every step), here simply forwarding to the fake handlers.
remote_handler() {
    printf '#!/bin/sh\n# downloaded step handler (%s)\nexec /bin/sh "%s/fake_impl.sh" "$@"\n' \
        "${2:-v1}" "$HANDLERS" > "$1"
}

# make_release <app> <modem> <coproc> [<a55>]: images + signed manifest in $REL
# REMOTE_APP=1: nrf91_app uses the handler "remote_mcuboot", downloaded from
# the server ("stepHandler" with url/sha256/sizeBytes) instead of installed.
make_release() {
    rm -rf "$REL"
    mkdir -p "$REL"
    local comps="" entry handler
    add() {  # add <component> <name> <version> <file> <handler> <compat> <reboot> [<handler script>]
        printf '%s image %s\n' "$1" "$3" > "$REL/$4"
        head -c 2000 /dev/urandom >> "$REL/$4"
        if [ -n "${8:-}" ]; then
            handler=$(printf '{"name": "%s", "url": "%s/%s", "sha256": "%s", "sizeBytes": %s}' \
                "$5" "${BASE_URL:-https://example.invalid/fw}" "$8" "$(sha "$REL/$8")" "$(size "$REL/$8")")
        else
            handler=$(printf '{"name": "%s"}' "$5")
        fi
        entry=$(printf '{"component": "%s", "provider": "nexrev", "name": "%s", "version": "%s",
          "compatibility": %s,
          "firmware": {"url": "%s/%s", "sha256": "%s", "sizeBytes": %s},
          "stepHandler": %s, "rebootRequired": %s}' "$1" "$2" "$3" "$6" "${BASE_URL:-https://example.invalid/fw}" "$4" "$(sha "$REL/$4")" "$(size "$REL/$4")" "$handler" "$7")
        comps="${comps:+$comps,
        }$entry"
    }
    if [ -n "${REMOTE_APP:-}" ]; then
        remote_handler "$REL/remote_mcuboot.sh" "${REMOTE_TAG:-v1}"
        add nrf91_app tricard-app "$1" "tricard-app-$1.hex" remote_mcuboot \
            '[{"hw_model": "nexrev_tri_card_full", "hw_rev": "2"}, {"hw_model": "nexrev_tri_card_mini", "hw_rev": "1"}]' false remote_mcuboot.sh
    else
    add nrf91_app tricard-app "$1" "tricard-app-$1.hex" fake_mcuboot \
        '[{"hw_model": "nexrev_tri_card_full", "hw_rev": "2"}, {"hw_model": "nexrev_tri_card_mini", "hw_rev": "1"}]' false
    fi
    add nrf91_modem nrf9160-modem "$2" "mfw_nrf9160_$2.zip" fake_modem_full \
        '[{"hw_model": "nexrev_tri_card_full"}, {"hw_model": "nexrev_tri_card_mini"}, {"hw_model": "nexrev_comms"}]' false
    add nrf52_coproc ble-coproc "$3" "ble-coproc-$3.bin" fake_mcuboot \
        '[{"hw_model": "nexrev_tri_card_full", "has_coprocessor": true}]' false
    if [ -n "${4:-}" ]; then
        add a55_rootfs nexus-rootfs "$4" "nexus-rootfs-$4.img" fake_ab \
            '[{"hw_model": "nexrev_tri_card_full"}, {"hw_model": "nexrev_tri_card_mini"}]' true
    fi
    cat > "$REL/manifest.json" <<EOF
{
  "release": {
    "releaseId": "nexrev-fleet-test-${SEQ:-1}",
    "sequence": ${SEQ:-1},
    "releaseDate": "2026-11-01",
    "notes": "devtest release",
    "components": [
        $comps
    ]
  }
}
EOF
    "$HERE/../tools/sign_manifest.sh" sign "$W/release.key" "$REL/manifest.json" > /dev/null
}

# -------------------------------------------------------------------- setup
[ -x "$BIN" ] || { echo "nexrev_update not found at $BIN (build with -DNEXREV_DEBUG_BUILD=ON)"; exit 2; }
mkdir -p "$PROPS"
cp -R "$HERE/step_handlers" "$HANDLERS"
echo nexrev_tri_card_full > "$PROPS/hw_model"
echo 2 > "$PROPS/hw_rev"
echo true > "$PROPS/has_coprocessor"
"$HERE/../tools/sign_manifest.sh" genkey "$W/release.key" "$W/release.pub" > /dev/null || { echo "key generation failed (OpenSSL 3 needed: set OPENSSL=...)"; exit 2; }
HEALTH=$HERE/health_check.sh

# -------------------------------------------------------------------- tests
title "1. manual mode: update all three MCUs, then --commit"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
run --local "$REL"
check "$RC" 0 "exit code"
check "$(phase)" AWAITING_COMMIT "phase"
check "$(versions)" "$APP1 $MODEM1 $COPROC1 $A550" "versions (uncommitted)"
run --commit
check "$RC" 0 "commit exit code"
check "$(phase)" IDLE "phase"
check "$(last_result)" committed "last_update result"
check "$(recorded nrf91_modem) $(recorded_release)" "$MODEM1 nexrev-fleet-test-1" "installed.json after commit"
contains "===== OTA SUMMARY ====="
contains "result  : COMMITTED"
grep -q "\[OTA-STEP\] nrf91_modem | apply | OK" "$STATE/update.log" && ok "[OTA-STEP] line for the modem apply" || bad "no [OTA-STEP] apply line"
grep -q "OTA: nexrev-fleet-factory → nexrev-fleet-test-1" "$STATE/update.log" && ok "OTA: from -> to header" || bad "no OTA header"
grep -q "\[nrf91_modem\] $MODEM0 → $MODEM1" "$STATE/update.log" && ok "component from -> to line" || bad "no component line"

title "2. same release again: nothing to do"
run --local "$REL"
check "$RC" 0 "exit code"
contains "Nothing to do"

title "3. compatibility: tri_card_mini rev 1 without coprocessor (--prop)"
reset_device; make_release "$APP1" "$MODEM1" "$COPROC1"
run --local "$REL" --prop hw_model=nexrev_tri_card_mini --prop hw_rev=1 --prop has_coprocessor=false
check "$RC" 0 "exit code"
contains "\[nrf52_coproc\] skipped: hw_model mismatch (device=nexrev_tri_card_mini, release needs nexrev_tri_card_full)"
run --commit
check "$(versions)" "$APP1 $MODEM1 $COPROC0 $A550" "versions (coproc untouched)"

title "3b. compatibility: unknown board revision gets no app update"
reset_device
run --local "$REL" --prop hw_rev=3
contains "\[nrf91_app\] skipped: hw_rev mismatch (device=3, release needs 2)"
run --rollback

title "4. install fails on the 3rd component -> everything aborted"
reset_device; make_release "$APP1" "$MODEM1" "$COPROC1"
hook fake_mcuboot FAIL.install.nrf52_coproc
run --local "$REL"
check "$RC" 1 "exit code"
check "$(phase)" IDLE "phase"
check "$(versions)" "$OLD" "versions"
check "$(last_result)" rolled_back "last_update result"
check "$(ls "$STATE"/handlers/*/*.staged 2>/dev/null | wc -l | tr -d ' ')" 0 "staged images left"

title "5. apply fails on the modem -> app rolled back, modem reflashed, coproc aborted"
reset_device
hook fake_modem_full FAIL.apply.nrf91_modem
run --local "$REL"
check "$RC" 1 "exit code"
check "$(versions)" "$OLD" "versions"
contains "rollback via fake_mcuboot"

title "6. health check passes -> automatic commit"
reset_device; write_config "$HEALTH"
run --local "$REL"
check "$RC" 0 "exit code"
check "$(phase)" IDLE "phase"
check "$(versions)" "$APP1 $MODEM1 $COPROC1 $A550" "versions"

title "7. health check fails -> everything rolled back (modem from the handler's own backup)"
reset_device
NEXREV_FAKE_HEALTH_FAIL=1 run --local "$REL"
check "$RC" 1 "exit code"
check "$(versions)" "$OLD" "versions"
contains "reflashing the backup ($MODEM0)"
check "$(recorded nrf91_modem)" "$MODEM0" "installed.json back on the old modem version"
contains "result  : ROLLED BACK"

title "8. with rootfs: reboot into the new slot -> boot check -> health check -> commit"
reset_device; make_release "$APP1" "$MODEM1" "$COPROC1" "$A551"
run --local "$REL"
check "$RC" 0 "exit code"
check "$(phase)" AWAITING_REBOOT "phase"
contains "REBOOT REQUIRED"
check "$(version fake_ab a55_rootfs)" "$A550" "rootfs before reboot"
sim_reboot ok
run --boot-check
check "$RC" 0 "boot-check exit code"
check "$(phase)" AWAITING_COMMIT "phase"
run --health-check
check "$RC" 0 "health-check exit code"
check "$(phase)" IDLE "phase"
check "$(versions)" "$APP1 $MODEM1 $COPROC1 $A551" "versions"

title "9. new rootfs fails to boot -> boot check rolls the MCUs back"
reset_device
run --local "$REL"
sim_reboot fail
run --boot-check
check "$RC" 1 "boot-check exit code"
check "$(phase)" IDLE "phase"
check "$(versions)" "$OLD" "versions"
contains "did not boot"

title "10. health check fails after the reboot -> rollback, slot switched back"
reset_device
run --local "$REL"
sim_reboot ok
run --boot-check
NEXREV_FAKE_HEALTH_FAIL=1 run --health-check
check "$RC" 1 "health-check exit code"
contains "REBOOT REQUIRED to return to the previous rootfs"
sim_reboot ok
check "$(versions)" "$OLD" "versions after the reboot"

title "11. power loss while activating -> boot check undoes it"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
hook fake_mcuboot CRASH.apply.nrf52_coproc
run --local "$REL"
check "$(phase)" ACTIVATING "phase after the crash"
run --boot-check
check "$RC" 1 "boot-check exit code"
check "$(phase)" IDLE "phase"
check "$(versions)" "$OLD" "versions"

title "12. power loss while committing -> boot check finishes the commit"
reset_device
run --local "$REL"
hook fake_modem_full CRASH.commit.nrf91_modem
run --commit
check "$(phase)" COMMITTING "phase after the crash"
run --boot-check
check "$RC" 0 "boot-check exit code"
check "$(phase)" IDLE "phase"
check "$(last_result)" committed "last_update result"

title "13. an MCU reverted on its own before commit -> --commit rolls back instead"
reset_device
run --local "$REL"
sim_mcu_reset fake_mcuboot nrf91_app
run --commit
check "$RC" 1 "commit exit code"
check "$(versions)" "$OLD" "versions"
contains "did it reset and revert on its own"

title "14. tampered manifest -> refused, nothing touched"
reset_device
sed -i.bak 's/devtest release/tampered/' "$REL/manifest.json"
run --local "$REL"
check "$RC" 1 "exit code"
contains "SIGNATURE INVALID"
check "$(phase)" IDLE "phase"
make_release "$APP1" "$MODEM1" "$COPROC1"

title "15. a kept download that no longer matches its sha256 is downloaded again (R10)"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
mkdir -p "$STATE/downloads"
cp "$REL/tricard-app-$APP1.hex" "$STATE/downloads/"
printf 'X' | dd of="$STATE/downloads/tricard-app-$APP1.hex" bs=1 seek=20 conv=notrunc 2>/dev/null
cp "$REL/mfw_nrf9160_$MODEM1.zip" "$STATE/downloads/"
run --local "$REL"
check "$RC" 0 "exit code"
contains "\[OTA-STEP\] nrf91_app | verify | FAILED SHA256 MISMATCH: downloading again"
contains "artifact cached, SHA ok — skipping download: mfw_nrf9160_$MODEM1.zip"
check "$(versions)" "$APP1 $MODEM1 $COPROC1 $A550" "versions"

title "16. image does not match its sha256 -> refused before anything is touched"
reset_device
echo corrupt >> "$REL/ble-coproc-$COPROC1.bin"
run --local "$REL"
check "$RC" 1 "exit code"
contains "size mismatch"
check "$(phase)" IDLE "phase"
make_release "$APP1" "$MODEM1" "$COPROC1"

title "17. a rollback step fails -> RECOVERY_FAILED, then a manual --rollback"
reset_device
hook fake_modem_full FAIL.apply.nrf91_modem
hook fake_mcuboot FAIL.rollback.nrf91_app
run --local "$REL"
check "$RC" 3 "exit code"
check "$(phase)" RECOVERY_FAILED "phase"
rm -f "$STATE"/handlers/*/FAIL.*
run --boot-check
check "$RC" 3 "boot-check leaves it alone"
run --rollback
check "$RC" 1 "rollback exit code"
check "$(phase)" IDLE "phase"
check "$(versions)" "$OLD" "versions"

title "18. a commit step fails -> forward only: retry --commit"
reset_device
run --local "$REL"
hook fake_mcuboot FAIL.commit.nrf52_coproc
run --commit
check "$RC" 3 "commit exit code"
check "$(phase)" COMMITTING "phase"
run --rollback
check "$RC" 4 "rollback refused while committing"
rm -f "$STATE"/handlers/*/FAIL.*
run --commit
check "$RC" 0 "second commit exit code"
check "$(phase)" IDLE "phase"

title "19. busy, manual rollback, status, normal boot"
reset_device
run --local "$REL"
run --local "$REL"
check "$RC" 4 "second update while one is pending"
run --status
check "$RC" 0 "status exit code"
contains "AWAITING_COMMIT"
run --rollback
check "$RC" 1 "rollback exit code"
check "$(versions)" "$OLD" "versions"
run --boot-check
check "$RC" 0 "boot-check on a normal boot"
check "$(wc -c < "$W/out.txt" | tr -d ' ')" 0 "boot-check output on a normal boot"
run --status
contains "UPDATE AVAILABLE"

# ------------------------------------------- step handler from the manifest
# nrf91_app uses "remote_mcuboot": not installed in $HANDLERS, its script comes
# from the release (stepHandler url/sha256/sizeBytes).
RS=$STATE/handler_scripts/remote_mcuboot
remote_versions() { echo "$(version remote_mcuboot nrf91_app) $(version fake_modem_full nrf91_modem) $(version fake_mcuboot nrf52_coproc)"; }
reset_remote() { reset_device; rm -rf "$STATE/handlers/fake_mcuboot/nrf91_app".*; seed remote_mcuboot nrf91_app "$APP0"; }

title "20. downloaded handler, nothing installed or cached -> the downloaded one does the whole update"
reset_remote; write_config ""
REMOTE_APP=1 REMOTE_TAG=v2 make_release "$APP1" "$MODEM1" "$COPROC1"
run --local "$REL"
check "$RC" 0 "exit code"
check "$(phase)" AWAITING_COMMIT "phase"
check "$(remote_versions)" "$APP1 $MODEM1 $COPROC1" "versions (uncommitted)"
run --rollback
check "$(remote_versions)" "$APP0 $MODEM0 $COPROC0" "versions after rollback"
check "$(recorded nrf91_app)" "$APP0" "recorded version unchanged by the rollback"

title "21. downloaded handler: update, commit, script cached"
reset_remote
mkdir -p "$RS"; remote_handler "$RS/current.sh" v1
run --local "$REL"
check "$RC" 0 "exit code"
check "$(phase)" AWAITING_COMMIT "phase"
check "$(remote_versions)" "$APP1 $MODEM1 $COPROC1" "versions (uncommitted)"
check "$(sha "$RS/$(sha "$REL/remote_mcuboot.sh").sh")" "$(sha "$REL/remote_mcuboot.sh")" "downloaded script stored by sha256"
contains "handler script remote_mcuboot.sh verified"
run --commit
check "$RC" 0 "commit exit code"
check "$(sha "$RS/current.sh")" "$(sha "$REL/remote_mcuboot.sh")" "committed script cached as current.sh"
check "$(ls "$RS" | tr '\n' ' ')" "current.sh " "downloaded copies removed after commit"
run --status
contains "nrf91_app: installed '$APP1'"

title "22. downloaded handler does not match its sha256 -> refused, nothing touched"
reset_remote
mkdir -p "$RS"; remote_handler "$RS/current.sh" v1
REMOTE_APP=1 REMOTE_TAG=v2 make_release "$APP1" "$MODEM1" "$COPROC1"
echo "# tampered" >> "$REL/remote_mcuboot.sh"
run --local "$REL"
check "$RC" 1 "exit code"
contains "PRE-FLIGHT FAILED, nothing was flashed: TRANSIENT SIZE_MISMATCH .*handler script"
check "$(remote_versions)" "$APP0 $MODEM0 $COPROC0" "versions"
check "$(phase)" IDLE "phase"

title "23. failure after apply -> rollback runs through the downloaded handler"
reset_remote
mkdir -p "$RS"; remote_handler "$RS/current.sh" v1
REMOTE_APP=1 REMOTE_TAG=v2 make_release "$APP1" "$MODEM1" "$COPROC1"
hook fake_mcuboot FAIL.apply.nrf52_coproc
run --local "$REL"
check "$RC" 1 "exit code"
check "$(remote_versions)" "$APP0 $MODEM0 $COPROC0" "versions"
grep -q '\[nrf91_app rollback#1\] run: /bin/sh .*/handler_scripts/remote_mcuboot/[0-9a-f]*\.sh rollback nrf91_app' "$STATE/update.log" \
    && ok "rollback ran the downloaded script" || bad "rollback did not run the downloaded script"
check "$(ls "$RS" | tr '\n' ' ')" "current.sh " "downloaded copies removed after rollback"
check "$(sed -n 's/^# downloaded step handler (\(.*\))/\1/p' "$RS/current.sh")" v1 "cached script unchanged after rollback"

# --------------------------------------- installed versions ($STATE/installed.json, R5)
title "24. the recorded version decides, not the handler; commit records the new ones"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
setver nrf91_app "$APP1"   # recorded as new already (device really runs $APP0)
run --local "$REL"
check "$RC" 0 "exit code"
contains "\[nrf91_app\] skipped: already at $APP1"
check "$(versions)" "$APP0 $MODEM1 $COPROC1 $A550" "versions: app not touched"
run --commit
check "$(recorded nrf91_modem) $(recorded nrf52_coproc) $(recorded a55_rootfs)" "$MODEM1 $COPROC1 $A550" "recorded versions after commit"

title "25. no recorded version -> first update of that component"
reset_device
setver nrf52_coproc ""
run --local "$REL"
check "$RC" 0 "exit code"
contains "\[nrf52_coproc\] selected: (none recorded) → $COPROC1"
check "$(phase)" AWAITING_COMMIT "phase"
run --status
contains "nrf52_coproc: installed '$COPROC1'"   # recorded as soon as it was verified (R5)
run --commit
check "$(recorded nrf52_coproc)" "$COPROC1" "recorded after the first update"

title "26. installed.json missing -> imported once from the old <component>_version files"
reset_device; rm -f "$STATE/installed.json"
echo "$APP0" > "$PROPS/nrf91_app_version"; echo "$MODEM0" > "$PROPS/nrf91_modem_version"
echo "$COPROC0" > "$PROPS/nrf52_coproc_version"; echo "$A550" > "$PROPS/a55_rootfs_version"
run --versions
contains "installed versions imported"
contains "nrf91_modem *$MODEM0"
check "$(recorded nrf52_coproc)" "$COPROC0" "imported into installed.json"
rm -f "$PROPS"/*_version

title "27. rootfs update: recorded when verified after the reboot, releaseId at commit (R5)"
reset_device; make_release "$APP0" "$MODEM0" "$COPROC0" "$A551"
run --local "$REL"
check "$(phase)" AWAITING_REBOOT "phase"
check "$(recorded a55_rootfs)" "$A550" "not recorded before the reboot"
sim_reboot ok
run --boot-check
check "$(recorded a55_rootfs) $(recorded_release)" "$A551 nexrev-fleet-factory" "recorded after the boot check, release not yet"
run --commit
check "$RC" 0 "commit exit code"
check "$(recorded nrf91_app) $(recorded nrf91_modem) $(recorded nrf52_coproc) $(recorded a55_rootfs)" \
    "$APP0 $MODEM0 $COPROC0 $A551" "recorded versions after commit"
check "$(recorded_release)" "nexrev-fleet-test-1" "releaseId after commit"


# ------------------------------------------------------------- service mode
if ! command -v python3 > /dev/null 2>&1; then
    echo; echo "(python3 not found: skipping the service tests, which need a local HTTP server)"
else
PORT=${PORT:-8781}
WWW=$W/www
mkdir -p "$WWW/channel"
(cd "$WWW" && exec python3 -m http.server "$PORT" --bind 127.0.0.1) > "$W/http.log" 2>&1 &
HTTP_PID=$!
trap 'kill $HTTP_PID 2>/dev/null; wait $HTTP_PID 2>/dev/null; [ -z "${KEEP:-}" ] && rm -rf "$W"' EXIT
sleep 1
CHANNEL=http://127.0.0.1:$PORT/channel/manifest.json

# publish <sequence> <app> <modem> <coproc> [<a55>]: an immutable release in
# www/releases/<sequence>/, then copied into the channel (signature first).
publish() {
    local seq=$1
    shift
    sleep 1.1  # python's http.server has 1 s Last-Modified resolution
    SEQ=$seq BASE_URL=http://127.0.0.1:$PORT/releases/$seq make_release "$@"
    mkdir -p "$WWW/releases/$seq"
    cp "$REL"/* "$WWW/releases/$seq/"
    cp "$REL/manifest.json.sig" "$WWW/channel/manifest.json.sig.new"
    cp "$REL/manifest.json" "$WWW/channel/manifest.json.new"
    mv "$WWW/channel/manifest.json.sig.new" "$WWW/channel/manifest.json.sig"
    mv "$WWW/channel/manifest.json.new" "$WWW/channel/manifest.json"
}
wait_for() {  # wait_for <seconds> <command...>
    local tries=$(($1 * 10))
    shift
    while [ "$tries" -gt 0 ]; do
        if "$@"; then return 0; fi
        sleep 0.1
        tries=$((tries - 1))
    done
    return 1
}
start_daemon() { "$BIN" --config "$CFG" --daemon > "$W/daemon.txt" 2>&1 & DAEMON_PID=$!; }
stop_daemon() { kill -TERM "$DAEMON_PID" 2> /dev/null; wait "$DAEMON_PID" 2> /dev/null; DRC=$?; cp "$W/daemon.txt" "$W/out.txt"; }
committed() { [ "$(last_result)" = committed ]; }
rolled_back() { [ "$(last_result)" = rolled_back ]; }
in_daemon_output() { grep -q -- "$1" "$W/daemon.txt"; }
count_in_daemon_output() { grep -c -- "$1" "$W/daemon.txt" | tr -d ' '; }
two_rollbacks() { [ "$(count_in_daemon_output 'ROLLING BACK')" = 2 ]; }

title "S1. service: new release in the channel -> update, health check, commit"
reset_device; write_config "$HEALTH" "$CHANNEL"
publish 1 "$APP1" "$MODEM1" "$COPROC1"
start_daemon
if wait_for 30 committed; then ok "committed by the service"; else bad "service did not commit"; fi
check "$(versions)" "$APP1 $MODEM1 $COPROC1 $A550" "versions"
sleep 3
stop_daemon
check "$DRC" 0 "service exit code on SIGTERM"
check "$(count_in_daemon_output 'new manifest at')" 1 "manifest acted on once"
if grep -q '"GET /channel/manifest.json HTTP/1.1" 304' "$W/http.log"; then ok "later checks were conditional (HTTP 304)"; else bad "no HTTP 304 seen"; fi

title "S2. service: a LOWER sequence is refused"
start_daemon
publish 5 "$APP1" "$MODEM1" "$COPROC1"   # nothing to do, but sequence 5 is now accepted
wait_for 15 grep -q '"highestSequence": 5' "$STATE/releases.json" && ok "sequence 5 recorded" || bad "sequence 5 not recorded"
publish 4 "$APP0" "$MODEM0" "$COPROC0"   # older, validly signed: replay/downgrade attempt
if wait_for 15 in_daemon_output "MANIFEST REFUSED"; then ok "sequence 4 refused"; else bad "sequence 4 not refused"; fi
stop_daemon
check "$(versions)" "$APP1 $MODEM1 $COPROC1 $A550" "versions unchanged"

title "S3. service: a failing release is rolled back once and NOT retried; --retry"
reset_device; write_config "$HEALTH" "$CHANNEL"
publish 6 "$APP1" "$MODEM1" "$COPROC1"
NEXREV_FAKE_HEALTH_FAIL=1 start_daemon
if wait_for 30 rolled_back; then ok "rolled back by the service"; else bad "no rollback"; fi
sleep 4
check "$(count_in_daemon_output 'ROLLING BACK')" 1 "rollbacks after several more checks"
check "$(versions)" "$OLD" "versions"
run --status
contains "FAILED nexrev-fleet-test-6"
wait_for 10 run --retry && check "$RC" 0 "--retry exit code"
if wait_for 30 two_rollbacks; then ok "retried after --retry"; else bad "not retried after --retry"; fi
stop_daemon

title "S4. service: rootfs release -> reboot_policy immediate -> boot check -> commit"
reset_device; write_config "$HEALTH" "$CHANNEL" "touch $W/rebooted"
rm -f "$W/rebooted"
publish 7 "$APP1" "$MODEM1" "$COPROC1" "$A551"
start_daemon
if wait_for 30 test -f "$W/rebooted"; then ok "service ran the reboot command"; else bad "no reboot"; fi
check "$(phase)" AWAITING_REBOOT "phase"
stop_daemon
sim_reboot ok
run --boot-check
check "$(phase)" AWAITING_COMMIT "phase after boot check"
start_daemon
if wait_for 30 committed; then ok "committed after the reboot"; else bad "not committed after the reboot"; fi
check "$(versions)" "$APP1 $MODEM1 $COPROC1 $A551" "versions"
stop_daemon

title "S5. service: reboot_policy never -> waits for a manual reboot"
reset_device; write_config "$HEALTH" "$CHANNEL" "touch $W/rebooted" never
rm -f "$W/rebooted"
publish 8 "$APP1" "$MODEM1" "$COPROC1" "$A551"
start_daemon
if wait_for 30 in_daemon_output "waiting for a manual reboot"; then ok "waiting for a manual reboot"; else bad "no wait message"; fi
sleep 2
stop_daemon
if [ -f "$W/rebooted" ]; then bad "rebooted anyway"; else ok "did not reboot"; fi
check "$(phase)" AWAITING_REBOOT "phase"

title "S6. service: manifest published before its signature -> retried shortly after"
reset_device; write_config "$HEALTH" "$CHANNEL"
publish 9 "$APP1" "$MODEM1" "$COPROC1"
cp "$WWW/channel/manifest.json.sig" "$W/good.sig"
head -c 64 /dev/urandom > "$WWW/channel/manifest.json.sig"   # the old/stale signature
start_daemon
if wait_for 15 in_daemon_output "SIGNATURE INVALID"; then ok "stale signature rejected"; else bad "stale signature not rejected"; fi
contains_daemon() { grep -q -- "$1" "$W/daemon.txt"; }
if contains_daemon "next attempt in about .*nothing was marked failed"; then ok "pre-flight failure: device untouched, retry scheduled (TRANSIENT, publish window)"; else bad "no retry note"; fi
cp "$W/good.sig" "$WWW/channel/manifest.json.sig"
if wait_for 30 committed; then ok "committed once the signature appeared"; else bad "not committed after the signature appeared"; fi
stop_daemon
check "$(versions)" "$APP1 $MODEM1 $COPROC1 $A550" "versions"

title "S7. single instance: a second service and a concurrent command are refused"
reset_device; write_config "" "$CHANNEL"
publish 10 "$APP1" "$MODEM1" "$COPROC1"
hook fake_mcuboot HANG.install.nrf91_app
start_daemon
phase_is() { [ "$(phase)" = "$1" ]; }
if wait_for 20 phase_is STAGING; then ok "service is updating (install hangs)"; else bad "service did not start the update"; fi
"$BIN" --config "$CFG" --daemon > "$W/out.txt" 2>&1
check "$?" 4 "second service exit code"
contains "already running (pid $DAEMON_PID"
run --rollback
check "$RC" 4 "command while the service is updating"
contains "busy (pid $DAEMON_PID: nexrev_update --daemon)"
run --status
check "$RC" 0 "--status still works"
rm -f "$STATE/handlers/fake_mcuboot/HANG.install.nrf91_app"
if wait_for 30 phase_is AWAITING_COMMIT; then ok "update finished staging + activation"; else bad "update did not continue"; fi
run --rollback
check "$RC" 1 "command once the service is idle again"
stop_daemon
start_daemon
"$BIN" --config "$CFG" --status > /dev/null 2>&1
check "$?" 0 "status alongside a running service"
stop_daemon
fi


# =========================================================================
# Robustness (ROBUSTNESS_SPEC.md): failure classes, retries, step logs,
# stall limits, progress, live status, irreversible components, ...
# =========================================================================
hookc() { mkdir -p "$STATE/handlers/$1"; printf '%s\n' "$3" > "$STATE/handlers/$1/$2"; }  # hookc <handler> <file> <content>
runs() { grep -c "^$2 $3 " "$STATE/handlers/$1/calls.log" 2>/dev/null | tr -d ' '; }    # runs <handler> <step> <component>
lastu() { python3 -c "import json,sys;d=json.load(open(sys.argv[2]));print(eval(sys.argv[1]))" "$1" "$STATE/last_update.json" 2>/dev/null; }
LOGS=$STATE/logs/nexrev-fleet-test-1

title "R1. install exits 75 (EX_TEMPFAIL) twice -> retried in place with backoff, update succeeds"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
hookc fake_mcuboot EXIT.install.nrf52_coproc "75 2"
run --local "$REL"
check "$RC" 0 "exit code"
check "$(phase)" AWAITING_COMMIT "phase"
contains "nrf52_coproc install: attempt 2/4 after [0-9]*s: HANDLER_TEMPFAIL"
contains "nrf52_coproc install: attempt 3/4 after"
check "$(runs fake_mcuboot install nrf52_coproc)" 3 "install runs"
check "$(ls "$LOGS" | grep -c '^nrf52_coproc.install.[123].log$')" 3 "one step log per attempt"
run --rollback

title "R2. unknown exit code 42 at install -> RELEASE_FATAL UNCLASSIFIED, no retry, all aborted"
reset_device; write_config ""
hookc fake_mcuboot EXIT.install.nrf52_coproc "42"
run --local "$REL"
check "$RC" 1 "exit code"
contains "RELEASE_FATAL UNCLASSIFIED"
check "$(runs fake_mcuboot install nrf52_coproc)" 1 "install runs"
check "$(lastu 'd["failure"]["class"] + " " + d["failure"]["code"]')" "RELEASE_FATAL UNCLASSIFIED" "failure record in last_update.json"
check "$(ls "$STATE"/handlers/*/*.staged 2>/dev/null | wc -l | tr -d ' ')" 0 "staged images left"
run --status
contains "FAILED nexrev-fleet-test-1 .*\[UNCLASSIFIED\]"

title "R3. install always 75 -> after 4 attempts undone, NOT marked failed, download kept and reused"
reset_device; write_config ""
hookc fake_mcuboot EXIT.install.nrf52_coproc "75"
run --local "$REL"
check "$RC" 1 "exit code"
check "$(runs fake_mcuboot install nrf52_coproc)" 4 "install runs"
contains "is TRANSIENT: the release is NOT marked failed"
check "$(versions)" "$OLD" "versions"
[ -f "$STATE/downloads/ble-coproc-$COPROC1.bin" ] && ok "verified download kept" || bad "download removed"
run --status
check "$(grep -c 'FAILED nexrev' "$W/out.txt")" 0 "release in the failed list"
rm -f "$STATE/handlers/fake_mcuboot/EXIT.install.nrf52_coproc"
run --local "$REL"
check "$RC" 0 "next attempt exit code"
contains "artifact cached, SHA ok — skipping download: ble-coproc-$COPROC1.bin"
run --rollback

title "R4. apply exits 76 (EX_PROTOCOL) -> no retry (target may have changed), rolled back"
reset_device; write_config ""
hookc fake_mcuboot EXIT.apply.nrf52_coproc "76"
run --local "$REL"
check "$RC" 1 "exit code"
check "$(runs fake_mcuboot apply nrf52_coproc)" 1 "apply runs"
contains "RELEASE_FATAL HANDLER_PROTOCOL"
check "$(versions)" "$OLD" "versions"
check "$(runs fake_mcuboot rollback nrf52_coproc)" 1 "the failed apply was rolled back"

title "R5. apply exits 75 once (target unchanged) -> retried, update succeeds"
reset_device; write_config ""
hookc fake_mcuboot EXIT.apply.nrf52_coproc "75 1"
run --local "$REL"
check "$RC" 0 "exit code"
check "$(runs fake_mcuboot apply nrf52_coproc)" 2 "apply runs"
run --rollback

title "R6. rollback exits 80 (IRREVERSIBLE) -> DEVICE_FATAL, RECOVERY_FAILED, no retry"
reset_device; write_config ""
hookc fake_mcuboot EXIT.rollback.nrf91_app "80"
hook fake_modem_full FAIL.apply.nrf91_modem
run --local "$REL"
check "$RC" 3 "exit code"
check "$(phase)" RECOVERY_FAILED "phase"
contains "DEVICE_FATAL ROLLBACK_IMPOSSIBLE"
check "$(runs fake_mcuboot rollback nrf91_app)" 1 "rollback runs"
rm -f "$STATE"/handlers/*/EXIT.* "$STATE"/handlers/*/FAIL.*
run --rollback
check "$(phase)" IDLE "phase after a manual --rollback"

title "R7. apply silent past its stall limit -> SIGTERM, STEP_STALLED, rolled back"
reset_device; CFG_EXTRA=', "stall_timeouts": {"apply": 2}' write_config ""
hookc fake_mcuboot SLOW.apply.nrf52_coproc "10 0"
t0=$(date +%s); run --local "$REL"; t1=$(date +%s)
check "$RC" 1 "exit code"
contains "RELEASE_FATAL STEP_STALLED"
[ $((t1 - t0)) -lt 9 ] && ok "stopped after $((t1 - t0))s (step would have run 10s)" || bad "not stopped early ($((t1 - t0))s)"
grep -q "end: STEP_STALLED, killed by SIGTERM" "$LOGS/nrf52_coproc.apply.1.log" && ok "step log names the signal and reason" \
    || bad "step log lacks the end line"
check "$(versions)" "$OLD" "versions"

title "R8. apply slow but printing (5s, a line per second, stall limit 2s) -> not stopped"
reset_device; CFG_EXTRA=', "stall_timeouts": {"apply": 2}' write_config ""
hookc fake_mcuboot SLOW.apply.nrf52_coproc "5 1"
run --local "$REL"
check "$RC" 0 "exit code"
contains "\[nrf52_coproc apply#1\] fake: apply of nrf52_coproc still working (3s)"
grep -q "\[out\] fake: apply of nrf52_coproc still working (5s)" "$LOGS/nrf52_coproc.apply.1.log" && ok "every line in the step log" \
    || bad "step log incomplete"
grep -q "env\] NEXREV_COMPONENT=nrf52_coproc" "$LOGS/nrf52_coproc.apply.1.log" && ok "step log header has the environment" \
    || bad "no environment in the step log"
run --commit
check "$RC" 0 "commit"
grep -q "\[OTA-STEP\] nrf52_coproc | apply | OK ([5-9]\.[0-9]s)" "$STATE/update.log" && ok "apply timing in its [OTA-STEP] line" \
    || bad "no apply timing"
check "$(lastu 'len([s for s in d["steps"] if s["step"] == "apply" and s["durationS"] >= 4])')" 1 "apply duration in last_update.json"

title "R9. silent wait sending HEARTBEAT on fd 3 (5s, stall limit 2s) -> not stopped"
reset_device; CFG_EXTRA=', "stall_timeouts": {"install": 2}' write_config ""
hookc fake_mcuboot HEARTBEAT.install.nrf52_coproc "5 1"
run --local "$REL"
check "$RC" 0 "exit code"
contains "progress: PHASE wait-lock"
run --rollback

title "R10. handler ignores SIGTERM -> SIGKILL after the grace period, nothing left running"
reset_device; CFG_EXTRA=', "stall_timeouts": {"apply": 1}' write_config ""
hookc fake_mcuboot IGNORETERM.apply.nrf52_coproc ""
run --local "$REL"
check "$RC" 1 "exit code"
grep -q "killed by SIGKILL" "$LOGS/nrf52_coproc.apply.1.log" && ok "ended by SIGKILL" || bad "no SIGKILL"
sleep 0.5
check "$(pgrep -f 'fake_impl.sh apply nrf52_coproc' | wc -l | tr -d ' ')" 0 "processes of the step left"

title "R11. progress on fd 3 -> live status file shows it; junk lines ignored"
reset_device; write_config ""
hookc fake_mcuboot PROGRESS.apply.nrf52_coproc "0.4"
"$BIN" --config "$CFG" --local "$REL" > "$W/out.txt" 2>&1 &
P=$!
seen_progress() { grep -q '"subPhase": "upload"' "$W/run/status.json" 2>/dev/null && grep -q '"progress": [1-9]' "$W/run/status.json"; }
if wait_for 15 seen_progress; then ok "status.json shows progress + sub-phase"; else bad "no progress in status.json"; fi
python3 -c "import json;json.load(open('$W/run/status.json'))" && ok "status.json is valid JSON while running" || bad "invalid status.json"
wait $P
contains "progress: PROGRESS 50 uploaded"
grep -q "\[prg?\] this is not a valid progress line" "$LOGS/nrf52_coproc.apply.1.log" && ok "malformed progress line ignored (step log only)" \
    || bad "malformed line not logged"
run --rollback

title "R12. --run-step: one step like during an update; target-changing steps need --force"
reset_device; write_config ""
run --local "$REL"
run --run-step nrf91_app get_version
check "$RC" 0 "get_version exit code"
contains "version: '$APP1'"
run --run-step nrf91_app apply
check "$RC" 2 "apply without --force"
contains "refused without --force"
run --rollback

title "R13. circuit breaker: 3 releases in a row fail after touching the device -> PAUSED"
reset_device; write_config ""
hook fake_mcuboot FAIL.apply.nrf52_coproc
for s in 21 22 23; do SEQ=$s make_release "$APP1" "$MODEM1" "$COPROC1"; run --local "$REL"; done
contains "CIRCUIT BREAKER"
run --status
contains "PAUSED (circuit breaker)"
run --resume
check "$RC" 0 "--resume"
run --status
check "$(grep -c 'PAUSED' "$W/out.txt")" 0 "paused after --resume"

title "R14. handler hash mismatch beyond the publish window -> RELEASE_FATAL, marked failed"
reset_remote; RETRY_EXTRA=', "publish_window_s": 0' write_config ""
REMOTE_APP=1 make_release "$APP1" "$MODEM1" "$COPROC1"
echo "# tampered" >> "$REL/remote_mcuboot.sh"
run --local "$REL"
check "$RC" 1 "exit code"
contains "RELEASE_FATAL SIZE_MISMATCH"
contains "release marked as failed"
check "$(remote_versions)" "$APP0 $MODEM0 $COPROC0" "nothing touched"

IRR=', "irreversible_components": ["nrf91_app"]'
title "R15. irreversible nrf91_app + rootfs: applied only after reboot + health check -> commit"
reset_device; CFG_EXTRA=$IRR write_config "$HEALTH"; make_release "$APP1" "$MODEM1" "$COPROC1" "$A551"
run --local "$REL"
check "$(phase)" AWAITING_REBOOT "phase"
check "$(version fake_mcuboot nrf91_app)" "$APP0" "nrf91_app not applied before the reboot"
contains "nrf91_app v2.2.7-9-gold0000->$APP1 (STAGED, applied last)"
sim_reboot ok
run --boot-check
run --health-check
check "$RC" 0 "exit code"
check "$(versions)" "$APP1 $MODEM1 $COPROC1 $A551" "versions"
hc=$(grep -n "health check passed" "$STATE/update.log" | head -1 | cut -d: -f1)
ap=$(grep -n "\[nrf91_app apply#1\] run:" "$STATE/update.log" | head -1 | cut -d: -f1)
[ -n "$hc" ] && [ -n "$ap" ] && [ "$ap" -gt "$hc" ] && ok "irreversible apply after the health check" || bad "wrong order ($hc / $ap)"

title "R16. irreversible: health check fails after the reboot -> it was never applied, clean rollback"
reset_device; CFG_EXTRA=$IRR write_config "$HEALTH"
run --local "$REL"; sim_reboot ok; run --boot-check
NEXREV_FAKE_HEALTH_FAIL=1 run --health-check
check "$RC" 1 "exit code"
check "$(runs fake_mcuboot apply nrf91_app)" 0 "nrf91_app apply runs"
check "$(version fake_mcuboot nrf91_app)" "$APP0" "nrf91_app version"
check "$(last_result)" rolled_back "last_update result"

title "R17. irreversible: fails after its apply -> PARTIAL_IRREVERSIBLE, the rest rolled back"
reset_device; CFG_EXTRA=$IRR write_config "$HEALTH"
run --local "$REL"; sim_reboot ok; run --boot-check
hookc fake_mcuboot WRONGVER.get_version.nrf91_app ""
run --health-check
check "$RC" 3 "exit code"
check "$(phase)" RECOVERY_FAILED "phase"
contains "DEVICE_FATAL PARTIAL_IRREVERSIBLE"
check "$(version fake_mcuboot nrf91_app) $(version fake_modem_full nrf91_modem) $(version fake_mcuboot nrf52_coproc)" \
    "$APP1 $MODEM0 $COPROC0" "nrf91_app kept new, the others rolled back"
check "$(recorded nrf91_app)" "$APP1" "recorded version of the kept component"
run --rollback
check "$RC" 1 "acknowledging --rollback"
check "$(phase)" IDLE "phase"
contains "EXCEPT its irreversible"

title "R18. power loss during install -> TRANSIENT, download kept; 4th time -> INTERRUPTED_REPEATEDLY"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
for i in 1 2 3; do
    hook fake_mcuboot CRASH.install.nrf52_coproc
    run --local "$REL"
    run --boot-check
done
check "$RC" 1 "boot check exit code"
contains "TRANSIENT INTERRUPTED_POWER_LOSS"
[ -f "$STATE/downloads/ble-coproc-$COPROC1.bin" ] && ok "download kept across power losses" || bad "download removed"
hook fake_mcuboot CRASH.install.nrf52_coproc
run --local "$REL"
contains "artifact cached, SHA ok — skipping download"
run --boot-check
contains "RELEASE_FATAL INTERRUPTED_REPEATEDLY"
run --status
contains "FAILED nexrev-fleet-test-1"

title "R19. step logs: only the newest releases kept; --status --live asks the handlers"
reset_device; write_config ""
for i in 1 2 3 4 5 6 7; do mkdir -p "$STATE/logs/old-$i"; echo x > "$STATE/logs/old-$i/a.log"; touch -t "20260101010$i" "$STATE/logs/old-$i"; done
run --local "$REL"
check "$(ls "$STATE/logs" | wc -l | tr -d ' ')" 5 "release log directories kept"
[ -d "$STATE/logs/old-7" ] && [ ! -d "$STATE/logs/old-1" ] && ok "oldest removed first" || bad "wrong ones removed"
run --commit
run --status
contains "nrf91_app: installed '$APP1' (recorded "
run --status --live
contains "live: running '$APP1'"


# ------------------------------------------- OTA requirements R1-R13 (OTA_REQUIREMENTS_SPEC.md)
title "N1. R9: no component compatible (hw_model) -> REJECTED, nothing downloaded or installed"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
run --local "$REL" --prop hw_model=nexrev_tri_card_neg
check "$RC" 0 "exit code"
contains "skipped: hw_model mismatch (device=nexrev_tri_card_neg, release needs nexrev_tri_card_full or nexrev_tri_card_mini)"
contains "REJECTED: not compatible with this device"
contains "result  : REJECTED"
check "$(versions)" "$OLD" "device unchanged"
check "$(ls "$STATE/downloads" 2>/dev/null | grep -cv incoming | tr -d ' ')" 0 "nothing downloaded"
check "$(phase)" IDLE "phase"

title "N2. R9: one component not compatible (has_coprocessor) -> skipped with the reason, the rest updated"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
run --local "$REL" --prop has_coprocessor=false
check "$RC" 0 "exit code"
contains "\[nrf52_coproc\] skipped: has_coprocessor mismatch (device=false, release needs true)"
check "$(phase)" AWAITING_COMMIT "phase"

title "N3. R13: abort flag set before the update -> aborted in pre-flight, nothing touched, flag cleared"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
touch "$STATE/abort"
run --local "$REL"
check "$RC" 1 "exit code"
contains "OTA ABORTED by user"
contains "result  : ABORTED"
check "$(versions)" "$OLD" "device unchanged"
if [ -f "$STATE/abort" ]; then bad "abort flag still there"; else ok "abort flag cleared"; fi

title "N4. R13: abort during an install -> that step finishes, then everything is undone"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
hookc fake_modem_full SLOW.install.nrf91_modem "3 1"
(wait_for 30 grep -qs "^install nrf91_modem" "$STATE/handlers/fake_modem_full/calls.log"; touch "$STATE/abort") &
ABORTER=$!
run --local "$REL"
wait $ABORTER
check "$RC" 1 "exit code"
contains "\[OTA-STEP\] nrf91_modem | install | OK"
if grep -q "\[OTA-STEP\] nrf52_coproc | install" "$W/out.txt"; then bad "a step ran after the abort"; else ok "no further step after the abort"; fi
contains "result  : ABORTED"
check "$(last_result)" aborted "last_update result"
check "$(versions)" "$OLD" "device unchanged"
check "$(recorded nrf91_modem)" "$MODEM0" "installed.json unchanged"
if [ -f "$STATE/abort" ]; then bad "abort flag still there"; else ok "abort flag cleared"; fi
run --status
contains "ABORTED_BY_USER"

title "N5. R13: abort after the components were applied -> rolled back (modem from the handler's backup)"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
hookc fake_mcuboot SLOW.apply.nrf52_coproc "3 1"
(wait_for 30 grep -qs "^apply nrf52_coproc" "$STATE/handlers/fake_mcuboot/calls.log"; touch "$STATE/abort") &
ABORTER=$!
run --local "$REL"
wait $ABORTER
check "$RC" 1 "exit code"
contains "\[OTA-STEP\] nrf52_coproc | apply | OK"
contains "reflashing the backup ($MODEM0)"
check "$(versions)" "$OLD" "device back on the old versions"
check "$(recorded nrf91_app) $(recorded nrf91_modem) $(recorded nrf52_coproc)" "$APP0 $MODEM0 $COPROC0" "installed.json back"
contains "result  : ABORTED"

title "N6. R1: a lower sequence is refused; accepted with allow_manifest_replay (debug)"
reset_device; write_config ""
SEQ=5 make_release "$APP1" "$MODEM1" "$COPROC1"
run --local "$REL"; run --commit
check "$(recorded_release)" "nexrev-fleet-test-5" "release 5 installed"
SEQ=3 make_release "$APP0" "$MODEM0" "$COPROC0"
run --local "$REL"
check "$RC" 1 "lower sequence refused"
contains "SEQUENCE_REPLAY"
CFG_EXTRA=', "allow_manifest_replay": true' write_config ""
run --local "$REL"
check "$RC" 0 "accepted with allow_manifest_replay"
contains 'sequence 3 < highest 5: accepted ("allow_manifest_replay", debug build)'
contains "OTA: nexrev-fleet-test-5 → nexrev-fleet-test-3"
run --commit
check "$(versions)" "$OLD" "old release installed again"

title "N7. R8 shape: only one component changes -> the others are logged as skipped: already at"
reset_device; write_config ""; make_release "$APP0" "$MODEM0" "$COPROC1"
run --local "$REL"; run --commit
grep -q "\[nrf91_app\] skipped: already at $APP0" "$STATE/update.log" && ok "app: skipped: already at" || bad "app not logged as skipped"
grep -q "\[nrf91_modem\] skipped: already at $MODEM0" "$STATE/update.log" && ok "modem: skipped: already at" || bad "modem not logged as skipped"
if grep -q "OTA-STEP\] nrf91_app\|OTA-STEP\] nrf91_modem" "$STATE/update.log"; then bad "a skipped component ran a step"; else ok "only nrf52_coproc ran steps"; fi
contains "nrf91_app *$APP0 *$APP0 *skipped"
contains "nrf52_coproc *$COPROC0 *$COPROC1 *updated"
check "$(versions)" "$APP0 $MODEM0 $COPROC1 $A550" "versions"


# ------------------------------------------- demo runbook D17-D29 (OTA_REQUIREMENTS_SPEC.md)
# edit_release <python statement on m (the manifest)>: change $REL/manifest.json, sign again.
edit_release() {
    python3 -I -c 'import json,sys
p=sys.argv[1]; m=json.load(open(p)); cs={c["component"]: c for c in m["release"]["components"]}
exec(sys.argv[2])
json.dump(m, open(p, "w"), indent=2)' "$REL/manifest.json" "$1"
    "$HERE/../tools/sign_manifest.sh" sign "$W/release.key" "$REL/manifest.json" > /dev/null
}

title "D1. D19/D23/D26: nothing to do for a new release -> recorded with its sequence; seen kept; --versions notes"
reset_device; write_config ""; SEQ=7 make_release "$APP0" "$MODEM0" "$COPROC0"
run --local "$REL"
check "$RC" 0 "exit code"
contains "Manifest fetched: nexrev-fleet-test-7, sequence 7 (previous: nexrev-fleet-factory, sequence unknown)"
contains "release nexrev-fleet-test-7 (seq 7) recorded: nothing to install, every applicable component already matches"
check "$(recorded_release)" "nexrev-fleet-test-7" "releaseId recorded"
grep -q '"sequence": 7' "$STATE/installed.json" && ok "sequence recorded" || bad "no sequence in installed.json"
grep -q '"result": "nothing to do"' "$STATE/last_update.json" && ok "lastSeen: nothing to do" || bad "no lastSeen"
run --local "$REL"
contains "manifest seq 7 = installed seq 7: no action"
run --versions
contains "releaseId : nexrev-fleet-test-7 (seq 7)"
contains "a55_rootfs .*(not in release nexrev-fleet-test-7)"
run --versions --prop has_coprocessor=false
contains "nrf52_coproc .*(not in this release for this device: has_coprocessor mismatch (device=false, release needs true))"
run --status
contains "last release seen"

title "D2. D20: \"enabled\": false -> skipped before compatibility, nothing downloaded for it"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
edit_release 'cs["nrf52_coproc"]["enabled"] = False'
run --local "$REL"
check "$RC" 0 "exit code"
contains "\[nrf52_coproc\] skipped: disabled in the manifest"
if ls "$STATE/downloads" | grep -q ble-coproc; then bad "disabled component downloaded"; else ok "nothing downloaded for it"; fi
run --commit
contains "nrf52_coproc .*skipped (disabled in manifest)"
check "$(versions)" "$APP1 $MODEM1 $COPROC0 $A550" "versions: coproc untouched"
run --versions
contains "nrf52_coproc .*(disabled in the release)"
edit_release 'cs["nrf52_coproc"]["enabled"] = "no"'
run --local "$REL"
check "$RC" 1 "bad enabled value refused"
contains '"enabled" must be true or false'

title "D3. D25/D27: hold_after_download_s -> DOWNLOADED, hold, then INSTALLING/INSTALLED/COMMITTED"
reset_device; CFG_EXTRA=', "hold_after_download_s": 2' write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
run --local "$REL"
check "$RC" 0 "exit code"
contains "\[OTA-STATE\] DOWNLOADED: all files verified and kept -- installing in 2 s (hold_after_download_s)"
contains "\[OTA-STATE\] INSTALLING: nexrev-fleet-test-1, sequence 1"
contains "\[OTA-STATE\] INSTALLED: every component applied and running the new version"
run --commit
contains "\[OTA-STATE\] COMMITTED: nexrev-fleet-test-1, sequence 1"

title "D4. D25: abort during the hold -> ABORTED, nothing installed"
reset_device; CFG_EXTRA=', "hold_after_download_s": 6' write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1"
(sleep 2; touch "$STATE/abort") &
ABORTER=$!
run --local "$REL"
wait $ABORTER
check "$RC" 1 "exit code"
contains "result  : ABORTED"
if grep -q "OTA-STEP\] .* | install" "$W/out.txt"; then bad "something was installed"; else ok "nothing installed"; fi
check "$(versions)" "$OLD" "device unchanged"

title "D5. D27: rebootRequired component -> REBOOT_PENDING; rollback -> ROLLING_BACK / ROLLED_BACK"
reset_device; write_config ""; make_release "$APP1" "$MODEM1" "$COPROC1" "$A551"
run --local "$REL"
contains "\[OTA-STATE\] REBOOT_PENDING: one reboot for every rebootRequired component"
run --rollback
contains "\[OTA-STATE\] ROLLING_BACK"
contains "\[OTA-STATE\] ROLLED_BACK"

title "D6. D22: debug default props dir is <state_dir>/props"
reset_device
sed '/"props_dir"/d' "$CFG" > "$W/cfg_noprops.json"
rm -rf "$STATE/props"; mkdir -p "$STATE/props"
echo nexrev_tri_card_mini > "$STATE/props/hw_model"; echo 1 > "$STATE/props/hw_rev"; echo false > "$STATE/props/has_coprocessor"
"$BIN" --config "$W/cfg_noprops.json" --status > "$W/out.txt" 2>&1
contains "device props : $STATE/props"
contains "hw_model=nexrev_tri_card_mini"
rm -rf "$STATE/props"

# ------------------------------------------- robustness: service mode
if command -v python3 > /dev/null 2>&1; then
PORT2=${PORT2:-8782}
WWW2=$W/www2
mkdir -p "$WWW2/channel"
python3 "$HERE/test_http_server.py" "$WWW2" "$PORT2" 2> "$W/http2.log" &
HTTP2_PID=$!
trap 'kill $HTTP_PID $HTTP2_PID 2>/dev/null; wait 2>/dev/null; [ -z "${KEEP:-}" ] && rm -rf "$W"' EXIT
sleep 1
CHANNEL2=http://127.0.0.1:$PORT2/channel/manifest.json
publish2() {  # publish2 <sequence> <app> <modem> <coproc> [<a55>]
    local seq=$1
    shift
    SEQ=$seq BASE_URL=http://127.0.0.1:$PORT2/releases/$seq make_release "$@"
    mkdir -p "$WWW2/releases/$seq"
    cp "$REL"/* "$WWW2/releases/$seq/"
    cp "$REL/manifest.json.sig" "$WWW2/channel/manifest.json.sig"
    cp "$REL/manifest.json" "$WWW2/channel/manifest.json"
}
faults() { printf '%s\n' "$1" > "$WWW2/_faults.json"; }

title "RS1. manifest HTTP 503 three times -> backoff grows (interval, 2x, 4x), then the update"
reset_device; write_config "$HEALTH" "$CHANNEL2"
publish2 31 "$APP1" "$MODEM1" "$COPROC1"
faults '{"/channel/manifest.json": {"status": 503, "times": 3}}'
start_daemon
if wait_for 40 committed; then ok "committed once the server recovered"; else bad "not committed"; fi
stop_daemon
contains "TRANSIENT failure #3 fetching the manifest: HTTP_503"
w=$(sed -n 's/.*fetching the manifest: HTTP_503 -- next attempt in about \([0-9]*\)s.*/\1/p' "$W/out.txt" | tr '\n' ' ')
set -- $w
[ "$#" -eq 3 ] && [ "$3" -gt "$1" ] && ok "waits grow: $w" || bad "waits do not grow: '$w'"
check "$(grep -c 'FAILED' "$W/out.txt")" 0 "nothing marked failed"

title "RS2. firmware download stalls at 1000 bytes -> resumed with a Range request, hash OK"
reset_device; CFG_EXTRA=', "download_stall_timeout_s": 2' write_config "$HEALTH" "$CHANNEL2"
publish2 32 "$APP1" "$MODEM1" "$COPROC1"
faults "{\"/releases/32/ble-coproc-$COPROC1.bin\": {\"stall_after\": 1000, \"stall_s\": 20, \"times\": 1}}"
start_daemon
if wait_for 40 committed; then ok "committed"; else bad "not committed"; fi
stop_daemon
grep -q "GET /releases/32/ble-coproc-$COPROC1.bin bytes=1000- -> 206" "$W/http2.log" && ok "resumed at byte 1000 (HTTP 206)" \
    || bad "no Range request"
contains "DOWNLOAD_STALLED"

title "RS3. downloaded handler changed on disk after the download -> not run, downloaded again"
reset_remote; write_config "$HEALTH" "$CHANNEL2"
REMOTE_APP=1 publish2 33 "$APP1" "$MODEM1" "$COPROC1"
hook fake_mcuboot TAMPER.install.nrf52_coproc
start_daemon
if wait_for 40 committed; then ok "committed"; else bad "not committed"; fi
stop_daemon
contains "changed on disk"
contains "handler script downloaded again"

title "RS4. service while PAUSED (circuit breaker) -> no update until --resume"
reset_device; write_config "$HEALTH" "$CHANNEL2"
hook fake_mcuboot FAIL.apply.nrf52_coproc
for s in 21 22 23; do SEQ=$s make_release "$APP1" "$MODEM1" "$COPROC1"; run --local "$REL"; done
rm -f "$STATE/handlers/fake_mcuboot/FAIL.apply.nrf52_coproc"
publish2 34 "$APP1" "$MODEM1" "$COPROC1"
start_daemon
sleep 3
in_daemon_output "automatic updates are PAUSED" && ok "service reports PAUSED" || bad "no PAUSED note"
in_daemon_output "new manifest at" && bad "acted on a manifest while paused" || ok "no update while paused"
run --resume
if wait_for 30 committed; then ok "updated after --resume"; else bad "not updated after --resume"; fi
stop_daemon

title "RS5. systemd notify: READY, STATUS and WATCHDOG sent"
reset_device; write_config "$HEALTH" "$CHANNEL2"
rm -f "$W/n.sock"
python3 -c '
import socket,sys
s=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM); s.bind(sys.argv[1])
while True: print(s.recv(4096).decode(errors="replace").replace("\n"," | "), flush=True)' "$W/n.sock" > "$W/notify.txt" 2>&1 &
NPID=$!
sleep 0.5
NOTIFY_SOCKET=$W/n.sock WATCHDOG_USEC=1000000 start_daemon
sleep 3
stop_daemon
kill $NPID 2>/dev/null
grep -q "READY=1" "$W/notify.txt" && ok "READY=1" || bad "no READY=1"
grep -q "STATUS=" "$W/notify.txt" && ok "STATUS= lines" || bad "no STATUS="
grep -q "WATCHDOG=1" "$W/notify.txt" && ok "WATCHDOG=1" || bad "no WATCHDOG=1"

title "RS6. --follow shows the pipeline and handler output live, ends with the update"
reset_device; write_config "$HEALTH" "$CHANNEL2"
publish2 35 "$APP1" "$MODEM1" "$COPROC1"
hookc fake_mcuboot SLOW.install.nrf52_coproc "3 1"
"$BIN" --config "$CFG" --follow > "$W/follow.txt" 2>&1 &
FPID=$!
start_daemon
if wait_for 40 committed; then ok "committed"; else bad "not committed"; fi
wait_for 10 grep -q "update ended" "$W/follow.txt"
kill $FPID 2>/dev/null
stop_daemon
grep -q "^\[pipeline\] .*nrf52_coproc .*(INSTALLING #1)" "$W/follow.txt" && ok "pipeline line" || bad "no pipeline line"
grep -q "still working" "$W/follow.txt" && ok "handler output" || bad "no handler output"
grep -q "update ended" "$W/follow.txt" && ok "ended with the update" || bad "did not end"

title "RS7. --check-manifest: publish check of a server tree"
"$BIN" --check-manifest "$CHANNEL2" > "$W/out.txt" 2>&1
check "$?" 0 "good tree"
contains "OK to publish"
echo corrupt >> "$WWW2/releases/35/mfw_nrf9160_$MODEM1.zip"
"$BIN" --check-manifest "$CHANNEL2" --min-sequence 40 > "$W/out.txt" 2>&1
check "$?" 1 "tree with a changed file"
contains "PROBLEM: nrf91_modem firmware: SIZE_MISMATCH"
contains "PROBLEM: sequence 35 is not higher than the previous 40"

title "RS8. R11: the server ignores the Range request (HTTP 200) -> part discarded, started over, hash OK"
reset_device; CFG_EXTRA=', "download_stall_timeout_s": 2' write_config "$HEALTH" "$CHANNEL2"
publish2 45 "$APP1" "$MODEM1" "$COPROC1"
faults "{\"/releases/45/ble-coproc-$COPROC1.bin\": {\"stall_after\": 1000, \"stall_s\": 20, \"times\": 1}, \"/releases/45/ble-coproc-$COPROC1.bin#range\": {\"ignore_range\": true, \"times\": 1}}"
start_daemon
if wait_for 40 committed; then ok "committed"; else bad "not committed"; fi
stop_daemon
contains "server sent the whole file (HTTP 200): partial download (1000 bytes) discarded, starting over"
grep -q "GET /releases/45/ble-coproc-$COPROC1.bin bytes=1000- -> 200" "$W/http2.log" && ok "Range request answered with 200" \
    || bad "no ignored Range request"
contains "\[OTA-STEP\] nrf52_coproc | verify | OK sha256"

title "RS9. D21/D27: first check logs the manifest + previous release; poll_interval validated (rejected), watched, applied at once"
reset_device; write_config "$HEALTH" "$CHANNEL2"
faults '{}'
publish2 46 "$APP0" "$MODEM0" "$COPROC0"
echo abc > "$STATE/poll_interval"
start_daemon
if wait_for 10 in_daemon_output "poll_interval 'abc' rejected (allowed 10..900 or -1): keeping 1 s"; then ok "abc rejected, default kept"; else bad "no warning for abc"; fi
wait_for 10 in_daemon_output "Manifest fetched: nexrev-fleet-test-46, sequence 46 (previous: nexrev-fleet-factory, sequence unknown)" \
    && ok "first check: manifest + previous release" || bad "no Manifest fetched line"
wait_for 5 in_daemon_output "release nexrev-fleet-test-46 (seq 46) recorded: nothing to install" && ok "nothing-to-do release recorded (D23)" \
    || bad "nothing-to-do release not recorded"
echo 5 > "$STATE/poll_interval"
if wait_for 5 in_daemon_output "poll_interval '5' rejected (allowed 10..900 or -1): keeping 1 s"; then ok "5 rejected"; else bad "5 not rejected"; fi
echo 900 > "$STATE/poll_interval"
if wait_for 5 in_daemon_output "poll interval changed 1 → 900 s, next check in 900 s"; then ok "change logged"; else bad "change not logged"; fi
echo 2000 > "$STATE/poll_interval"
if wait_for 5 in_daemon_output "poll_interval '2000' rejected (allowed 10..900 or -1): keeping 900 s"; then ok "2000 rejected, 900 kept"; else bad "2000 not rejected"; fi
publish2 47 "$APP1" "$MODEM1" "$COPROC1"
echo 12 > "$STATE/poll_interval"   # a change triggers an immediate check (the interval is 900 s now)
if wait_for 30 committed; then ok "checked right away after the change, committed"; else bad "no immediate check"; fi
stop_daemon
contains "Manifest change detected: nexrev-fleet-test-46 → nexrev-fleet-test-47"
contains "Manifest fetched: nexrev-fleet-test-47, sequence 47 (previous: nexrev-fleet-test-46, sequence 46)"

title "RS10. R4: user_input enabled -> paused after the reboot, continue -> commit"
reset_device; write_config "$HEALTH" "$CHANNEL2" "" never
faults '{}'
publish2 48 "$APP1" "$MODEM1" "$COPROC1" "$A551"
echo enabled > "$STATE/user_input"
start_daemon
if wait_for 30 in_daemon_output "waiting for a manual reboot"; then ok "applied, waiting for the reboot"; else bad "not awaiting reboot"; fi
stop_daemon
sim_reboot ok
run --boot-check
contains "PAUSED after the reboot"
check "$(cat "$STATE/user_input")" waiting "user_input set to waiting"
check "$(recorded a55_rootfs)" "$A551" "rootfs recorded when verified after the reboot"
run --status
contains "PAUSED: waiting for"
start_daemon
sleep 3
if committed; then bad "committed while paused"; else ok "still paused"; fi
echo continue > "$STATE/user_input"
if wait_for 30 committed; then ok "committed after continue"; else bad "not committed after continue"; fi
stop_daemon
contains "user_input 'continue': continuing the update"
check "$(versions)" "$APP1 $MODEM1 $COPROC1 $A551" "versions"

title "RS11. R4: no answer within user_input_timeout_s -> continues by itself (no rollback)"
reset_device; CFG_EXTRA=', "user_input_timeout_s": 3' write_config "$HEALTH" "$CHANNEL2" "" never
publish2 49 "$APP1" "$MODEM1" "$COPROC1" "$A551"
echo enabled > "$STATE/user_input"
start_daemon
wait_for 30 in_daemon_output "waiting for a manual reboot"
stop_daemon
sim_reboot ok
run --boot-check
contains "PAUSED after the reboot"
start_daemon
if wait_for 30 committed; then ok "committed after the time limit"; else bad "not committed"; fi
stop_daemon
contains "user_input: no answer after 0 min: continuing"

title "RS12. R4: user_input disabled -> no pause"
reset_device; write_config "$HEALTH" "$CHANNEL2" "" never
publish2 50 "$APP1" "$MODEM1" "$COPROC1" "$A551"
echo disabled > "$STATE/user_input"
start_daemon
wait_for 30 in_daemon_output "waiting for a manual reboot"
stop_daemon
sim_reboot ok
run --boot-check
if grep -q "PAUSED" "$W/out.txt"; then bad "paused although disabled"; else ok "not paused"; fi
start_daemon
if wait_for 30 committed; then ok "committed"; else bad "not committed"; fi
stop_daemon

title "RS13. R13: abort while paused after the reboot -> rolled back (slot switched back), ABORTED, flag cleared"
reset_device; write_config "$HEALTH" "$CHANNEL2" "touch $W/rebooted" never
publish2 51 "$APP1" "$MODEM1" "$COPROC1" "$A551"
echo enabled > "$STATE/user_input"
start_daemon
wait_for 30 in_daemon_output "waiting for a manual reboot"
stop_daemon
sim_reboot ok
run --boot-check
start_daemon
sleep 2
touch "$STATE/abort"
if wait_for 30 in_daemon_output "result  : ABORTED"; then ok "aborted"; else bad "not aborted"; fi
stop_daemon
contains "OTA ABORTED by user"
check "$(recorded nrf91_app) $(recorded a55_rootfs)" "$APP0 $A550" "installed.json back on the old versions"
if [ -f "$STATE/abort" ]; then bad "abort flag still there"; else ok "abort flag cleared"; fi
contains "switching a55_rootfs back to the old slot"
title "DS1. D17/D18/D21: poll_interval -1 pauses checks; check_now checks once while paused; resume checks at once"
reset_device; write_config "$HEALTH" "$CHANNEL2"
faults '{}'
publish2 52 "$APP0" "$MODEM0" "$COPROC0"
echo -1 > "$STATE/poll_interval"
start_daemon
if wait_for 5 in_daemon_output "updates paused (poll_interval -1): no manifest checks until it changes"; then ok "paused at start"; else bad "no paused line"; fi
publish2 53 "$APP1" "$MODEM1" "$COPROC1"
sleep 3
in_daemon_output "Manifest fetched" && bad "fetched a manifest while paused" || ok "no manifest fetched while paused"
touch "$STATE/check_now"
if wait_for 5 in_daemon_output "check_now: checking the manifest now"; then ok "check_now picked up"; else bad "check_now ignored"; fi
if wait_for 30 committed; then ok "release 53 installed by check_now"; else bad "not installed by check_now"; fi
[ -f "$STATE/check_now" ] && bad "check_now not deleted" || ok "check_now deleted"
in_daemon_output "updates resumed" && bad "check_now ended the pause" || ok "still paused after check_now"
echo 0 > "$STATE/poll_interval"
if wait_for 5 in_daemon_output "poll_interval '0' rejected (allowed 10..900 or -1): keeping updates paused"; then ok "0 rejected, still paused"; else bad "0 not rejected"; fi
publish2 54 "$APP1" "$MODEM1" "$COPROC1"
echo 30 > "$STATE/poll_interval"
if wait_for 5 in_daemon_output "updates resumed: poll interval 30 s, checking now"; then ok "resumed"; else bad "no resume line"; fi
if wait_for 10 in_daemon_output "Manifest fetched: nexrev-fleet-test-54"; then ok "checked right away"; else bad "no check after resume"; fi
run --status
contains "last release seen"
stop_daemon

title "DS2. D24: device props change -> an unchanged manifest is evaluated again"
reset_device; write_config "$HEALTH" "$CHANNEL2"
faults '{}'
publish2 55 "$APP0" "$MODEM0" "$COPROC1"
echo false > "$PROPS/has_coprocessor"
start_daemon
if wait_for 10 in_daemon_output "\[nrf52_coproc\] skipped: has_coprocessor mismatch"; then ok "coproc skipped first"; else bad "coproc not skipped"; fi
sleep 2
echo true > "$PROPS/has_coprocessor"
if wait_for 30 committed; then ok "updated after the props change"; else bad "not re-evaluated"; fi
stop_daemon
echo true > "$PROPS/has_coprocessor"
contains "device props changed: has_coprocessor=false, hw_model=nexrev_tri_card_full, hw_rev=2 → has_coprocessor=true"
check "$(recorded nrf52_coproc)" "$COPROC1" "coproc installed"

kill $HTTP2_PID 2>/dev/null
fi

printf '\n\033[1m%d passed, %d failed\033[0m\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
