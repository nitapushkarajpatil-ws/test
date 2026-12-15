*** Settings ***
Documentation       Runtime controls in /data/nexrev on the board: poll_interval (validated,
...                 applied live, -1 pauses), check_now, and the device props. The service
...                 runs on; nothing is installed unless the live manifest has something for
...                 this device. poll_interval and the props are put back afterwards.
Resource            ../../resources/target.resource
Suite Setup         Target Suite Setup Saving Controls
Suite Teardown      Target Suite Teardown
Test Tags           target    runtime-controls    modifies-settings


*** Test Cases ***
Valid Poll Interval Is Applied Live
    Set Poll Interval    60
    Mark Update Log
    Set Poll Interval    ${POLL_DEMO}
    Wait For Update Log Line    poll interval changed .* → ${POLL_DEMO} s, next check in ${POLL_DEMO} s    15
    ${out}=    Updater Status
    Should Contain    ${out}    poll interval ${POLL_DEMO} s (${NX}/poll_interval)

Out Of Range Poll Interval Is Rejected And The Interval Kept
    Set Poll Interval    ${POLL_DEMO}
    Mark Update Log
    Set Poll Interval    1
    Wait For Update Log Line
    ...    poll_interval '1' rejected \\(allowed 10\\.\\.900 or -1\\): keeping ${POLL_DEMO} s    15
    ${out}=    Updater Status
    Should Contain    ${out}    INVALID (10..900 or -1)
    [Teardown]    Set Poll Interval    ${POLL_DEMO}

Non Numeric Poll Interval Is Rejected
    Mark Update Log
    Set Poll Interval    abc
    Wait For Update Log Line    poll_interval 'abc' rejected    15
    [Teardown]    Set Poll Interval    ${POLL_DEMO}

Minus One Pauses Manifest Checks
    Set Poll Interval    10
    Mark Update Log
    Set Poll Interval    -1
    Wait For Update Log Line    updates paused \\(poll_interval -1\\): no manifest checks until it changes    15
    Update Log Should Not Show    Manifest fetched    25
    ${out}=    Updater Status
    Should Contain    ${out}    checks: PAUSED (poll_interval -1)

Check Now Checks Once While Paused
    Set Poll Interval    -1
    ${id}=    Get Live Release Id
    Mark Update Log
    Request Check Now
    Wait For Update Log Line    check_now: checking the manifest now    15
    Wait For Update Log Line    Manifest fetched: ${id}    90
    ${left}=    Run On Target    test -e ${NX}/check_now && echo left || echo removed
    Should Be Equal    ${left}    removed    check_now is deleted once picked up
    Update Log Should Not Show    updates resumed    5

Resume Checks Right Away
    Set Poll Interval    -1
    Mark Update Log
    Set Poll Interval    ${POLL_DEMO}
    Wait For Update Log Line    updates resumed: poll interval ${POLL_DEMO} s, checking now    15
    Wait For Update Log Line    Manifest fetched:    90

Changed Device Prop Makes The Manifest Be Evaluated Again
    [Documentation]    A probe prop that no manifest targets: re-evaluation without any
    ...                change to what applies to this device.
    [Tags]    props
    Mark Update Log
    Set Device Prop    robot_probe    1
    Wait For Update Log Line    device props changed: (?!.*robot_probe.*→).*→ .*robot_probe=1    90
    Mark Update Log
    Remove Device Prop    robot_probe
    Wait For Update Log Line    device props changed: .*robot_probe=1[^→]* → (?!.*robot_probe).*-- the manifest is evaluated again    90
