*** Settings ***
Documentation       The updater as a service (--daemon) polling a local test server: the
...                 runtime controls in the state dir (poll_interval, check_now, device props)
...                 and recovery from server faults.
Resource            ../../resources/sim.resource
Suite Setup         Start Test Server For Suite
Suite Teardown      Sim Suite Teardown
Test Teardown       Stop Service If Running
Test Tags           sim    service


*** Test Cases ***
New Release In The Channel Is Installed And Committed
    Fresh Service Device
    Publish Release    1    ${APP1}    ${MODEM1}    ${COPROC1}
    Start Service
    Wait Until Last Result Is    committed
    Device Should Run The New MCU Versions
    Sleep    3s    a few more checks
    ${rc}=    Stop Service
    Should Be Equal As Integers    ${rc}    0
    ${n}=    Count In Service Output    new manifest at
    Should Be Equal As Integers    ${n}    1    acted on the manifest once
    Server Log Should Contain    GET /channel/manifest.json - -> 304

Lower Sequence In The Channel Is Refused
    Fresh Service Device
    Publish Release    5    ${APP1}    ${MODEM1}    ${COPROC1}
    Start Service
    Wait Until Last Result Is    committed
    Publish Release    4    ${APP0}    ${MODEM0}    ${COPROC0}
    Wait Until Service Output Contains    MANIFEST REFUSED
    Stop Service
    Device Should Run The New MCU Versions

Poll Interval Is Validated And Applied At Once
    [Tags]    poll-interval
    Fresh Service Device
    Publish Release    10    ${APP0}    ${MODEM0}    ${COPROC0}
    Start Service
    Wait Until Service Output Contains    Manifest fetched: nexrev-fleet-test-10
    Set Poll Interval    abc
    Wait Until Service Output Contains    poll_interval 'abc' rejected (allowed 10..900 or -1): keeping 1 s    10
    Set Poll Interval    5
    Wait Until Service Output Contains    poll_interval '5' rejected (allowed 10..900 or -1): keeping 1 s    10
    Set Poll Interval    900
    Wait Until Service Output Matches    poll interval changed .* → 900 s    10
    Set Poll Interval    2000
    Wait Until Service Output Contains    poll_interval '2000' rejected (allowed 10..900 or -1): keeping 900 s    10

Pause Stops Checks And Check Now Checks Once While Paused
    [Tags]    poll-interval    check-now
    Fresh Service Device
    Publish Release    20    ${APP0}    ${MODEM0}    ${COPROC0}
    Set Poll Interval    -1
    Start Service
    Wait Until Service Output Contains    updates paused (poll_interval -1): no manifest checks until it changes    5
    Publish Release    21    ${APP1}    ${MODEM1}    ${COPROC1}
    Sleep    3s
    Service Output Should Not Contain    Manifest fetched
    Request Check Now
    Wait Until Service Output Contains    check_now: checking the manifest now    5
    Wait Until Last Result Is    committed
    State File Should Not Exist    check_now
    Service Output Should Not Contain    updates resumed

Resume After Pause Checks Right Away
    [Tags]    poll-interval
    Fresh Service Device
    Publish Release    30    ${APP0}    ${MODEM0}    ${COPROC0}
    Set Poll Interval    -1
    Start Service
    Wait Until Service Output Contains    updates paused    5
    Set Poll Interval    0
    Wait Until Service Output Contains
    ...    poll_interval '0' rejected (allowed 10..900 or -1): keeping updates paused    5
    Set Poll Interval    30
    Wait Until Service Output Contains    updates resumed: poll interval 30 s, checking now    5
    Wait Until Service Output Contains    Manifest fetched: nexrev-fleet-test-30    10
    Run Updater    --status
    Output Should Contain    last release seen

Changed Device Prop Makes The Same Manifest Be Evaluated Again
    [Tags]    props
    Fresh Service Device
    Publish Release    40    ${APP0}    ${MODEM0}    ${COPROC1}
    Set Device Prop    has_coprocessor    false
    Start Service
    Wait Until Service Output Contains    [nrf52_coproc] skipped: has_coprocessor mismatch    10
    Sleep    2s
    Set Device Prop    has_coprocessor    true
    Wait Until Last Result Is    committed
    Stop Service
    Output Should Contain
    ...    device props changed: has_coprocessor=false, hw_model=nexrev_tri_card_full, hw_rev=2 → has_coprocessor=true
    Recorded Version Should Be    nrf52_coproc    ${COPROC1}

Failing Release Is Rolled Back Once And Not Retried Until Retry
    [Tags]    retry
    Fresh Service Device
    Publish Release    50    ${APP1}    ${MODEM1}    ${COPROC1}
    Set Updater Environment    NEXREV_FAKE_HEALTH_FAIL=1
    Start Service
    Wait Until Last Result Is    rolled_back
    Sleep    4s    several more checks
    ${n}=    Count In Service Output    ROLLING BACK
    Should Be Equal As Integers    ${n}    1
    Device Should Be Unchanged
    Run Updater    --status
    Output Should Contain    FAILED nexrev-fleet-test-50
    ${files}=    Downloaded Files
    Should Not Be Empty    ${files}    verified downloads are kept after a RELEASE_FATAL rollback
    Run Updater    --retry
    Exit Code Should Be    0
    Wait Until Keyword Succeeds    30s    0.5s    Rolled Back Twice
    ${n}=    Count In Service Output    artifact cached, SHA ok
    Should Be True    ${n} >= 1    the retry reused the kept downloads instead of fetching them again

Rootfs Release Reboots Then Commits After The Boot Check
    [Tags]    rootfs    reboot
    ${marker}=    Workspace Path    rebooted
    Fresh Service Device    reboot_command=touch ${marker}
    Publish Release    60    ${APP1}    ${MODEM1}    ${COPROC1}    ${A551}
    Start Service
    Wait Until Workspace File Exists    rebooted
    Phase Should Be    AWAITING_REBOOT
    Stop Service
    Simulate Reboot    ok
    Run Updater    --boot-check
    Phase Should Be    AWAITING_COMMIT
    Start Service
    Wait Until Last Result Is    committed
    Device Should Run    ${APP1}    ${MODEM1}    ${COPROC1}    ${A551}

Reboot Policy Never Waits For A Manual Reboot
    [Tags]    rootfs    reboot
    ${marker}=    Workspace Path    rebooted-never
    Fresh Service Device    reboot_command=touch ${marker}    reboot_policy=never
    Publish Release    61    ${APP1}    ${MODEM1}    ${COPROC1}    ${A551}
    Start Service
    Wait Until Service Output Contains    waiting for a manual reboot
    Sleep    2s
    Stop Service
    File Should Not Exist    ${marker}
    Phase Should Be    AWAITING_REBOOT

Manifest Server Errors Back Off Then Update
    [Tags]    resilience
    Fresh Service Device
    Publish Release    70    ${APP1}    ${MODEM1}    ${COPROC1}
    Set Server Faults    {"/channel/manifest.json": {"status": 503, "times": 3}}
    Start Service
    Wait Until Last Result Is    committed    40
    Stop Service
    Output Should Contain    TRANSIENT failure #3 fetching the manifest: HTTP_503
    Output Should Not Contain    FAILED

Stalled Download Is Resumed With A Range Request
    [Tags]    resilience
    Fresh Service Device    download_stall_timeout_s=2
    Publish Release    71    ${APP1}    ${MODEM1}    ${COPROC1}
    Set Server Faults
    ...    {"/releases/71/ble-coproc-${COPROC1}.bin": {"stall_after": 1000, "stall_s": 20, "times": 1}}
    Start Service
    Wait Until Last Result Is    committed    40
    Stop Service
    Server Log Should Contain    GET /releases/71/ble-coproc-${COPROC1}.bin bytes=1000- -> 206
    Output Should Contain    DOWNLOAD_STALLED


*** Keywords ***
Rolled Back Twice
    ${n}=    Count In Service Output    ROLLING BACK
    Should Be Equal As Integers    ${n}    2
