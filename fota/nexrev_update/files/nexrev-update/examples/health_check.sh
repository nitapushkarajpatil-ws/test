#!/bin/sh
# Example health check -- install as /etc/nexrev/health_check and set
# "health_check": "/etc/nexrev/health_check" in nexrev_update.json.
#
# Run as /bin/sh <script> after every component runs its new version
# (after the reboot, if the rootfs was updated). Exit 0 = healthy -> commit;
# anything else = not healthy (yet). It is retried every
# health_check_interval_s until health_check_timeout_s, then rolled back.
#
# Environment: NEXREV_RELEASE_ID, NEXREV_COMPONENTS ("nrf91_app nrf91_modem ..."),
#              NEXREV_PROP_<key> (device props).

set -u

# Development/test hook (examples/devtest.sh): fail on request.
if [ -n "${NEXREV_FAKE_HEALTH_FAIL:-}" ]; then
    echo "health: failing on request (NEXREV_FAKE_HEALTH_FAIL)" >&2
    exit 1
fi

for comp in ${NEXREV_COMPONENTS:-}; do
    case $comp in
    nrf91_app)
        # e.g. the nRF91 answers over SMP:  smpmgr --port /dev/ttyNRF91 os echo hello
        : ;;
    nrf91_modem)
        # e.g. the modem registers on the network within the timeout
        : ;;
    nrf52_coproc)
        # e.g. the BLE coprocessor answers through the bridge
        : ;;
    a55_rootfs)
        # e.g. your i.MX93 services are running:  systemctl is-active tricard-app
        : ;;
    esac
done
echo "health: OK for ${NEXREV_RELEASE_ID:-?}"
exit 0
