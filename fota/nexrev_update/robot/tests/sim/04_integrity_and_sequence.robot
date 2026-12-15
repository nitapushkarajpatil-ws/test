*** Settings ***
Documentation       Manifest signature, firmware sha256/size pinning, kept downloads, and the
...                 release sequence (no replay or downgrade; allowed by a debug setting).
Resource            ../../resources/sim.resource
Suite Setup         Sim Suite Setup
Suite Teardown      Sim Suite Teardown
Test Setup          Fresh Device With MCU Release
Test Tags           sim    security


*** Test Cases ***
Tampered Manifest Is Refused And Nothing Is Touched
    Tamper With Release Manifest
    Update Should Fail With    SIGNATURE INVALID
    Phase Should Be    IDLE
    Device Should Be Unchanged

Image Not Matching Its Pinned Size Is Refused Before Anything Is Touched
    Corrupt Release File    nrf52_coproc
    Update Should Fail With    size mismatch
    Phase Should Be    IDLE
    Device Should Be Unchanged

Corrupted Kept Download Is Downloaded Again
    Put Corrupted Copy In Download Cache    nrf91_app
    Put Copy In Download Cache    nrf91_modem
    Run Update From Release
    Exit Code Should Be    0
    Output Should Contain    [OTA-STEP] nrf91_app | verify | FAILED SHA256 MISMATCH: downloading again
    Output Should Contain    artifact cached, SHA ok — skipping download: mfw_nrf9160_${MODEM1}.zip
    Device Should Run The New MCU Versions

Lower Sequence Is Refused
    Make Release    ${APP1}    ${MODEM1}    ${COPROC1}    sequence=5
    Run Update From Release
    Run Updater    --commit
    Recorded Release Should Be    nexrev-fleet-test-5
    Make Release    ${APP0}    ${MODEM0}    ${COPROC0}    sequence=3
    Update Should Fail With    SEQUENCE_REPLAY

Lower Sequence Is Accepted With Allow Manifest Replay
    [Documentation]    Debug builds only: the demo uses it to re-apply an older release.
    Make Release    ${APP1}    ${MODEM1}    ${COPROC1}    sequence=5
    Run Update From Release
    Run Updater    --commit
    Write Config    allow_manifest_replay=true
    Make Release    ${APP0}    ${MODEM0}    ${COPROC0}    sequence=3
    Run Update From Release
    Exit Code Should Be    0
    Output Should Contain    sequence 3 < highest 5: accepted ("allow_manifest_replay", debug build)
    Output Should Contain    OTA: nexrev-fleet-test-5 → nexrev-fleet-test-3
    Run Updater    --commit
    Device Should Be Unchanged
