*** Settings ***
Documentation       Hardware targeting: each component's compatibility list is compared with
...                 the device props (hw_model, hw_rev, has_coprocessor); "enabled": false
...                 turns a component off in a release.
Resource            ../../resources/sim.resource
Suite Setup         Sim Suite Setup
Suite Teardown      Sim Suite Teardown
Test Setup          Fresh Device With MCU Release
Test Tags           sim    compatibility


*** Test Cases ***
Mini Card Without Coprocessor Skips The Coprocessor
    Run Update From Release    --prop    hw_model=nexrev_tri_card_mini    --prop    hw_rev=1
    ...    --prop    has_coprocessor=false
    Exit Code Should Be    0
    Output Should Contain
    ...    [nrf52_coproc] skipped: hw_model mismatch (device=nexrev_tri_card_mini, release needs nexrev_tri_card_full)
    Run Updater    --commit
    Device Should Run    ${APP1}    ${MODEM1}    ${COPROC0}    ${A550}

Unknown Board Revision Gets No App Update
    Run Update From Release    --prop    hw_rev=3
    Output Should Contain    [nrf91_app] skipped: hw_rev mismatch (device=3, release needs 2)
    Run Updater    --rollback

No Compatible Component Rejects The Release
    Run Update From Release    --prop    hw_model=nexrev_tri_card_neg
    Exit Code Should Be    0
    Output Should Contain
    ...    skipped: hw_model mismatch (device=nexrev_tri_card_neg, release needs nexrev_tri_card_full or nexrev_tri_card_mini)
    ...    REJECTED: not compatible with this device
    ...    result  : REJECTED
    Device Should Be Unchanged
    Phase Should Be    IDLE
    ${files}=    Downloaded Files
    Should Be Empty    ${files}

One Incompatible Component Is Skipped With The Reason
    Run Update From Release    --prop    has_coprocessor=false
    Exit Code Should Be    0
    Output Should Contain    [nrf52_coproc] skipped: has_coprocessor mismatch (device=false, release needs true)
    Phase Should Be    AWAITING_COMMIT

Device Props Are Read From The Props Dir
    Set Device Prop    has_coprocessor    false
    Run Update From Release
    Output Should Contain    [nrf52_coproc] skipped: has_coprocessor mismatch (device=false, release needs true)

Disabled Component Is Skipped And Not Downloaded
    Set Release Field    nrf52_coproc    enabled    false
    Run Update From Release
    Exit Code Should Be    0
    Output Should Contain    [nrf52_coproc] skipped: disabled in the manifest
    ${files}=    Downloaded Files
    Should Not Contain Match    ${files}    ble-coproc*
    Run Updater    --commit
    Output Should Match    nrf52_coproc .*skipped \\(disabled in manifest\\)
    Device Should Run    ${APP1}    ${MODEM1}    ${COPROC0}    ${A550}

Invalid Enabled Value Is Refused
    Set Release Field    nrf52_coproc    enabled    "no"
    Update Should Fail With    "enabled" must be true or false

Versions Shows Why A Component Does Not Apply
    Make Release    ${APP0}    ${MODEM0}    ${COPROC0}    sequence=7
    Run Update From Release
    Run Updater    --versions    --prop    has_coprocessor=false
    Output Should Match
    ...    nrf52_coproc .*\\(not in this release for this device: has_coprocessor mismatch \\(device=false, release needs true\\)\\)
