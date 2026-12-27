#!/bin/sh
# Run through a pinned, read-only SSH diagnostic account. No files on the SD.
export LC_ALL=C PATH=/usr/sbin:/usr/bin:/sbin:/bin
set -u
policy=/sys/devices/system/cpu/cpufreq/policy0
alarm=/dev/null
for p in /sys/class/hwmon/hwmon*; do
    if [ -r "$p/in0_lcrit_alarm" ] && [ "$(cat "$p/name")" = rpi_volt ]; then
        alarm=$p/in0_lcrit_alarm
        break
    fi
done
echo BEGIN
printf 'BOOT_ID '; cat /proc/sys/kernel/random/boot_id
printf 'MODEL '; tr -d '\000' < /proc/device-tree/model; echo
printf 'GOVERNOR '; cat "$policy/scaling_governor"
printf 'POLICY '; cat "$policy/scaling_driver" "$policy/scaling_min_freq" "$policy/scaling_max_freq" | tr '\n' ' '; echo
printf 'BOOTARG '; tr ' ' '\n' < /proc/cmdline | grep '^cpufreq.default_governor=' || echo default
echo 'SAMPLE uptime_s requested_kHz temperature_mC low_voltage'
limit=340
tail_samples=6
while [ "$limit" -gt 0 ]; do
    read -r up rest </proc/uptime || exit 1
    read -r freq <"$policy/scaling_cur_freq" || freq=NA
    read -r temp </sys/class/thermal/thermal_zone0/temp || temp=NA
    read -r low <"$alarm" || low=NA
    printf 'SAMPLE %s %s %s %s\n' "$up" "$freq" "$temp" "$low"
    if grep -Eq 'OS ready$|ERROR Maintenance:' /run/pi3.log 2>/dev/null; then
        tail_samples=$((tail_samples-1))
        [ "$tail_samples" -gt 0 ] || break
    fi
    limit=$((limit-1))
    sleep 1
done
echo CPU_RESIDENCY
cat "$policy/stats/time_in_state"
echo POWER_EVENTS
dmesg | grep -iE 'voltage|hwmon[0-9]+:|throttl|thermal.*critical|clock.*limit|out of memory|oom-kill' || :
echo BOOT_STAGES
cat /run/pi3.log
echo LLM
if [ -r /run/aid.log ]; then
    grep -E '^aid: (ctx=|probe input=|op input=|chat input=)' /run/aid.log | head -4
fi
if [ -r /run/clock.log ]; then echo CLOCK; cat /run/clock.log; fi
echo MEMORY
grep -E '^MemTotal:|^MemAvailable:|^SwapTotal:|^SwapFree:' /proc/meminfo
for pid in $(pidof aid); do
    grep -E '^VmHWM:|^VmRSS:|^RssAnon:|^RssFile:|^Threads:' "/proc/$pid/status"
done
printf 'END '; cat /proc/sys/kernel/random/boot_id
exit 0
