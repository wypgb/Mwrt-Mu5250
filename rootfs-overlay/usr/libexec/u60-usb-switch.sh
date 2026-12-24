#!/bin/sh
# Unified Cross-Platform High-Speed USB Gadget Switcher for U60 Pro (SDX75 / OpenWrt 25.12.7)
# Replaces stock /sbin/usb/compositions/usb_switch (via bind-mount in init mountns):
#   - Primary default (macOS / iPhone / iPad / Windows 11 / Linux / Android 12+):
#     1.2+ Gbps CDC-NCM (0x19d2:0x1408, functions/ncm.0) with 16KB NTB aggregation, qmult=32,
#     UAA unicast host_addr, and MS OS 1.0 WINNCM descriptor, serialized across mount namespaces
#     via /dev/.u60-usb-bind.lock so concurrent ConfigFS bind/unbind can never occur.
#   - Automatic one-way fallbacks:
#     * Legacy Android without cdc_ncm -> CDC-ECM (0x19d2:0x1405, functions/ecm.ecm)
#     * Legacy Windows without UsbNcm.sys -> RNDIS 6.0 (0x19d2:0x1403, functions/rndis.rndis)

LOG_FILE="/tmp/usb.log"
USB_LOCK="/dev/.u60-usb-bind.lock"
USB_FLOCK="/dev/.u60-usb-bind.flock"
G1="/sys/kernel/config/usb_gadget/g1"
SYMLINK_F1="$G1/configs/c.1/f1"

# Keep DWC3 & eUSB2 PHY runtime PM in native 'auto' mode so Qualcomm dwc3-msm's
# LPM <-> usb_role_switch(device) state machine never races on fast unplug/replug,
# and ensure DWC3 wrapper advertises USB 3.2 Gen 2 SuperSpeedPlus (4.2 Gbps NCM/RNDIS).
for pm in /sys/devices/platform/soc/a600000.ssusb/power/control \
          /sys/devices/platform/soc/a600000.ssusb/a600000.dwc3/power/control \
          /sys/devices/platform/soc/ff4000.hsphy/power/control; do
	[ -f "$pm" ] && echo auto > "$pm" 2>/dev/null || :
done
if [ "$(cat /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null || :)" = "peripheral" ] && \
   [ -w /sys/devices/platform/soc/a600000.ssusb/speed ] && \
   [ "$(cat /sys/devices/platform/soc/a600000.ssusb/speed 2>/dev/null || :)" != "super-speed-plus" ]; then
	echo super-speed-plus > /sys/devices/platform/soc/a600000.ssusb/speed 2>/dev/null || :
fi

is_host_role() {
	[ "$(cat /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null || :)" = "host" ] && return 0
	for _rsw in /sys/class/usb_role/*role-switch/role; do
		[ -f "$_rsw" ] && [ "$(cat "$_rsw" 2>/dev/null || :)" = "host" ] && return 0
	done
	case "$(cat /sys/class/typec/port0/data_role 2>/dev/null || :)" in *"[host]"*) return 0 ;; esac
	return 1
}

quiesce_usb_netdevs() {
	_dyn_ifs=""
	for _ifp in "$G1"/functions/*/ifname; do
		[ -f "$_ifp" ] || continue
		_ifv="$(cat "$_ifp" 2>/dev/null || :)"
		case "$_ifv" in
			""|*"("*|*" "*) ;;
			*) _dyn_ifs="$_dyn_ifs $_ifv" ;;
		esac
	done
	_quiesced=0
	for uif in usb0 usb1 usb2 usb3 ecm0 rndis0 ncm0 $_dyn_ifs; do
		if [ -d "/sys/class/net/$uif" ]; then
			case "$uif" in
				usb*)
					devp="$(readlink "/sys/class/net/$uif" 2>/dev/null || :)"
					case "$devp" in *xhci*) continue ;; esac
					;;
			esac
		elif ! grep -q "^[[:space:]]*${uif}:" /proc/net/dev 2>/dev/null; then
			continue
		fi
		ip link set dev "$uif" down 2>/dev/null || :
		ip link set dev "$uif" nomaster 2>/dev/null || :
		_quiesced=1
	done
	if [ "$_quiesced" = "1" ]; then
		ucode -e 'sleep(150)' 2>/dev/null || sleep 1
	fi
}

has_zombie_gadget_netdev() {
	for uif in usb0 usb1 usb2 usb3 ecm0 rndis0 ncm0; do
		if [ ! -d "/sys/class/net/$uif" ] && grep -q "^[[:space:]]*${uif}:" /proc/net/dev 2>/dev/null; then
			return 0
		fi
	done
	return 1
}

# NEVER bind or reconfigure USB Gadget while DWC3 / Type-C is in xHCI HOST mode
# (e.g. PD Pass-Through USB 2.5G NIC dock, bus-powered Type-C NIC, or OTG storage attached)!
if is_host_role; then
	exec 9>"$USB_FLOCK"
	flock -n 9 || exit 0
	if [ -n "$(cat "$G1/UDC" 2>/dev/null || :)" ] || has_zombie_gadget_netdev; then
		echo "$$" > "$USB_LOCK"
		trap 'rm -f "$USB_LOCK"' EXIT INT TERM
		quiesce_usb_netdevs
		[ -n "$(cat "$G1/UDC" 2>/dev/null || :)" ] && echo "" > "$G1/UDC" 2>/dev/null || :
		rm -f "$USB_LOCK"
	fi
	exit 0
fi

# During quiet off-mode USB battery charging OR Mode 2 (18W Fast-Charge PowerBank mode),
# keep USB Gadget UDC unbound so VBUS power delivery runs cleanly with USB network paused.
if [ -f /tmp/.u60-offmode-charger ] || [ -f /proc/1/root/tmp/.u60-offmode-charger ] || \
   [ "$(cat /sys/class/power/zte_power/powerbank_zte/online_mbb 2>/dev/null || echo 0)" = "1" ]; then
	exec 9>"$USB_FLOCK"
	flock -n 9 || exit 0
	echo "$$" > "$USB_LOCK"
	trap 'rm -f "$USB_LOCK"' EXIT INT TERM
	quiesce_usb_netdevs
	echo "" > "$G1/UDC" 2>/dev/null || :
	rm -f "$USB_LOCK"
	exit 0
fi

USB_DEV_PFX=""
USB_HOST_PFX=""
USB_SERIAL=""
for _ids in /tmp/.u60-usb-ids /proc/1/root/tmp/.u60-usb-ids; do
	if [ -f "$_ids" ]; then
		# shellcheck disable=SC1090
		. "$_ids" 2>/dev/null || :
		break
	fi
done
if [ -z "$USB_DEV_PFX" ] || [ -z "$USB_HOST_PFX" ]; then
	_bmac="$(tr 'A-F' 'a-f' < /sys/class/net/br-lan/address 2>/dev/null || echo "34:4b:50:00:01:fe")"
	_m1="${_bmac%%:*}"; _r="${_bmac#*:}"
	_m2="${_r%%:*}";    _r="${_r#*:}"
	_m3="${_r%%:*}";    _r="${_r#*:}"
	_m4="${_r%%:*}";    _r="${_r#*:}"
	_m5="${_r%%:*}"
	_d5="$(printf '%02x' $(( (0x${_m5:-01} + 1) & 0xff )) 2>/dev/null || echo 02)"
	_h5="$(printf '%02x' $(( (0x${_m5:-01} + 2) & 0xff )) 2>/dev/null || echo 03)"
	USB_DEV_PFX="${_m1:-02}:${_m2:-52}:${_m3:-50}:${_m4:-00}:${_d5}"
	USB_HOST_PFX="${_m1:-34}:${_m2:-4b}:${_m3:-50}:${_m4:-00}:${_h5}"
fi
[ -n "$USB_SERIAL" ] || USB_SERIAL="MU5250ZTED0000000"

# Clear multicast (bit 0) and locally-administered (bit 1) flags on host_addr's first byte:
# Linux/Android usbnet_probe() ONLY names cdc_ether/rndis_host interfaces 'eth%d' (matching
# Android EthernetTracker's eth\d regex) when (dev_addr[0] & 0x02) == 0!
_hm1="${USB_HOST_PFX%%:*}"
_hm_rest="${USB_HOST_PFX#*:}"
_hm1_uaa="$(printf '%02x' $(( 0x${_hm1:-34} & 0xfc )) 2>/dev/null || echo 34)"
[ "$_hm1_uaa" = "00" ] && _hm1_uaa="34"
USB_HOST_UAA_PFX="${_hm1_uaa}:${_hm_rest}"

enslave_usb_netdevs() {
	[ -d /sys/class/net/br-lan ] || return 0
	is_host_role && return 0
	[ -n "$(cat "$G1/UDC" 2>/dev/null || :)" ] || return 0
	[ "$(cat /sys/class/power/zte_power/powerbank_zte/online_mbb 2>/dev/null || echo 0)" = "1" ] && return 0
	ip link set dev br-lan up 2>/dev/null || :
	_act_if="$(cat "$G1/configs/c.1/f1/ifname" 2>/dev/null || :)"
	case "$_act_if" in
		""|*"("*|*" "*) _cand_ifs="usb0 usb1 usb2 usb3 ecm0 rndis0 ncm0" ;;
		*)              _cand_ifs="$_act_if" ;;
	esac
	for uif in $_cand_ifs; do
		[ -d "/sys/class/net/$uif" ] || continue
		case "$uif" in
			usb*)
				devp="$(readlink "/sys/class/net/$uif" 2>/dev/null || :)"
				case "$devp" in *xhci*) continue ;; esac
				;;
		esac
		ip link set dev "$uif" master br-lan 2>/dev/null || :
		ip link set dev "$uif" txqueuelen 2000 2>/dev/null || :
		ip link set dev "$uif" up 2>/dev/null || :
		for rxq in /sys/class/net/$uif/queues/rx-*; do
			[ -d "$rxq" ] || continue
			echo d > "$rxq/rps_cpus" 2>/dev/null || :
			echo 4096 > "$rxq/rps_flow_cnt" 2>/dev/null || :
		done
	done
	for irq in $(awk -F: '/dwc3/{gsub(/ /,"",$1); print $1}' /proc/interrupts 2>/dev/null); do
		echo 2 > "/proc/irq/$irq/smp_affinity" 2>/dev/null || :
	done
}

run_msconfig() {
	echo 1 > "$G1/functions/mass_storage.0/lun.0/cdrom" 2>/dev/null || :
	[ -d "$G1/functions/mass_storage.0/lun.1" ] && rm -rf "$G1/functions/mass_storage.0/lun.1" 2>/dev/null || :
	iso=""
	for cand in /usr/zte_web/*.ISO /proc/1/root/usr/zte_web/*.ISO; do
		if [ -f "$cand" ]; then
			iso="$cand"
			break
		fi
	done
	[ -n "$iso" ] && echo "$iso" > "$G1/functions/mass_storage.0/lun.0/file" 2>/dev/null || :
}

is_openwrt_active() {
	[ -f /tmp/u60-allow-diag-usb ] && return 1
	[ -f /proc/1/root/tmp/u60-allow-diag-usb ] && return 1
	[ "${container:-}" = "u60" ] && return 0
	[ "$(cat /tmp/.u60-boot-decision 2>/dev/null || :)" = "custom" ] && return 0
	[ "$(cat /proc/1/root/tmp/.u60-boot-decision 2>/dev/null || :)" = "custom" ] && return 0
	[ -f /tmp/.u60-custom-procd.pid ] && return 0
	[ -d /sys/class/net/br-lan ] && [ -f /etc/openwrt_release ] && grep -q "25\.12" /etc/openwrt_release 2>/dev/null && return 0
	return 1
}

# Keep stock kernel USB hook in passive mode (2) so Chromium/Electron WebUSB probes on macOS/Android
# never trigger kernel-side RNDIS switches; u60-modemd switches to RNDIS only when a PC sink host
# leaves CDC-ECM unconfigured / carrier-down for >=6s.
if is_openwrt_active && [ -f /sys/class/android_usb/android0/usb_op ]; then
	if [ "$(cat /sys/class/android_usb/android0/usb_op 2>/dev/null || :)" != "2" ]; then
		echo 2 > /sys/class/android_usb/android0/usb_op 2>/dev/null || :
	fi
fi

preferred_lan_comp() {
	if [ -f /data/openwrt-custom/state/usb_force_rndis ]; then
		echo "0x19d2 0x1403 rndis"
	elif [ -f /data/openwrt-custom/state/usb_force_ecm ]; then
		echo "0x19d2 0x1405 ecm"
	else
		echo "0x19d2 0x1408 ncm"
	fi
}

if [ "${1:-}" = "START_PERIPHERAL" ]; then
	if [ -L "$SYMLINK_F1" ]; then
		f1_tgt="$(readlink "$SYMLINK_F1" 2>/dev/null || :)"
		if is_openwrt_active; then
			_need_recomp=0
			if [ -f /data/openwrt-custom/state/usb_force_rndis ]; then
				case "$f1_tgt" in *rndis.rndis*) ;; *) _need_recomp=1 ;; esac
			elif [ -f /data/openwrt-custom/state/usb_force_ecm ]; then
				case "$f1_tgt" in *ecm.ecm*) ;; *) _need_recomp=1 ;; esac
			else
				case "$f1_tgt" in *ncm.0*|*ecm.ecm*|*rndis.rndis*) ;; *) _need_recomp=1 ;; esac
			fi
			if [ "$_need_recomp" = "1" ]; then
				# shellcheck disable=SC2046
				set -- $(preferred_lan_comp) "$USB_SERIAL"
			else
				_cur_if="$(cat "$SYMLINK_F1/ifname" 2>/dev/null || :)"
				if [ -n "$_cur_if" ] && [ ! -d "/sys/class/net/$_cur_if" ]; then
					# Stale zombie netdev after xHCI host-mode excursion -> force clean function recreation
					# shellcheck disable=SC2046
					set -- $(preferred_lan_comp) "$USB_SERIAL"
				else
					udcname="$(ls -1 /sys/class/udc 2>/dev/null | head -n 1)"
					udc_setting="$(cat "$G1/UDC" 2>/dev/null || :)"
					if [ -z "$udc_setting" ] && [ -n "$udcname" ] && ! is_host_role; then
						exec 9>"$USB_FLOCK"
						flock -n 9 || exit 0
						echo "$$" > "$USB_LOCK"
						trap 'rm -f "$USB_LOCK"' EXIT INT TERM
						echo super-speed-plus > "$G1/max_speed" 2>/dev/null || :
						echo 0x0210 > "$G1/bcdUSB" 2>/dev/null || :
						echo "$udcname" > "$G1/UDC" 2>/dev/null || :
						rm -f "$USB_LOCK"
					fi
					enslave_usb_netdevs
					exit 0
				fi
			fi
		else
			udcname="$(ls -1 /sys/class/udc 2>/dev/null | head -n 1)"
			udc_setting="$(cat "$G1/UDC" 2>/dev/null || :)"
			if [ -z "$udc_setting" ] && [ -n "$udcname" ]; then
				exec 9>"$USB_FLOCK"
				flock -n 9 || exit 0
				echo "$$" > "$USB_LOCK"
				trap 'rm -f "$USB_LOCK"' EXIT INT TERM
				echo super-speed-plus > "$G1/max_speed" 2>/dev/null || :
				echo 0x0210 > "$G1/bcdUSB" 2>/dev/null || :
				echo "$udcname" > "$G1/UDC" 2>/dev/null || :
				rm -f "$USB_LOCK"
			fi
			enslave_usb_netdevs
			exit 0
		fi
	elif is_openwrt_active; then
		# shellcheck disable=SC2046
		set -- $(preferred_lan_comp) "$USB_SERIAL"
	else
		exit 0
	fi
fi

vid="${1:-0x19d2}"
pid="${2:-0x1408}"
fuctions="${3:-ncm}"
serial_num="${4:-$USB_SERIAL}"

# Normalize stock/MPSS composition requests strictly to LAN functions:
#   - Default ('ncm*'):   0x19d2:0x1408 functions/ncm.0 (1.2+ Gbps CDC-NCM for iOS / macOS / Win11 / Linux / Android 12+)
#   - Fallback ('ecm*'):  0x19d2:0x1405 functions/ecm.ecm (CDC-ECM for legacy Android without cdc_ncm)
#   - Windows ('rndis*'): 0x19d2:0x1403 functions/rndis.rndis (RNDIS 6.0 for legacy Windows without UsbNcm.sys)
if is_openwrt_active; then
	if [ -f /data/openwrt-custom/state/usb_force_rndis ]; then
		vid="0x19d2"; pid="0x1403"; fuctions="rndis"
	elif [ -f /data/openwrt-custom/state/usb_force_ecm ]; then
		vid="0x19d2"; pid="0x1405"; fuctions="ecm"
	else
		case "$fuctions" in
			*rndis*)
				vid="0x19d2"; pid="0x1403"; fuctions="rndis"
				;;
			*ecm*)
				vid="0x19d2"; pid="0x1405"; fuctions="ecm"
				;;
			*ncm*)
				vid="0x19d2"; pid="0x1408"; fuctions="ncm"
				;;
			*)
				echo "$(date '+%Y-%m-%d %H:%M:%S') [u60-usb-switch] normalized ($vid:$pid $fuctions) -> 0x19d2:0x1408 ncm" >> "$LOG_FILE" 2>/dev/null || :
				vid="0x19d2"; pid="0x1408"; fuctions="ncm"
				;;
		esac
	fi
fi

exec 9>"$USB_FLOCK"
flock -n 9 || exit 0

in_progress="$(cat "$USB_LOCK" 2>/dev/null || cat /tmp/usb_bind_in_progress 2>/dev/null || :)"
if [ -n "$in_progress" ] && [ "$in_progress" != "$$" ]; then
	case "$in_progress" in
		*[!0-9]*) rm -f "$USB_LOCK" /tmp/usb_bind_in_progress 2>/dev/null || : ;;
		*) kill -0 "$in_progress" 2>/dev/null && exit 0 || rm -f "$USB_LOCK" /tmp/usb_bind_in_progress 2>/dev/null || : ;;
	esac
fi

udc_setting="$(cat "$G1/UDC" 2>/dev/null || :)"
if is_host_role; then
	exit 0
fi

# Skip redundant UDC detach/re-attach if the exact requested function, PID, live sysfs netdev & SuperSpeedPlus caps are already bound
if [ "${FORCE_REBIND:-0}" != "1" ] && [ -n "$udc_setting" ] && [ -L "$SYMLINK_F1" ]; then
	cur_f1="$(readlink "$SYMLINK_F1" 2>/dev/null || :)"
	cur_if="$(cat "$SYMLINK_F1/ifname" 2>/dev/null || :)"
	cur_pid="$(tr 'A-F' 'a-f' < "$G1/idProduct" 2>/dev/null || :)"
	cur_bcd="$(tr 'A-F' 'a-f' < "$G1/bcdDevice" 2>/dev/null || :)"
	cur_spd="$(cat "$G1/max_speed" 2>/dev/null || :)"
	cur_usb="$(tr 'A-F' 'a-f' < "$G1/bcdUSB" 2>/dev/null || :)"
	want_pid_lc="$(printf '%s' "$pid" | tr 'A-F' 'a-f')"
	if [ -n "$cur_if" ] && [ -d "/sys/class/net/$cur_if" ] && \
	   [ "$cur_pid" = "$want_pid_lc" ] && [ "$cur_bcd" = "0x0519" ] && \
	   [ "$cur_spd" = "super-speed-plus" ] && [ "$cur_usb" = "0x0210" ]; then
		case "$fuctions" in
			rndis) case "$cur_f1" in *rndis.rndis*) enslave_usb_netdevs; exit 0 ;; esac ;;
			ecm)   case "$cur_f1" in *ecm.ecm*)     enslave_usb_netdevs; exit 0 ;; esac ;;
			ncm)   case "$cur_f1" in *ncm.0*)       enslave_usb_netdevs; exit 0 ;; esac ;;
		esac
	fi
fi

# Cap /tmp/usb.log at 64 KiB so long uptimes never bloat tmpfs
if [ -f "$LOG_FILE" ] && [ "$(wc -c < "$LOG_FILE" 2>/dev/null || echo 0)" -gt 65536 ]; then
	tail -c 32768 "$LOG_FILE" > "${LOG_FILE}.tmp" 2>/dev/null && mv "${LOG_FILE}.tmp" "$LOG_FILE" 2>/dev/null || :
fi

echo "$$" > "$USB_LOCK"
echo "$$" > /tmp/usb_bind_in_progress
trap 'rm -f "$USB_LOCK" /tmp/usb_bind_in_progress' EXIT INT TERM
cd "$G1" || exit 1

# Quiesce & detach USB gadget netdevs from br-lan BEFORE unbinding UDC
quiesce_usb_netdevs
echo "" > UDC 2>/dev/null || :
if [ -n "$udc_setting" ]; then
	# Wait >=650ms after unbinding an active UDC so host xHCI SuperSpeed ports complete SS.Inactive
	# teardown and train at USB 3.x (4.2 Gbps) instead of falling back to USB 2.0 companion port (480 Mbps).
	ucode -e 'sleep(650)' 2>/dev/null || sleep 1
else
	ucode -e 'sleep(150)' 2>/dev/null || sleep 1
fi

rm -f os_desc/c* configs/c*/f* 2>/dev/null || :
rmdir configs/c.2/strings/* configs/c.3/strings/* 2>/dev/null || :
rm -rf configs/c.2 configs/c.3 2>/dev/null || :

if [ -n "$serial_num" ]; then
	if [ "$pid" = "0x1404" ] && [ -f /logfs/debug.serial ]; then
		s_adb="$(cat /logfs/debug.serial 2>/dev/null || :)"
		[ -n "$s_adb" ] && serial_num="$s_adb"
	fi
	echo "$serial_num" > strings/0x409/serialnumber 2>/dev/null || :
fi

echo super-speed-plus > max_speed 2>/dev/null || :
echo 0x0210 > bcdUSB 2>/dev/null || :
echo "$vid" > idVendor 2>/dev/null || :
echo "$pid" > idProduct 2>/dev/null || :
echo 0x0519 > bcdDevice 2>/dev/null || :
echo "Mobile Broadband" > strings/0x409/product 2>/dev/null || :
echo "Mobile Broadband" > strings/0x409/manufacturer 2>/dev/null || :
echo 0x80 > configs/c.1/bmAttributes 2>/dev/null || :
echo 500 > configs/c.1/MaxPower 2>/dev/null || :

if [ "${from_adb:-y}" = "n" ] && [ -x /etc/launch_adbd ]; then
	pkill adbd 2>/dev/null || :
	/etc/launch_adbd start 9>&- >/dev/null 2>&1 || :
	sleep 1
fi

link_os_desc=0
i=1
for element in $(printf '%s' "$fuctions" | tr ',' ' '); do
	case "$element" in
		*rndis*)
			rmdir functions/ncm.0 functions/ecm.ecm 2>/dev/null || :
			_rif="$(cat functions/rndis.rndis/ifname 2>/dev/null || :)"
			if [ -d functions/rndis.rndis ] && { [ "$(cat functions/rndis.rndis/qmult 2>/dev/null || :)" != "20" ] || { [ -n "$_rif" ] && [ ! -d "/sys/class/net/$_rif" ]; }; }; then
				rmdir functions/rndis.rndis 2>/dev/null || :
			fi
			[ -d functions/rndis.rndis ] || mkdir -p functions/rndis.rndis 2>/dev/null || :
			echo 0xef > bDeviceClass 2>/dev/null || :
			echo 0x02 > bDeviceSubClass 2>/dev/null || :
			echo 0x01 > bDeviceProtocol 2>/dev/null || :
			echo "RNDIS" > configs/c.1/strings/0x409/configuration 2>/dev/null || :
			echo 1 > os_desc/use 2>/dev/null || :
			echo 0xcd > os_desc/b_vendor_code 2>/dev/null || :
			echo MSFT100 > os_desc/qw_sign 2>/dev/null || :
			echo ef > functions/rndis.rndis/class 2>/dev/null || :
			echo 04 > functions/rndis.rndis/subclass 2>/dev/null || :
			echo 01 > functions/rndis.rndis/protocol 2>/dev/null || :
			echo "${USB_DEV_PFX}:fd" > functions/rndis.rndis/dev_addr 2>/dev/null || :
			echo "${USB_HOST_UAA_PFX}:fd" > functions/rndis.rndis/host_addr 2>/dev/null || :
			echo 20 > functions/rndis.rndis/qmult 2>/dev/null || :
			echo RNDIS > functions/rndis.rndis/os_desc/interface.rndis/compatible_id 2>/dev/null || :
			echo 5162001 > functions/rndis.rndis/os_desc/interface.rndis/sub_compatible_id 2>/dev/null || :
			ln -s functions/rndis.rndis "configs/c.1/f$i" 2>/dev/null || :
			link_os_desc=1
			;;
		*ncm*)
			rmdir functions/ecm.ecm functions/rndis.rndis 2>/dev/null || :
			_nif="$(cat functions/ncm.0/ifname 2>/dev/null || :)"
			if [ -d functions/ncm.0 ] && { [ "$(cat functions/ncm.0/qmult 2>/dev/null || :)" != "32" ] || { [ -n "$_nif" ] && [ ! -d "/sys/class/net/$_nif" ]; }; }; then
				rmdir functions/ncm.0 2>/dev/null || :
			fi
			[ -d functions/ncm.0 ] || mkdir -p functions/ncm.0 2>/dev/null || :
			echo 0x00 > bDeviceClass 2>/dev/null || :
			echo 0x00 > bDeviceSubClass 2>/dev/null || :
			echo 0x00 > bDeviceProtocol 2>/dev/null || :
			echo "CDC_NCM" > configs/c.1/strings/0x409/configuration 2>/dev/null || :
			echo 1 > os_desc/use 2>/dev/null || :
			echo 0xbc > os_desc/b_vendor_code 2>/dev/null || :
			echo MSFT100 > os_desc/qw_sign 2>/dev/null || :
			echo "${USB_DEV_PFX}:fc" > functions/ncm.0/dev_addr 2>/dev/null || :
			echo "${USB_HOST_UAA_PFX}:fe" > functions/ncm.0/host_addr 2>/dev/null || :
			echo 32 > functions/ncm.0/qmult 2>/dev/null || :
			echo WINNCM > functions/ncm.0/os_desc/interface.ncm/compatible_id 2>/dev/null || :
			echo "" > functions/ncm.0/os_desc/interface.ncm/sub_compatible_id 2>/dev/null || :
			ln -s functions/ncm.0 "configs/c.1/f$i" 2>/dev/null || :
			link_os_desc=1
			;;
		*ecm*)
			rmdir functions/ncm.0 functions/rndis.rndis 2>/dev/null || :
			_eif="$(cat functions/ecm.ecm/ifname 2>/dev/null || :)"
			if [ -d functions/ecm.ecm ] && { [ "$(cat functions/ecm.ecm/qmult 2>/dev/null || :)" != "20" ] || { [ -n "$_eif" ] && [ ! -d "/sys/class/net/$_eif" ]; }; }; then
				rmdir functions/ecm.ecm 2>/dev/null || :
			fi
			[ -d functions/ecm.ecm ] || mkdir -p functions/ecm.ecm 2>/dev/null || :
			echo 0x02 > bDeviceClass 2>/dev/null || :
			echo 0x00 > bDeviceSubClass 2>/dev/null || :
			echo 0x00 > bDeviceProtocol 2>/dev/null || :
			echo "CDC_ECM" > configs/c.1/strings/0x409/configuration 2>/dev/null || :
			echo 0 > os_desc/use 2>/dev/null || :
			echo "${USB_DEV_PFX}:fe" > functions/ecm.ecm/dev_addr 2>/dev/null || :
			echo "${USB_HOST_UAA_PFX}:fe" > functions/ecm.ecm/host_addr 2>/dev/null || :
			echo 20 > functions/ecm.ecm/qmult 2>/dev/null || :
			ln -s functions/ecm.ecm "configs/c.1/f$i" 2>/dev/null || :
			;;
		*mass_storage*)
			run_msconfig
			ln -s functions/mass_storage.0 "configs/c.1/f$i" 2>/dev/null || :
			;;
		*ffs*)
			ln -s functions/ffs.adb "configs/c.1/f$i" 2>/dev/null || :
			;;
		*diag*)
			ln -s functions/ffs.diag "configs/c.1/f$i" 2>/dev/null || :
			;;
		*serial*)
			ln -s functions/cser.nmea.1 "configs/c.1/f$i" 2>/dev/null || :
			;;
		*modem*)
			ln -s functions/cser.dun.0 "configs/c.1/f$i" 2>/dev/null || :
			;;
		*rmnet*)
			ln -s functions/gsi.rmnet "configs/c.1/f$i" 2>/dev/null || :
			;;
		*dpl*)
			ln -s functions/gsi.dpl "configs/c.1/f$i" 2>/dev/null || :
			;;
		*qdss*)
			ln -s functions/qdss.qdss_mdm "configs/c.1/f$i" 2>/dev/null || :
			;;
	esac
	i=$((i + 1))
done

if [ "$link_os_desc" = "1" ]; then
	ln -s configs/c.1 os_desc 2>/dev/null || :
fi

tries=0
udcname=""
max_udc_tries=10
if [ "$(cat /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null || :)" = "none" ]; then
	max_udc_tries=1
fi
while [ "$tries" -lt "$max_udc_tries" ]; do
	is_host_role && break
	udcname="$(ls -1 /sys/class/udc 2>/dev/null | head -n 1)"
	if [ -n "$udcname" ]; then
		if ! is_host_role; then
			echo "$udcname" > UDC 2>/dev/null || :
		fi
		break
	fi
	tries=$((tries + 1))
	[ "$tries" -lt "$max_udc_tries" ] && sleep 1
done

if [ -n "$udcname" ] && ! is_host_role; then
	ucode -e 'sleep(180)' 2>/dev/null || sleep 1
	enslave_usb_netdevs
fi
rm -f "$USB_LOCK" /tmp/usb_bind_in_progress

echo "$(date '+%Y-%m-%d %H:%M:%S') [u60-usb-switch] bound $vid:$pid ($fuctions) -> ${udcname:-none}" >> "$LOG_FILE" 2>/dev/null || :
cd /
exit 0
