*** Settings ***
Documentation       A55 rootfs (A/B slots, rebootRequired) and power loss: reboot into the new
...                 slot, boot check, health check, rollback, and recovery after a crash.
Resource            ../../resources/sim.resource
Suite Setup         Sim Suite Setup
Suite Teardown      Sim Suite Teardown
Test Tags           sim    rootfs    reboot


*** Keywords ***
Fresh Device With Rootfs Release
    [Documentation]    With the health check configured: it runs after the reboot.
    Fresh Device    health_check=True
    Make Release    ${APP1}    ${MODEM1}    ${COPROC1}    ${A551}


*** Test Cases ***
Rootfs Update Reboots Into The New Slot Then Commits
    Fresh Device With Rootfs Release
    Run Update From Release
    Exit Code Should Be    0
    Phase Should Be    AWAITING_REBOOT
    Output Should Contain    REBOOT REQUIRED
    ${rootfs}=    Running Version    a55_rootfs
    Should Be Equal    ${rootfs}    ${A550}    rootfs changes only at the reboot
    Simulate Reboot    ok
    Run Updater    --boot-check
    Exit Code Should Be    0
    Phase Should Be    AWAITING_COMMIT
    Run Updater    --health-check
    Exit Code Should Be    0
    Phase Should Be    IDLE
    Device Should Run    ${APP1}    ${MODEM1}    ${COPROC1}    ${A551}

Reboot Pending And Rollback Are Reported As OTA States
    Fresh Device With Rootfs Release
    Run Update From Release
    Output Should Contain    [OTA-STATE] REBOOT_PENDING: one reboot for every rebootRequired component
    Run Updater    --rollback
    Output Should Contain    [OTA-STATE] ROLLING_BACK    [OTA-STATE] ROLLED_BACK

New Rootfs That Does Not Boot Makes The Boot Check Roll Back
    Fresh Device With Rootfs Release
    Run Update From Release
    Simulate Reboot    fail
    Run Updater    --boot-check
    Exit Code Should Be    1
    Phase Should Be    IDLE
    Device Should Be Unchanged
    Output Should Contain    did not boot

Health Check Failing After The Reboot Switches The Slot Back
    Fresh Device With Rootfs Release
    Run Update From Release
    Simulate Reboot    ok
    Run Updater    --boot-check
    Set Updater Environment    NEXREV_FAKE_HEALTH_FAIL=1
    Run Updater    --health-check
    Exit Code Should Be    1
    Output Should Contain    REBOOT REQUIRED to return to the previous rootfs
    Simulate Reboot    ok
    Device Should Be Unchanged

Power Loss While Activating Is Undone By The Boot Check
    Fresh Device With MCU Release
    Inject Handler Fault    fake_mcuboot    CRASH.apply.nrf52_coproc
    Run Update From Release
    Phase Should Be    ACTIVATING
    Run Updater    --boot-check
    Exit Code Should Be    1
    Phase Should Be    IDLE
    Device Should Be Unchanged

Power Loss While Committing Is Finished By The Boot Check
    Fresh Device With MCU Release
    Run Update From Release
    Inject Handler Fault    fake_modem_full    CRASH.commit.nrf91_modem
    Run Updater    --commit
    Phase Should Be    COMMITTING
    Run Updater    --boot-check
    Exit Code Should Be    0
    Phase Should Be    IDLE
    Last Result Should Be    committed
