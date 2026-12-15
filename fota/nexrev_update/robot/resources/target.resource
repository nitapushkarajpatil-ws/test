*** Settings ***
Documentation       Shared setup and keywords for the board suites (tests/target).
...                 Board, build machine and releases come from demo/demo.conf
...                 (variables/target_vars.py); see libraries/NexrevTarget.py.
Variables           ../variables/target_vars.py
Library             Collections
Library             String
Library             ../libraries/NexrevTarget.py


*** Keywords ***
Target Suite Setup
    [Documentation]    The board answers, the service runs, and no update is in progress.
    Target Should Be Reachable
    ${state}=    Run On Target    systemctl is-active nexrev-update    expected_rc=any
    Should Be Equal    ${state}    active    the nexrev-update service is not running
    Updater Should Be Idle

Target Suite Setup Saving Controls
    [Documentation]    Target Suite Setup, and remember poll_interval and the device props;
    ...                Target Suite Teardown puts them back.
    Target Suite Setup
    Save Runtime Controls

Target Suite Teardown
    Restore Runtime Controls

Updater Status
    ${out}=    Run On Target    nexrev_update --status
    RETURN    ${out}

Updater Versions
    ${out}=    Run On Target    nexrev_update --versions
    RETURN    ${out}

Check Now And Expect Manifest
    [Documentation]    check_now; the service must pick it up and fetch RELEASE_ID.
    [Arguments]    ${release_id}    ${sequence}
    Mark Update Log
    Request Check Now
    Wait For Update Log Line    check_now: checking the manifest now    15
    Wait For Update Log Line    Manifest fetched: ${release_id}, sequence ${sequence}    90

Versions Should Show
    [Documentation]    ``nexrev_update --versions`` output must match each regular expression.
    [Arguments]    @{patterns}
    ${out}=    Updater Versions
    FOR    ${p}    IN    @{patterns}
        Should Match Regexp    ${out}    ${p}
    END

Publish And Wait
    [Documentation]    Make RELEASE_ID live on the update server and wait until the board sees it.
    [Arguments]    ${release_id}    ${sequence}    ${a55_version}=${EMPTY}
    Updater Should Be Idle
    Publish Release    ${release_id}    ${sequence}    ${a55_version}
    Wait Until Server Serves    ${release_id}    ${CDN_WAIT_S}

Put Device On Baseline Release
    [Documentation]    As demo.sh --reset: the baseline release M0 live and installed
    ...                (re-applied with allow_manifest_replay if the board is past it).
    Set Device Prop    hw_model    ${TRI_MODEL}
    Remove Target File    ${NX}/poll_interval
    Publish And Wait    ${M0}    ${M0_SEQ}
    ${out}=    Updater Versions
    IF    "${M0} (seq ${M0_SEQ})" not in $out
        Check Now And Expect Manifest    ${M0}    ${M0_SEQ}
        Wait For Update Log Line    \\[OTA-STATE\\] COMMITTED|${M0} .*recorded: nothing to install    600
    END
    Versions Should Show    ${M0} \\(seq ${M0_SEQ}\\)    a55_rootfs +${A55_M0}    m33_fw +${M33_M0}
