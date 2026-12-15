*** Settings ***
Documentation       The abort flag, the debug hold after download, and how step handler exit
...                 codes are classified (retried, fatal).
Resource            ../../resources/sim.resource
Suite Setup         Sim Suite Setup
Suite Teardown      Sim Suite Teardown
Test Setup          Fresh Device With MCU Release
Test Teardown       Wait For Background Actions
Test Tags           sim    abort


*** Test Cases ***
Abort Flag Set Before The Update Aborts In Pre-Flight
    Request Abort
    Update Should Fail With    OTA ABORTED by user
    Output Should Contain    result  : ABORTED
    Device Should Be Unchanged
    State File Should Not Exist    abort

Abort During An Install Finishes That Step Then Undoes Everything
    Inject Handler Fault    fake_modem_full    SLOW.install.nrf91_modem    3 1
    Request Abort When Step Starts    fake_modem_full    install    nrf91_modem
    Run Update From Release
    Exit Code Should Be    1
    Output Should Contain    [OTA-STEP] nrf91_modem | install | OK    result  : ABORTED
    Output Should Not Contain    [OTA-STEP] nrf52_coproc | install
    Last Result Should Be    aborted
    Device Should Be Unchanged
    Recorded Version Should Be    nrf91_modem    ${MODEM0}
    State File Should Not Exist    abort
    Run Updater    --status
    Output Should Contain    ABORTED_BY_USER

Abort After The Components Were Applied Rolls Back
    Inject Handler Fault    fake_mcuboot    SLOW.apply.nrf52_coproc    3 1
    Request Abort When Step Starts    fake_mcuboot    apply    nrf52_coproc
    Run Update From Release
    Exit Code Should Be    1
    Output Should Contain    [OTA-STEP] nrf52_coproc | apply | OK    reflashing the backup (${MODEM0})
    Output Should Contain    result  : ABORTED
    Device Should Be Unchanged

Hold After Download Reports The OTA States
    [Tags]    hold
    Write Config    hold_after_download_s=2
    Run Update From Release
    Exit Code Should Be    0
    Output Should Contain
    ...    [OTA-STATE] DOWNLOADED: all files verified and kept -- installing in 2 s (hold_after_download_s)
    ...    [OTA-STATE] INSTALLING: nexrev-fleet-test-1, sequence 1
    ...    [OTA-STATE] INSTALLED: every component applied and running the new version
    Run Updater    --commit
    Output Should Contain    [OTA-STATE] COMMITTED: nexrev-fleet-test-1, sequence 1

Abort During The Hold Installs Nothing
    [Tags]    hold
    Write Config    hold_after_download_s=6
    Request Abort After    2
    Run Update From Release
    Exit Code Should Be    1
    Output Should Contain    result  : ABORTED
    Output Should Not Contain    | install
    Device Should Be Unchanged

Temporary Failure Exit 75 Is Retried In Place
    [Tags]    retry
    Inject Handler Fault    fake_mcuboot    EXIT.install.nrf52_coproc    75 2
    Run Update From Release
    Exit Code Should Be    0
    Phase Should Be    AWAITING_COMMIT
    Output Should Match    nrf52_coproc install: attempt 2/4 after [0-9]*s: HANDLER_TEMPFAIL
    Output Should Contain    nrf52_coproc install: attempt 3/4 after
    ${runs}=    Handler Step Count    fake_mcuboot    install    nrf52_coproc
    Should Be Equal As Integers    ${runs}    3
    Run Updater    --rollback

Unknown Exit Code Is Fatal For The Release And Not Retried
    [Tags]    retry
    Inject Handler Fault    fake_mcuboot    EXIT.install.nrf52_coproc    42
    Update Should Fail With    RELEASE_FATAL UNCLASSIFIED
    ${runs}=    Handler Step Count    fake_mcuboot    install    nrf52_coproc
    Should Be Equal As Integers    ${runs}    1
    ${last}=    Get Last Update
    Should Be Equal    ${last}[failure][class] ${last}[failure][code]    RELEASE_FATAL UNCLASSIFIED
    Staged Images Should Be Gone
    Run Updater    --status
    Output Should Match    FAILED nexrev-fleet-test-1 .*\\[UNCLASSIFIED\\]
