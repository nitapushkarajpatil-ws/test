*** Settings ***
Documentation       Shared setup and keywords for the simulation suites (tests/sim).
...                 The updater runs on this machine against fake step handlers;
...                 see libraries/NexrevSim.py.
Library             Collections
Library             OperatingSystem
Library             ../libraries/NexrevSim.py


*** Variables ***
# Versions on the fake device before an update (0) and in the test releases (1).
${APP0}         v2.2.7-9-gold0000
${APP1}         v2.2.8-14-gabc1234
${MODEM0}       1.3.6
${MODEM1}       1.3.7
${COPROC0}      v1.3.0
${COPROC1}      v1.4.0
${A550}         2025.01.0
${A551}         2026.11.0


*** Keywords ***
Sim Suite Setup
    Create Workspace

Sim Suite Teardown
    Remove Workspace

Fresh Device
    [Documentation]    Factory versions, no update state, default config.
    ...                Extra config as key=value, e.g. ``hold_after_download_s=2``.
    [Arguments]    ${health_check}=False    &{config}
    Reset Device    ${APP0}    ${MODEM0}    ${COPROC0}    ${A550}
    Write Config    health_check=${health_check}    &{config}

Fresh Device With MCU Release
    [Documentation]    Fresh Device and a release that updates the three MCUs.
    [Arguments]    ${health_check}=False    &{config}
    Fresh Device    ${health_check}    &{config}
    Make Release    ${APP1}    ${MODEM1}    ${COPROC1}

Device Should Be Unchanged
    Device Should Run    ${APP0}    ${MODEM0}    ${COPROC0}    ${A550}

Device Should Run The New MCU Versions
    Device Should Run    ${APP1}    ${MODEM1}    ${COPROC1}    ${A550}

Update Should Fail With
    [Documentation]    Run the update from release/; it must exit 1 with TEXT in the output.
    [Arguments]    ${text}    @{args}
    Run Update From Release    @{args}
    Exit Code Should Be    1
    Output Should Contain    ${text}

Fresh Service Device
    [Documentation]    Fresh Device whose config points at the test server's channel.
    [Arguments]    ${health_check}=True    &{config}
    Fresh Device    ${health_check}    url=${CHANNEL}    &{config}
    Set Server Faults    {}

Start Test Server For Suite
    Sim Suite Setup
    ${url}=    Start Test Server
    VAR    ${CHANNEL}    ${url}    scope=SUITE

Stop Service If Running
    Run Keyword And Ignore Error    Stop Service
