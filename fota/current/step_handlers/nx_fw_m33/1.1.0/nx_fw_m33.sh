#!/bin/sh
# Step handler "nx_fw_m33" (single script, all steps): the Cortex-M33
# firmware of the i.MX93 (cargt-m33-command-demo), loaded by Linux through
# remoteproc. Follows docs/HANDLERS.md.
#
# Manifest entry:
#     { "component": "m33_fw", "version": "<CARGT_M33_FW_VERSION>",
#       "firmware": { <the .elf> }, "stepHandler": { "name": "nx_fw_m33", ... },
#       "rebootRequired": false }
# The artifact is the firmware .elf built by ~/nexrev-m33/build.sh. It must
# carry "NXM33VER=<version>", and the running firmware answers "version" on
# its rpmsg tty with "M33 version <version>".
#
# Files (/data is shared by both A/B rootfs slots):
#   /data/firmware/m33/m33_<version>.elf  install: the downloaded firmware
#   /data/firmware/m33/latest.elf         newest firmware that passed apply
#   /data/firmware/m33/previous.elf       the one before it (rollback)
#   /data/firmware/m33/applied            apply -> commit/rollback marker
#   /lib/firmware/cargt_m33_latest.elf    symlink -> latest.elf (image)
#   /lib/firmware/cargt_m33_command_demo.elf  image default
# cargt-m33-autoboot loads cargt_m33_latest.elf at every boot when
# latest.elf exists, else the default. The M33 runs from TCM, so nothing
# stays on the core itself.
#
# Two kinds of image, told apart by nexrev-m33-ctl:
#   absent   the RPMsg-Lite demo firmware; this script drives remoteproc and
#            asks for the version on /dev/ttyRPMSG*. Everything above.
#   present  nx-ipcd owns the M33 (Zephyr/OpenAMP firmware, built by
#            firmware/nexrev-m33/zephyr/build.sh). The M33 is restarted
#            through nx-ipcd and asked on /dev/nx-session, and the files are
#            in /data/firmware/m33-openamp/. nx-ipcd boots latest.elf there,
#            else the image's nx_ctrl.elf.
# A firmware of the other kind is refused by check and install.
#
# Steps:
#   capabilities  JSON
#   get_version   ask the running firmware ("version" on /dev/ttyRPMSG*)
#   check         the .elf carries NXM33VER=$NEXREV_VERSION_TO
#   install       copy it to /data/firmware/m33/m33_<version>.elf (M33 untouched)
#   abort         delete that file
#   apply         stop the M33, load m33_<version>.elf from /data/firmware/m33,
#                 start it, check its version; only if that passes:
#                 latest.elf -> previous.elf, m33_<version>.elf -> latest.elf.
#                 Fails: the M33 is restarted with what it ran before.
#   commit        drop the marker
#   rollback      after apply: previous.elf -> latest.elf (or none = image
#                 default), restart the M33; before apply: delete the file
#
# Called as: handler.sh <step> <component> [args...]
#
# Exit codes (contract v2, docs/HANDLERS.md): 0 ok, 3 abort with nothing to
# undo, 64 usage, 65 image rejected (bad .elf, version mismatch, or the new
# firmware does not come up / reports another version: the M33 is restarted
# with the previous firmware first), 69 the M33 does not answer right now
# (retried), 70 internal error (image without the latest symlink, no
# remoteproc, file system).

set -u
if [ $# -lt 2 ]; then
	echo "usage: $0 capabilities|get_version|check|install|abort|apply|commit|rollback <component> [args...]" >&2
	exit 64
fi
step=$1
comp=$2
shift 2

RPROC=${NX_M33_RPROC:-/sys/class/remoteproc/remoteproc0}
CTL=$(command -v "${NX_M33_CTL:-nexrev-m33-ctl}" 2>/dev/null) || CTL=
if [ -n "$CTL" ]; then
	FW_DIR=${NX_M33_FW_DIR:-/data/firmware/m33-openamp}
else
	FW_DIR=${NX_M33_FW_DIR:-/data/firmware/m33}
fi
LIB_FW=${NX_M33_LIB_FW:-/lib/firmware}
DEFAULT_FW=cargt_m33_command_demo.elf
LATEST_FW=cargt_m33_latest.elf
FW_PATH_PARAM=${NX_M33_FW_PATH_PARAM:-/sys/module/firmware_class/parameters/path}
TTY_GLOB=${NX_M33_TTY_GLOB:-/dev/ttyRPMSG}
# Seconds to wait for the firmware's rpmsg tty / version reply after a start
# (it announces its channel ~1 s after boot).
TTY_WAIT=${NX_M33_TTY_WAIT:-20}
running=
rc=

log() { echo "nx_fw_m33: $*"; }
# fail <exit code> <reason>. Last line of stderr = the reason the updater records.
fail() {
	code=$1
	shift
	echo "nx_fw_m33: $*" >&2
	exit "$code"
}
progress() {
	[ -n "${NEXREV_PROGRESS_FD:-}" ] || return 0
	echo "$*" >&3 2>/dev/null || true
}

staged_file() { echo "$FW_DIR/m33_$1.elf"; }

# m33_tty: the rpmsg tty of the running firmware, or nothing.
m33_tty() {
	for t in "$TTY_GLOB"*; do
		[ -c "$t" ] && { echo "$t"; return 0; }
	done
	return 1
}

# m33_version: the version the running firmware reports, or exit status 1.
m33_version() {
	[ "$(cat "$RPROC/state" 2>/dev/null)" = running ] || return 1
	if [ -n "$CTL" ]; then
		"$CTL" version 2>/dev/null
		return
	fi
	tty=$(m33_tty) || return 1
	stty -F "$tty" raw -echo 2>/dev/null
	for try in 1 2 3; do
		reply=$(timeout 3 sh -c 'exec 3<>"$1"; printf "version\r\n" >&3; head -n 1 <&3' sh "$tty" 2>/dev/null | tr -d '\r')
		case "$reply" in
		"M33 version "*) echo "${reply#M33 version }"; return 0 ;;
		esac
		sleep 1
	done
	return 1
}

# wait_state <state>: remoteproc reaches <state> within 10 s.
wait_state() {
	i=0
	while [ $i -lt 10 ]; do
		[ "$(cat "$RPROC/state" 2>/dev/null)" = "$1" ] && return 0
		sleep 1
		i=$((i + 1))
	done
	return 1
}

# m33_start <dir|-> <firmware name>: (re)start the M33 with that firmware,
# from <dir> (via firmware_class.path) or "-" for /lib/firmware. Waits for
# its rpmsg tty.
m33_start() {
	if [ -n "$CTL" ]; then
		"$CTL" start "$1/$2"
		return
	fi
	if [ "$(cat "$RPROC/state")" = running ]; then
		echo stop > "$RPROC/state" || return 1
		wait_state offline || return 1
	fi
	if [ "$1" != - ]; then
		echo -n "$1" > "$FW_PATH_PARAM" || return 1
	fi
	echo "$2" > "$RPROC/firmware" || rc=1
	[ -n "$rc" ] || echo start > "$RPROC/state" || rc=1
	[ -n "$rc" ] || wait_state running || rc=1
	# firmware_class.path is global: put it back once the file is loaded.
	[ "$1" = - ] || echo -n "" > "$FW_PATH_PARAM"
	if [ -n "$rc" ]; then rc=; return 1; fi
	i=0
	while [ $i -lt "$TTY_WAIT" ]; do
		m33_tty > /dev/null && return 0
		sleep 1
		i=$((i + 1))
	done
	return 1
}

# m33_start_boot: start the M33 the way cargt-m33-autoboot does at boot:
# latest.elf (through the /lib/firmware symlink) if present, else default.
m33_start_boot() {
	if [ -n "$CTL" ]; then
		"$CTL" start
		return
	fi
	if [ -f "$FW_DIR/latest.elf" ]; then
		m33_start - "$LATEST_FW" && return 0
		log "cargt_m33_latest.elf did not start, trying the image default"
	fi
	m33_start - "$DEFAULT_FW"
}

boot_fw_name() {
	if [ -f "$FW_DIR/latest.elf" ]; then
		echo "latest.elf (version $(elf_version "$FW_DIR/latest.elf"))"
	elif [ -n "$CTL" ]; then
		echo "the image's firmware"
	else
		echo "the image default $DEFAULT_FW"
	fi
}

# wait_version <version>: the running firmware reports <version> within
# TTY_WAIT seconds. Sets running.
wait_version() {
	running=
	i=0
	while [ $i -lt "$TTY_WAIT" ]; do
		running=$(m33_version) && [ "$running" = "$1" ] && return 0
		sleep 1
		i=$((i + 1))
	done
	return 1
}

elf_version() {
	grep -a -o 'NXM33VER=[0-9A-Za-z._+-]*' "$1" 2>/dev/null | head -n 1 | sed 's/^NXM33VER=//'
}

# m33_select: after latest.elf changed without a restart, make it (or the
# image's firmware) the one nx-ipcd loads next.
m33_select() {
	[ -z "$CTL" ] || "$CTL" select
}

check_file() {
	[ -r "$1" ] || fail 70 "cannot read $1"
	[ "$(head -c 4 "$1" | od -An -c | tr -d ' ')" = '177ELF' ] || fail 65 "${1##*/} is not an ELF file"
	v=$(elf_version "$1")
	[ -n "$v" ] || fail 65 "${1##*/} carries no NXM33VER= version string (not built with ~/nexrev-m33/build.sh?)"
	[ "$v" = "${NEXREV_VERSION_TO:-}" ] ||
		fail 65 "${1##*/} is version $v, the manifest says ${NEXREV_VERSION_TO:-?}"
	if grep -a -q 'nx-session' "$1"; then
		[ -n "$CTL" ] || fail 65 "${1##*/} needs an image with nx-ipcd (update the A55 image first)"
	else
		[ -z "$CTL" ] || fail 65 "${1##*/} is the RPMsg-Lite demo firmware, which nx-ipcd cannot run"
	fi
}

case "$step" in
capabilities)
	echo '{ "contract": 2, "rollback": "full", "check": true, "progress": true, "timeouts": { "apply": 120, "rollback": 120 } }'
	;;

get_version)
	if [ "$(cat "$RPROC/state" 2>/dev/null)" != running ]; then
		echo ""    # nothing running = nothing installed
		exit 0
	fi
	m33_version || fail 69 "the M33 runs but does not answer \"version\" (firmware without version support?)"
	;;

check)
	[ $# -ge 1 ] || fail 64 "check: no file"
	check_file "$1"
	[ -d "$RPROC" ] || fail 70 "no remoteproc at $RPROC"
	[ -n "$CTL" ] || [ -L "$LIB_FW/$LATEST_FW" ] || fail 70 "$LIB_FW/$LATEST_FW missing: this image cannot boot OTA M33 firmware (needs the new cargt-m33-command-demo)"
	log "check: ${1##*/} is version $NEXREV_VERSION_TO"
	;;

install)
	[ $# -ge 1 ] || fail 64 "install: no file"
	check_file "$1"
	f=$(staged_file "$NEXREV_VERSION_TO")
	mkdir -p "$FW_DIR" || fail 70 "cannot create $FW_DIR"
	cp "$1" "$f.part" && sync && mv "$f.part" "$f" || fail 70 "cannot copy the firmware to $f"
	log "install: version $NEXREV_VERSION_TO downloaded to $f; the running M33 is not touched"
	;;

abort)
	set -- "$FW_DIR"/m33_*.elf "$FW_DIR"/m33_*.elf.part
	found=
	for f in "$@"; do [ -e "$f" ] && found=1; done
	rm -f "$@"
	[ -n "$found" ] || { log "abort: nothing downloaded"; exit 3; }
	log "abort: downloaded firmware deleted"
	;;

apply)
	v=${NEXREV_VERSION_TO:-}
	f=$(staged_file "$v")
	[ -f "$f" ] || fail 70 "apply: $f missing (run install first)"
	progress "PHASE load stopping the M33, loading ${f##*/}"
	log "apply: stopping the M33 and loading ${f##*/} from $FW_DIR"
	if ! m33_start "$FW_DIR" "${f##*/}" || ! wait_version "$v"; then
		why="the M33 did not come up with ${f##*/}"
		[ -z "$running" ] || why="the M33 reports version $running, expected $v"
		log "apply: $why; restarting it with $(boot_fw_name)"
		m33_start_boot || log "apply: the previous firmware did not start either"
		rm -f "$f"
		fail 65 "apply: $why"
	fi
	log "apply: the M33 runs version $v; making it the latest M33 firmware"
	# Passed: latest -> previous, the new file -> latest.
	if [ -f "$FW_DIR/latest.elf" ]; then
		mv -f "$FW_DIR/latest.elf" "$FW_DIR/previous.elf" || fail 70 "apply: cannot keep the old latest.elf"
	else
		rm -f "$FW_DIR/previous.elf"    # none = the image default
	fi
	mv -f "$f" "$FW_DIR/latest.elf" || fail 70 "apply: cannot move ${f##*/} to latest.elf"
	echo "$v" > "$FW_DIR/applied"
	m33_select || fail 70 "apply: cannot select latest.elf"
	sync
	log "apply: $FW_DIR/latest.elf is version $v (loaded at every boot)"
	progress "PROGRESS 100"
	;;

commit)
	rm -f "$FW_DIR/applied"
	log "commit: M33 firmware $(elf_version "$FW_DIR/latest.elf" 2>/dev/null) is the latest; rollback target: $( [ -f "$FW_DIR/previous.elf" ] && echo "previous.elf ($(elf_version "$FW_DIR/previous.elf"))" || echo "the image default")"
	;;

rollback)
	rm -f "$FW_DIR"/m33_*.elf "$FW_DIR"/m33_*.elf.part
	if [ -f "$FW_DIR/applied" ]; then
		if [ -f "$FW_DIR/previous.elf" ]; then
			mv -f "$FW_DIR/previous.elf" "$FW_DIR/latest.elf" || fail 70 "rollback: cannot restore latest.elf"
		else
			rm -f "$FW_DIR/latest.elf"
		fi
		rm -f "$FW_DIR/applied"
		sync
		log "rollback: back to $(boot_fw_name)"
	else
		log "rollback: nothing was applied; latest.elf unchanged"
	fi
	if [ -n "$CTL" ]; then
		# The updater passes the version it recorded, which is stale after an
		# A55 update brought another image firmware. Expect the version of the
		# file that is started.
		f=$FW_DIR/latest.elf
		[ -f "$f" ] || f=$LIB_FW/nx_ctrl.elf
		v=$(elf_version "$f")
		[ -z "$v" ] || [ "$v" = "${NEXREV_VERSION_FROM:-}" ] ||
			log "rollback: the updater recorded ${NEXREV_VERSION_FROM:-no version}, ${f##*/} is version $v"
		[ -z "$v" ] || NEXREV_VERSION_FROM=$v
	fi
	if [ -n "${NEXREV_VERSION_FROM:-}" ] && [ "$(m33_version 2>/dev/null)" = "$NEXREV_VERSION_FROM" ]; then
		m33_select || fail 70 "rollback: cannot select the previous firmware"
		log "rollback: the M33 runs version $NEXREV_VERSION_FROM"
		exit 0
	fi
	m33_start_boot || fail 70 "rollback: the M33 did not start"
	if [ -n "${NEXREV_VERSION_FROM:-}" ]; then
		wait_version "$NEXREV_VERSION_FROM" ||
			fail 70 "rollback: the M33 reports version ${running:-none}, expected $NEXREV_VERSION_FROM"
		log "rollback: the M33 runs version $NEXREV_VERSION_FROM"
	fi
	;;

*)
	echo "nx_fw_m33: unknown step '$step'" >&2
	exit 64
	;;
esac
exit 0
