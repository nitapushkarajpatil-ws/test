*** Settings ***
Documentation       The demo's release flow end to end (runbook scenes 1, 4, 5): releases are
...                 published to the update server from the build machine and installed on the
...                 board. Changes the LIVE manifest that every device on the channel follows,
...                 and the M33 firmware on the board. Needs the manifests from
...                 demo/demo.sh --prepare-manifests. Run only with --include publish.
Resource            ../../resources/target.resource
Suite Setup         Release Flow Setup
Suite Teardown      Target Suite Teardown
Test Tags           target    publish    slow    modifies-device    modifies-server


*** Keywords ***
Release Flow Setup
    Target Suite Setup Saving Controls
    Host Should Be Reachable
    ${missing}=    Run On Host
    ...    cd ~/${REPO}/fota/current && for i in ${M0} ${M1} ${M2}; do [ -f manifest_$i.json ] || echo $i; done
    Should Be Empty    ${missing}    manifests missing on the build machine (demo/demo.sh --prepare-manifests)
    Put Device On Baseline Release
    Set Poll Interval    ${POLL_DEMO}


*** Test Cases ***
Same Release Is No Action
    [Documentation]    Scene 1: the board is on M0; checking again changes nothing.
    Check Now And Expect Manifest    ${M0}    ${M0_SEQ}
    Wait For Update Log Line    \\[a55_rootfs\\] skipped: already at ${A55_M0}    30
    Wait For Update Log Line    \\[nrf91_app\\] skipped: hw_model mismatch    30
    Wait For Update Log Line    \\[m33_fw\\] skipped: already at    30
    Wait For Update Log Line    manifest seq ${M0_SEQ} = installed seq ${M0_SEQ}: no action    30

Single Component Update Without Reboot
    [Documentation]    Scene 4: M1 changes only the M33 (and disables the nRF91).
    Publish And Wait    ${M1}    ${M1_SEQ}
    Check Now And Expect Manifest    ${M1}    ${M1_SEQ}
    Wait For Update Log Line    \\[a55_rootfs\\] skipped: already at ${A55_M0}    30
    Wait For Update Log Line    \\[nrf91_app\\] skipped: disabled in the manifest    30
    Wait For Update Log Line    \\[m33_fw\\] selected: .* → ${M33_M1}    30
    Wait For Update Log Line    \\[OTA-STATE\\] DOWNLOADED    120
    Wait For Update Log Line    \\[OTA-STATE\\] INSTALL(ING|ED)    120
    Wait For Update Log Line    \\[OTA-STATE\\] COMMITTED    300
    Update Log Should Not Show    \\[OTA-STATE\\] REBOOT_PENDING    1
    Versions Should Show    ${M1} \\(seq ${M1_SEQ}\\)    m33_fw +${M33_M1}

Component For Another Hardware Model Is Skipped
    [Documentation]    Scene 5: M2's M33 targets only the Comms card.
    Publish And Wait    ${M2}    ${M2_SEQ}
    Check Now And Expect Manifest    ${M2}    ${M2_SEQ}
    Wait For Update Log Line    \\[m33_fw\\] skipped: hw_model mismatch \\(device=${TRI_MODEL}    30
    Update Log Should Not Show    \\[OTA-STATE\\] DOWNLOADED|selected:    15
    Versions Should Show    ${M1} \\(seq ${M1_SEQ}\\)

Hardware Model Change Makes The Component Apply
    [Documentation]    Scene 5: as a Comms card, M2's M33 applies; the Tri-card A55 doesn't.
    Mark Update Log
    Set Device Prop    hw_model    ${COMMS_MODEL}
    Request Check Now
    Wait For Update Log Line    \\[m33_fw\\] selected: .* → ${M33_M2}    90
    Wait For Update Log Line    \\[a55_rootfs\\] skipped: hw_model mismatch \\(device=${COMMS_MODEL}    30
    Wait For Update Log Line    \\[OTA-STATE\\] COMMITTED    300
    Versions Should Show    ${M2} \\(seq ${M2_SEQ}\\)    m33_fw +${M33_M2}
    [Teardown]    Set Device Prop    hw_model    ${TRI_MODEL}
