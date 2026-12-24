#!/usr/bin/env python3
"""
Builds the Full OpenWrt 25.12.7 + Mainline Linux 7.3.9 Stage-0/Stage-1 Initramfs
(`build/mainline/initramfs-openwrt.cpio`) for U60 Pro (MU5250 / Qualcomm SDX75):

Architecture:
  - Stage-0 (`/init` in initramfs):
      1. Mounts Stock `/dev/mmcblk0p59` (`system_a`, read-only) + RAM tmpfs upperdir via
         OverlayFS as `/newroot`, preserving 100% of `/proc/1/root` libraries, musl loader,
         AudioReach `libqahw.so` / `agm_server` / `csd_server` / `servicemanager` /
         `diag-router` / `tftp_server`, `/etc/*.xml`, `/etc/acdbdata`, and `/usr/ui/res`
         FreeType fonts with ZERO writes to `/dev/mmcblk0p59`!
      2. Overlays `ath12k` WCN7850 `board-2.bin` + firmware, `rmtfs`, `qrtr-lookup`,
         `u60-reboot-bootloader`, and `/sbin/u60-mainline-init` into RAM `/newroot`,
         while masking vendor `qcacld-3.0` `/usr/sbin/hostapd` & `/usr/sbin/wpa_supplicant`
         so OpenWrt 25.12.7 automatically uses its native `wpad-openssl` on mainline `ath12k`.
      3. `exec switch_root /newroot /sbin/u60-mainline-init`.
  - Stage-1 (`/sbin/u60-mainline-init` running as PID 1):
      1. Mounts `/data`, `/firmware`, `/persist`, `/cache`, `/zteoverlay` (ro for MACs),
         `configfs`, `debugfs`, `pstore`, `cgroup2`, `bpffs`, `binderfs`, `/dev/ffs-diag`,
         and populates `/dev/disk/by-partlabel/*` + `/dev/block/bootdevice/by-name/*`.
      2. Launches early 40 FPS `u60-bootsplash` on `/dev/dri/card0` (QPIC ST77926 BAM DMA).
      3. Configures USB ConfigFS Gadget `g1` (`0x19d2:0x1408` SuperSpeedPlus CDC-NCM) and
         bind-mounts `u60-usb-switch.sh` onto `/sbin/usb/compositions/usb_switch`.
      4. Starts `rmtfs` + `tftp_server` and boots SDX75 MPSS (`remoteproc0`, `recovery=enabled`).
      5. Configures `ath12k` `wlan0` + `wlan2` with factory MACs and `rmnet_ipa0` (`disable_ipv6=1`).
      6. Launches OpenWrt 25.12.7 `/data/openwrt-custom/current/sbin/procd` (`PROCD_SUBREAPER=1`)
         inside a private mount namespace with `/etc/netns`, `/etc/netns`, and `/data/openwrt-custom`.
      7. Verifies 90s health check (`br-lan` 192.168.0.1 + SSH :22 + WebUI :80/:443) and enslaves `usb0`.
      8. `--mode test` (for zero-risk `fastboot boot` RAM soak): requires external SSH lease refresh
         on `/sys/kernel/u60_failsafe/confirm` (auto-reverts to Stock `boot_a` if SSH ever drops!).
         `--mode prod` (for final `boot_a` flash after 100% RAM verification): automatically pets
         `/sys/kernel/u60_failsafe/confirm` every 25s as long as OpenWrt `procd` is alive & healthy!
"""

import argparse
import os
import pathlib
import struct
import tarfile

KDIR = pathlib.Path(__file__).resolve().parent
ROOT = KDIR.parent
_default_base_tar = ROOT / "build" / "mwrt-base-rootfs.tar.gz"
if not _default_base_tar.is_file():
    _default_base_tar = ROOT / "build" / "openwrt-25.12.7-stage5-raw-rootfs.tar.gz"
BASE_TAR = pathlib.Path(os.environ.get("MWRT_BASE_TAR", str(_default_base_tar)))
OUT_DIR = KDIR


def parse_elf_needed(elf_bytes: bytes) -> list[str]:
    if len(elf_bytes) < 64 or elf_bytes[:4] != b"\x7fELF" or elf_bytes[4] != 2:
        return []
    e_phoff, _, _, _, e_phentsize, e_phnum = struct.unpack_from("<QQIHHH", elf_bytes, 32)
    pt_load = []
    dyn_off = dyn_sz = 0
    for i in range(e_phnum):
        p_type, _, p_offset, p_vaddr, _, p_filesz, _ = struct.unpack_from(
            "<IIQQQQQ", elf_bytes, e_phoff + i * e_phentsize
        )
        if p_type == 1:
            pt_load.append((p_vaddr, p_filesz, p_offset))
        elif p_type == 2:
            dyn_off, dyn_sz = p_offset, p_filesz
    if not dyn_off:
        return []

    def vaddr_to_off(va: int) -> int:
        for v0, fsz, foff in pt_load:
            if v0 <= va < v0 + fsz:
                return foff + (va - v0)
        return -1

    needed_offsets = []
    strtab_va = 0
    for off in range(dyn_off, dyn_off + dyn_sz, 16):
        d_tag, d_val = struct.unpack_from("<qQ", elf_bytes, off)
        if d_tag == 0:
            break
        elif d_tag == 1:
            needed_offsets.append(d_val)
        elif d_tag == 5:
            strtab_va = d_val
    strtab_off = vaddr_to_off(strtab_va)
    if strtab_off < 0:
        return []
    res = []
    for noff in needed_offsets:
        s_start = strtab_off + noff
        s_end = elf_bytes.index(b"\x00", s_start)
        res.append(elf_bytes[s_start:s_end].decode("ascii"))
    return res


class CpioWriter:
    def __init__(self):
        self.buf = bytearray()
        self.ino = 1
        self.seen = set()

    def _hdr(self, mode, nlink, filesize, namesize):
        ino = self.ino
        self.ino += 1
        h = (
            f"070701"
            f"{ino:08X}{mode:08X}{0:08X}{0:08X}{nlink:08X}{0:08X}"
            f"{filesize:08X}{0:08X}{0:08X}{0:08X}{0:08X}{namesize:08X}{0:08X}"
        )
        return h.encode("ascii")

    def _pad4(self):
        rem = len(self.buf) % 4
        if rem:
            self.buf.extend(b"\x00" * (4 - rem))

    def add_dir(self, path: str, mode: int = 0o755):
        path = path.strip("/")
        if not path or path in self.seen:
            return
        parts = path.split("/")
        for i in range(1, len(parts)):
            self.add_dir("/".join(parts[:i]), 0o755)
        self.seen.add(path)
        name_b = path.encode("utf-8") + b"\x00"
        self.buf.extend(self._hdr(0o040000 | mode, 2, 0, len(name_b)))
        self.buf.extend(name_b)
        self._pad4()

    def add_file(self, path: str, data: bytes, mode: int = 0o644):
        path = path.strip("/")
        if "/" in path:
            self.add_dir(path.rsplit("/", 1)[0], 0o755)
        self.seen.add(path)
        name_b = path.encode("utf-8") + b"\x00"
        self.buf.extend(self._hdr(0o100000 | mode, 1, len(data), len(name_b)))
        self.buf.extend(name_b)
        self._pad4()
        self.buf.extend(data)
        self._pad4()

    def add_symlink(self, path: str, target: str):
        path = path.strip("/")
        if "/" in path:
            self.add_dir(path.rsplit("/", 1)[0], 0o755)
        self.seen.add(path)
        name_b = path.encode("utf-8") + b"\x00"
        tgt_b = target.encode("utf-8")
        self.buf.extend(self._hdr(0o120777, 1, len(tgt_b), len(name_b)))
        self.buf.extend(name_b)
        self._pad4()
        self.buf.extend(tgt_b)
        self._pad4()

    def add_chardev(self, path: str, major: int, minor: int, mode: int = 0o600):
        path = path.strip("/")
        if "/" in path:
            self.add_dir(path.rsplit("/", 1)[0], 0o755)
        self.seen.add(path)
        name_b = path.encode("utf-8") + b"\x00"
        ino = self.ino
        self.ino += 1
        h = (
            f"070701"
            f"{ino:08X}{(0o020000 | mode):08X}{0:08X}{0:08X}{1:08X}{0:08X}"
            f"{0:08X}{0:08X}{0:08X}{major:08X}{minor:08X}{len(name_b):08X}{0:08X}"
        ).encode("ascii")
        self.buf.extend(h)
        self.buf.extend(name_b)
        self._pad4()

    def finish(self) -> bytes:
        name_b = b"TRAILER!!!\x00"
        self.buf.extend(self._hdr(0, 1, 0, len(name_b)))
        self.buf.extend(name_b)
        self._pad4()
        rem = len(self.buf) % 512
        if rem:
            self.buf.extend(b"\x00" * (512 - rem))
        return bytes(self.buf)


STAGE0_INIT = r"""#!/bin/sh
export PATH=/usr/sbin:/usr/bin:/sbin:/bin

mkdir -p /proc /sys /dev /stage/lower /stage/rw /stage/zteov /stage/data /newroot
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true

s0log() {
    echo "[u60-ml-stage0] $*" > /dev/kmsg 2>/dev/null || true
    if [ -d /stage/data/openwrt-custom ]; then
        echo "[u60-ml-stage0] $*" >> /stage/data/mainline-stage0.log 2>/dev/null || true
    fi
}

s0log "Stage-0 initramfs alive on $(uname -a)"

# Wait up to 10s for eMMC system_a/system_b & userdata partitions (100ms fast poll)
i=0
while [ "$i" -lt 100 ]; do
    { [ -b /dev/mmcblk0p59 ] || [ -b /dev/mmcblk0p60 ]; } && [ -b /dev/mmcblk0p68 ] && break
    usleep 100000 2>/dev/null || sleep 1
    i=$((i + 1))
done

BOOT_SLOT="_a"
if grep -qE 'SLOT_SUFFIX=_b|root=/dev/mmcblk0p60' /proc/cmdline 2>/dev/null; then
    BOOT_SLOT="_b"
fi

SYS_A_DEV="/dev/mmcblk0p59"
SYS_B_DEV="/dev/mmcblk0p60"
ZOV_DEV="/dev/mmcblk0p64"
DAT_DEV="/dev/mmcblk0p68"
for uev in /sys/block/mmcblk0/mmcblk0p*/uevent; do
    [ -f "$uev" ] || continue
    dn=""; pn=""
    while IFS='=' read -r k v; do
        case "$k" in
            DEVNAME) dn="$v" ;;
            PARTNAME) pn="$v" ;;
        esac
    done < "$uev"
    case "$pn" in
        system|system_a) [ -b "/dev/$dn" ] && SYS_A_DEV="/dev/$dn" ;;
        system_b)        [ -b "/dev/$dn" ] && SYS_B_DEV="/dev/$dn" ;;
        zteoverlay)      [ -b "/dev/$dn" ] && ZOV_DEV="/dev/$dn" ;;
        userdata)        [ -b "/dev/$dn" ] && DAT_DEV="/dev/$dn" ;;
    esac
done

if [ "$BOOT_SLOT" = "_b" ] && [ -b "$SYS_B_DEV" ]; then
    SYS_DEV="$SYS_B_DEV"
    SYS_ALT_DEV="$SYS_A_DEV"
else
    SYS_DEV="$SYS_A_DEV"
    SYS_ALT_DEV="$SYS_B_DEV"
fi

if [ -b "$DAT_DEV" ] && mount -t ext4 -o rw,relatime "$DAT_DEV" /stage/data 2>/dev/null; then
    echo "=== STAGE-0 START slot=$BOOT_SLOT $(uname -a) ===" > /stage/data/mainline-stage0.log 2>/dev/null || true
    s0log "Mounted $DAT_DEV for flight-recorder (slot=$BOOT_SLOT SYS_DEV=$SYS_DEV ZOV_DEV=$ZOV_DEV)"
fi

if ! mount -t ext4 -o ro,noload "$SYS_DEV" /stage/lower 2>/dev/null && \
   ! mount -t ext4 -o ro "$SYS_DEV" /stage/lower 2>/dev/null; then
    if [ -b "$SYS_ALT_DEV" ] && { mount -t ext4 -o ro,noload "$SYS_ALT_DEV" /stage/lower 2>/dev/null || mount -t ext4 -o ro "$SYS_ALT_DEV" /stage/lower 2>/dev/null; }; then
        s0log "WARN: primary $SYS_DEV mount failed; fell back to $SYS_ALT_DEV"
        SYS_DEV="$SYS_ALT_DEV"
    else
        s0log "FATAL: failed to mount $SYS_DEV (and fallback $SYS_ALT_DEV); saving dmesg and rebooting!"
        dmesg >> /stage/data/mainline-stage0.log 2>/dev/null || true
        sync
        umount /stage/data 2>/dev/null || true
        reboot -f
    fi
fi
s0log "Mounted $SYS_DEV ro on /stage/lower (slot=$BOOT_SLOT)"

mount -t tmpfs -o size=64M,mode=0755 tmpfs /stage/rw
mkdir -p /stage/rw/upper /stage/rw/work

if ! mount -t overlay overlay -o "lowerdir=/stage/lower,upperdir=/stage/rw/upper,workdir=/stage/rw/work" /newroot; then
    s0log "FATAL: failed to mount RAM overlay over $SYS_DEV!"
    dmesg >> /stage/data/mainline-stage0.log 2>/dev/null || true
    sync
    umount /stage/data 2>/dev/null || true
    reboot -f
fi
s0log "Mounted RAM OverlayFS on /newroot"

mkdir -p /newroot/proc /newroot/sys /newroot/dev /newroot/tmp /newroot/data /newroot/firmware /newroot/persist /newroot/cache /newroot/usr/sbin
mount -t devtmpfs devtmpfs /newroot/dev 2>/dev/null || true
mount -t proc proc /newroot/proc 2>/dev/null || true
mount -t sysfs sysfs /newroot/sys 2>/dev/null || true
mount -t tmpfs -o nosuid,nodev,noatime tmpfs /newroot/tmp 2>/dev/null || true
if [ -f /ml-overlay/usr/sbin/u60-bootsplash ]; then
    cp -pf /ml-overlay/usr/sbin/u60-bootsplash /newroot/usr/sbin/u60-bootsplash
    chmod 0755 /newroot/usr/sbin/u60-bootsplash
fi

# Launch Mwrt 60 FPS DRM bootsplash inside /newroot (~2.10s) so it shares the exact
# /tmp, /dev, /proc, /sys mounts with Stage-1 and OpenWrt across switch_root — zero black-screen gap!
if ! grep -qiE '(^|[[:space:]])(androidboot\.mode|zte\.bootmode)=charger([[:space:]]|$)' /proc/cmdline 2>/dev/null && \
   [ ! -f /stage/data/openwrt-custom/state/poweroff_charger_once ] && \
   [ -x /newroot/usr/sbin/u60-bootsplash ]; then
    echo "0|初始化系统环境" > /newroot/tmp/.u60-boot-stage 2>/dev/null || true
    /bin/chroot /newroot /usr/sbin/u60-bootsplash >/dev/null 2>&1 </dev/null &
    echo "$!" > /newroot/tmp/.u60-bootsplash.pid 2>/dev/null || true
fi

# Preserve factory wireless MACs from zteoverlay (read-only!) into RAM overlay
if [ -b "$ZOV_DEV" ] && mount -t ext4 -o ro,noload "$ZOV_DEV" /stage/zteov 2>/dev/null; then
    _wsrc="/stage/zteov/etc-upper_a/config/wireless"
    if [ "$BOOT_SLOT" = "_b" ] && [ -f /stage/zteov/etc-upper_b/config/wireless ]; then
        _wsrc="/stage/zteov/etc-upper_b/config/wireless"
    fi
    if [ -f "$_wsrc" ]; then
        mkdir -p /newroot/etc/config
        cp -pf "$_wsrc" /newroot/etc/config/wireless 2>/dev/null || true
    fi
    umount /stage/zteov 2>/dev/null || true
fi

# Inject mainline firmware, regulatory.db, tools, and Stage-1 PID1 supervisor into RAM /newroot
mkdir -p /newroot/lib/firmware/ath12k/WCN7850/hw2.0 /newroot/usr/sbin /newroot/usr/bin /newroot/bin /newroot/sbin /newroot/etc/initscripts
cp -af /ml-overlay/lib/firmware/ath12k/WCN7850/hw2.0/* /newroot/lib/firmware/ath12k/WCN7850/hw2.0/ 2>/dev/null || true
for rf in regulatory.db regulatory.db.p7s; do
    [ -f "/ml-overlay/lib/firmware/$rf" ] && cp -pf "/ml-overlay/lib/firmware/$rf" "/newroot/lib/firmware/$rf" 2>/dev/null || true
done
for b in rmtfs qrtr-lookup qrtr-cfg u60-bootsplash; do
    [ -f "/ml-overlay/usr/sbin/$b" ] && cp -pf "/ml-overlay/usr/sbin/$b" "/newroot/usr/sbin/$b" && chmod 0755 "/newroot/usr/sbin/$b"
done
if [ -f /ml-overlay/usr/bin/u60-bootctl ]; then
    cp -pf /ml-overlay/usr/bin/u60-bootctl /newroot/usr/bin/u60-bootctl
    chmod 0755 /newroot/usr/bin/u60-bootctl
fi
cp -pf /ml-overlay/bin/u60-reboot-bootloader /newroot/bin/u60-reboot-bootloader
chmod 0755 /newroot/bin/u60-reboot-bootloader
cp -pf /ml-overlay/sbin/u60-mainline-init /newroot/sbin/u60-mainline-init
chmod 0755 /newroot/sbin/u60-mainline-init
cp -pf /ml-overlay/etc/u60-mainline-mode /newroot/etc/u60-mainline-mode

# Mask downstream qcacld-3.0 hostapd/wpa_supplicant & 5.15-only ko loaders in RAM overlay
# (keep hostapd_cli & wpa_cli intact as UNIX control-socket clients for u60-wifi-mgr!)
rm -f /newroot/usr/sbin/hostapd /newroot/usr/sbin/wpa_supplicant /newroot/etc/init.d/qwesd.init 2>/dev/null || true
cat > /newroot/etc/initscripts/start_audio_le << 'EOF'
#!/bin/sh
exit 0
EOF
chmod 0755 /newroot/etc/initscripts/start_audio_le

s0log "Prepared /newroot overlay; unmounting /stage/data and running switch_root -> /sbin/u60-mainline-init"
dmesg >> /stage/data/mainline-stage0.log 2>/dev/null || true
sync
umount /stage/data 2>/dev/null || true

umount /proc 2>/dev/null || true
umount /sys 2>/dev/null || true

exec /sbin/switch_root /newroot /sbin/u60-mainline-init
"""


STAGE1_TEMPLATE = r"""#!/bin/sh
# Stage-1 PID 1 Mainline Linux 7.3.9 Host Supervisor for U60 Pro (OpenWrt 25.12.7)
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
umask 022

BOOT_MODE="__BOOT_MODE__"
CUSTOM_BASE="/data/openwrt-custom"
ROOTFS="$CUSTOM_BASE/current"
ML_OV="$CUSTOM_BASE/mainline-overlay"
STATE_DIR="$CUSTOM_BASE/state"

klog() {
    printf '[u60-ml-init] %s\n' "$*" > /dev/kmsg 2>/dev/null || true
    if [ -d /data/openwrt-custom ]; then
        printf '[%s] %s\n' "$(cut -d' ' -f1 /proc/uptime 2>/dev/null || echo ?)" "$*" >> /data/mainline-stage1.log 2>/dev/null || true
    fi
}

msleep() {
    usleep "${1}000" 2>/dev/null || sleep "0.$(printf '%03d' "$1")" 2>/dev/null || sleep 1
}

mkdir -p /proc /sys /dev /tmp /run /var/run /data /firmware /persist /cache /usr/zte_web /etc_ro/manufacture /ztebat
[ -d /proc/1 ] || mount -t proc proc /proc 2>/dev/null || true
[ -d /sys/class ] || mount -t sysfs sysfs /sys 2>/dev/null || true
[ -c /dev/zero ] || mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mkdir -p /dev/pts /dev/shm /dev/binderfs /dev/ffs-diag /dev/usb-ffs/adb
grep -q ' /dev/pts ' /proc/mounts 2>/dev/null || mount -t devpts devpts /dev/pts 2>/dev/null || true
grep -q ' /tmp ' /proc/mounts 2>/dev/null || mount -t tmpfs -o nosuid,nodev,noatime tmpfs /tmp 2>/dev/null || true
mkdir -p /sys/kernel/config /sys/kernel/debug /sys/fs/pstore /sys/fs/cgroup /sys/fs/bpf
mount -t configfs configfs /sys/kernel/config 2>/dev/null || true
mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null || true
mount -t pstore pstore /sys/fs/pstore 2>/dev/null || true
mount -t cgroup2 cgroup2 /sys/fs/cgroup 2>/dev/null || true
mount -t bpf bpffs /sys/fs/bpf 2>/dev/null || true
mount -t binder binder /dev/binderfs 2>/dev/null || true
chmod 0666 /dev/binderfs/* 2>/dev/null || true
ln -sfn /dev/binderfs/binder /dev/binder
ln -sfn /dev/binderfs/hwbinder /dev/hwbinder
ln -sfn /dev/binderfs/vndbinder /dev/vndbinder

BOOT_SLOT="_a"
if grep -qE 'SLOT_SUFFIX=_b|root=/dev/mmcblk0p60' /proc/cmdline 2>/dev/null; then
    BOOT_SLOT="_b"
fi

ip link set lo up 2>/dev/null || ifconfig lo 127.0.0.1 up 2>/dev/null || true
klog "PID 1 Mainline Host Supervisor starting (mode=$BOOT_MODE, slot=$BOOT_SLOT, kernel=$(uname -r))"

# 1. Populate /dev/disk/by-partlabel/* and /dev/block/bootdevice/by-name/*
mkdir -p /dev/disk/by-partlabel /dev/block/bootdevice/by-name
for uev in /sys/block/mmcblk0/mmcblk0p*/uevent; do
    [ -f "$uev" ] || continue
    dn=""; pn=""
    while IFS='=' read -r k v; do
        case "$k" in
            DEVNAME) dn="$v" ;;
            PARTNAME) pn="$v" ;;
        esac
    done < "$uev"
    if [ -n "$dn" ] && [ -n "$pn" ] && [ -b "/dev/$dn" ]; then
        ln -sfn "/dev/$dn" "/dev/disk/by-partlabel/$pn"
        ln -sfn "/dev/$dn" "/dev/block/bootdevice/by-name/$pn"
        case "$pn" in
            boot|modem|system|ztedata|tz|qhee|hyp|abl|aop|devcfg|xbl|cpucp|ipa_fw|qupfw|uefi|cmnlib64|keymaster|shrm|multi_oem|aop_devcfg|tz_devcfg|xbl_config|xbl_ramdump)
                [ -e "/dev/block/bootdevice/by-name/${pn}_a" ] || \
                    ln -sfn "/dev/$dn" "/dev/block/bootdevice/by-name/${pn}_a"
                ;;
        esac
    fi
done
# /sbin/abctl calls setgid(6) + setuid(1000) before reading/writing recoveryinfo (mmcblk0p46)
chown 0:6 /dev/mmcblk0 /dev/mmcblk0p* 2>/dev/null || true
chmod 0660 /dev/mmcblk0 /dev/mmcblk0p46 2>/dev/null || true
if [ ! -e /dev/disk/by-partlabel/fsc ]; then
    dd if=/dev/zero of=/tmp/empty_fsc bs=4096 count=1 >/dev/null 2>&1 || true
    ln -sfn /tmp/empty_fsc /dev/disk/by-partlabel/fsc
fi

# 2. Mount /data immediately and start 60 FPS Mwrt bootsplash before secondary partition mounts
mount -t ext4 -o rw,relatime /dev/block/bootdevice/by-name/userdata /data 2>/dev/null || \
    mount -t ext4 -o rw,relatime /dev/mmcblk0p68 /data 2>/dev/null || true
echo "=== STAGE-1 START mode=$BOOT_MODE kernel=$(uname -a) ===" > /data/mainline-stage1.log 2>/dev/null || true
klog "Mounted /data (userdata)"
mkdir -p "$STATE_DIR"

_pon_ev="$(tr -d ' \t\r\n' < /sys/class/power/zte_power/event_power_on_event 2>/dev/null || true)"
_pon_boot="$(tr -d ' \t\r\n' < /sys/class/power/zte_power/boot 2>/dev/null || true)"
_had_poff_once=0
if [ -f "$STATE_DIR/poweroff_charger_once" ]; then
    rm -f "$STATE_DIR/poweroff_charger_once" 2>/dev/null || true
    sync
    _had_poff_once=1
fi
_is_offmode_charger=0
if grep -qiE '(^|[[:space:]])(androidboot\.mode|zte\.bootmode)=charger([[:space:]]|$)' /proc/cmdline 2>/dev/null; then
    _is_offmode_charger=1
elif [ "$_pon_ev" = "2" ] || [ "$_pon_boot" = "0x2" ] || [ "$_pon_boot" = "2" ] || [ "$_had_poff_once" = "1" ]; then
    _is_offmode_charger=1
fi

_splash_started=0
[ -s /tmp/.u60-boot-stage ] || echo "0|初始化系统环境" > /tmp/.u60-boot-stage
if [ "$_is_offmode_charger" = "1" ]; then
    killall u60-bootsplash 2>/dev/null || true
elif pidof u60-bootsplash >/dev/null 2>&1; then
    pidof u60-bootsplash | awk '{print $1}' > /tmp/.u60-bootsplash.pid 2>/dev/null || true
    _splash_started=1
else
    for _bs in /usr/sbin/u60-bootsplash "$CUSTOM_BASE/bin/u60-bootsplash" "$ROOTFS/usr/sbin/u60-bootsplash"; do
        if [ -x "$_bs" ]; then
            LD_LIBRARY_PATH="$ROOTFS/usr/lib:$ROOTFS/lib:/usr/lib:/lib" "$_bs" >/dev/null 2>&1 </dev/null &
            echo "$!" > /tmp/.u60-bootsplash.pid
            _splash_started=1
            break
        fi
    done
fi

# Rotate previous Mainline 7.3.9 persistent flight-recorder logs in $STATE_DIR (visible in both 7.3.9 & 5.15!)
[ -s "$STATE_DIR/ml-kmsg.log" ] && cp -pf "$STATE_DIR/ml-kmsg.log" "$STATE_DIR/ml-kmsg.prev.log" 2>/dev/null || true
[ -s "$STATE_DIR/ml-wifi-diag.log" ] && cp -pf "$STATE_DIR/ml-wifi-diag.log" "$STATE_DIR/ml-wifi-diag.prev.log" 2>/dev/null || true
: > "$STATE_DIR/ml-kmsg.log" 2>/dev/null || true
printf '=== ML-WIFI-DIAG START %s (mode=%s) ===\n' "$(uname -a)" "$BOOT_MODE" > "$STATE_DIR/ml-wifi-diag.log" 2>/dev/null || true
dd if=/dev/kmsg bs=8192 >> "$STATE_DIR/ml-kmsg.log" 2>/dev/null </dev/null &
KMSG_REC_PID=$!

# Archive any preserved pstore/ramoops records from the previous boot before continuing
if ls /sys/fs/pstore/* >/dev/null 2>&1; then
    [ -f /data/mainline-pstore-last.log ] && cp -pf /data/mainline-pstore-last.log /data/mainline-pstore-prev.log 2>/dev/null || true
    [ -f "$STATE_DIR/ml-pstore-last.log" ] && cp -pf "$STATE_DIR/ml-pstore-last.log" "$STATE_DIR/ml-pstore-prev.log" 2>/dev/null || true
    {
        echo "=== PSTORE ARCHIVE AT STAGE-1 START ($(uname -a)) ==="
        for pf in /sys/fs/pstore/*; do
            [ -f "$pf" ] || continue
            echo "--- $pf ($(wc -c < "$pf" 2>/dev/null || echo 0) B) ---"
            cat "$pf" 2>/dev/null || true
            echo ""
        done
    } > /data/mainline-pstore-last.log 2>/dev/null || true
    cp -pf /data/mainline-pstore-last.log "$STATE_DIR/ml-pstore-last.log" 2>/dev/null || true
    rm -f /sys/fs/pstore/dmesg-ramoops-* /sys/fs/pstore/console-ramoops-* 2>/dev/null || true
    sync
    klog "Archived /sys/fs/pstore/* to $STATE_DIR/ml-pstore-last.log"
fi
if [ "$BOOT_SLOT" = "_b" ]; then
    mount -t vfat -o ro,relatime /dev/block/bootdevice/by-name/modem_b /firmware 2>/dev/null || \
        mount -t vfat -o ro,relatime /dev/mmcblk0p2 /firmware 2>/dev/null || \
        mount -t vfat -o ro,relatime /dev/block/bootdevice/by-name/modem /firmware 2>/dev/null || \
        mount -t vfat -o ro,relatime /dev/mmcblk0p1 /firmware 2>/dev/null || true
else
    mount -t vfat -o ro,relatime /dev/block/bootdevice/by-name/modem /firmware 2>/dev/null || \
        mount -t vfat -o ro,relatime /dev/mmcblk0p1 /firmware 2>/dev/null || true
fi
[ -b /dev/block/bootdevice/by-name/cache ] && \
    mount -t ext4 -o rw,nosuid,nodev,noatime /dev/block/bootdevice/by-name/cache /cache 2>/dev/null || true
if [ "$BOOT_SLOT" = "_b" ] && [ -b /dev/block/bootdevice/by-name/ztedata_b ]; then
    mount -t ext4 -o ro,nosuid,nodev,noexec,noatime /dev/block/bootdevice/by-name/ztedata_b /usr/zte_web 2>/dev/null || \
        mount -t ext4 -o ro,nosuid,nodev,noexec,noatime /dev/block/bootdevice/by-name/ztedata /usr/zte_web 2>/dev/null || true
elif [ -b /dev/block/bootdevice/by-name/ztedata ]; then
    mount -t ext4 -o ro,nosuid,nodev,noexec,noatime /dev/block/bootdevice/by-name/ztedata /usr/zte_web 2>/dev/null || true
fi
[ -b /dev/block/bootdevice/by-name/manufacture ] && \
    mount -t ext4 -o ro,nosuid,nodev,noexec,noatime /dev/block/bootdevice/by-name/manufacture /etc_ro/manufacture 2>/dev/null || true
[ -b /dev/block/bootdevice/by-name/ztebat ] && \
    mount -t ext4 -o ro,nosuid,nodev,noexec,noatime /dev/block/bootdevice/by-name/ztebat /ztebat 2>/dev/null || true
if [ -r /ztebat/charging_cycle_record ] && [ -w /sys/class/power/zte_power/battery_zte/charging_cycles_record ]; then
    _zcyc="$(tr -dc '0-9' < /ztebat/charging_cycle_record 2>/dev/null || echo 0)"
    case "$_zcyc" in ''|0) ;; *) echo $(( _zcyc / 100 )) > /sys/class/power/zte_power/battery_zte/charging_cycles_record 2>/dev/null || true ;; esac
fi

if [ "$BOOT_MODE" = "test" ]; then
    mkdir -p /tmp/persist_ro /tmp/persist_shadow
    if mount -t ext4 -o ro /dev/block/bootdevice/by-name/persist /tmp/persist_ro 2>/dev/null; then
        cp -a /tmp/persist_ro/. /tmp/persist_shadow/ 2>/dev/null || true
        umount /tmp/persist_ro 2>/dev/null || true
    fi
    mount --bind /tmp/persist_shadow /persist 2>/dev/null || true
else
    mount -t ext4 -o rw,relatime /dev/block/bootdevice/by-name/persist /persist 2>/dev/null || true
fi
mkdir -p /data/persist /data/tombstones/modem /data/tombstones/lpass "$STATE_DIR"
if [ "$BOOT_MODE" = "test" ]; then
    mkdir -p /tmp/tombstones_shadow/modem /tmp/tombstones_shadow/lpass
    chown -R 1000:1000 /tmp/tombstones_shadow 2>/dev/null || true
    mount --bind /tmp/tombstones_shadow /data/tombstones 2>/dev/null || true
fi

# Symlink MPSS firmware into /lib/firmware/qcom/sdx75 for qcom_q6v5_pas
mkdir -p /lib/firmware/qcom/sdx75 /lib/firmware/updates
if [ -d /firmware/image ]; then
    for f in /firmware/image/*; do
        [ -e "$f" ] || continue
        bn="${f##*/}"
        [ -e "/lib/firmware/$bn" ] || ln -sfn "$f" "/lib/firmware/$bn" 2>/dev/null || true
        ln -sfn "$f" "/lib/firmware/qcom/sdx75/$bn" 2>/dev/null || true
    done
fi

echo "custom" > /tmp/.u60-boot-decision

run_host_qmicli() {
    if [ -x "$ROOTFS/usr/bin/qmicli" ] && [ -x "$ROOTFS/lib/ld-musl-aarch64.so.1" ]; then
        "$ROOTFS/lib/ld-musl-aarch64.so.1" --library-path "$ROOTFS/usr/lib:$ROOTFS/lib" "$ROOTFS/usr/bin/qmicli" "$@" >/dev/null 2>&1 || true
    elif command -v qmicli >/dev/null 2>&1; then
        qmicli "$@" >/dev/null 2>&1 || true
    fi
}

start_mpss_subsys() {
    [ "${_mpss_started:-0}" = "1" ] && return 0
    [ "${_is_offmode_charger:-0}" = "1" ] || echo "1|初始化基带" > /tmp/.u60-boot-stage 2>/dev/null || true
    echo enabled > /sys/class/remoteproc/remoteproc0/recovery 2>/dev/null || true
    if [ "$BOOT_MODE" = "test" ]; then
        /usr/sbin/rmtfs -P -r -s </dev/null >/tmp/rmtfs.log 2>&1 &
    else
        /usr/sbin/rmtfs -P -s </dev/null >/tmp/rmtfs.log 2>&1 &
    fi
    /usr/sbin/tftp_server </dev/null >/tmp/tftp.log 2>&1 &
    msleep 200
    echo start > /sys/class/remoteproc/remoteproc0/state 2>/dev/null || true
    _mpss_started=1
    klog "Booted remoteproc0 (state=$(cat /sys/class/remoteproc/remoteproc0/state 2>/dev/null))"
}

# 3. Off-Mode Quiet Fast Charge Gate (PMK8550 CBLPWR / androidboot.mode=charger / poweroff-with-USB)
if [ "$_is_offmode_charger" = "1" ]; then
    [ -w /sys/kernel/u60_failsafe/confirm ] && echo 1 > /sys/kernel/u60_failsafe/confirm 2>/dev/null || true
    echo "persistent" > /tmp/.u60-offmode-charger
    echo "OFF_MODE_CHARGER" > "$STATE_DIR/last_boot_status" 2>/dev/null || true
    sync
    for _gov in /sys/devices/system/cpu/cpufreq/policy*/scaling_governor; do
        [ -w "$_gov" ] && echo powersave > "$_gov" 2>/dev/null || true
    done
    klog "Entering quiet off-mode fast charging (pon_ev=${_pon_ev:-?}, boot=${_pon_boot:-?}, poff_once=$_had_poff_once)"
    for _bs in /usr/sbin/u60-bootsplash "$CUSTOM_BASE/bin/u60-bootsplash" "$ROOTFS/usr/sbin/u60-bootsplash"; do
        if [ -x "$_bs" ]; then
            LD_LIBRARY_PATH="$ROOTFS/usr/lib:$ROOTFS/lib:/usr/lib:/lib" "$_bs" --charger >/dev/null 2>&1 </dev/null &
            echo "$!" > /tmp/.u60-bootsplash.pid
            _splash_started=1
            break
        fi
    done
    # Bring up ADSP pmic_glink (dual SMB1394 fast charging + fuel gauge) with cellular RF silenced
    start_mpss_subsys
    _rf_lpm_done=0
    while [ -f /tmp/.u60-offmode-charger ]; do
        [ -f /tmp/.u60-charger-poweron ] && break
        if [ -f /tmp/.u60-charger-poweroff ]; then
            sync
            poweroff -f 2>/dev/null || reboot -f
            exit 0
        fi
        if [ "$_rf_lpm_done" = "0" ] && [ "$(cat /sys/class/remoteproc/remoteproc0/state 2>/dev/null || true)" = "running" ]; then
            run_host_qmicli -d qrtr://3 --dms-set-operating-mode=low-power
            _rf_lpm_done=1
        fi
        _bspid="$(cat /tmp/.u60-bootsplash.pid 2>/dev/null || true)"
        if [ -z "$_bspid" ] || ! kill -0 "$_bspid" 2>/dev/null; then
            [ -f /tmp/.u60-charger-poweron ] && break
            if [ -f /tmp/.u60-charger-poweroff ]; then
                sync
                poweroff -f 2>/dev/null || reboot -f
                exit 0
            fi
            for _bs in /usr/sbin/u60-bootsplash "$CUSTOM_BASE/bin/u60-bootsplash" "$ROOTFS/usr/sbin/u60-bootsplash"; do
                if [ -x "$_bs" ]; then
                    LD_LIBRARY_PATH="$ROOTFS/usr/lib:$ROOTFS/lib:/usr/lib:/lib" "$_bs" --charger >/dev/null 2>&1 </dev/null &
                    echo "$!" > /tmp/.u60-bootsplash.pid
                    _splash_started=1
                    break
                fi
            done
        fi
        [ -w /sys/kernel/u60_failsafe/confirm ] && echo 240 > /sys/kernel/u60_failsafe/confirm 2>/dev/null || true
        sleep 1
    done
    rm -f /tmp/.u60-offmode-charger /tmp/.u60-charger-poweron
    for _gov in /sys/devices/system/cpu/cpufreq/policy*/scaling_governor; do
        [ -w "$_gov" ] && echo schedutil > "$_gov" 2>/dev/null || true
    done
    run_host_qmicli -d qrtr://3 --dms-set-operating-mode=online
    klog "Power-key hold detected from off-mode charger -> seamlessly resuming Mwrt 25.12.7 boot!"
fi

# Ensure 60 FPS Mwrt u60-bootsplash is running on /dev/dri/card0 if not already started
if [ "$_splash_started" != "1" ]; then
    for _bs in /usr/sbin/u60-bootsplash "$CUSTOM_BASE/bin/u60-bootsplash" "$ROOTFS/usr/sbin/u60-bootsplash"; do
        if [ -x "$_bs" ]; then
            LD_LIBRARY_PATH="$ROOTFS/usr/lib:$ROOTFS/lib:/usr/lib:/lib" "$_bs" >/dev/null 2>&1 </dev/null &
            echo "$!" > /tmp/.u60-bootsplash.pid
            _splash_started=1
            break
        fi
    done
fi

# 4. Derive factory Wi-Fi & USB MACs and configure USB ConfigFS Gadget g1 (CDC-NCM + ffs.diag)
mac_2g="$(sed -n "/config wifi-iface 'main_2g'/,/^config /s/.*option macaddr '\([^']*\)'.*/\1/p" /etc/config/wireless 2>/dev/null | head -n 1 | tr 'A-F' 'a-f')"
mac_5g="$(sed -n "/config wifi-iface 'main_5g'/,/^config /s/.*option macaddr '\([^']*\)'.*/\1/p" /etc/config/wireless 2>/dev/null | head -n 1 | tr 'A-F' 'a-f')"
[ -n "$mac_2g" ] || mac_2g="02:52:50:00:01:fe"
[ -n "$mac_5g" ] || mac_5g="02:52:50:00:02:fe"
_m1="${mac_2g%%:*}"; _rest="${mac_2g#*:}"
_m2="${_rest%%:*}";  _rest="${_rest#*:}"
_m3="${_rest%%:*}";  _rest="${_rest#*:}"
_m4="${_rest%%:*}";  _rest="${_rest#*:}"
_m5="${_rest%%:*}"
_usb_b5="$(printf '%02x' $(( (0x${_m5:-27} + 1) & 0xff )) 2>/dev/null || echo 28)"
_usb_hb5="$(printf '%02x' $(( (0x${_m5:-27} + 2) & 0xff )) 2>/dev/null || echo 29)"
_usb_hm1="$(printf '%02x' $(( 0x${_m1:-5c} & 0xfc )) 2>/dev/null || echo 5c)"
[ "$_usb_hm1" = "00" ] && _usb_hm1="34"
_usb_pfx="${_m1}:${_m2}:${_m3}:${_m4}:${_usb_b5}"
_usb_hpfx="${_usb_hm1}:${_m2}:${_m3}:${_m4}:${_usb_hb5}"
_usb_ser="$(sed -n 's/.*androidboot\.serialno=\([^ ]*\).*/\1/p' /proc/cmdline 2>/dev/null | head -n 1)"
[ -n "$_usb_ser" ] || _usb_ser="$(tr -dc 'A-Za-z0-9' < /sys/devices/soc0/serial_number 2>/dev/null || true)"
[ -n "$_usb_ser" ] || _usb_ser="MU5250"
cat > /tmp/.u60-usb-ids <<EOF
USB_DEV_PFX='${_usb_pfx}'
USB_HOST_PFX='${_usb_hpfx}'
USB_SERIAL='${_usb_ser}'
EOF

G=/sys/kernel/config/usb_gadget/g1
mkdir -p "$G/strings/0x409" "$G/configs/c.1/strings/0x409" "$G/functions/ncm.0" "$G/functions/ffs.diag"
echo 0x19d2 > "$G/idVendor"
echo 0x1408 > "$G/idProduct"
echo 0x0519 > "$G/bcdDevice"
echo 0x0210 > "$G/bcdUSB"
echo 0x00   > "$G/bDeviceClass" 2>/dev/null || true
echo 0x00   > "$G/bDeviceSubClass" 2>/dev/null || true
echo 0x00   > "$G/bDeviceProtocol" 2>/dev/null || true
echo super-speed-plus > "$G/max_speed" 2>/dev/null || true
echo "$_usb_ser"            > "$G/strings/0x409/serialnumber"
echo "Mobile Broadband"     > "$G/strings/0x409/manufacturer"
echo "Mobile Broadband" > "$G/strings/0x409/product"
echo 1         > "$G/os_desc/use" 2>/dev/null || true
echo 0xbc      > "$G/os_desc/b_vendor_code" 2>/dev/null || true
echo "MSFT100" > "$G/os_desc/qw_sign" 2>/dev/null || true
echo "${_usb_hpfx}:fe"   > "$G/functions/ncm.0/host_addr" 2>/dev/null || true
echo "${_usb_pfx}:fc"    > "$G/functions/ncm.0/dev_addr" 2>/dev/null || true
echo 32        > "$G/functions/ncm.0/qmult" 2>/dev/null || true
echo "WINNCM"  > "$G/functions/ncm.0/os_desc/interface.ncm/compatible_id" 2>/dev/null || true
echo ""        > "$G/functions/ncm.0/os_desc/interface.ncm/sub_compatible_id" 2>/dev/null || true
echo "CDC_NCM" > "$G/configs/c.1/strings/0x409/configuration"
echo 0x80      > "$G/configs/c.1/bmAttributes" 2>/dev/null || true
echo 500       > "$G/configs/c.1/MaxPower" 2>/dev/null || true
ln -sfn "$G/functions/ncm.0" "$G/configs/c.1/f1"
ln -sfn "$G/configs/c.1" "$G/os_desc/c.1" 2>/dev/null || true
mount -t functionfs diag /dev/ffs-diag 2>/dev/null || true

if [ -x "$ROOTFS/usr/libexec/u60-usb-switch.sh" ] && [ -f /sbin/usb/compositions/usb_switch ]; then
    mount --bind "$ROOTFS/usr/libexec/u60-usb-switch.sh" /sbin/usb/compositions/usb_switch 2>/dev/null || true
fi

UDC_NAME="$(ls -1 /sys/class/udc 2>/dev/null | head -n 1 || true)"
if [ -n "$UDC_NAME" ]; then
    echo "$UDC_NAME" > "$G/UDC" 2>/dev/null || true
    for pctl in /sys/bus/platform/devices/a600000.dwc3/power/control /sys/bus/platform/devices/a600000.usb/power/control /sys/class/udc/*/device/power/control; do
        [ -w "$pctl" ] && echo on > "$pctl" 2>/dev/null || true
    done
    klog "Bound USB CDC-NCM gadget to UDC=$UDC_NAME"
fi

# 5. Start rmtfs + tftp_server and boot SDX75 MPSS remoteproc0 (no-op if already started in off-mode charger)
start_mpss_subsys

# 6. Prepare ath12k Wi-Fi 7 interfaces (wlan0 + wlan2) & rmnet_ipa0 (fast 150ms polling)
echo "2|加载 Wi-Fi 7 驱动" > /tmp/.u60-boot-stage
w_try=0
while [ ! -d /sys/class/net/wlan0 ] && [ "$w_try" -lt 100 ]; do
    w_try=$((w_try + 1))
    msleep 150
done
if [ -d /sys/class/net/wlan0 ]; then
    ip link set dev wlan0 down 2>/dev/null || true
    ip link set dev wlan0 address "$mac_2g" 2>/dev/null || true
    if [ ! -d /sys/class/net/wlan2 ]; then
        iw dev wlan0 interface add wlan2 type __ap 2>/dev/null || \
            "$ROOTFS/lib/ld-musl-aarch64.so.1" --library-path "$ROOTFS/usr/lib:$ROOTFS/lib" "$ROOTFS/usr/sbin/iw" dev wlan0 interface add wlan2 type __ap 2>/dev/null || true
    fi
    if [ -d /sys/class/net/wlan2 ]; then
        ip link set dev wlan2 down 2>/dev/null || true
        ip link set dev wlan2 address "$mac_5g" 2>/dev/null || true
    fi
fi

# Wait up to 6s for MPSS + IPAv6.0 rmnet_ipa0 so disable_ipv6=1 is set before OpenWrt starts
ipa_try=0
while [ ! -d /sys/class/net/rmnet_ipa0 ] && [ "$ipa_try" -lt 40 ]; do
    ipa_try=$((ipa_try + 1))
    msleep 150
done
[ -f /proc/sys/net/ipv6/conf/rmnet_ipa0/disable_ipv6 ] && \
    echo 1 > /proc/sys/net/ipv6/conf/rmnet_ipa0/disable_ipv6 2>/dev/null || true

# Prepare OverlayFS for Mwrt 25.12.7 rootfs (persistent /data/openwrt-custom/overlay-rw in prod; RAM in test)
mkdir -p "$ML_OV" /tmp/u60-owrt-merged
if [ "$BOOT_MODE" = "prod" ] && [ -d "$CUSTOM_BASE" ]; then
    OV_BASE="$CUSTOM_BASE/overlay-rw"
    OV_UPPER="$OV_BASE/upper"
    OV_WORK="$OV_BASE/work"
    _cur_rf_target="$(readlink "$ROOTFS" 2>/dev/null || echo "$ROOTFS")"
    _old_rf_target="$(cat "$STATE_DIR/overlay_base_target" 2>/dev/null || true)"
    if [ -n "$_old_rf_target" ] && [ "$_old_rf_target" != "$_cur_rf_target" ] && [ -d "$OV_UPPER" ]; then
        klog "Base rootfs changed ($_old_rf_target -> $_cur_rf_target): migrating /etc user configs and resetting overlay-rw"
        _mig="/tmp/.u60-ov-mig"
        rm -rf "$_mig"
        mkdir -p "$_mig"
        for _kp in etc/config etc/tailscale etc/dropbear etc/crontabs etc/shadow etc/sysupgrade.conf; do
            if [ -e "$OV_UPPER/$_kp" ]; then
                mkdir -p "$_mig/$(dirname "$_kp")"
                cp -af "$OV_UPPER/$_kp" "$_mig/$_kp" 2>/dev/null || true
            fi
        done
        rm -rf "$OV_UPPER" "$OV_WORK"
        mkdir -p "$OV_UPPER" "$OV_WORK"
        cp -af "$_mig/." "$OV_UPPER/" 2>/dev/null || true
        rm -rf "$_mig"
    fi
    mkdir -p "$OV_UPPER" "$OV_WORK"
    rm -rf "$OV_UPPER/tmp" "$OV_UPPER/run" "$OV_WORK"/* 2>/dev/null || true
    [ -d "$OV_UPPER/var" ] && [ ! -L "$OV_UPPER/var" ] && rm -rf "$OV_UPPER/var" 2>/dev/null || true
    echo "$_cur_rf_target" > "$STATE_DIR/overlay_base_target" 2>/dev/null || true
    OV_KIND="Persistent"
else
    OV_UPPER="/tmp/u60-owrt-rw/upper"
    OV_WORK="/tmp/u60-owrt-rw/work"
    mkdir -p "$OV_UPPER" "$OV_WORK"
    OV_KIND="RAM"
fi

for _kmod_src in "$ML_OV/lib/modules/$(uname -r)" "$ROOTFS/lib/modules/$(uname -r)"; do
    if [ -d "$_kmod_src" ]; then
        mkdir -p /lib/modules
        rm -rf "/lib/modules/$(uname -r)" 2>/dev/null || true
        ln -sfn "$_kmod_src" "/lib/modules/$(uname -r)" 2>/dev/null || true
        break
    fi
done

OWRT_RUN_ROOT="/tmp/u60-owrt-merged"
if [ -n "$(ls -A "$ML_OV" 2>/dev/null || true)" ] && mount -t overlay overlay -o "lowerdir=$ML_OV:$ROOTFS,upperdir=$OV_UPPER,workdir=$OV_WORK" "$OWRT_RUN_ROOT" 2>/dev/null; then
    klog "Mounted $OV_KIND OverlayFS Mwrt root at $OWRT_RUN_ROOT (lower=$ML_OV:$ROOTFS upper=$OV_UPPER)"
elif mount -t overlay overlay -o "lowerdir=$ROOTFS,upperdir=$OV_UPPER,workdir=$OV_WORK" "$OWRT_RUN_ROOT" 2>/dev/null; then
    [ -n "$(ls -A "$ML_OV" 2>/dev/null || true)" ] && cp -af "$ML_OV/." "$OWRT_RUN_ROOT/" 2>/dev/null || true
    klog "Mounted $OV_KIND OverlayFS Mwrt root at $OWRT_RUN_ROOT (lower=$ROOTFS upper=$OV_UPPER)"
elif mkdir -p /tmp/u60-owrt-rw/upper /tmp/u60-owrt-rw/work && mount -t overlay overlay -o "lowerdir=$ROOTFS,upperdir=/tmp/u60-owrt-rw/upper,workdir=/tmp/u60-owrt-rw/work" "$OWRT_RUN_ROOT" 2>/dev/null; then
    [ -n "$(ls -A "$ML_OV" 2>/dev/null || true)" ] && cp -af "$ML_OV/." "$OWRT_RUN_ROOT/" 2>/dev/null || true
    klog "WARN: Persistent overlay mount failed; fell back to RAM OverlayFS at $OWRT_RUN_ROOT"
else
    klog "FATAL: Failed to mount Mwrt OverlayFS!"
    reboot -f
fi

mkdir -p "$OWRT_RUN_ROOT/proc" "$OWRT_RUN_ROOT/sys" "$OWRT_RUN_ROOT/dev" "$OWRT_RUN_ROOT/tmp" \
    "$OWRT_RUN_ROOT/data/openwrt-custom" "$OWRT_RUN_ROOT/etc/dropbear" \
    "$OWRT_RUN_ROOT/usr/bin" "$OWRT_RUN_ROOT/usr/sbin"

# Ensure A/B slot-aware u60-bootctl is available at /usr/bin/u60-bootctl & /usr/sbin/u60-bootctl
for _bctl_src in "$CUSTOM_BASE/bin/u60-bootctl" /usr/bin/u60-bootctl; do
    if [ -x "$_bctl_src" ]; then
        if ! cmp -s "$_bctl_src" "$OWRT_RUN_ROOT/usr/bin/u60-bootctl" 2>/dev/null; then
            cp -pf "$_bctl_src" "$OWRT_RUN_ROOT/usr/bin/u60-bootctl" 2>/dev/null || true
            chmod 0755 "$OWRT_RUN_ROOT/usr/bin/u60-bootctl" 2>/dev/null || true
        fi
        [ -L "$OWRT_RUN_ROOT/usr/sbin/u60-bootctl" ] || ln -sfn /usr/bin/u60-bootctl "$OWRT_RUN_ROOT/usr/sbin/u60-bootctl" 2>/dev/null || true
        break
    fi
done

# Sync Dropbear host key & mainline test SSH key into overlay
if [ -f "$STATE_DIR/dropbear_ed25519_host_key" ]; then
    if ! cmp -s "$STATE_DIR/dropbear_ed25519_host_key" "$OWRT_RUN_ROOT/etc/dropbear/dropbear_ed25519_host_key" 2>/dev/null; then
        cp -pf "$STATE_DIR/dropbear_ed25519_host_key" "$OWRT_RUN_ROOT/etc/dropbear/dropbear_ed25519_host_key" 2>/dev/null || true
        chmod 600 "$OWRT_RUN_ROOT/etc/dropbear/dropbear_ed25519_host_key" 2>/dev/null || true
    fi
fi
if [ "$BOOT_MODE" = "test" ] && [ -f /etc/u60-mainline-authorized-key ]; then
    if ! grep -qF "$(cat /etc/u60-mainline-authorized-key)" "$OWRT_RUN_ROOT/etc/dropbear/authorized_keys" 2>/dev/null; then
        cat /etc/u60-mainline-authorized-key >> "$OWRT_RUN_ROOT/etc/dropbear/authorized_keys"
        chmod 600 "$OWRT_RUN_ROOT/etc/dropbear/authorized_keys"
    fi
fi

if [ -f "$OWRT_RUN_ROOT/etc/config/dhcp" ] && grep -qE "list server '127\\.0\\.0\\.1#|option noresolv '1'" "$OWRT_RUN_ROOT/etc/config/dhcp" 2>/dev/null; then
    sed -i \
        -e "/list server '127\\.0\\.0\\.1#/d" \
        -e "s/option noresolv '1'/option noresolv '0'/g" \
        "$OWRT_RUN_ROOT/etc/config/dhcp" 2>/dev/null || true
fi
if [ -f "$OWRT_RUN_ROOT/etc/config/firewall" ]; then
    if [ ! -f "$STATE_DIR/ipa-accel.disabled" ]; then
        if grep -q "option flow_offloading " "$OWRT_RUN_ROOT/etc/config/firewall" 2>/dev/null; then
            sed -i "s/option flow_offloading '0'/option flow_offloading '1'/g" "$OWRT_RUN_ROOT/etc/config/firewall" 2>/dev/null || true
        else
            sed -i "/config defaults/a\\\toption flow_offloading '1'" "$OWRT_RUN_ROOT/etc/config/firewall" 2>/dev/null || true
        fi
        if grep -q "option flow_offloading_hw " "$OWRT_RUN_ROOT/etc/config/firewall" 2>/dev/null; then
            sed -i "s/option flow_offloading_hw '0'/option flow_offloading_hw '1'/g" "$OWRT_RUN_ROOT/etc/config/firewall" 2>/dev/null || true
        else
            sed -i "/config defaults/a\\\toption flow_offloading_hw '1'" "$OWRT_RUN_ROOT/etc/config/firewall" 2>/dev/null || true
        fi
    else
        sed -i \
            -e "s/option flow_offloading '1'/option flow_offloading '0'/g" \
            -e "s/option flow_offloading_hw '1'/option flow_offloading_hw '0'/g" \
            "$OWRT_RUN_ROOT/etc/config/firewall" 2>/dev/null || true
    fi
fi
if [ ! -f "$STATE_DIR/wifi-txpower-30dbm-ml.migrated" ]; then
    for _wcfg in "$ROOTFS/etc/config/u60_wifi" "$OWRT_RUN_ROOT/etc/config/u60_wifi"; do
        if [ -f "$_wcfg" ]; then
            sed -i "s/option txpower '14'/option txpower '30'/g" "$_wcfg" 2>/dev/null || true
        fi
    done
    echo 1 > "$STATE_DIR/wifi-txpower-30dbm-ml.migrated" 2>/dev/null || true
    echo 1 > "$STATE_DIR/wifi-txpower-30dbm.migrated" 2>/dev/null || true
fi

# 7. Launch OpenWrt 25.12.7 procd inside private mount namespace
UNSHARE_BIN="unshare"
for _ub in "$CUSTOM_BASE/bin/unshare" "$OWRT_RUN_ROOT/usr/bin/unshare" "$ROOTFS/usr/bin/unshare" "/usr/local/lib/openssh-b31/bin/unshare"; do
    if [ -x "$_ub" ]; then
        UNSHARE_BIN="$_ub"
        break
    fi
done

echo "3|启动核心网络服务" > /tmp/.u60-boot-stage
klog "Launching Mwrt 25.12.7 procd from $OWRT_RUN_ROOT via $UNSHARE_BIN"
"$UNSHARE_BIN" --mount --propagation private -- /bin/sh -c '
    set -eu
    umask 022
    R="'"$OWRT_RUN_ROOT"'"
    chmod 0755 "$R" 2>/dev/null || :
    mount --bind "$R" "$R"
    mount -t tmpfs -o mode=1777,nosuid,nodev,noatime,size=256M tmpfs "$R/tmp"
    mkdir -p -m 0755 "$R/tmp/run" "$R/tmp/lock" "$R/tmp/log" "$R/tmp/state" "$R/tmp/resolv.conf.d"
    [ -f "$R/tmp/resolv.conf.d/resolv.conf.auto" ] || : > "$R/tmp/resolv.conf.d/resolv.conf.auto"
    ln -snf /tmp/resolv.conf.d/resolv.conf.auto "$R/tmp/resolv.conf"
    [ -f /tmp/.u60-usb-ids ] && cp -pf /tmp/.u60-usb-ids "$R/tmp/.u60-usb-ids" 2>/dev/null || :
    mount --bind /proc "$R/proc"
    mount --rbind /sys "$R/sys"
    mount --rbind /dev "$R/dev"
    chmod 0666 "$R/dev/null" "$R/dev/zero" "$R/dev/random" "$R/dev/urandom" 2>/dev/null || :
    mount --bind "'"$CUSTOM_BASE"'" "$R/data/openwrt-custom"
    if [ -d /cache ]; then
        mkdir -p "$R/cache" 2>/dev/null || :
        mount --bind /cache "$R/cache" 2>/dev/null || :
    fi
    if [ ! -f "'"$STATE_DIR"'/ipa-accel.disabled" ]; then
        if [ -f "$R/usr/share/firewall4/templates/ruleset.uc" ]; then
            sed "s/meta l4proto { tcp, udp } flow offload @ft;/meta l4proto { tcp, udp } iifname != \"tailscale0\" oifname != \"tailscale0\" th dport != 53 th sport != 53 ct packets >= 4 flow offload @ft;/g" \
                "$R/usr/share/firewall4/templates/ruleset.uc" > "$R/tmp/.u60-ruleset-ml.uc" 2>/dev/null || :
            if [ -s "$R/tmp/.u60-ruleset-ml.uc" ]; then
                mount --bind "$R/tmp/.u60-ruleset-ml.uc" "$R/usr/share/firewall4/templates/ruleset.uc" 2>/dev/null || :
            fi
        fi
    fi
    # A bind mount follows hostapd -> wpad and would also intercept wpa_supplicant.
    # u60-wifi-hapd.sh already strips vendor options from mainline AP configs.
    if [ -x "$R/usr/sbin/hostapd" ] && [ ! -L "$R/usr/sbin/hostapd" ]; then
        mkdir -p "$R/tmp/.u60-hapd-orig"
        : > "$R/tmp/.u60-hapd-orig/hostapd"
        mount --bind "$R/usr/sbin/hostapd" "$R/tmp/.u60-hapd-orig/hostapd" 2>/dev/null || :
        cat > "$R/tmp/.u60-hostapd-ml.sh" << '\''HAPDEOF'\''
#!/bin/sh
for _arg in "$@"; do
    case "$_arg" in *.conf) [ -f "$_arg" ] && sed -i "/^ht2040_coex_disable=/d" "$_arg" 2>/dev/null || : ;; esac
done
exec /tmp/.u60-hapd-orig/hostapd "$@"
HAPDEOF
        chmod 0755 "$R/tmp/.u60-hostapd-ml.sh"
        mount --bind "$R/tmp/.u60-hostapd-ml.sh" "$R/usr/sbin/hostapd" 2>/dev/null || :
    fi
    echo "$$" > /tmp/.u60-custom-procd.pid
    exec env -i \
        PATH=/usr/sbin:/usr/bin:/sbin:/bin \
        HOME=/root \
        TERM=xterm-256color \
        container=u60 \
        PROCD_SUBREAPER=1 \
        chroot "$R" /sbin/procd
' >> "$STATE_DIR/procd-console.log" 2>&1 < /dev/null &
RUNNER_PID=$!

# 8. Wait up to 90s for br-lan + SSH :22 + HTTP/HTTPS :80/:443 (fast 400ms poll), enslaving usb0 immediately
healthy=0
usb_enslaved=0
# H2 fix: require SSH/HTTP only on the very first boot; later boots accept LAN+procd
# (user may legitimately disable dropbear/uhttpd via LuCI).
_first_boot=1
[ -f "$STATE_DIR/ml-first-boot-done" ] && _first_boot=0
for _sec in $(seq 1 225); do
    msleep 400
    if ! kill -0 "$RUNNER_PID" 2>/dev/null; then
        klog "CRITICAL: OpenWrt procd exited early!"
        break
    fi
    if [ -d /sys/class/net/br-lan ]; then
        for _uif in usb0 usb1 ecm0 rndis0 ncm0 eth0 eth1; do
            if [ -d "/sys/class/net/$_uif" ]; then
                [ -d "/sys/class/net/$_uif/brport" ] || ip link set dev "$_uif" master br-lan 2>/dev/null || true
                ip link set dev "$_uif" up 2>/dev/null || true
                usb_enslaved=1
            fi
        done
    fi
    has_lan=0
    ip -4 -o addr show dev br-lan scope global 2>/dev/null | grep -q 'inet [0-9]' && has_lan=1
    has_ssh=0
    awk '$4 == "0A" && $2 ~ /:0016$/ {found=1; exit 0} END {exit(found?0:1)}' /proc/net/tcp /proc/net/tcp6 2>/dev/null && has_ssh=1
    has_http=0
    awk '$4 == "0A" && ($2 ~ /:0050$/ || $2 ~ /:01BB$/) {found=1; exit 0} END {exit(found?0:1)}' /proc/net/tcp /proc/net/tcp6 2>/dev/null && has_http=1

    if [ "$has_lan" = "1" ] && { [ "$_first_boot" = "0" ] || { [ "$has_ssh" = "1" ] && [ "$has_http" = "1" ]; }; }; then
        healthy=1
        break
    fi
done

if [ "$healthy" != "1" ]; then
    klog "CRITICAL: Health check failed (lan=$has_lan ssh=$has_ssh http=$has_http) -> saving dmesg & rebooting!"
    dmesg > /data/mainline-openwrt-fail-dmesg.log 2>&1 || true
    sync
    reboot -f
fi

# Re-verify usb0 / eth* enslavement after Type-C PD SuperSpeedPlus settle
for _uif in usb0 usb1 ecm0 rndis0 ncm0; do
    if [ -d "/sys/class/net/$_uif" ]; then
        [ -d "/sys/class/net/$_uif/brport" ] || ip link set dev "$_uif" master br-lan 2>/dev/null || true
        ip link set dev "$_uif" txqueuelen 2000 up 2>/dev/null || true
    fi
done
for _eif in /sys/class/net/eth[0-9]*; do
    [ -d "$_eif" ] || continue
    ip link set dev "${_eif##*/}" master br-lan txqueuelen 2000 up 2>/dev/null || true
done

if [ "$BOOT_MODE" = "prod" ] && [ -x /sbin/abctl ]; then
    chown 0:6 /dev/mmcblk0 /dev/mmcblk0p46 2>/dev/null || true
    chmod 0660 /dev/mmcblk0 /dev/mmcblk0p46 2>/dev/null || true
    _bslot="$(/sbin/abctl --boot_slot 2>/dev/null | tr -d ' \t\r\n' || true)"
    case "$_bslot" in
        _a|_b)
            if /sbin/abctl --set_success >/dev/null 2>&1; then
                _rci_sel="$(/sbin/abctl --print_rci 2>/dev/null | awk -F': ' '/boot_set\.selected_set:/ {gsub(/[[:space:]]/, "", $2); print $2; exit}')"
                klog "A/B abctl --set_success OK (boot_slot=$_bslot selected_set=${_rci_sel:-?})"
            else
                klog "WARN: abctl --set_success returned non-zero on slot $_bslot"
            fi
            ;;
    esac
fi

echo "0" > "$STATE_DIR/boot_fail_count" 2>/dev/null || true
touch "$STATE_DIR/ml-first-boot-done" 2>/dev/null || true
rm -f "$STATE_DIR/rollback_on_fail" 2>/dev/null || true
echo "HEALTHY_MAINLINE_$(uname -r) $(date -Iseconds 2>/dev/null || date)" > "$STATE_DIR/last_boot_status" 2>/dev/null || true
echo "none" > "$STATE_DIR/last_fallback_reason" 2>/dev/null || true
if [ ! -f "$STATE_DIR/ipa-accel.disabled" ] && [ -x /usr/bin/nsenter ] && [ -f /tmp/.u60-custom-procd.pid ]; then
    (
        _ppid="$(cat /tmp/.u60-custom-procd.pid 2>/dev/null || true)"
        for _w in 1 2 3 4 5 6; do
            sleep 2
            if [ -d /sys/class/net/rmnet_data0 ] && { [ -d /sys/class/net/br-lan/lower_wlan2 ] || [ -d /sys/class/net/br-lan/lower_wlan0 ]; }; then
                [ -n "$_ppid" ] && nsenter -t "$_ppid" -m -- chroot "$OWRT_RUN_ROOT" /sbin/fw4 reload >/dev/null 2>&1 || true
                break
            fi
        done
    ) </dev/null >/dev/null 2>&1 &
fi
dmesg > /data/mainline-openwrt-boot-dmesg.log 2>&1 || true
sync
klog "U60_MAINLINE_OPENWRT_BOOT_HEALTHY (kernel=$(uname -r) mode=$BOOT_MODE br-lan UP first_boot=$_first_boot ssh=$has_ssh http=$has_http)"

# 9. Steady-state PID 1 supervisor loop
_diag_tick=0
while true; do
    if ! kill -0 "$RUNNER_PID" 2>/dev/null; then
        klog "CRITICAL: OpenWrt procd exited unexpectedly -> rebooting!"
        dmesg > /data/mainline-openwrt-exit-dmesg.log 2>&1 || true
        cp -pf /data/mainline-openwrt-exit-dmesg.log "$STATE_DIR/ml-exit-dmesg.log" 2>/dev/null || true
        sync
        reboot -f
    fi
    if [ -n "${KMSG_REC_PID:-}" ] && ! kill -0 "$KMSG_REC_PID" 2>/dev/null; then
        dd if=/dev/kmsg bs=8192 >> "$STATE_DIR/ml-kmsg.log" 2>/dev/null </dev/null &
        KMSG_REC_PID=$!
    fi
    _diag_tick=$(( _diag_tick + 1 ))
    if [ "$_diag_tick" -ge 4 ]; then
        _diag_tick=0
        _ksz="$(wc -c < "$STATE_DIR/ml-kmsg.log" 2>/dev/null || echo 0)"
        if [ "${_ksz:-0}" -gt 524288 ]; then
            cp -pf "$STATE_DIR/ml-kmsg.log" "$STATE_DIR/ml-kmsg.rot.log" 2>/dev/null || true
            : > "$STATE_DIR/ml-kmsg.log" 2>/dev/null || true
        fi
        _dsz="$(wc -c < "$STATE_DIR/ml-wifi-diag.log" 2>/dev/null || echo 0)"
        if [ "${_dsz:-0}" -gt 262144 ]; then
            cp -pf "$STATE_DIR/ml-wifi-diag.log" "$STATE_DIR/ml-wifi-diag.rot.log" 2>/dev/null || true
            : > "$STATE_DIR/ml-wifi-diag.log" 2>/dev/null || true
        fi
        if [ ! -f "$OWRT_RUN_ROOT/tmp/.u60-wifi-idle-sleeping" ]; then
            {
                printf '[up=%s load=%s] w0=%s w2=%s d_tasks=%s\n' \
                    "$(cut -d' ' -f1 /proc/uptime 2>/dev/null || echo ?)" \
                    "$(cut -d' ' -f1-3 /proc/loadavg 2>/dev/null || echo ?)" \
                    "$(cat /sys/class/net/wlan0/operstate 2>/dev/null || echo -)" \
                    "$(cat /sys/class/net/wlan2/operstate 2>/dev/null || echo -)" \
                    "$(awk '$3 == "D" {printf "%s(%s) ", $1, $2}' /proc/[0-9]*/stat 2>/dev/null || true)"
                head -n 6 /sys/kernel/debug/ipa_wdi3_stats 2>/dev/null || true
            } >> "$STATE_DIR/ml-wifi-diag.log" 2>/dev/null || true
        fi
    fi
    # Ensure usb0 stays enslaved to br-lan across USB Type-C unplug/replug
    if [ -d /sys/class/net/br-lan ] && [ -d /sys/class/net/usb0 ] && [ ! -d /sys/class/net/usb0/brport ]; then
        case "$(cat /sys/class/typec/port0/data_role 2>/dev/null || true)" in
            *"[host]"*) ;;
            *)
                ip link set dev usb0 master br-lan up 2>/dev/null || true
                ;;
        esac
    fi
    if [ "$BOOT_MODE" = "prod" ] && [ -w /sys/kernel/u60_failsafe/confirm ]; then
        if [ -d /sys/class/net/br-lan ] && \
           { [ -n "$(ls -A /sys/class/udc 2>/dev/null || true)" ] || [ -d /sys/bus/usb/devices/usb1 ]; }; then
            echo 180 > /sys/kernel/u60_failsafe/confirm 2>/dev/null || true
        fi
    fi
    sleep 15
done
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=("test", "prod"), default="test")
    ap.add_argument("--out", default=str(OUT_DIR / "initramfs-openwrt.cpio"))
    args = ap.parse_args()

    tar_files = {}
    tar_links = {}
    with tarfile.open(BASE_TAR, "r:gz") as tf:
        for m in tf:
            n = m.name.removeprefix("./").rstrip("/")
            if not n:
                continue
            if m.isfile():
                tar_files[n] = (tf.extractfile(m).read(), m.mode & 0o7777)
            elif m.issym():
                tar_links[n] = m.linkname

    # Stage-0 only needs busybox + musl libc + mainline overlay assets!
    include_files = {
        "bin/busybox": tar_files["bin/busybox"],
        "lib/libc.so": tar_files["lib/libc.so"],
        "ml-overlay/bin/u60-reboot-bootloader": (
            ((KDIR / "bin" / "u60-reboot-bootloader") if (KDIR / "bin" / "u60-reboot-bootloader").exists() else (ROOT / "bin" / "u60-reboot-bootloader")).read_bytes(),
            0o755,
        ),
        "ml-overlay/sbin/u60-mainline-init": (
            STAGE1_TEMPLATE.replace("__BOOT_MODE__", args.mode).encode("utf-8"),
            0o755,
        ),
        "ml-overlay/etc/u60-mainline-mode": (f"{args.mode}\n".encode("utf-8"), 0o644),
    }

    for sbin_tool in ("rmtfs", "qrtr-lookup", "qrtr-cfg"):
        tool_p = OUT_DIR / "bin" / sbin_tool
        assert tool_p.is_file(), f"Missing required mainline helper binary: {tool_p}"
        include_files[f"ml-overlay/usr/sbin/{sbin_tool}"] = (tool_p.read_bytes(), 0o755)
    splash_p = ROOT / "bin" / "u60-bootsplash"
    if splash_p.exists():
        include_files["ml-overlay/usr/sbin/u60-bootsplash"] = (splash_p.read_bytes(), 0o755)
    bctl_p = ROOT / "boot-dual-slot" / "u60-bootctl"
    if bctl_p.exists():
        include_files["ml-overlay/usr/bin/u60-bootctl"] = (bctl_p.read_bytes(), 0o755)
    fw_hw_dir = OUT_DIR / "fw" / "ath12k" / "WCN7850" / "hw2.0"
    assert fw_hw_dir.is_dir(), f"Missing ath12k firmware dir: {fw_hw_dir}"
    for fw_p in sorted(fw_hw_dir.iterdir()):
        if fw_p.is_file():
            include_files[f"ml-overlay/lib/firmware/ath12k/WCN7850/hw2.0/{fw_p.name}"] = (
                fw_p.read_bytes(),
                0o644,
            )
    for reg_name in ("regulatory.db", "regulatory.db.p7s"):
        reg_p = OUT_DIR / "fw" / reg_name
        if reg_p.is_file():
            include_files[f"ml-overlay/lib/firmware/{reg_name}"] = (
                reg_p.read_bytes(),
                0o644,
            )

    include_links = {
        "lib/ld-musl-aarch64.so.1": "libc.so",
        "lib/firmware": "/ml-overlay/lib/firmware",
    }
    for app in (
        "sh", "mount", "umount", "mkdir", "cp", "rm", "rmdir", "cat", "chmod",
        "chown", "ln", "dd", "sleep", "usleep", "switch_root", "chroot", "pivot_root",
        "reboot", "sync", "dmesg", "uname", "ls", "grep", "sed", "awk", "tr",
        "head", "tail", "seq", "kill", "killall", "pidof",
    ):
        include_links[f"bin/{app}"] = "/bin/busybox"
        include_links[f"sbin/{app}"] = "/bin/busybox"

    # Transitive libs for busybox
    queue = [tar_files["bin/busybox"][0]]
    visited = set()
    while queue:
        eb = queue.pop()
        for needed in parse_elf_needed(eb):
            if needed in visited:
                continue
            visited.add(needed)
            for ldir in ("lib", "usr/lib"):
                cand = f"{ldir}/{needed}"
                if cand in tar_links:
                    tgt = tar_links[cand]
                    include_links[cand] = tgt
                    real = f"{ldir}/{tgt}" if not tgt.startswith("/") else tgt.lstrip("/")
                    if real in tar_files and real not in include_files:
                        include_files[real] = tar_files[real]
                        queue.append(tar_files[real][0])
                    break
                elif cand in tar_files:
                    include_files[cand] = tar_files[cand]
                    queue.append(tar_files[cand][0])
                    break

    cpio = CpioWriter()
    for d in ("bin", "sbin", "lib", "proc", "sys", "dev", "tmp", "stage", "newroot", "ml-overlay"):
        cpio.add_dir(d, 0o755)
    cpio.add_chardev("dev/console", 5, 1, 0o600)
    cpio.add_chardev("dev/null", 1, 3, 0o666)
    cpio.add_file("init", STAGE0_INIT.encode("utf-8"), 0o755)

    # Production firmware never embeds developer SSH keys

    for p, (data, mode) in sorted(include_files.items()):
        cpio.add_file(p, data, mode if mode else 0o755)
    for p, tgt in sorted(include_links.items()):
        if p not in include_files:
            cpio.add_symlink(p, tgt)

    raw = cpio.finish()
    out_p = pathlib.Path(args.out)
    out_p.write_bytes(raw)
    print(f"[OK] Wrote {out_p} (mode={args.mode}, {len(raw)} bytes)")


if __name__ == "__main__":
    main()
