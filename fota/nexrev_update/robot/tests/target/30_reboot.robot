*** Settings ***
Documentation       Settings survive a reboot of the board: they live on the /data partition.
...                 Reboots the board. Run only with --include reboot.
Resource            ../../resources/target.resource
Suite Setup         Target Suite Setup Saving Controls
Suite Teardown      Target Suite Teardown
Test Tags           target    reboot    modifies-settings


*** Test Cases ***
Pause Survives A Reboot
    Set Poll Interval    -1
    Mark Update Log
    Reboot Target And Wait
    Wait For Update Log Line    updates paused \\(poll_interval -1\\): no manifest checks until it changes    120
    Update Log Should Not Show    Manifest fetched    20
    Updater Should Be Idle
