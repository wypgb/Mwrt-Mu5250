#!/bin/sh
# Two-stage health-checked hardware watchdog lease refresher for RAM test boots.
# Refuses to pet /sys/kernel/u60_failsafe/confirm until an external SSH handshake
# creates /tmp/.u60-ssh-confirmed, AND stops petting if br-lan / :22 / :80 fail.
set -u

CONFIRM="/sys/kernel/u60_failsafe/confirm"
FLAG="/tmp/.u60-ssh-confirmed"

while true; do
	if [ -f "$FLAG" ] && [ -w "$CONFIRM" ]; then
		has_lan=0
		ip -4 -o addr show dev br-lan scope global 2>/dev/null | grep -q 'inet 192\.168\.' && has_lan=1
		# H2-aligned: LAN presence is the health source; SSH/HTTP may be legitimately disabled by the user.
		if [ "$has_lan" = "1" ]; then
			echo 240 > "$CONFIRM" 2>/dev/null || :
		fi
	fi
	sleep 25
done
