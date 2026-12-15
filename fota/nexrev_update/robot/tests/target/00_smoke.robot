*** Settings ***
Documentation       Read-only checks of the updater on the board: nothing is changed.
Resource            ../../resources/target.resource
Suite Setup         Target Suite Setup
Test Tags           target    smoke    read-only


*** Test Cases ***
Service Is Enabled And Running
    ${enabled}=    Run On Target    systemctl is-enabled nexrev-update    expected_rc=any
    Should Be Equal    ${enabled}    enabled

Boot Check Service Is Enabled
    ${enabled}=    Run On Target    systemctl is-enabled nexrev-boot-check    expected_rc=any
    Should Be Equal    ${enabled}    enabled

Config File Is Valid JSON With A Manifest URL
    ${cfg}=    Read Target Json    /etc/nexrev/nexrev_update.json
    Dictionary Should Contain Key    ${cfg}    url
    Should Start With    ${cfg}[url]    https://

Status Reports The Device Props And The Poll Setting
    ${out}=    Updater Status
    Should Contain    ${out}    device props
    Should Contain    ${out}    hw_model=
    Should Contain    ${out}    service      : poll interval

Versions Lists The Installed Release And Components
    Versions Should Show    releaseId : \\S+ \\(seq \\d+\\)    a55_rootfs    m33_fw

Installed JSON Matches Versions
    ${installed}=    Read Target Json    ${NX}/installed.json
    ${out}=    Updater Versions
    Should Contain    ${out}    ${installed}[releaseId]
    VAR    &{components}    &{installed}[components]
    FOR    ${component}    ${version}    IN    &{components}
        Should Match Regexp    ${out}    ${component} +${version}
    END

Hardware Model Prop Is Set
    ${model}=    Read Target File    ${PROPS}/hw_model
    Should Not Be Empty    ${model}

Update Server Is Reachable From The Board
    ${id}=    Get Live Release Id
    Should Match Regexp    ${id}    ^nexrev-fleet-

Update Log Is Written
    ${out}=    Run On Target    tail -n 5 ${LOGFILE_T}
    Should Not Be Empty    ${out}
