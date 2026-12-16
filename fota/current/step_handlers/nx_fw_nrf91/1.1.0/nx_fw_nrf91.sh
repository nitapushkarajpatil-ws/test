#!/bin/sh
# Step handler "nx_fw_nrf91" (single script, all steps, contract v2): the
# application of the Serial Modem v2 firmware on the nRF9160 (LTE IoT 4
# Click), updated over its AT UART with the DFU kit (nx-modem-dfu.sh,
# sm_dfu_host.py, sm_at.py). Follows docs/HANDLERS.md.
#
# Delivered from the server ("stepHandler" url/sha256/sizeBytes in the
# manifest), not installed by the nexrev-update recipe:
#   fota/current/step_handlers/nx_fw_nrf91/<handler version>/nx_fw_nrf91.sh
# This file is the source of that script.
#
# 1.1.0 (2026-12-16): uses the image's own /usr/bin/nx-modem-dfu (meta-cargt-nexrev,
# CMUX + ModemManager stack) before the old DFU kit; reads AT#XSMVER through
# ModemManager (mmcli --command, link stays up) and only falls back to
# "nx-modem-dfu version" (stops the cellular stack) when ModemManager has no
# modem; after apply it takes the version nx-modem-dfu read right after the
# swap ("== done: old -> new"), so the verify does not wait for LTE.
# With the security-counter MCUboot (kit 2026-12-01) a lower version of the same
# counter installs too; rollback stays "before_apply_only" (the old image is not kept).
#
# Manifest entry (the component name is free, the handler is fixed):
#     { "component": "nrf91_app", "stepHandler": { "name": "nx_fw_nrf91", ... },
#       "rebootRequired": false, "version": "v2.0.2",
#       "firmware": { "url": ".../sm2-click-app-2.0.2.signed.bin", ... } }
# The artifact is the MCUboot-signed application image
# (sm2-click-app-<x.y.z>.signed.bin). "version" must be what AT#XSMVER reports
# once the image runs (first field, e.g. v2.0.2); get_version reads exactly that.
#
# IRREVERSIBLE once applied: MCUboot on the Click has downgrade prevention.
# The capabilities say "rollback": "before_apply_only", so the updater
# applies it LAST -- after every other component is applied, (rebooted,)
# verified and health-checked (docs/STATE_MACHINE.md, [SM-5b]).
#
# Steps:
#   capabilities JSON: contract 2, rollback before_apply_only, progress, check
#   get_version  AT#XSMVER through "nx-modem-dfu.sh version". This stops the
#                cellular stack for a few seconds and restarts it (the
#                updater never runs it during a download).
#   check        pre-flight, changes nothing on the Click: DFU kit present,
#                image named after the target version, Click answering.
#   install      checks the downloaded file against the sha256 and keeps a
#                copy in NEXREV_STATE_DIR. The modem is NOT touched.
#   abort        drops the staged copy.
#   apply        "nx-modem-dfu.sh application <file>": streams the image over
#                AT#XDFU*, activates it, MCUboot swaps (~80 s) and the stack is
#                restarted. Then checks that AT#XSMVER reports the target.
#                Never reboots the i.MX93.
#   commit       checks AT#XSMVER == target, drops the staged copy.
#   rollback     drops the staged copy. After a completed apply (the Click
#                runs the new version) it is impossible: exit 80.
#
# Exit codes (docs/HANDLERS.md, contract v2):
#   0 ok   64 usage / unknown step   65 image rejected (wrong name/version,
#   MCUboot kept the old image)   69 Click not answering (temporary)
#   70 DFU kit missing   75 temporary, Click unchanged (apply: before the
#   transfer started) -- retried   76 transfer / AT error   80 rollback impossible
#
# Progress (fd $NEXREV_PROGRESS_FD, if set): PHASE version / upload / swap /
# verify, HEARTBEAT every 15 s while the DFU tool runs.
#
# Called by the updater as: handler.sh <step> <component> [args...]
# NEXREV_VERSION_FROM/TO and NEXREV_STATE_DIR come from the updater; set them
# yourself when running it by hand (or use `nexrev_update --run-step nrf91_app <step>`).
#
# Needs on the device (not part of this handler): the DFU kit tools directory,
# found in $NX_NRF91_TOOLS or one of
#   /usr/lib/nx-nrf91-dfu/tools  /opt/nrf91-dfu-kit/tools
# and a Click already running Serial Modem v2 (first install over SWD).

set -u
if [ "${NEXREV_DEBUG:-}" = 1 ]; then set -x; fi
if [ $# -lt 2 ]; then
    echo "usage: $0 capabilities|get_version|check|install|abort|apply|commit|rollback <component> [args...]" >&2
    exit 64
fi
step=$1
comp=$2
shift 2

EX_DATAERR=65
EX_UNAVAILABLE=69
EX_SOFTWARE=70
EX_TEMPFAIL=75
EX_PROTOCOL=76
EX_IRREVERSIBLE=80

progress() {
    if [ -n "${NEXREV_PROGRESS_FD:-}" ]; then
        echo "$*" >&3 2>/dev/null || true
    fi
}

# Last line of stderr = the reason the updater records.
fail_code() {
    code=$1
    shift
    echo "nx_fw_nrf91: $*" >&2
    exit "$code"
}

if [ "$step" = capabilities ]; then
    cat <<'EOF'
{"contract": 2, "rollback": "before_apply_only", "progress": true, "check": true,
 "timeouts": {"get_version": 90, "check": 120, "apply": 600, "commit": 90, "rollback": 90},
 "stallTimeouts": {"get_version": 90, "check": 120, "apply": 240, "commit": 90, "rollback": 90}}
EOF
    exit 0
fi

TOOLS=""
DFU=""
if [ -z "${NX_NRF91_TOOLS:-}" ] && [ -x /usr/bin/nx-modem-dfu ]; then
    TOOLS=/usr/bin
    DFU=/usr/bin/nx-modem-dfu
else
    for d in "${NX_NRF91_TOOLS:-}" /usr/lib/nx-nrf91-dfu/tools /opt/nrf91-dfu-kit/tools /data/nrf91-dfu-kit-2026-11-19/tools; do
        if [ -n "$d" ] && [ -f "$d/nx-modem-dfu.sh" ]; then
            TOOLS=$d
            DFU=$d/nx-modem-dfu.sh
            break
        fi
    done
fi
[ -n "$DFU" ] || fail_code $EX_SOFTWARE "nx-modem-dfu not found (/usr/bin/nx-modem-dfu, NX_NRF91_TOOLS or the DFU kit)"

S=${NEXREV_STATE_DIR:-/var/lib/nexrev/handlers/nx_fw_nrf91}
STAGED=$S/staged.bin
META=$S/staged.sha256

# Heartbeats while a long, quiet DFU tool runs; stopped on every exit.
HB=""
heartbeat_start() {
    [ -n "${NEXREV_PROGRESS_FD:-}" ] || return 0
    ( while :; do sleep 15; echo HEARTBEAT >&3 2>/dev/null || exit 0; done ) &
    HB=$!
}
heartbeat_stop() {
    if [ -n "$HB" ]; then
        kill "$HB" 2>/dev/null
        wait "$HB" 2>/dev/null
        HB=""
    fi
}

# AT#XSMVER through ModemManager: a second or two, the link stays up.
mm_version() {
    command -v mmcli >/dev/null 2>&1 || return 1
    out=$(timeout 30 mmcli -m any --command='AT#XSMVER' 2>/dev/null) || return 1
    v=$(printf '%s\n' "$out" | sed -n 's/.*#XSMVER: *"\([^"]*\)".*/\1/p' | head -n 1)
    [ -n "$v" ] || return 1
    printf '%s\n' "$v"
}

# stdout: the application version only, e.g. v2.0.2.
read_version() {
    mm_version && return 0
    echo "nx_fw_nrf91: ModemManager has no modem; asking the Click directly (cellular stops briefly)" >&2
    out=$(sh "$DFU" version 2>&1) || {
        printf '%s\n' "$out" | tail -n 5 >&2
        return 1
    }
    v=$(printf '%s\n' "$out" | sed -n 's/.*#XSMVER: *"\([^"]*\)".*/\1/p' | head -n 1)
    [ -n "$v" ] || {
        echo "nx_fw_nrf91: no #XSMVER in the reply" >&2
        return 1
    }
    printf '%s\n' "$v"
}

# The wrapper leaves the cellular stack stopped when a step fails; "version"
# starts it again.
restart_stack() {
    sh "$DFU" version >/dev/null 2>&1 || true
}

drop_staged() {
    rm -f "$STAGED" "$META"
}

# Stopped by the updater: stop our heartbeat, bring the cellular stack back.
on_term() {
    heartbeat_stop
    restart_stack
    echo "nx_fw_nrf91: $step stopped by SIGTERM" >&2
    exit 143
}
trap on_term TERM
trap heartbeat_stop EXIT

case $step in
get_version)
    read_version || fail_code $EX_UNAVAILABLE "cannot read AT#XSMVER from the Click"
    ;;

check)
    file=${1:?}
    [ -s "$file" ] || fail_code $EX_DATAERR "image $file missing or empty"
    want=${NEXREV_VERSION_TO:?}
    case ${file##*/} in
    *"${want#v}"*) ;;
    *) fail_code $EX_DATAERR "file name ${file##*/} does not contain the manifest version $want" ;;
    esac
    progress "PHASE version asking the Click for its version"
    cur=$(read_version) || fail_code $EX_UNAVAILABLE "the Click does not answer AT#XSMVER"
    echo "nx_fw_nrf91: check ok: Click runs $cur, ${file##*/} matches $want, DFU kit in $TOOLS"
    ;;

install)
    file=${1:?}
    sha=${2:?}
    [ -f "$file" ] || fail_code $EX_DATAERR "image $file not found"
    got=$(sha256sum "$file" | cut -d' ' -f1)
    [ "$got" = "$sha" ] || fail_code $EX_TEMPFAIL "sha256 of $file is $got, expected $sha"
    # The signed image is named after its version (sm2-click-app-2.0.2.signed.bin).
    want=${NEXREV_VERSION_TO:?}
    case ${file##*/} in
    *"${want#v}"*) ;;
    *) fail_code $EX_DATAERR "file name ${file##*/} does not contain the manifest version $want" ;;
    esac
    mkdir -p "$S" || fail_code $EX_SOFTWARE "cannot create $S"
    drop_staged
    ln "$file" "$STAGED" 2>/dev/null || cp "$file" "$STAGED" || fail_code $EX_TEMPFAIL "cannot stage $file in $S"
    echo "$sha" >"$META"
    echo "nx_fw_nrf91: ${file##*/} staged ($want); the Click is not touched yet"
    ;;

abort)
    drop_staged
    echo "nx_fw_nrf91: staged image dropped"
    ;;

apply)
    want=${NEXREV_VERSION_TO:?}
    progress "PHASE version reading the running version"
    # Nothing has been sent yet: any failure here leaves the Click unchanged (75).
    cur=$(read_version) || fail_code $EX_TEMPFAIL "cannot read the running version (Click not answering); nothing sent"
    if [ "$cur" = "$want" ]; then
        echo "nx_fw_nrf91: Click already runs $want, nothing to apply"
        exit 0
    fi
    [ -f "$STAGED" ] && [ -f "$META" ] || fail_code $EX_SOFTWARE "no staged image (install did not run)"
    got=$(sha256sum "$STAGED" | cut -d' ' -f1)
    [ "$got" = "$(cat "$META")" ] || fail_code $EX_TEMPFAIL "staged image changed since install (sha256 $got); nothing sent"

    echo "nx_fw_nrf91: updating the Click $cur -> $want over the AT UART (cellular is down meanwhile)"
    progress "PHASE upload streaming the image over AT#XDFU, then MCUboot swap (~80 s)"
    heartbeat_start
    LOG=$S/apply.log
    mkdir -p "$S"
    # nx-modem-dfu restarts the cellular stack itself, also when it fails.
    rc=0
    sh "$DFU" application "$STAGED" >"$LOG" 2>&1 || rc=$?
    tr '\r' '\n' <"$LOG" | grep -v '^Application \[' | grep -v '^$'
    heartbeat_stop
    if [ "$rc" -ne 0 ]; then
        [ "$DFU" = /usr/bin/nx-modem-dfu ] || restart_stack
        [ "$rc" -eq 3 ] && fail_code $EX_DATAERR "MCUboot did not take the image: the Click still runs $cur (security counter or version too low, or bad signature)"
        fail_code $EX_PROTOCOL "nx-modem-dfu application failed (exit $rc); the Click still runs the old image or is being reverted by MCUboot"
    fi
    progress "PHASE verify reading the new version"
    now=$(tr '\r' '\n' <"$LOG" | sed -n 's/^== done: .* -> \(v[^ ]*\).*/\1/p' | tail -n 1)
    [ -n "$now" ] || now=$(read_version) || fail_code $EX_PROTOCOL "update finished but AT#XSMVER cannot be read"
    [ "$now" = "$want" ] ||
        fail_code $EX_DATAERR "after the update the Click reports $now, not $want (MCUboot kept the old image: downgrade prevention, bad signature or version?)"
    progress "PROGRESS 100 running $now"
    echo "nx_fw_nrf91: Click now runs $now"
    ;;

commit)
    want=${NEXREV_VERSION_TO:?}
    cur=$(read_version) || fail_code $EX_UNAVAILABLE "cannot read the running version"
    [ "$cur" = "$want" ] || fail_code 1 "Click reports $cur, not $want: nothing to commit"
    drop_staged
    echo "nx_fw_nrf91: $cur committed"
    ;;

rollback)
    drop_staged
    cur=$(read_version) || fail_code $EX_UNAVAILABLE "cannot read the running version"
    if [ "$cur" = "${NEXREV_VERSION_TO:?}" ] && [ "$cur" != "${NEXREV_VERSION_FROM:-}" ]; then
        fail_code $EX_IRREVERSIBLE "Click already runs $cur and MCUboot's downgrade prevention blocks going back to ${NEXREV_VERSION_FROM:-the old version} over DFU; reflash over SWD or ship a build with a higher version"
    fi
    echo "nx_fw_nrf91: Click runs $cur, nothing to roll back"
    ;;

*)
    echo "nx_fw_nrf91: unknown step $step" >&2
    exit 64
    ;;
esac
