#!/vendor/bin/sh
#
# set_charger_poweroff_mode.sh
#
# Ensures charger_partition power_off_mode stays armed to 1 (offline charging enabled)
# after charger_partition.ko's charger_partition_prepare() resets it to 2 ~5s post-boot.
# Re-writing 1 after prepare() ensures cable-insert while powered off always enters
# offline charging, including after unplugging from a previous offline charging session.

SYSFS="/sys/class/xm_power/charger/charger_partition/charger_partition_poweroffmode"

for i in 1 2 3 4 5; do
    sleep 5
    if [ -f "$SYSFS" ]; then
        CURRENT=$(cat "$SYSFS" 2>/dev/null || echo "unreadable")
        echo 1 > "$SYSFS"
        log -t charger_poweroff_mode "Iteration $i: set power_off_mode=1 (was: $CURRENT)"
    else
        log -t charger_poweroff_mode "Iteration $i: sysfs not available yet"
    fi
done

FINAL=$(cat "$SYSFS" 2>/dev/null || echo "N/A")
log -t charger_poweroff_mode "Done. Final power_off_mode=$FINAL"
