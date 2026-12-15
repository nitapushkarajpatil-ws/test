#!/bin/sh
# Fake step handlers for development boards and examples/devtest.sh.
# NOT for production. Follows the contract in docs/HANDLERS.md, simulating
# the device with plain files in $NEXREV_STATE_DIR:
#
#   fake_mcuboot     MCUboot test swap: apply runs the new image, rollback
#                    (or an MCU reset before commit) brings the old one back
#   fake_modem_full  full image, no A/B: apply overwrites the old firmware
#                    after keeping a backup (<c>.previous), rollback
#                    reflashes that backup (like nx_fw_m33's previous.elf)
#   fake_ab          A/B rootfs: apply only switches the slot for the next
#                    boot; examples/devtest.sh simulates the reboot
#
# Files per component <c>:  <c>.running  version running now
#                           <c>.confirmed version an MCU reset falls back to
#                           <c>.staged    version staged by install
#                           <c>.next      (fake_ab) slot to boot next time
#
# Test hooks:  touch $NEXREV_STATE_DIR/FAIL.<step>.<component>   -> step exits 1
#              touch $NEXREV_STATE_DIR/CRASH.<step>.<component>  -> kills the
#              updater in the middle of the step (simulated power loss)
#              touch $NEXREV_STATE_DIR/HANG.<step>.<component>   -> step waits
#              until that file is removed (at most 60 s)
# Robustness hooks (contract v2, docs/HANDLERS.md), file content = parameters:
#   EXIT.<step>.<component>      "<code> [<n>]"  exit <code> for the next n runs (default: always)
#   SLOW.<step>.<component>      "<secs> <every>" run <secs> s, a stdout line every <every> s
#                                (0 = silent)
#   HEARTBEAT.<step>.<component> "<secs> <every>" run <secs> s silently, HEARTBEAT on fd 3
#   PROGRESS.<step>.<component>  PROGRESS 10..100 (+ PHASE upload, + one junk line) on fd 3,
#                                <secs> s apart (default 0.2)
#   IGNORETERM.<step>.<component> ignore SIGTERM and sleep 60 s silently
#   WRONGVER.get_version.<component> get_version prints a wrong version
#   TAMPER.<step>.<component>    modify the downloaded handler scripts (SV-2 test)
#   CAPS                         its content is printed for "capabilities" (else exit 64)
# Every call is appended to $NEXREV_STATE_DIR/calls.log: "<step> <component> <attempt>".
#
# Called as: fake_impl.sh <step> <component> [args...]

set -eu
step=$1
comp=$2
shift 2
S=${NEXREV_STATE_DIR:?}
case ${NEXREV_HANDLER:?} in
    *_ab) kind=ab ;;
    *_full) kind=full ;;
    *) kind=mcuboot ;;
esac
running=$S/$comp.running
confirmed=$S/$comp.confirmed
staged=$S/$comp.staged
next=$S/$comp.next

i=0
while [ -e "$S/HANG.$step.$comp" ] && [ $i -lt 600 ]; do
    sleep 0.1
    i=$((i + 1))
done
if [ -e "$S/FAIL.$step.$comp" ]; then
    echo "fake: injected failure in $step for $comp" >&2
    exit 1
fi
if [ -e "$S/CRASH.$step.$comp" ]; then
    rm -f "$S/CRASH.$step.$comp"
    echo "fake: simulating power loss during $step of $comp"
    kill -9 "$PPID"
    sleep 1
    exit 1
fi

read_version() { if [ -f "$1" ]; then cat "$1"; fi; }

echo "$step $comp ${NEXREV_ATTEMPT:-?}" >> "$S/calls.log"
H="$S/$step.$comp"
progress() { if [ -n "${NEXREV_PROGRESS_FD:-}" ]; then echo "$*" >&3 2>/dev/null || true; fi; }

if [ -f "$S/EXIT.$step.$comp" ]; then
    set -- "$@"
    read -r code n < "$S/EXIT.$step.$comp" || true
    if [ -n "${n:-}" ]; then
        if [ "$n" -le 1 ]; then rm -f "$S/EXIT.$step.$comp"; else echo "$code $((n - 1))" > "$S/EXIT.$step.$comp"; fi
    fi
    echo "fake: injected exit $code in $step for $comp" >&2
    exit "$code"
fi
if [ -f "$S/IGNORETERM.$step.$comp" ]; then
    trap '' TERM
    echo "fake: ignoring SIGTERM in $step of $comp"
    i=0; while [ $i -lt 600 ]; do sleep 0.1; i=$((i + 1)); done
fi
if [ -f "$S/SLOW.$step.$comp" ]; then
    read -r secs every < "$S/SLOW.$step.$comp" || true
    t=0
    while [ "$t" -lt "$secs" ]; do
        sleep 1; t=$((t + 1))
        if [ "$every" -gt 0 ] && [ $((t % every)) -eq 0 ]; then echo "fake: $step of $comp still working (${t}s)"; fi
    done
fi
if [ -f "$S/HEARTBEAT.$step.$comp" ]; then
    read -r secs every < "$S/HEARTBEAT.$step.$comp" || true
    progress "PHASE wait-lock waiting for an external lock"
    t=0
    while [ "$t" -lt "$secs" ]; do
        sleep 1; t=$((t + 1))
        if [ $((t % every)) -eq 0 ]; then progress HEARTBEAT; fi
    done
fi
if [ -f "$S/PROGRESS.$step.$comp" ]; then
    d=$(cat "$S/PROGRESS.$step.$comp"); d=${d:-0.2}
    progress "PHASE upload sending the image"
    progress "this is not a valid progress line"
    for p in 10 20 30 40 50 60 70 80 90 100; do progress "PROGRESS $p uploaded"; sleep "$d"; done
    progress "INFO upload complete"
fi
if [ -f "$S/TAMPER.$step.$comp" ]; then
    for f in "$S"/../../handler_scripts/*/*.sh; do
        case $f in */current.sh) ;; *) echo "# tampered" >> "$f" ;; esac
    done
fi
if [ "$step" = capabilities ]; then
    if [ -f "$S/CAPS" ]; then cat "$S/CAPS"; exit 0; fi
    echo "fake: unknown step capabilities" >&2
    exit 64
fi
if [ "$step" = check ]; then
    echo "fake: check of $comp ok"
    exit 0
fi

case $step in
get_version)
    if [ -f "$S/WRONGVER.get_version.$comp" ]; then echo "v0.0.0-reverted"; exit 0; fi
    printf '%s\n' "$(read_version "$running")"
    ;;
install)
    file=$1
    if [ ! -f "$file" ]; then echo "fake: image $file not found" >&2; exit 1; fi
    echo "fake: staging $(basename "$file") for $comp (sha256 $2)"
    printf '%s\n' "$NEXREV_VERSION_TO" > "$staged"
    ;;
abort)
    rm -f "$staged"
    ;;
apply)
    if [ ! -f "$staged" ]; then echo "fake: nothing staged for $comp" >&2; exit 1; fi
    case $kind in
    mcuboot)
        echo "fake: MCUboot test swap + reset of $comp"
        mv "$staged" "$running"
        ;;
    full)
        echo "fake: backing up $comp, then flashing the full image (old firmware overwritten)"
        if [ -f "$running" ]; then cp "$running" "$S/$comp.previous"; fi
        mv "$staged" "$running"
        cp "$running" "$confirmed"
        ;;
    ab)
        echo "fake: switching $comp boot slot (takes effect on next boot)"
        mv "$staged" "$next"
        ;;
    esac
    ;;
rollback)
    rm -f "$staged"
    case $kind in
    mcuboot)
        echo "fake: reset without confirm -> MCUboot reverts $comp"
        if [ -f "$confirmed" ]; then cp "$confirmed" "$running"; fi
        ;;
    full)
        if [ "$(read_version "$running")" != "$NEXREV_VERSION_TO" ]; then
            echo "fake: $comp does not run the new version: nothing to roll back"
        elif [ -f "$S/$comp.previous" ]; then
            echo "fake: reflashing the backup ($(read_version "$S/$comp.previous")) to $comp"
            mv "$S/$comp.previous" "$running"
            cp "$running" "$confirmed"
        else
            echo "fake: full-image rollback needs the backup $S/$comp.previous" >&2
            exit 1
        fi
        ;;
    ab)
        if [ -f "$next" ]; then
            echo "fake: cancelling the $comp slot switch"
            rm -f "$next"
        elif [ "$(read_version "$running")" = "$NEXREV_VERSION_TO" ]; then
            echo "fake: switching $comp back to the old slot (takes effect on next boot)"
            printf '%s\n' "$NEXREV_VERSION_FROM" > "$next"
        fi
        ;;
    esac
    ;;
commit)
    echo "fake: confirming $comp"
    if [ -f "$running" ]; then cp "$running" "$confirmed"; fi
    ;;
*)
    echo "fake: unknown step $step" >&2
    exit 2
    ;;
esac
