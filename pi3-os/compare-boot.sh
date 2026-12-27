#!/bin/sh
set -eu
grep -q 'OS ready' /run/pi3.log
cap=/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq
original=$(cat "$cap")
case "$original" in 600000|900000|1200000) ;; *) exit 1;; esac
setcap() {
    printf '%s' "$1" >/run/pi3-cap
    sleep 2
    test "$(cat "$cap")" = "$1"000
}
trap 'setcap "$((original/1000))"' EXIT
trap 'exit 1' HUP INT TERM
for mhz in 600 900 1200; do
    setcap "$mhz"
    for threads in 1 2 3 4; do
        read -r temp </sys/class/thermal/thermal_zone0/temp
        test "$temp" -lt 75000
        echo "cap=$mhz threads=$threads"
        cat /proc/uptime
        result=$(/usr/bin/aid --bench "$threads" 2>&1 | grep -E '^aid: |^probe OK')
        echo "$result"
        echo "$result" | grep -q '^probe OK'
        cat /proc/uptime
        sleep 4
    done
done
