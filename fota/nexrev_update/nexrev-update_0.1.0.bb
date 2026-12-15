# nexrev-update -- firmware update agent for the i.MX93 (Linux) side of Nexus V2.
# Polls a signed manifest and updates the nRF91 app + modem, the nRF52
# coprocessor and the A55 rootfs through per-component step handlers, with
# health check, commit and automatic rollback. C++17, libcurl + OpenSSL 3.
#
# The CMake project lives in files/nexrev-update/ (start with its
# docs/README.md, then STATE_MACHINE.md and HANDLERS.md). To iterate on it:
#
#     devtool modify nexrev-update
#     bitbake nexrev-update
#     devtool reset nexrev-update
#
# BUILD FLAVOURS (PACKAGECONFIG)
#   default   production: manifest signature REQUIRED, device props read from
#             the U-Boot device tree (/proc/device-tree/chosen/nexrev). Needs
#             the release public key in NEXREV_RELEASE_PUBKEY.
#   debug     development boards: props editable in /etc/nexrev/props,
#             signature optional, key read from a file. Also installs the fake
#             step handlers, a sample config and health check so the updater
#             can be exercised without hardware. NEVER ship a debug build.
#
#     PACKAGECONFIG:append:pn-nexrev-update = " debug"        # local.conf, dev builds
#     NEXREV_RELEASE_PUBKEY = "/path/to/release.pub"          # production builds
SUMMARY = "Nexus V2 firmware update agent"
DESCRIPTION = "Polls a signed manifest, downloads releases and updates the nRF91 \
app/modem, nRF52 coprocessor and rootfs via step handlers, with health check, \
commit and automatic rollback."

LICENSE = "CLOSED"

# State lives on the /data partition, which only the Nexus machines mount
# (base-files/nexrev/fstab).
COMPATIBLE_MACHINE = "nexrev"

SRC_URI = "file://nexrev-update/"
# Debug builds: development config (test FOTA server URL, dev board props,
# dev manifest public key). /etc is on the rootfs, so this is what a board
# has after an A/B switch into a new image.
SRC_URI += "${@bb.utils.contains('PACKAGECONFIG', 'debug', 'file://dev/', '', d)}"

S = "${UNPACKDIR}/nexrev-update"

inherit cmake systemd pkgconfig

DEPENDS = "curl openssl"
# libsystemd: structured journal fields for handler output (NEXREV_RELEASE,
# NEXREV_COMPONENT, NEXREV_STEP, NEXREV_ATTEMPT). Without it the output is
# plain text lines in the journal. sd_notify needs no library.
DEPENDS += "${@bb.utils.filter('DISTRO_FEATURES', 'systemd', d)}"
EXTRA_OECMAKE += "${@bb.utils.contains('DISTRO_FEATURES', 'systemd', '-DNEXREV_WITH_LIBSYSTEMD=ON', '-DNEXREV_WITH_LIBSYSTEMD=OFF', d)}"
# libcurl / libcrypto runtime deps come from shlibs. ca-certificates is needed
# for https manifest/artifact downloads (config "ca_bundle" is empty by default).
RDEPENDS:${PN} += "ca-certificates"
# nx_fw_a55 handler: installs the rootfs through nx-fw-update, writes the
# U-Boot environment (fw_printenv/fw_setenv) under its lock (flock).
RDEPENDS:${PN} += "nx-fw-update libubootenv-bin util-linux-flock"

PACKAGECONFIG ??= ""
PACKAGECONFIG[debug] = "-DNEXREV_DEBUG_BUILD=ON,-DNEXREV_DEBUG_BUILD=OFF"

# Persistent state, logs and downloads. Must be on the data partition, not
# the rootfs, so it survives a rootfs A/B switch and a rollback.
NEXREV_STATE_DIR ?= "/data/nexrev"

# Release public key(s), semicolon separated Ed25519 PEM files, compiled into
# the binary. Required unless the 'debug' PACKAGECONFIG is enabled.
NEXREV_RELEASE_PUBKEY ?= ""

EXTRA_OECMAKE += "-DNEXREV_STATE_DIR=${NEXREV_STATE_DIR}"
EXTRA_OECMAKE += "${@bb.utils.contains('PACKAGECONFIG', 'debug', '', '-DNEXREV_MANIFEST_PUBKEYS=' + d.getVar('NEXREV_RELEASE_PUBKEY'), d)}"
# Rebuild when the key file contents change, not just its path.
do_configure[file-checksums] += "${@' '.join(k + ':True' for k in (d.getVar('NEXREV_RELEASE_PUBKEY') or '').split(';') if k)}"

python () {
    if not bb.utils.contains('PACKAGECONFIG', 'debug', True, False, d) and not d.getVar('NEXREV_RELEASE_PUBKEY'):
        # Skip rather than bb.fatal so a missing key only fails builds that
        # actually need this recipe, with this message.
        raise bb.parse.SkipRecipe("a production build needs NEXREV_RELEASE_PUBKEY "
            "(path to the release public key PEM); for a development image add "
            "PACKAGECONFIG:append:pn-nexrev-update = \" debug\" to local.conf")
}

do_install:append() {
    # The unit orders the boot check after the state directory's mount.
    sed -i 's#^RequiresMountsFor=.*#RequiresMountsFor=${NEXREV_STATE_DIR}#' \
        ${D}${systemd_system_unitdir}/nexrev-boot-check.service

    # Real step handlers (all builds). nx_fw_a55: the A55 rootfs (A/B slots)
    # through nx-fw-update; manifest "stepHandler": "nx_fw_a55",
    # "rebootRequired": true. One script, step_handlers/nx_fw_a55/handler.sh
    # (contract v2: capabilities, check, progress -- docs/HANDLERS.md).
    # step_handlers/nx_fw_nrf91/handler.sh is NOT installed: it is the source
    # of the script the server delivers (fota/current/step_handlers/nx_fw_nrf91/).
    # step_handlers/nx_fw_m33/handler.sh likewise (fota/current/step_handlers/nx_fw_m33/):
    # the Cortex-M33 firmware, manifest component "m33_fw".
    install -d ${D}${libdir}/nexrev/step_handlers/nx_fw_a55
    install -m 0755 ${S}/step_handlers/nx_fw_a55/*.sh ${D}${libdir}/nexrev/step_handlers/nx_fw_a55/

    # Debug builds also get the fake handlers + sample config, to try the
    # updater on a development board before the real handlers exist.
    if ${@bb.utils.contains('PACKAGECONFIG', 'debug', 'true', 'false', d)}; then
        install -d ${D}${sysconfdir}/nexrev
        install -m 0644 ${UNPACKDIR}/dev/nexrev_update.json ${D}${sysconfdir}/nexrev/nexrev_update.json
        install -m 0644 ${UNPACKDIR}/dev/manifest_pubkey.pem ${D}${sysconfdir}/nexrev/manifest_pubkey.pem
        install -d ${D}${sysconfdir}/nexrev/props
        install -m 0644 ${UNPACKDIR}/dev/props/* ${D}${sysconfdir}/nexrev/props/
        install -m 0755 ${S}/examples/health_check.sh ${D}${sysconfdir}/nexrev/health_check
        install -d ${D}${libdir}/nexrev/step_handlers
        cp -R --no-preserve=ownership ${S}/examples/step_handlers/. ${D}${libdir}/nexrev/step_handlers/
    fi
}

SYSTEMD_SERVICE:${PN} = "nexrev-boot-check.service nexrev-update.service"
SYSTEMD_AUTO_ENABLE:${PN} = "enable"

FILES:${PN} += "${libdir}/nexrev ${sysconfdir}/nexrev"
CONFFILES:${PN} += "${sysconfdir}/default/nexrev-update \
    ${@bb.utils.contains('PACKAGECONFIG', 'debug', '${sysconfdir}/nexrev/nexrev_update.json ${sysconfdir}/nexrev/health_check ${sysconfdir}/nexrev/manifest_pubkey.pem', '', d)}"
