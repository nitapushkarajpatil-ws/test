#!/bin/sh
# throttle.sh: slow the target's downloads from GitHub so the 3.1 MB A55 .swu
# takes about a minute (demo scene 8: power cut mid-download). D28.
#
#   demo/throttle.sh on [KBIT]   police ingress from GitHub on the target's eth1
#                                (default 400 kbit/s: 3.1 MB in about 66 s)
#   demo/throttle.sh off         remove it
#   demo/throttle.sh status      show whether it is active, with packet counters
#
# Runs on the Mac and applies the rule on the target over ssh. Only traffic
# FROM GitHub's download ranges is slowed, so ssh (Tailscale) stays fast.
# Ingress policing drops packets above the rate; TCP backs off to it.
#
# Environment: TARGET (default root@<board-ip>), IFACE (default eth1).
# Exit status: 0 ok; for status: 0 active, 3 not active; 1 error; 2 usage.

set -eu
TARGET=${TARGET:-root@<board-ip>}
IFACE=${IFACE:-eth1}

# GitHub: raw/media.githubusercontent.com (185.199.108.0/22, 2606:50c0:8000::/46)
# and github.com (140.82.112.0/20, 143.55.64.0/20, 192.30.252.0/22).
V4="185.199.108.0/22 140.82.112.0/20 143.55.64.0/20 192.30.252.0/22"
V6="2606:50c0:8000::/46"

tgt() { ssh -o BatchMode=yes -o ConnectTimeout=10 "$TARGET" "$@"; }

usage() { sed -n '2,16p' "$0" >&2; exit 2; }

[ $# -ge 1 ] || usage
case $1 in
on)
    # DISABLED (2026-12-04): the first test cut the target off completely
    # (no ssh over Tailscale, no ping on the LAN) until a power cycle. Don't
    # use it until that is understood; test only with THROTTLE_FORCE=1 and a
    # serial console or someone at the bench.
    if [ "${THROTTLE_FORCE:-0}" != 1 ]; then
        echo "throttle: 'on' is disabled: the rule took the target off the network on its first test." >&2
        echo "          Set THROTTLE_FORCE=1 only with a way to reach the board other than the network." >&2
        exit 1
    fi
    KBIT=${2:-400}
    case $KBIT in *[!0-9]*|'') echo "throttle: rate must be a number of kbit/s" >&2; exit 2 ;; esac
    # burst: about 1/8 s at the rate, at least 16 KiB
    BURST=$(( KBIT * 1000 / 8 / 8 )); [ $BURST -ge 16384 ] || BURST=16384
    cmds="tc qdisc del dev $IFACE ingress 2>/dev/null || true; tc qdisc add dev $IFACE handle ffff: ingress"
    prio=1
    for n in $V4; do
        cmds="$cmds; tc filter add dev $IFACE parent ffff: protocol ip prio $prio flower src_ip $n action police rate ${KBIT}kbit burst $BURST drop"
        prio=$((prio + 1))
    done
    for n in $V6; do
        cmds="$cmds; tc filter add dev $IFACE parent ffff: protocol ipv6 prio $prio flower src_ip $n action police rate ${KBIT}kbit burst $BURST drop"
        prio=$((prio + 1))
    done
    if ! tgt "set -e; $cmds"; then
        echo "throttle: could not set the rule on $TARGET $IFACE; removing any half-set rule" >&2
        tgt "tc qdisc del dev $IFACE ingress 2>/dev/null || true" || true
        exit 1
    fi
    echo "throttle ON: downloads from GitHub on $TARGET $IFACE limited to $KBIT kbit/s"
    ;;
off)
    tgt "tc qdisc del dev $IFACE ingress 2>/dev/null || true"
    echo "throttle OFF: $TARGET $IFACE unrestricted"
    ;;
status)
    out=$(tgt "tc -s filter show dev $IFACE parent ffff: 2>/dev/null" || true)
    if echo "$out" | grep -q police; then
        rate=$(echo "$out" | grep -o 'rate [0-9]*[KMG]*bit' | head -1)
        echo "throttle ACTIVE on $TARGET $IFACE ($rate)"
        echo "$out" | grep -E 'src_ip|Sent|dropped' | sed 's/^/  /'
        exit 0
    fi
    echo "throttle NOT active on $TARGET $IFACE"
    exit 3
    ;;
*) usage ;;
esac
