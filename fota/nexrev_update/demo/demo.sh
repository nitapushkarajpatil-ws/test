#!/bin/bash
# demo.sh: guided V2 FOTA demo (runbook "V2 FOTA Demo Plan", decisions D17-D29).
#
#   demo/demo.sh [options]                 run the scenes in order
#   demo/demo.sh --prepare-manifests       build M1..M5 on the build machine (make_manifest.py)
#
# Options:
#   --reset             demo prep: clean flags/files on the target, Tri-card props,
#                       baseline M0 live on the server, check M1..M5 exist; then stop
#   --from SCENE        start at SCENE (1 2 3 1b 4 5 6 7 8 9)
#   --dry-run           print what would be done; change nothing
#   --auto SECONDS      continue by itself after SECONDS at each "next step" prompt
#                       (manual steps -- reboot, power cut, failed checks -- still wait)
#   --input FILE        read the answers from FILE (a FIFO) instead of the terminal
#   --log FILE          log file (default demo/logs/demo-<time>.log); scene timing
#                       for the voice-over goes to the same name with .markers.tsv
#   --with-power-cut    scene 8 with the throttle and a power cut (needs demo/throttle.sh,
#                       currently disabled); without it scene 8 installs M5 normally
#
# Before each step: [Enter] run  [s] skip  [q] quit.  After a failed check:
# [Enter] continue  [r] check again  [q] quit.
#
# Runs on the Mac. Target over ssh ($TARGET); the manifest repo and the artifact
# stores are on the build machine ($HOST), see demo/demo.conf. Expected log
# lines are read from the target's /data/nexrev/update.log (it survives reboots;
# the journal doesn't).
#
# Scene order: the presenter scenes 2-3 come before 1b, so that 1b part D
# (resume) leads straight into scene 4 as the runbook intends.

set -u
DEMO_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$DEMO_DIR/.." && pwd)
# shellcheck source=demo.conf
. "$DEMO_DIR/demo.conf"

SCENES="1 2 3 1b 4 5 6 7 8 9"
FROM=""; DRY=0; AUTO=""; INPUT=/dev/tty; LOG=""; RESET=0; PREPARE=0; POWERCUT=0
while [ $# -gt 0 ]; do
    case $1 in
        --reset) RESET=1 ;;
        --prepare-manifests) PREPARE=1 ;;
        --from) FROM=${2:?--from needs a scene}; shift ;;
        --dry-run) DRY=1 ;;
        --auto) AUTO=${2:?--auto needs seconds}; shift ;;
        --input) INPUT=${2:?--input needs a file}; shift ;;
        --log) LOG=${2:?--log needs a file}; shift ;;
        --with-power-cut) POWERCUT=1 ;;
        -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
        *) echo "demo.sh: unknown option $1 (see --help)" >&2; exit 2 ;;
    esac
    shift
done
if [ -n "$FROM" ] && ! echo " $SCENES " | grep -q " $FROM "; then
    echo "demo.sh: no scene $FROM (scenes: $SCENES)" >&2; exit 2
fi

# ---------------------------------------------------------------- output / log
if [ -t 1 ]; then
    B=$'\e[1m'; DIM=$'\e[2m'; G=$'\e[32m'; R=$'\e[31m'; Y=$'\e[33m'; C=$'\e[36m'; N=$'\e[0m'
else
    B=""; DIM=""; G=""; R=""; Y=""; C=""; N=""
fi
mkdir -p "$DEMO_DIR/logs"
[ -n "$LOG" ] || LOG="$DEMO_DIR/logs/demo-$(date +%Y%m%d-%H%M%S).log"
MARKERS="${LOG%.log}.markers.tsv"
exec > >(tee -a "$LOG") 2>&1
# answers: the terminal, or a FIFO opened read-write so opening it never blocks
exec 3<>"$INPUT" || { echo "demo.sh: can't open $INPUT" >&2; exit 2; }

now() { perl -MTime::HiRes=time -e 'printf "%.3f", time'; }
CUR_SCENE=-
mark() { printf '%s\t%s\t%s\t%s\n' "$(now)" "$CUR_SCENE" "$1" "${2:-}" >> "$MARKERS"; }

PASS=0; FAIL=0; FAILED_LIST=""
say()   { echo "$*"; }
info()  { echo "${DIM}$*${N}"; }
title() { echo; echo "${B}${C}━━━ $* ━━━${N}"; }
ok()    { PASS=$((PASS + 1)); echo "  ${G}✔ $1${N}${2:+  ${DIM}$2${N}}"; mark check-ok "$1"; }
bad()   { FAIL=$((FAIL + 1)); FAILED_LIST="$FAILED_LIST
  scene $CUR_SCENE: $1"; echo "  ${R}✘ $1${N}${2:+  ${DIM}$2${N}}"; mark check-fail "$1"; }

# ------------------------------------------------------------------- prompts
ask() {  # ask PROMPT [TIMEOUT] -> answer in $ANS ("" on timeout)
    ANS=""
    printf '%s' "${Y}$1${N} "
    if [ -n "${2:-}" ]; then
        read -r -t "$2" -u 3 ANS || ANS=""
    else
        read -r -u 3 ANS || ANS=q
    fi
    echo "${DIM}[${ANS:-Enter}]${N}"
}

# step TEXT: before an action. Returns 0 = run, 1 = skip. q quits.
step() {
    echo; echo "${B}▶ $1${N}"
    while :; do
        ask "  [Enter] run  [s] skip  [q] quit:" "$AUTO"
        case $ANS in
            "") mark step "$1"; return 0 ;;
            s) info "  skipped"; mark skip "$1"; return 1 ;;
            q) finish 1 ;;
        esac
    done
}

# manual TEXT: someone has to do something by hand; always waits.
manual() {
    echo; echo "${B}${Y}✋ $1${N}"; mark manual "$1"
    while :; do
        ask "  [Enter] done  [q] quit:"
        case $ANS in "") return 0 ;; q) finish 1 ;; esac
    done
}

# ---------------------------------------------------------------- remote
tgt() {  # tgt CMD...: run on the target (quietly)
    if [ $DRY = 1 ]; then echo "  ${DIM}[dry-run] target# $*${N}" >&2; return 0; fi
    ssh -o BatchMode=yes -o ConnectTimeout=8 -o ServerAliveInterval=5 -o ServerAliveCountMax=2 "$TARGET" "$*"
}
host() {  # host CMD...: run on the build machine
    if [ $DRY = 1 ]; then echo "  ${DIM}[dry-run] host\$ $*${N}" >&2; return 0; fi
    ssh -o BatchMode=yes -o ConnectTimeout=8 "$HOST" "$*"
}
host_script() {  # host_script ARGS... < script: run a bash script on the build machine
    if [ $DRY = 1 ]; then echo "  ${DIM}[dry-run] host\$ bash -s $*${N}" >&2; cat > /dev/null; return 0; fi
    # quote each argument for the remote shell: ssh joins them with spaces, and an
    # empty one would otherwise vanish and shift the rest
    ssh -o BatchMode=yes -o ConnectTimeout=8 "$HOST" "bash -s -- $(printf '%q ' "$@")"
}
show_tgt() {  # show_tgt CMD: show the command, run it on the target, show its output
    echo "${C}target#${N} $*"
    mark cmd "target# $*"
    tgt "$*" 2>&1 | sed 's/^/  /'
}

# ------------------------------------------------------------- log checks
MARK_OFF=0
log_mark() {  # remember where the target log ends now; later checks read from here
    [ $DRY = 1 ] && return 0
    local o
    o=$(tgt "stat -c %s $LOGFILE_T" 2>/dev/null) || o=""
    case $o in ''|*[!0-9]*) info "  (could not read the log size; checking the whole log)"; MARK_OFF=0 ;; *) MARK_OFF=$o ;; esac
}
log_since() {  # the target log after MARK_OFF (handles one rotation)
    tgt "f=$LOGFILE_T; s=\$(stat -c %s \$f); if [ \$s -lt $MARK_OFF ]; then tail -c +$((MARK_OFF + 1)) \$f.1 2>/dev/null; cat \$f; else tail -c +$((MARK_OFF + 1)) \$f; fi" 2>/dev/null
}

# expect DESC REGEX TIMEOUT_S: wait for a log line (extended regex) after the mark
expect() {
    local desc=$1 re=$2 to=$3 t0 line chunk down=0
    if [ $DRY = 1 ]; then echo "  ${DIM}[dry-run] expect ($to s): $desc  /$re/${N}"; return 0; fi
    while :; do
        t0=$(date +%s)
        printf '  %s… %s' "${DIM}waiting" "$desc${N}"
        while :; do
            if chunk=$(log_since); then
                [ $down = 1 ] && { printf ' %s' "${DIM}(target back)${N}"; down=0; }
                line=$(printf '%s\n' "$chunk" | grep -E -m1 -- "$re")
                if [ -n "$line" ]; then printf '\r\033[K'; ok "$desc" "${line#????-??-??T??:??:??Z }"; return 0; fi
            else
                [ $down = 0 ] && printf ' %s' "${DIM}(target not reachable)${N}"; down=1
            fi
            [ $(( $(date +%s) - t0 )) -ge "$to" ] && break
            sleep 2; printf '.'
        done
        printf '\r\033[K'; bad "$desc" "no line matching /$re/ within $to s"
        if ! after_fail; then return 1; fi
    done
}

# expect_not DESC REGEX SECONDS: the line must NOT appear within SECONDS
expect_not() {
    local desc=$1 re=$2 s=$3 line
    if [ $DRY = 1 ]; then echo "  ${DIM}[dry-run] expect none ($s s): $desc  /$re/${N}"; return 0; fi
    printf '  %s' "${DIM}watching ${s} s: $desc${N}"
    local i=0
    while [ $i -lt "$s" ]; do sleep 5; i=$((i + 5)); printf '.'; done
    printf '\r\033[K'
    line=$(log_since | grep -E -m1 -- "$re")
    if [ -z "$line" ]; then ok "$desc" "nothing in $s s"; else bad "$desc" "${line#????-??-??T??:??:??Z }"; after_fail; fi
}

# check_out DESC REGEX CMD: run CMD on the target, its output must match REGEX
check_out() {
    local desc=$1 re=$2 cmd=$3 out
    if [ $DRY = 1 ]; then echo "  ${DIM}[dry-run] check: $desc  /$re/ in: $cmd${N}"; return 0; fi
    out=$(tgt "$cmd" 2>&1)
    if printf '%s\n' "$out" | grep -E -q -- "$re"; then ok "$desc"; else bad "$desc" "/$re/ not in: $cmd"; after_fail; fi
}

after_fail() {  # 0 = continue, 1 = check again
    while :; do
        ask "  check failed: [Enter] continue  [r] check again  [q] quit:"
        case $ANS in "") return 1 ;; r) return 0 ;; q) finish 1 ;; esac
    done
}

# --------------------------------------------------------- target helpers
check_now()   { show_tgt "touch $NX/check_now"; }
set_poll()    { show_tgt "echo $1 > $NX/poll_interval"; }
set_model()   { show_tgt "echo $1 > $PROPS/hw_model"; }
versions()    { show_tgt "nexrev_update --versions"; }
boot_id()     { tgt "cat /proc/sys/kernel/random/boot_id" 2>/dev/null; }
update_running() { [ $DRY = 0 ] && tgt "test -e $NX/state.json" 2>/dev/null; }

# wait_reboot OLD_BOOT_ID: until the target is back on a new boot with the service up
wait_reboot() {
    local old=$1 t0 b
    [ $DRY = 1 ] && { echo "  ${DIM}[dry-run] wait for the target to reboot${N}"; return 0; }
    t0=$(date +%s); printf '  %s' "${DIM}waiting for the target to reboot"
    while :; do
        b=$(boot_id) || b=""
        if [ -n "$b" ] && [ "$b" != "$old" ] && [ "$(tgt 'systemctl is-active nexrev-update' 2>/dev/null)" = active ]; then
            printf '\r\033[K'; ok "target rebooted and the updater is running" "after $(( $(date +%s) - t0 )) s"; mark rebooted; return 0
        fi
        if [ $(( $(date +%s) - t0 )) -ge 600 ]; then
            printf '\r\033[K'; bad "target back within 10 min"; after_fail && { t0=$(date +%s); continue; }; return 1
        fi
        sleep 5; printf '.'
    done
}

# ---------------------------------------------------------- publishing
# publish RELEASE_ID SEQ [A55_VERSION]: make manifest_<id>.json the live
# manifest.json (and, for an A55 release, its .zck the live delta source),
# commit, push, then wait until the target can fetch it.
publish() {
    local id=$1 seq=$2 a55=${3:-}
    if [ -n "$a55" ] && update_running; then
        bad "no A55 install running before publishing $id ($NX/state.json exists)"; after_fail
    fi
    echo "${C}host\$${N} publish $id (seq $seq)${a55:+ with the A55 $a55 delta source}"
    mark publish "$id seq $seq"
    host_script "$REPO" "$STORE" "$id" "$seq" "$a55" "$ZCK_NAME" <<'EOF' 2>&1 | sed 's/^/  /'
set -e
REPO=$1 STORE=$2 ID=$3 SEQ=$4 A55=$5 ZCK=$6
cd ~/"$REPO"
git pull --ff-only -q
C=fota/current
m=$C/manifest_$ID.json
[ -f "$m" ] || { echo "missing $m: run demo.sh --prepare-manifests"; exit 1; }
cp "$m" $C/manifest.json
if [ -f "$m.sig" ]; then cp "$m.sig" $C/manifest.json.sig; else rm -f $C/manifest.json.sig; fi
if [ -n "$A55" ]; then
    z=~/"$STORE"/zck-store/$A55/$ZCK
    [ -f "$z" ] || { echo "missing $z"; exit 1; }
    cp "$z" $C/delta/a55/$ZCK
fi
git add -A $C
if git diff --cached --quiet; then
    echo "already live: $ID"
else
    git commit -q -m "FOTA demo: activate $ID (sequence $SEQ)"
    git push -q
    git log --oneline -1
fi
EOF
    [ ${PIPESTATUS[0]} = 0 ] || { bad "publish $id"; after_fail; return 1; }
    wait_cdn "$id"
}

wait_cdn() {  # until the target fetches a manifest.json with this releaseId
    local id=$1 t0
    [ $DRY = 1 ] && { echo "  ${DIM}[dry-run] wait until the target sees $id${N}"; return 0; }
    t0=$(date +%s); printf '  %s' "${DIM}waiting for GitHub's cache to serve $id"
    while :; do
        if tgt "curl -fsS -H 'Cache-Control: no-cache' '$MANIFEST_URL' | grep -q '\"releaseId\": \"$id\"'" 2>/dev/null; then
            printf '\r\033[K'; ok "server serves $id" "after $(( $(date +%s) - t0 )) s"; mark live "$id"; return 0
        fi
        if [ $(( $(date +%s) - t0 )) -ge "$CDN_WAIT_S" ]; then
            printf '\r\033[K'; bad "server serves $id within $CDN_WAIT_S s"; after_fail && { t0=$(date +%s); continue; }; return 1
        fi
        sleep 5; printf '.'
    done
}

show_diff() {  # show_diff OLD_ID NEW_ID: the manifest diff, on the host
    echo "${C}host\$${N} diff manifest_$1.json manifest_$2.json"
    mark cmd "diff $1 → $2"
    host "cd ~/$REPO/fota/current && git diff --no-index --color=always manifest_$1.json manifest_$2.json" 2>&1 | sed 's/^/  /'
}

# ---------------------------------------------------------------- scenes
scene_1() {
    title "Scene 1 — Idle, nothing to do ($M0, seq $M0_SEQ)"
    if step "Show what is installed"; then versions; fi
    if step "Check the manifest now (check_now)"; then
        log_mark; check_now
        expect "check_now picked up" 'check_now: checking the manifest now' 15
        expect "manifest fetched: $M0, seq $M0_SEQ" "Manifest fetched: $M0, sequence $M0_SEQ " 60
        expect "A55 skipped: already at $A55_M0" "\[a55_rootfs\] skipped: already at $A55_M0" 30
        expect "nRF91 not applicable (hw_model)" '\[nrf91_app\] skipped: hw_model mismatch' 30
        expect "M33 skipped: already at its version" '\[m33_fw\] skipped: already at' 30
        expect "seq $M0_SEQ = installed: no action" "manifest seq $M0_SEQ = installed seq $M0_SEQ: no action" 30
    fi
}

scene_2() {
    title "Scene 2 — Manifest anatomy (presenter)"
    if step "Show the current manifest $M0"; then
        echo "${C}host\$${N} cat manifest_$M0.json"
        host "cat ~/$REPO/fota/current/manifest_$M0.json" 2>&1 | sed 's/^/  /'
    fi
    manual "Presenter: release header, three components, targets, sha256 + size pinning"
}

scene_3() {
    title "Scene 3 — Step handlers, one per component (presenter)"
    if step "List the step handlers in the release repo"; then
        echo "${C}host\$${N} ls fota/current/step_handlers/*/*/"
        host "cd ~/$REPO/fota/current && ls -l step_handlers/*/*/" 2>&1 | sed 's/^/  /'
    fi
    manual "Presenter: nx_fw_a55 / nx_fw_m33 / nx_fw_nrf91 — install, verify, rollback; downloaded and SHA-checked like firmware"
}

scene_1b() {
    title "Scene 1b — Polling interval and update pause"
    if step "Part A: set the poll interval to $POLL_DEMO s"; then
        log_mark; set_poll "$POLL_DEMO"
        expect "interval applied live" "poll interval changed .* → $POLL_DEMO s, next check in $POLL_DEMO s|poll interval .*$POLL_DEMO s" 15
        show_tgt "nexrev_update --status | grep -i -E 'checks|poll'"
    fi
    if step "Optional: an invalid value (1 s) is rejected"; then
        log_mark; set_poll 1
        expect "1 s rejected, interval kept" "poll_interval '1' rejected \(allowed 10\.\.900 or -1\)" 15
        set_poll "$POLL_DEMO"
    fi
    if step "Part B: pause updates (poll_interval -1)"; then
        log_mark; set_poll -1
        expect "updates paused" 'updates paused \(poll_interval -1\)' 15
        show_tgt "nexrev_update --status | grep -i checks"
    fi
    if step "Part B: show the M1 diff and push M1 while paused"; then
        show_diff "$M0" "$M1"
        publish "$M1" "$M1_SEQ"
        log_mark
        expect_not "no manifest check while paused, although $M1 is live" "Manifest fetched: $M1" 45
    fi
    if step "Part C: reboot the target while paused"; then
        local b; b=$(boot_id); log_mark
        show_tgt "systemctl reboot"
        wait_reboot "$b"
        expect "still paused after the reboot" 'updates paused \(poll_interval -1\)' 90
        expect_not "no manifest check after the reboot" "Manifest fetched: $M1" 30
    fi
    if step "Part D: back to $POLL_DEMO s — checks now and picks up M1"; then
        log_mark; set_poll "$POLL_DEMO"
        expect "updates resumed, checking now" "updates resumed: poll interval $POLL_DEMO s, checking now" 15
        # scene 4 continues from this mark
        SCENE4_MARK=$MARK_OFF
    fi
}

SCENE4_MARK=""
scene_4() {
    title "Scene 4 — One component changes ($M1, seq $M1_SEQ: M33 → $M33_M1)"
    if [ -z "$SCENE4_MARK" ]; then
        info "  (1b part D did not run in this session: pushing $M1 and checking now)"
        if step "Push $M1 and check now"; then
            show_diff "$M0" "$M1"; publish "$M1" "$M1_SEQ"; log_mark; check_now
        fi
    else
        MARK_OFF=$SCENE4_MARK
    fi
    expect "manifest fetched: $M1, seq $M1_SEQ (previous $M0)" "Manifest fetched: $M1, sequence $M1_SEQ \(previous: $M0, sequence $M0_SEQ\)" 90
    expect "A55 skipped: already at $A55_M0" "\[a55_rootfs\] skipped: already at $A55_M0" 30
    expect "nRF91 skipped: disabled in the manifest" '\[nrf91_app\] skipped: disabled in the manifest' 30
    expect "M33 selected → $M33_M1" "\[m33_fw\] selected: .* → $M33_M1" 30
    expect "M33 downloaded, SHA ok" '\[OTA-STATE\] DOWNLOADED' 120
    expect "M33 installed (nx_fw_m33)" '\[OTA-STATE\] INSTALL(ING|ED)' 120
    expect_not "no reboot for M33" '\[OTA-STATE\] REBOOT_PENDING' 5
    expect "release committed" '\[OTA-STATE\] COMMITTED' 300
    if step "Show what is installed now"; then
        versions
        check_out "installed: seq $M1_SEQ, m33_fw $M33_M1, a55_rootfs $A55_M0" "m33_fw +$M33_M1" "nexrev_update --versions"
    fi
}

scene_5() {
    title "Scene 5 — Hardware targeting ($M2, seq $M2_SEQ: M33 $M33_M2 for $COMMS_MODEL only)"
    if step "Part A: device is $TRI_MODEL; push $M2 and check now"; then
        show_diff "$M1" "$M2"
        publish "$M2" "$M2_SEQ"
        log_mark; check_now
        expect "manifest fetched: $M2, seq $M2_SEQ" "Manifest fetched: $M2, sequence $M2_SEQ" 60
        expect "M33 skipped: hw_model mismatch (device=$TRI_MODEL)" "\[m33_fw\] skipped: hw_model mismatch \(device=$TRI_MODEL" 30
        expect_not "nothing downloaded" '\[OTA-STATE\] DOWNLOADED|selected:' 15
        versions
        show_tgt "python3 -c \"import json; print(json.dumps(json.load(open('$NX/last_update.json')).get('lastSeen'), indent=2))\""
    fi
    if step "Part B: switch the device to $COMMS_MODEL and check now"; then
        log_mark; set_model "$COMMS_MODEL"; check_now
        expect "M33 selected → $M33_M2" "\[m33_fw\] selected: .* → $M33_M2" 90
        expect "A55 skipped: hw_model mismatch" "\[a55_rootfs\] skipped: hw_model mismatch \(device=$COMMS_MODEL" 30
        expect "release committed" '\[OTA-STATE\] COMMITTED' 300
        versions
        check_out "installed: seq $M2_SEQ, m33_fw $M33_M2" "m33_fw +$M33_M2" "nexrev_update --versions"
    fi
    if step "Switch the device back to $TRI_MODEL (before M3)"; then
        log_mark; set_model "$TRI_MODEL"; check_now
        expect "re-evaluated as $TRI_MODEL" "device +: .*hw_model=$TRI_MODEL" 60
    fi
}

scene_6() {
    title "Scene 6 — rebootRequired ($M3, seq $M3_SEQ: A55 rootfs $A55_M3)"
    manual "Presenter: each component declares rebootRequired; all selected components install first, then ONE reboot if any asked for it"
    if step "Push $M3 (with the $A55_M3 delta source) and check now"; then
        show_diff "$M2" "$M3"
        publish "$M3" "$M3_SEQ" "$A55_M3"
        log_mark; local b; b=$(boot_id); check_now
        expect "manifest fetched: $M3, seq $M3_SEQ" "Manifest fetched: $M3, sequence $M3_SEQ" 60
        expect "A55 selected: $A55_M0 → $A55_M3" "\[a55_rootfs\] selected: .* → $A55_M3" 30
        expect "M33 skipped: already at $M33_M2" "\[m33_fw\] skipped: already at $M33_M2" 30
        expect "DOWNLOADED" '\[OTA-STATE\] DOWNLOADED' 180
        expect "INSTALLING (to the inactive slot)" '\[OTA-STATE\] INSTALLING' 120
        expect "INSTALLED" '\[OTA-STATE\] INSTALLED' 2700
        expect "REBOOT_PENDING: one reboot" '\[OTA-STATE\] REBOOT_PENDING' 300
        wait_reboot "$b"
        expect "COMMITTED on the new slot" '\[OTA-STATE\] COMMITTED' 900
        versions
        check_out "a55_rootfs $A55_M3 reported" "a55_rootfs +$A55_M3" "nexrev_update --versions"
    fi
}

scene_7() {
    title "Scene 7 — Reboot after download, before install ($M4, seq $M4_SEQ: A55 $A55_M4)"
    if step "Push $M4 and check now; reboot as soon as it is DOWNLOADED"; then
        show_diff "$M3" "$M4"
        publish "$M4" "$M4_SEQ" "$A55_M4"
        log_mark; local b; b=$(boot_id); check_now
        expect "manifest fetched: $M4, seq $M4_SEQ" "Manifest fetched: $M4, sequence $M4_SEQ" 60
        expect "A55 selected → $A55_M4" "\[a55_rootfs\] selected: .* → $A55_M4" 30
        expect "DOWNLOADED: SHA ok, holding before install" '\[OTA-STATE\] DOWNLOADED' 180
        echo; echo "${B}${Y}✋ Rebooting the target in the hold window (Enter = now; it goes by itself in 8 s)${N}"
        ask "  [Enter] reboot now:" 8
        mark manual "reboot in the hold window"
        show_tgt "systemctl reboot"
        wait_reboot "$b"
        b=$(boot_id)
        expect "resuming at state=DOWNLOADED" 'resuming at state=DOWNLOADED' 120
        expect "artifact cached, SHA ok — skipping download" 'artifact cached, SHA ok' 120
        expect_not "no new download" 'resuming download at offset|download attempt' 5
        expect "INSTALLING" '\[OTA-STATE\] INSTALLING' 300
        expect "REBOOT_PENDING" '\[OTA-STATE\] REBOOT_PENDING' 2700
        wait_reboot "$b"
        expect "COMMITTED" '\[OTA-STATE\] COMMITTED' 900
        check_out "a55_rootfs $A55_M4 reported" "a55_rootfs +$A55_M4" "nexrev_update --versions"
    fi
}

scene_8() {
    title "Scene 8 — Power loss mid-download, resume ($M5, seq $M5_SEQ: A55 $A55_M5)"
    local b
    if [ $POWERCUT = 0 ]; then
        info "  Throttle disabled (demo/throttle.sh): unthrottled, the 3.1 MB download takes under a second,"
        info "  too fast to cut. This run installs $M5 without a power cut (narrate the resume behaviour)."
        if step "Push $M5 and check now"; then
            show_diff "$M4" "$M5"
            publish "$M5" "$M5_SEQ" "$A55_M5"
            log_mark; b=$(boot_id); check_now
            expect "manifest fetched: $M5, seq $M5_SEQ" "Manifest fetched: $M5, sequence $M5_SEQ" 60
            expect "A55 selected → $A55_M5" "\[a55_rootfs\] selected: .* → $A55_M5" 30
            expect "DOWNLOADED" '\[OTA-STATE\] DOWNLOADED' 180
            expect "REBOOT_PENDING" '\[OTA-STATE\] REBOOT_PENDING' 2700
            wait_reboot "$b"
            expect "COMMITTED" '\[OTA-STATE\] COMMITTED' 900
        fi
        return 0
    fi
    manual "Second terminal: demo/throttle.sh on"
    if [ $DRY = 1 ] || "$DEMO_DIR/throttle.sh" status | sed 's/^/  /'; then ok "throttle active"; else bad "throttle active"; after_fail; fi
    if step "Push $M5 and check now; cut power at 40–60 %"; then
        show_diff "$M4" "$M5"
        publish "$M5" "$M5_SEQ" "$A55_M5"
        log_mark; b=$(boot_id); check_now
        expect "A55 selected → $A55_M5" "\[a55_rootfs\] selected: .* → $A55_M5" 90
        local f="$NX/downloads/nexus-rootfs-$A55_M5.swu.part" size pct=0
        size=$(host "stat -c %s ~/$STORE/zck-store/$A55_M5/nexus-rootfs-$A55_M5.swu")
        while [ "$pct" -lt 40 ]; do
            sleep 1
            n=$(tgt "stat -c %s $f 2>/dev/null || echo 0"); pct=$(( n * 100 / size ))
            printf '\r  download %3d %%  (%s of %s bytes)' "$pct" "$n" "$size"
        done
        echo; printf '\a'
        manual "CUT POWER at the bench supply now, restore it, and press Enter"
        wait_reboot "$b"; b=$(boot_id)
        expect "resuming download at offset N (Range)" 'resuming download at offset [0-9]+ of [0-9]+ bytes' 300
        expect "DOWNLOADED: full-file SHA-256 ok" '\[OTA-STATE\] DOWNLOADED' 300
        manual "Second terminal: demo/throttle.sh off"
        expect "REBOOT_PENDING" '\[OTA-STATE\] REBOOT_PENDING' 2700
        wait_reboot "$b"
        expect "COMMITTED" '\[OTA-STATE\] COMMITTED' 900
    fi
}

scene_9() {
    title "Scene 9 — Reported state check"
    if step "Show versions, status and the last update record"; then
        versions
        show_tgt "nexrev_update --status"
        show_tgt "python3 -c \"import json; d=json.load(open('$NX/last_update.json')); print(json.dumps({k: d[k] for k in d if k != 'steps'}, indent=2))\""
        check_out "installed: $LAST_ID seq $LAST_SEQ" "$LAST_ID \(seq $LAST_SEQ\)" "nexrev_update --versions"
    fi
    manual "Presenter: compare with the manifest on screen, field by field"
}

# ----------------------------------------------------------------- prep
do_reset() {
    title "Demo prep (--reset)"
    if update_running; then
        bad "no update in progress ($NX/state.json exists): let it finish or abort it first"; finish 1
    fi
    show_tgt "tc qdisc del dev eth1 ingress 2>/dev/null; rm -f $NX/poll_interval $NX/user_input $NX/abort $NX/check_now; echo cleaned"
    show_tgt "if [ -e $NX/state.json.recovery-failed-bak ]; then mkdir -p /data/nexrev-demo-prep && mv $NX/state.json.recovery-failed-bak /data/nexrev-demo-prep/ && echo 'moved state.json.recovery-failed-bak to /data/nexrev-demo-prep/'; fi"
    set_model "$TRI_MODEL"
    local missing
    missing=$(host "cd ~/$REPO/fota/current && for i in $M0 $M1 $M2; do [ -f manifest_\$i.json ] || echo \$i; done")
    if [ -z "$missing" ]; then ok "manifests M0..M2 prepared"; else bad "manifests prepared" "missing: $(echo $missing)"; fi
    missing=$(host "cd ~/$REPO/fota/current && for i in $M3 $M4 $M5; do [ -f manifest_\$i.json ] || echo \$i; done")
    [ -z "$missing" ] || info "  A55 manifests not built yet (scenes 6-8 will be skipped): $(echo $missing)"
    publish "$M0" "$M0_SEQ"
    # Not on the starting release yet: apply it (an older release is re-applied
    # because the dev config has allow_manifest_replay).
    if [ $DRY = 1 ] || ! tgt "nexrev_update --versions" 2>/dev/null | grep -q "$M0 (seq $M0_SEQ)"; then
        info "  the device is not on $M0 yet: applying it"
        log_mark; check_now
        expect "manifest fetched: $M0" "Manifest fetched: $M0, sequence $M0_SEQ" 60
        expect "$M0 installed" "\[OTA-STATE\] COMMITTED|$M0 .*recorded: nothing to install" 600
    fi
    versions
    check_out "device at $M0 (seq $M0_SEQ)" "$M0 \(seq $M0_SEQ\)" "nexrev_update --versions"
    check_out "a55_rootfs $A55_M0" "a55_rootfs +$A55_M0" "nexrev_update --versions"
    check_out "m33_fw $M33_M0" "m33_fw +$M33_M0" "nexrev_update --versions"
}

do_prepare() {
    title "Build M1..M5 on $HOST"
    echo "${C}mac\$${N} scp make_manifest.py → $HOST:~/$STORE/tools/"
    if [ $DRY = 0 ]; then
        scp -q "$ROOT/files/nexrev-update/tools/make_manifest.py" "$HOST:$STORE/tools/make_manifest.py" || { bad "copy make_manifest.py"; finish 1; }
    fi
    host_script "$REPO" "$STORE" "$ZCK_NAME" \
        "$M0" "$M1" "$M1_SEQ" "$M2" "$M2_SEQ" "$M3" "$M3_SEQ" "$M4" "$M4_SEQ" "$M5" "$M5_SEQ" \
        "$M33_M1" "$M33_M2" "$A55_M0" "$A55_M3" "$A55_M4" "$A55_M5" "$TRI_MODEL" "$MINI_MODEL" "$COMMS_MODEL" <<'EOF' 2>&1 | sed 's/^/  /'
set -e
REPO=$1 STORE=$2 ZCK=$3 M0=$4 M1=$5 S1=$6 M2=$7 S2=$8 M3=$9; shift 9
S3=$1 M4=$2 S4=$3 M5=$4 S5=$5 V1=$6 V2=$7 A0=$8 A3=$9; shift 9
A4=$1 A5=$2 TRI=$3 MINI=$4 COMMS=$5
S=~/"$STORE"; C=fota/current
cd ~/"$REPO"; git pull --ff-only -q
# the starting release M0: an older release, taken from the history of manifest.json
if [ ! -f $C/manifest_$M0.json ]; then
    for h in $(git log --format=%h -- $C/manifest.json); do
        if git show $h:$C/manifest.json | grep -q "\"releaseId\": \"$M0\""; then
            git show $h:$C/manifest.json > $C/manifest_$M0.json; echo "M0: $M0 from commit $h"; break
        fi
    done
    [ -f $C/manifest_$M0.json ] || { echo "STOP: $M0 not found in the history of $C/manifest.json"; exit 1; }
fi
MM() { python3 "$S/tools/make_manifest.py" "$@" --repo .; }
elf() { f=$(ls "$S"/m33-store/$1/*.elf $C/firmware/m33_fw/$1/*.elf 2>/dev/null | head -1)
        [ -n "$f" ] || { echo "STOP: no M33 $1 build in $S/m33-store/$1/ or $C/firmware/m33_fw/$1/" >&2; return 1; }; echo "$f"; }
swu() { f=$S/zck-store/$1/nexus-rootfs-$1.swu; [ -f "$f" ] || { echo "STOP: no A55 $1 image: $f" >&2; return 1; }
        [ -f "$S/zck-store/$1/$ZCK" ] || { echo "STOP: no A55 $1 delta source: $S/zck-store/$1/$ZCK" >&2; return 1; }; echo "$f"; }
lfs_up() {  # upload the .zck's LFS object now, so the publish during the demo only pushes a pointer
    z=$S/zck-store/$1/$ZCK; d=$C/delta/a55/$ZCK
    cp "$z" "$d"; git add "$d"
    git lfs push --object-id origin "$(sha256sum "$z" | cut -d' ' -f1)"
    git reset -q -- "$d"; GIT_LFS_SKIP_SMUDGE=1 git checkout -- "$d"
    echo "A55 $1 delta source uploaded (LFS)"
}
built=""
run() {
    e=$(elf "$V1") && MM $C/manifest_$M0.json $C/manifest_$M1.json --release-id "$M1" --sequence "$S1" \
        --notes "M33 firmware $V1; A55 rootfs $A0 unchanged; nRF91 disabled (enabled: false)" \
        --set m33_fw version="$V1" file="$e" \
        --set nrf91_app enabled=false compat="$TRI,$MINI" || return 0
    built="$built M1"
    e=$(elf "$V2") && MM $C/manifest_$M1.json $C/manifest_$M2.json --release-id "$M2" --sequence "$S2" \
        --notes "M33 firmware $V2 for the Comms card only ($COMMS)" \
        --set m33_fw version="$V2" file="$e" compat="$COMMS" || return 0
    built="$built M2"
    f=$(swu "$A3") && MM $C/manifest_$M2.json $C/manifest_$M3.json --release-id "$M3" --sequence "$S3" \
        --notes "A55 rootfs $A3 (reboot); M33 $V2 for Tri-card full, mini and Comms card" \
        --set a55_rootfs version="$A3" file="$f" \
        --set m33_fw compat="$TRI,$MINI,$COMMS" || return 0
    lfs_up "$A3"; built="$built M3"
    f=$(swu "$A4") && MM $C/manifest_$M3.json $C/manifest_$M4.json --release-id "$M4" --sequence "$S4" \
        --notes "A55 rootfs $A4" --set a55_rootfs version="$A4" file="$f" || return 0
    lfs_up "$A4"; built="$built M4"
    f=$(swu "$A5") && MM $C/manifest_$M4.json $C/manifest_$M5.json --release-id "$M5" --sequence "$S5" \
        --notes "A55 rootfs $A5" --set a55_rootfs version="$A5" file="$f" || return 0
    lfs_up "$A5"; built="$built M5"
}
run
[ -n "$built" ] || { echo "nothing built"; exit 1; }
git add $C/manifest_$M0.json $C/manifest_*.json $C/firmware
if git diff --cached --quiet; then echo "built:$built (already committed)"; exit 0; fi
git status --short $C
git commit -q -m "FOTA demo: manifests$built and their firmware (not live)"
git push -q
echo "built and pushed:$built"; git log --oneline -1
EOF
    [ ${PIPESTATUS[0]} = 0 ] && ok "prepare manifests" || bad "prepare manifests"
}

# ----------------------------------------------------------------- main
finish() {
    echo; title "Done: $PASS ✔  $FAIL ✘"
    [ -n "$FAILED_LIST" ] && echo "${R}failed:$FAILED_LIST${N}"
    echo "${DIM}log: $LOG"; echo "markers: $MARKERS${N}"
    mark end "$PASS ok, $FAIL failed"
    exit "${1:-0}"
}

say "${B}V2 FOTA demo${N}  target $TARGET  build machine $HOST$( [ $DRY = 1 ] && echo '  (dry run)')"
mark start "$*"
if [ $PREPARE = 1 ]; then do_prepare; finish 0; fi
if [ $RESET = 1 ]; then do_reset; finish 0; fi

# Scenes 6-8 need the A55 manifests M3-M5; skip those not built yet. Scene 9
# then checks the last release that is.
LAST_ID=$M2; LAST_SEQ=$M2_SEQ; NO_A55=""
if [ $DRY = 0 ]; then
    NO_A55=$(host "cd ~/$REPO/fota/current && for i in 3:$M3 4:$M4 5:$M5; do [ -f manifest_\${i#*:}.json ] || echo \${i%%:*}; done")
fi
case " $(echo $NO_A55) " in *" 3 "*) ;; *) LAST_ID=$M3; LAST_SEQ=$M3_SEQ ;; esac
case " $(echo $NO_A55) " in *" 3 "*|*" 4 "*) ;; *) LAST_ID=$M4; LAST_SEQ=$M4_SEQ ;; esac
case " $(echo $NO_A55) " in *" 3 "*|*" 4 "*|*" 5 "*) ;; *) LAST_ID=$M5; LAST_SEQ=$M5_SEQ ;; esac

started=0; [ -z "$FROM" ] && started=1
for s in $SCENES; do
    [ "$s" = "$FROM" ] && started=1
    [ $started = 1 ] || continue
    case $s in 6|7|8)
        if echo " $(echo $NO_A55) " | grep -q " $((s - 3)) "; then
            info "Scene $s skipped: manifest M$((s - 3)) (A55 image with the new updater) not built yet"; continue
        fi ;;
    esac
    CUR_SCENE=$s; mark scene-start "$s"
    "scene_$s"
    mark scene-end "$s"
done
CUR_SCENE=-
info "Optional scenes not scripted (D29): user_input pause after the reboot (R4), abort switch (R13)."
finish 0
