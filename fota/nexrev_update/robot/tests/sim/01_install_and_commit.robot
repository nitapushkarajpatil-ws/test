*** Settings ***
Documentation       One-shot updates of the MCUs: staging, activation, commit (manual or by
...                 the health check), and the log lines that report them.
Resource            ../../resources/sim.resource
Suite Setup         Sim Suite Setup
Suite Teardown      Sim Suite Teardown
Test Tags           sim    install


*** Test Cases ***
Manual Mode Updates All Three MCUs Then Commit
    Fresh Device With MCU Release
    Run Update From Release
    Exit Code Should Be    0
    Phase Should Be    AWAITING_COMMIT
    Device Should Run The New MCU Versions
    Run Updater    --commit
    Exit Code Should Be    0
    Phase Should Be    IDLE
    Last Result Should Be    committed
    Recorded Version Should Be    nrf91_modem    ${MODEM1}
    Recorded Release Should Be    nexrev-fleet-test-1
    Output Should Contain    ===== OTA SUMMARY =====    result  : COMMITTED
    Update Log Should Contain    [OTA-STEP] nrf91_modem | apply | OK
    Update Log Should Contain    OTA: nexrev-fleet-factory → nexrev-fleet-test-1
    Update Log Should Contain    [nrf91_modem] ${MODEM0} → ${MODEM1}

Same Release Again Is Nothing To Do
    Fresh Device With MCU Release
    Run Update From Release
    Run Updater    --commit
    Run Update From Release
    Exit Code Should Be    0
    Output Should Contain    Nothing to do

Passing Health Check Commits Automatically
    Fresh Device With MCU Release    health_check=True
    Run Update From Release
    Exit Code Should Be    0
    Phase Should Be    IDLE
    Device Should Run The New MCU Versions
    Last Result Should Be    committed

Failing Health Check Rolls Everything Back
    [Documentation]    The modem has no A/B slot: its handler reflashes its own backup.
    Fresh Device With MCU Release    health_check=True
    Set Updater Environment    NEXREV_FAKE_HEALTH_FAIL=1
    Update Should Fail With    reflashing the backup (${MODEM0})
    Device Should Be Unchanged
    Recorded Version Should Be    nrf91_modem    ${MODEM0}
    Output Should Contain    result  : ROLLED BACK

Install Failure On The Third Component Aborts Everything
    Fresh Device With MCU Release
    Inject Handler Fault    fake_mcuboot    FAIL.install.nrf52_coproc
    Run Update From Release
    Exit Code Should Be    1
    Phase Should Be    IDLE
    Device Should Be Unchanged
    Last Result Should Be    rolled_back
    Staged Images Should Be Gone

Apply Failure On The Modem Rolls Back The Applied Components
    Fresh Device With MCU Release
    Inject Handler Fault    fake_modem_full    FAIL.apply.nrf91_modem
    Update Should Fail With    rollback via fake_mcuboot
    Device Should Be Unchanged

MCU That Reverted Before Commit Makes Commit Roll Back
    Fresh Device With MCU Release
    Run Update From Release
    Simulate MCU Reset    fake_mcuboot    nrf91_app
    Run Updater    --commit
    Exit Code Should Be    1
    Device Should Be Unchanged
    Output Should Contain    did it reset and revert on its own

Only The Changed Component Runs Steps
    [Documentation]    The others are logged as "skipped: already at".
    Fresh Device
    Make Release    ${APP0}    ${MODEM0}    ${COPROC1}
    Run Update From Release
    Run Updater    --commit
    Update Log Should Contain    [nrf91_app] skipped: already at ${APP0}
    Update Log Should Contain    [nrf91_modem] skipped: already at ${MODEM0}
    Update Log Should Not Match    OTA-STEP\\] (nrf91_app|nrf91_modem)
    Output Should Match    nrf91_app +${APP0} *${APP0} *skipped    nrf52_coproc +${COPROC0} +${COPROC1} +updated
    Device Should Run    ${APP0}    ${MODEM0}    ${COPROC1}    ${A550}

OTA Summary Columns Stay Separated For Long Versions
    [Documentation]    KNOWN ISSUE: a version longer than the 14-character column runs into
    ...                the next one ("v2.2.7-9-gold0000v2.2.7-9-gold0000skipped").
    [Tags]    known-issue
    Fresh Device
    Make Release    ${APP0}    ${MODEM0}    ${COPROC1}
    Run Update From Release
    Run Updater    --commit
    Output Should Match    nrf91_app +${APP0} +${APP0} +skipped

Release With Nothing New Is Recorded With Its Sequence
    Fresh Device
    Make Release    ${APP0}    ${MODEM0}    ${COPROC0}    sequence=7
    Run Update From Release
    Exit Code Should Be    0
    Output Should Contain
    ...    Manifest fetched: nexrev-fleet-test-7, sequence 7 (previous: nexrev-fleet-factory, sequence unknown)
    ...    release nexrev-fleet-test-7 (seq 7) recorded: nothing to install
    Recorded Release Should Be    nexrev-fleet-test-7    sequence=7
    Run Update From Release
    Output Should Contain    manifest seq 7 = installed seq 7: no action
    Run Updater    --versions
    Output Should Contain    releaseId : nexrev-fleet-test-7 (seq 7)
    Output Should Match    a55_rootfs .*\\(not in release nexrev-fleet-test-7\\)
