#!/bin/sh
# Step handler "nx_fw_a55", step get_version -- standalone (no handler.sh /
# impl.sh needed). Follows docs/HANDLERS.md:
#
#   get_version.sh <component>
#
# Prints the version of the A55 rootfs running now on stdout, one line and
# nothing else: /etc/sw-versions of the running slot, as read by
# nx-fw-update. Fast and read-only (nx-fw-update takes no lock for this),
# so it is safe while an install is in progress.
#
# The updater runs it to decide whether a55_rootfs needs an update, before
# the step handler from the manifest is downloaded. The other steps
# (install, apply, commit, rollback, abort) come from the server.
#
# Exit: 0 version printed; 1 version could not be read or nx-fw-update is
# missing. The last line of stderr is the reason the updater records.

NX_FW=${NX_FW:-nx-fw-update}

if ! command -v "$NX_FW" > /dev/null 2>&1; then
    echo "nx_fw_a55: $NX_FW not found: nx-fw-update not installed" >&2
    exit 1
fi

version=$("$NX_FW" get_version a55)
rc=$?
if [ "$rc" -ne 0 ]; then
    echo "nx_fw_a55: nx-fw-update get_version a55 failed (exit $rc)" >&2
    exit 1
fi
if [ -z "$version" ]; then
    echo "nx_fw_a55: nx-fw-update get_version a55 printed no version" >&2
    exit 1
fi
printf '%s\n' "$version"
