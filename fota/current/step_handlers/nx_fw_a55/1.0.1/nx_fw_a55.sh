#!/bin/sh
# Step handler "nx_fw_a55" (single script, all steps, contract v2): the Linux
# rootfs of the i.MX93 (Cortex-A55), A/B slots, installed through
# nx-fw-update (meta-cargt-nexrev, recipes-cargt/nx-fw-update). Follows
# docs/HANDLERS.md.
#
# Manifest entry (the component name is free, the handler is fixed):
#     { "component": "a55_rootfs", "stepHandler": "nx_fw_a55",
#       "rebootRequired": true, "version": "<SW_VER_STRING of the image>",
#       ... }
# The artifact is the signed .swu of the image (cargt-image-dev-swu or
# the production equivalent). "version" must equal the version in the
# .swu's sw-description, which is what /etc/sw-versions shows once it
# runs: install refuses the image otherwise.
#
# Steps, on the U-Boot environment (nx_slot, upgrade_available, bootcount):
#   capabilities JSON: contract 2, full rollback, progress, check, limits
#   get_version  nx-fw-update get_version a55 (/etc/sw-versions)
#   check        pre-flight, changes nothing: tools present, A/B boot, the
#                image is a readable .swu
#   install      nx-fw-update download a55 <file>; nx-fw-update install a55:
#                the inactive slot is written, the running slot stays
#                selected
#   abort        nx-fw-update commit fail: running slot stays selected
#   apply        nx-fw-update commit pass: U-Boot boots the new slot next
#                (upgrade_available=1, bootcount=0). Does not reboot.
#   commit       after the reboot, new slot running: bootcount=0,
#                upgrade_available=0 (what nx-boot-commit writes too)
#   rollback     select the slot that runs NEXREV_VERSION_FROM for the next
#                boot, with nothing pending; works after install, after
#                apply and after the reboot into the new slot. The updater
#                reboots if needed.
#
# Exit codes (docs/HANDLERS.md, contract v2):
#   0 ok   3 abort: nothing staged   64 usage / unknown step
#   65 image rejected (bad .swu, version in the image != manifest)
#   70 handler/device problem (tool missing, not booted from an A/B slot)
#   75 temporary, nothing changed: nx-fw-update busy / its lock held too long,
#      staged copy corrupted -- the updater retries
#   1  anything else (the updater treats it as fatal for this release)
#
# Progress (fd $NEXREV_PROGRESS_FD, if set): PHASE wait-lock / download /
# install / switch, HEARTBEAT every 10 s while waiting for nx-fw-update's lock
# (up to NX_A55_BUSY_WAIT s), so the updater's stall limit never fires on a
# wait. nx-fw-update's own output (e.g. "indexing slot a ... 55%") passes
# through as handler output.
#
# Called by the updater as: handler.sh <step> <component> [args...]
#   handler.sh capabilities <component>
#   handler.sh get_version  <component>
#   handler.sh check        <component> <file> <sha256>
#   handler.sh install      <component> <file> <sha256>
#   handler.sh abort        <component>
#   handler.sh apply        <component>
#   handler.sh commit       <component>
#   handler.sh rollback     <component>
# The NEXREV_* environment comes from the updater (docs/HANDLERS.md); set
# NEXREV_VERSION_FROM/TO and NEXREV_STATE_DIR yourself when running it by
# hand (or use `nexrev_update --run-step a55_rootfs <step>`).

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
EX_SOFTWARE=70
EX_TEMPFAIL=75

# Progress channel: one line per message; never fails the step.
progress() {
    if [ -n "${NEXREV_PROGRESS_FD:-}" ]; then
        echo "$*" >&3 2>/dev/null || true
    fi
}

# Last line of stderr = the reason the updater records.
fail_code() {
    code=$1
    shift
    echo "nx_fw_a55: $*" >&2
    exit "$code"
}
fail() { fail_code 1 "$@"; }

if [ "$step" = capabilities ]; then
    # Limits: waits for nx-fw-update's lock can take NX_A55_BUSY_WAIT (600 s)
    # with a HEARTBEAT every 10 s; install also writes the whole slot.
    cat <<'EOF'
{"contract": 2, "rollback": "full", "progress": true, "check": true,
 "timeouts": {"install": 2400, "apply": 900, "abort": 900, "commit": 900, "rollback": 900},
 "stallTimeouts": {"install": 600, "apply": 120, "abort": 120, "commit": 120, "rollback": 120}}
EOF
    exit 0
fi

TARGET=a55
NX_FW=${NX_FW:-nx-fw-update}
# Settings and helpers of nx-fw-update (NX_FW_DIR, NX_FW_LOCK, nx_env...).
if [ -r /etc/default/nx-fw-update ]; then
    . /etc/default/nx-fw-update
fi
: "${NX_FW_DIR:=/data/firmware}"
: "${NX_FW_LIBDIR:=/usr/lib/nx-fw-update}"
: "${NX_FW_LOCK:=/run/nx-fw-update.lock}"
: "${NX_FW_DOWNLOAD_DIR:=$NX_FW_DIR/download}"
if ! . "$NX_FW_LIBDIR/nx-fw-lib.sh"; then
    fail_code $EX_SOFTWARE "$NX_FW_LIBDIR/nx-fw-lib.sh missing: nx-fw-update not installed"
fi
# How long to wait while another nx-fw-update holds its lock (e.g. its
# boot-time run waiting for nx-boot-commit), in seconds.
: "${NX_A55_BUSY_WAIT:=600}"

# Stopped by the updater (stall / timeout / service stop): remove our
# temporary copy; nx-fw-update (same process group) gets SIGTERM as well.
src=""
on_term() {
    [ -n "$src" ] && rm -f "$src"
    echo "nx_fw_a55: $step stopped by SIGTERM" >&2
    exit 143
}
trap on_term TERM

# nx_fw <args>: runs nx-fw-update, retrying while it reports "busy" (exit 5:
# another nx-fw-update runs, or nothing may start yet), with heartbeats.
# Sets rc and out (stdout); stderr passes through. rc=75 if still busy.
nx_fw() {
    waited=0
    while :; do
        out=$("$NX_FW" "$@")
        rc=$?
        [ "$rc" -eq 5 ] || return 0
        if [ "$waited" -ge "$NX_A55_BUSY_WAIT" ]; then
            echo "nx_fw_a55: nx-fw-update $1 still busy after ${waited}s" >&2
            rc=$EX_TEMPFAIL
            return 0
        fi
        if [ "$waited" -eq 0 ]; then
            echo "nx_fw_a55: nx-fw-update busy, waiting (at most ${NX_A55_BUSY_WAIT}s)"
            progress "PHASE wait-lock nx-fw-update busy"
        fi
        sleep 10
        waited=$((waited + 10))
        progress HEARTBEAT
    done
}

# Take nx-fw-update's lock for our own environment writes, so they never
# interleave with an nx-fw-update run. Never call nx-fw-update while
# holding it: it would see itself as busy. Waits with heartbeats; exit 75
# if it is not free in time.
lock() {
    exec 9>"$NX_FW_LOCK" || fail "cannot open $NX_FW_LOCK"
    waited=0
    until flock -n 9; do
        if [ "$waited" -ge "$NX_A55_BUSY_WAIT" ]; then
            fail_code $EX_TEMPFAIL "nx-fw-update lock $NX_FW_LOCK still held after ${waited}s"
        fi
        [ "$waited" -eq 0 ] && progress "PHASE wait-lock $NX_FW_LOCK held"
        sleep 5
        waited=$((waited + 5))
        progress HEARTBEAT
    done
}
unlock() {
    exec 9>&-
}

booted_slot() {
    booted=$(nx_booted_slot)
    case "$booted" in
    a|b) ;;
    *) fail_code $EX_SOFTWARE "running slot is '${booted:-unknown}', not a or b (safe image, or not booted by the A/B boot script)" ;;
    esac
}

# Forget nx-fw-update's record of this install (state + the downloaded
# image), so its boot-time run does not treat our rollback as a failed
# install of its own. Call with the lock held.
forget_nx_fw_install() {
    st=$NX_FW_DIR/.state/$TARGET
    [ -f "$st" ] || return 0
    f=$(nx_state_get "$st" file)
    case "$NX_FW_DIR/$f" in
    "$NX_FW_DOWNLOAD_DIR"/*)
        rm -f "$NX_FW_DIR/$f"
        rm -rf "$NX_FW_DOWNLOAD_DIR/.fetch-$TARGET"
        ;;
    esac
    rm -f "$st"
    echo "nx_fw_a55: cleared nx-fw-update's pending install record (${f:-?})"
}

# set_env name=value...: one environment write, checked afterwards.
set_env() {
    nx_env_set "$@" || fail "fw_setenv $* failed"
    for kv in "$@"; do
        [ "$(nx_env "${kv%%=*}")" = "${kv#*=}" ] ||
            fail "U-Boot environment not updated: ${kv%%=*}=$(nx_env "${kv%%=*}"), wanted ${kv#*=}"
    done
}

running_version() {
    "$NX_FW" get_version "$TARGET" 2>/dev/null
}

# map_nx_rc <what>: exit with the contract code for nx-fw-update's $rc.
map_nx_rc() {
    case $rc in
    3) fail_code $EX_DATAERR "nx-fw-update $1: image rejected as invalid (exit 3)" ;;
    2) fail_code $EX_SOFTWARE "nx-fw-update $1: component $TARGET unknown to nx-fw-update (exit 2)" ;;
    "$EX_TEMPFAIL") fail_code $EX_TEMPFAIL "nx-fw-update $1: still busy, nothing done" ;;
    *) fail "nx-fw-update $1 failed (exit $rc)" ;;
    esac
}

case $step in
get_version)
    # stdout: the version only. nx-fw-update exits 1 if it cannot be read.
    exec "$NX_FW" get_version "$TARGET"
    ;;

check)
    # Pre-flight: nothing is changed.
    file=${1:?}
    command -v "$NX_FW" >/dev/null 2>&1 || fail_code $EX_SOFTWARE "$NX_FW not found"
    command -v fw_printenv >/dev/null 2>&1 || fail_code $EX_SOFTWARE "fw_printenv not found (libubootenv-bin)"
    command -v flock >/dev/null 2>&1 || fail_code $EX_SOFTWARE "flock not found"
    booted_slot
    [ -s "$file" ] || fail_code $EX_DATAERR "image $file missing or empty"
    # A .swu is a cpio archive ("070701"/"070702" newc header) starting with sw-description.
    magic=$(head -c 6 "$file")
    case $magic in
    070701|070702) ;;
    *) fail_code $EX_DATAERR "${file##*/} is not a SWUpdate image (no cpio header)" ;;
    esac
    echo "nx_fw_a55: check ok: running slot $booted, ${file##*/} is a .swu, tools present"
    ;;

install)
    file=${1:?}
    sha=${2:?}
    [ -f "$file" ] || fail_code $EX_DATAERR "image $file not found"
    # nx-fw-update keeps the source's extension and only stages a .swu.
    S=${NEXREV_STATE_DIR:?}
    mkdir -p "$S" || fail "cannot create $S"
    src=$S/incoming.swu
    rm -f "$src"
    ln "$file" "$src" 2>/dev/null || cp "$file" "$src" || fail "cannot copy $file to $src"

    echo "nx_fw_a55: handing ${file##*/} to nx-fw-update"
    progress "PHASE download staging ${file##*/} in nx-fw-update"
    nx_fw download "$TARGET" "$src"
    rm -f "$src"
    src=""
    [ "$rc" -eq 0 ] || map_nx_rc "download $TARGET"
    stored=$(printf '%s\n' "$out" | tail -n 1)
    [ -f "$stored" ] || fail "nx-fw-update download did not store the image (got '$stored')"

    # The copy nx-fw-update stages is the image the updater verified. A
    # different hash = the copy got corrupted: temporary, retry.
    got=$(sha256sum "$stored" | cut -d' ' -f1)
    [ "$got" = "$sha" ] || fail_code $EX_TEMPFAIL "sha256 of $stored is $got, expected $sha"

    # After the reboot get_version reads this version from /etc/sw-versions;
    # a different one would look like a bootloader fallback.
    v=${stored##*/}
    v=${v#"$TARGET"_}
    v=${v%.*}
    [ "$v" = "${NEXREV_VERSION_TO:?}" ] ||
        fail_code $EX_DATAERR "image version (sw-description) is '$v' but the manifest says '$NEXREV_VERSION_TO'"

    progress "PHASE install writing the inactive slot"
    nx_fw install "$TARGET"
    [ "$rc" -eq 0 ] || map_nx_rc "install $TARGET"
    progress "PROGRESS 100 staged"
    echo "nx_fw_a55: version $v staged in the inactive slot; running slot stays selected"
    ;;

abort)
    nx_fw commit fail
    case $rc in
    0) echo "nx_fw_a55: staged install aborted, running slot stays selected" ;;
    4) echo "nx_fw_a55: nothing staged" ;;
    *) map_nx_rc "commit fail" ;;
    esac
    ;;

apply)
    booted_slot
    other=$(nx_other_slot "$booted")
    progress "PHASE switch selecting slot $other for the next boot"
    nx_fw commit pass
    case $rc in
    0)
        echo "nx_fw_a55: slot $other selected for the next boot ($out)"
        ;;
    4)
        # Run twice (power cut after the switch): already applied?
        if [ "$(nx_env nx_slot)" = "$other" ] && [ "$(nx_env upgrade_available)" = 1 ]; then
            echo "nx_fw_a55: slot $other already selected for the next boot"
        else
            fail "nothing staged to apply (nx_slot=$(nx_env nx_slot), upgrade_available=$(nx_env upgrade_available))"
        fi
        ;;
    "$EX_TEMPFAIL") fail_code $EX_TEMPFAIL "nx-fw-update busy, slot not switched; the running slot stays selected" ;;
    *) fail "nx-fw-update commit pass failed (exit $rc); the running slot stays selected" ;;
    esac
    ;;

commit)
    booted_slot
    v=$(running_version) || fail "cannot read the running version"
    [ "$v" = "${NEXREV_VERSION_TO:?}" ] ||
        fail "running version is '$v' on slot $booted, not $NEXREV_VERSION_TO: nothing to commit"
    lock
    if [ "$(nx_env nx_slot)" != "$booted" ]; then
        fail "U-Boot selects slot '$(nx_env nx_slot)' for the next boot, not the running slot $booted; not committing"
    fi
    if [ "$(nx_env upgrade_available)" = 0 ] && [ "$(nx_env bootcount)" = 0 ]; then
        echo "nx_fw_a55: slot $booted ($v) already committed"
    else
        set_env bootcount=0 upgrade_available=0 nx_other_failed=0
        echo "nx_fw_a55: slot $booted ($v) committed"
    fi
    unlock
    ;;

rollback)
    # 1. Anything still staged in nx-fw-update: drop it (the running slot
    #    stays selected). Not under our lock: nx-fw-update takes it itself.
    nx_fw commit fail
    case $rc in
    0|4) ;;
    *) map_nx_rc "commit fail" ;;
    esac

    # 2. Select the slot that runs NEXREV_VERSION_FROM, nothing pending.
    booted_slot
    v=$(running_version) || fail "cannot read the running version"
    if [ "$v" = "${NEXREV_VERSION_TO:?}" ] && [ "$NEXREV_VERSION_TO" != "${NEXREV_VERSION_FROM:-}" ]; then
        # Booted into the new slot: back to the other one (untouched since
        # the update started) for the next boot.
        target=$(nx_other_slot "$booted")
        why="running new version $v on slot $booted; slot $target ($NEXREV_VERSION_FROM) boots next"
    else
        # Still (or again, after a U-Boot fallback) on the old slot.
        target=$booted
        why="running $v on slot $booted; it stays selected"
    fi
    lock
    set_env "nx_slot=$target" upgrade_available=0 bootcount=0
    forget_nx_fw_install
    unlock
    sync
    echo "nx_fw_a55: rolled back: $why"
    ;;

*)
    echo "nx_fw_a55: unknown step $step" >&2
    exit 64
    ;;
esac
