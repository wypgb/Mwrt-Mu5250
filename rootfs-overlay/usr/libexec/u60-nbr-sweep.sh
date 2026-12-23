#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# u60-nbr-sweep.sh: Crash-safe All-Band 4G/5G Deep Neighbor Cell Sweep for U60 Pro (SDX75)
#
# Temporarily steps across non-serving 5G NR SA band layers (Sub-1G / FDD Mid / TDD High)
# and 4G LTE full-band layer while u60-qmi-diag stream-neighbors collects real L1 QSH + 0x0043
# cells with 120s retention, then atomically restores the exact original mode, bands, and locks.

SWEEP_FLAG="/tmp/u60-nbr-sweep"
SWEEP_PID="/tmp/u60-nbr-sweep.pid"
SWEEP_HOLD="/tmp/u60-nbr-sweep-hold"
NBR_ACTIVE="/tmp/u60-nbr-active"
NBR_JSON="/tmp/u60-neighbors.json"
LOCK_JSON="/data/openwrt-custom/state/modem-lock.json"
QMI_DIAG="/proc/1/root/lib/ld-musl-aarch64.so.1 --library-path /proc/1/root/usr/lib:/proc/1/root/lib /usr/libexec/u60-qmi-diag"

# Ignore SIGHUP/SIGPIPE and close any inherited rpcd/uhttpd pipe fds so LuCI Web RPC never aborts the sweep!
trap '' HUP PIPE
for _fd in 3 4 5 6 7 8 9; do
	eval "exec ${_fd}>&-" 2>/dev/null || :
done

# Serialize with stream-signaling from before the first probe through restore.
# Do not truncate the lock file or pass this descriptor to the neighbor daemon.
umask 077
exec 9>>/tmp/u60-signaling.lock || exit 1
flock -n 9 || exit 1
trap 'rm -f "$SWEEP_FLAG" "$SWEEP_PID"' EXIT
trap 'exit 1' INT TERM

echo "$$" > "$SWEEP_PID"
printf '%s\n' "正在初始化全频段扫描..." > "$SWEEP_FLAG"
date +%s > "$NBR_ACTIVE"

# Never use a cached streaming=true from a dead worker as permission to retune.
neighbor_ready() {
	pid="$(jsonfilter -i "$NBR_JSON" -e '@.pid' 2>/dev/null)"
	case "$pid" in ''|*[!0-9]*) return 1 ;; esac
	pgrep -f '[u]60-qmi-diag stream-neighbors' | grep -qx "$pid" &&
		[ "$(jsonfilter -i "$NBR_JSON" -e '@.streaming' 2>/dev/null)" = true ]
}
if ! pgrep -f '[u]60-qmi-diag stream-neighbors' >/dev/null 2>&1; then
	$QMI_DIAG stream-neighbors "$NBR_JSON" "$NBR_ACTIVE" 35 9>&- </dev/null >/tmp/u60-nbr.log 2>&1 &
fi
attempt=0
until neighbor_ready; do
	attempt=$((attempt + 1))
	[ "$attempt" -lt 5 ] || { echo 'neighbor stream unavailable' >&2; exit 1; }
	sleep 1
done

# 1. Snapshot exact live QMI NAS mode & band preferences BEFORE touching anything
PREF="$(qmicli -d qrtr://3 --nas-get-system-selection-preference 2>/dev/null)"

ORIG_MODE="5g_4g"
mp_line="$(printf '%s\n' "$PREF" | grep "Mode preference:" | head -n 1)"
[ -n "$mp_line" ] || { echo 'cannot snapshot network mode' >&2; exit 1; }
case "$mp_line" in
	*5gnr*)
		case "$mp_line" in
			*lte*)
				case "$mp_line" in
					*umts*) ORIG_MODE="auto" ;;
					*)      ORIG_MODE="5g_4g" ;;
				esac
				;;
			*) ORIG_MODE="5g_sa" ;;
		esac
		;;
	*lte*) ORIG_MODE="4g_only" ;;
esac

extract_csv() {
	printf '%s\n' "$1" | sed -n "s/.*'\\([^']*\\)'.*/\\1/p" | tr -cs '0-9' ',' | sed 's/^,//;s/,$//'
}

ORIG_LTE="$(extract_csv "$(printf '%s\n' "$PREF" | grep "LTE band preference (extended):" | head -n 1)")"
[ -z "$ORIG_LTE" ] && ORIG_LTE="$(extract_csv "$(printf '%s\n' "$PREF" | grep "LTE band preference:" | head -n 1)")"
[ -z "$ORIG_LTE" ] && ORIG_LTE="default"

ORIG_SA="$(extract_csv "$(printf '%s\n' "$PREF" | grep "NR5G SA band preference:" | head -n 1)")"
[ -z "$ORIG_SA" ] && ORIG_SA="default"

ORIG_NSA="$(extract_csv "$(printf '%s\n' "$PREF" | grep "NR5G NSA band preference:" | head -n 1)")"
[ -z "$ORIG_NSA" ] && ORIG_NSA="default"

# Read current primary serving band & any active PCI cell lock
eval "$(ucode -e "
import * as fs from 'fs';
let st = json(fs.readfile('/tmp/u60-state.json') || '{}') || {};
let lk = json(fs.readfile('${LOCK_JSON}') || '{}') || {};
let b = ((st.modem && st.modem.carriers && st.modem.carriers[0] && st.modem.carriers[0].band) || (st.modem && st.modem.band) || '');
let m = match('' + b, /([0-9]+)/);
print('CUR_BAND=' + (m ? m[1] : '0') + '\n');
print('NR_LOCKED=' + (lk.nr_locked ? 1 : 0) + '\n');
print('NR_PCI=' + int(lk.nr_pci || 0) + '\n');
print('NR_ARFCN=' + int(lk.nr_arfcn || 0) + '\n');
print('NR_SCS=' + int(lk.nr_scs || 30) + '\n');
print('NR_BAND=' + int(lk.nr_band || 0) + '\n');
print('LTE_LOCKED=' + (lk.lte_locked ? 1 : 0) + '\n');
print('LTE_PCI=' + int(lk.lte_pci || 0) + '\n');
print('LTE_EARFCN=' + int(lk.lte_earfcn || 0) + '\n');
" 2>/dev/null)"

RESTORED=0
restore_all() {
	[ "$RESTORED" = "1" ] && return
	trap '' INT TERM
	RESTORED=1
	printf '%s\n' "正在恢复原网络制式与频段配置..." > "$SWEEP_FLAG"
	date +%s > "$NBR_ACTIVE"

	/usr/sbin/u60-nas-ctl set-bands "${ORIG_LTE:-default}" "${ORIG_SA:-default}" "${ORIG_NSA:-default}" >/dev/null 2>&1 || :
	/usr/sbin/u60-nas-ctl set-mode "${ORIG_MODE:-5g_4g}" >/dev/null 2>&1 || :

	if [ "${NR_LOCKED:-0}" = "1" ] && [ "${NR_ARFCN:-0}" -gt 0 ]; then
		$QMI_DIAG lock-nr "$NR_PCI" "$NR_ARFCN" "${NR_SCS:-30}" "${NR_BAND:-0}" >/dev/null 2>&1 || :
		flock -w 3 /tmp/u60-at.lock /usr/sbin/u60-nas-ctl at 'AT+CFUN=4' >/dev/null 2>&1 || :
		sleep 1
		flock -w 3 /tmp/u60-at.lock /usr/sbin/u60-nas-ctl at 'AT+CFUN=1' >/dev/null 2>&1 || :
		sleep 2
		[ ! -f /data/openwrt-custom/state/mobile-data.disabled ] && [ ! -f /data/openwrt-custom/state/airplane-mode.enabled ] && /etc/init.d/u60-5g restart 9>&- >/dev/null 2>&1 || :
	elif [ "${LTE_LOCKED:-0}" = "1" ] && [ "${LTE_EARFCN:-0}" -gt 0 ]; then
		$QMI_DIAG lock-lte "$LTE_PCI" "$LTE_EARFCN" >/dev/null 2>&1 || :
		flock -w 3 /tmp/u60-at.lock /usr/sbin/u60-nas-ctl at 'AT+CFUN=4' >/dev/null 2>&1 || :
		sleep 1
		flock -w 3 /tmp/u60-at.lock /usr/sbin/u60-nas-ctl at 'AT+CFUN=1' >/dev/null 2>&1 || :
		sleep 2
		[ ! -f /data/openwrt-custom/state/mobile-data.disabled ] && [ ! -f /data/openwrt-custom/state/airplane-mode.enabled ] && /etc/init.d/u60-5g restart 9>&- >/dev/null 2>&1 || :
	fi

	hold_until=$(( $(date +%s) + 600 ))
	echo "$hold_until" > "$SWEEP_HOLD"
	rm -f "$SWEEP_FLAG" "$SWEEP_PID"
	date +%s > "$NBR_ACTIVE"
	echo 1 > /tmp/.u60-force-slow
}

neighbor_ready || exit 1
trap restore_all EXIT

# Temporarily release hard PCI cell lock if active so RF synthesizer can tune to other bands
if [ "${NR_LOCKED:-0}" = "1" ]; then
	$QMI_DIAG unlock-nr >/dev/null 2>&1 || :
fi
if [ "${LTE_LOCKED:-0}" = "1" ]; then
	$QMI_DIAG unlock-lte >/dev/null 2>&1 || :
fi

# Stage 1/4: 5G NR Sub-1G Low-Band Layer (n28 / n8 / n5 / n20)
date +%s > "$NBR_ACTIVE"
LOW_BANDS="28,8,5,20"
[ "${CUR_BAND:-0}" = "28" ] && LOW_BANDS="8,5,20"
printf '%s\n' "扫描进度 (1/4)：5G NR 低频段 (n28/n8/n5)..." > "$SWEEP_FLAG"
/usr/sbin/u60-nas-ctl set-mode 5g_sa >/dev/null 2>&1 || :
/usr/sbin/u60-nas-ctl set-bands keep "$LOW_BANDS" keep >/dev/null 2>&1 || :
sleep 3
# Also catch n28 if CUR_BAND was 28? It was already measured on serving, so probing 8,5,20 discovers non-n28!
# If CUR_BAND was NOT 28 (e.g. n41/n78), LOW_BANDS="28,8,5,20" discovers n28/n8/n5 immediately!

# Stage 2/4: 5G NR FDD Mid-Band Layer (n1 / n3)
date +%s > "$NBR_ACTIVE"
MID_BANDS="1,3"
[ "${CUR_BAND:-0}" = "1" ] && MID_BANDS="3"
[ "${CUR_BAND:-0}" = "3" ] && MID_BANDS="1"
printf '%s\n' "扫描进度 (2/4)：5G NR FDD 频段 (n1/n3)..." > "$SWEEP_FLAG"
/usr/sbin/u60-nas-ctl set-bands keep "$MID_BANDS" keep >/dev/null 2>&1 || :
sleep 3

# Stage 3/4: 5G NR TDD High-Capacity Layer (n78 / n79 / n41 / n40)
# Exclude already-measured primary band so RF transceiver is forced onto the other TDD bands!
date +%s > "$NBR_ACTIVE"
TDD_BANDS="41,78,79,40"
case "${CUR_BAND:-0}" in
	41) TDD_BANDS="78,79,40" ;;
	78) TDD_BANDS="41,79,40" ;;
	79) TDD_BANDS="41,78,40" ;;
	40) TDD_BANDS="41,78,79" ;;
esac
TDD_DISP="n$(printf '%s' "$TDD_BANDS" | sed 's/,/\/n/g')"
printf '%s\n' "扫描进度 (3/4)：5G NR TDD 频段 (${TDD_DISP})..." > "$SWEEP_FLAG"
/usr/sbin/u60-nas-ctl set-bands keep "$TDD_BANDS" keep >/dev/null 2>&1 || :
sleep 3

# Stage 4/4: 4G LTE Full-Band Intra + Inter-Frequency Layer
date +%s > "$NBR_ACTIVE"
printf '%s\n' "扫描进度 (4/4)：4G LTE 全频段..." > "$SWEEP_FLAG"
/usr/sbin/u60-nas-ctl set-bands default keep keep >/dev/null 2>&1 || :
/usr/sbin/u60-nas-ctl set-mode 4g_only >/dev/null 2>&1 || :
sleep 3

# Restore happens automatically via EXIT trap (restore_all), then wait 1s for serving cell re-camp
restore_all
sleep 1
exit 0
