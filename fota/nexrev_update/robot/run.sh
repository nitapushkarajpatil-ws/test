#!/bin/bash
# run.sh: run the nexrev_update Robot Framework tests.
#
#   robot/run.sh sim [robot options]       simulation on this machine (no board)
#   robot/run.sh target [robot options]    the board: smoke + runtime controls
#   robot/run.sh dryrun                    check every suite's syntax and keywords
#   robot/run.sh setup                     create robot/.venv with the requirements
#
# target runs only what doesn't publish or reboot. Add them explicitly:
#   robot/run.sh target --include publish      release flow (changes the live manifest!)
#   robot/run.sh target --include reboot       reboots the board
#   robot/run.sh target --include read-only    smoke checks only
#
# Examples: robot/run.sh sim --include service
#           robot/run.sh sim --test "*Abort*"
#           TARGET=root@10.0.0.5 robot/run.sh target
# Results: robot/results/<suite>/report.html and log.html

set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
VENV=$HERE/.venv
ROBOT=$VENV/bin/robot

setup() {
    python3 -m venv "$VENV"
    "$VENV/bin/pip" install -q -r "$HERE/requirements.txt"
}

what=${1:-}
[ $# -gt 0 ] && shift
[ "$what" = setup ] && { setup; exit 0; }
[ -x "$ROBOT" ] || setup

# OpenSSL 3+ for signing test manifests (macOS's openssl may be LibreSSL)
if [ -z "${OPENSSL:-}" ] && ! openssl version 2>/dev/null | grep -q '^OpenSSL [3-9]'; then
    for o in /opt/homebrew/opt/openssl@3/bin/openssl /usr/local/opt/openssl@3/bin/openssl; do
        [ -x "$o" ] && export OPENSSL=$o && break
    done
fi

cd "$HERE"
case $what in
    sim)
        exec "$ROBOT" --outputdir results/sim --skiponfailure known-issue "$@" tests/sim ;;
    target)
        includes=" $* "
        excl=()
        case $includes in *" publish "*) ;; *) excl+=(--exclude publish) ;; esac
        case $includes in *" reboot "*) ;; *) excl+=(--exclude reboot) ;; esac
        exec "$ROBOT" --outputdir results/target "${excl[@]}" "$@" tests/target ;;
    dryrun)
        exec "$ROBOT" --dryrun --outputdir results/dryrun "$@" tests ;;
    *)
        sed -n '2,17p' "$0"; exit 2 ;;
esac
