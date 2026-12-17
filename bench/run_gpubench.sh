#!/bin/sh
# Runs gpubench on the Brick with the muOS frontend stopped, then restores the frontend and CPU governor.
# Usage: run_gpubench.sh [ms_per_workload]
B=/mnt/mmc/ports/d2r-brick/bench
O=$B/gpubench.out
MS="${1:-2500}"
. /opt/muos/script/var/service.sh
. /opt/muos/script/var/display.sh

GOV=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor)
restore() {
	for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do echo "$GOV" >"$g"; done
	FRONTEND start
}
trap restore EXIT

FRONTEND stop
SETUP_SDL_ENVIRONMENT
for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do echo performance >"$g"; done

{
	echo "governor_before=$GOV gpu_temp_before=$(cat /sys/class/thermal/thermal_zone1/temp)"
	"$B/gpubench" "$MS"
	echo "gpubench_exit=$?"
	echo "gpu_temp_after=$(cat /sys/class/thermal/thermal_zone1/temp) cpu_temp_after=$(cat /sys/class/thermal/thermal_zone0/temp)"
} >"$O" 2>&1
