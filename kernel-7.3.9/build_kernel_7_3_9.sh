#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ==============================================================================
# Build Mainline Linux 7.3.9 + Mwrt 25.12.6 Boot Image for ZTE U60 Pro (MU5250)
#
# Usage (Ubuntu 22.04 / 24.04 with clang / lld / llvm):
#   ./kernel-7.3.9/build_kernel_7_3_9.sh prod
#   LINUX_SRC=/path/to/linux-7.3.9 ./kernel-7.3.9/build_kernel_7_3_9.sh prod
# ==============================================================================
set -euo pipefail

MODE="${1:-prod}"
KDIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$KDIR/.." && pwd)"
DL_DIR="${DL_DIR:-$ROOT/build/cache/dl}"
LINUX_VER="7.3.9"
LINUX_SRC="${LINUX_SRC:-$ROOT/build/linux-$LINUX_VER}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

mkdir -p "$DL_DIR" "$ROOT/build"

# 1. Verify factory WCN7850 firmware was extracted from the user's own U60 Pro
if [ ! -f "$KDIR/fw/ath12k/WCN7850/hw2.0/amss.bin" ] || \
   [ ! -f "$KDIR/fw/ath12k/WCN7850/hw2.0/m3.bin" ] || \
   [ ! -f "$KDIR/fw_raw/bdwlan.elf" ] || \
   [ ! -f "$KDIR/fw_raw/regdb.bin" ]; then
    cat >&2 <<'EOF'
ERROR: Missing factory WCN7850 firmware/calibration files in kernel-7.3.9/fw_raw/ and kernel-7.3.9/fw/.
This repository contains pure source code only. Please extract the factory wireless
firmware from your own ZTE U60 Pro (Stock ZTE OS) once before compiling:

  ./scripts/extract-stock-firmware.sh root@192.168.0.1
EOF
    exit 1
fi

if [ ! -f "$KDIR/fw/regulatory.db" ]; then
    echo "==> Fetching upstream wireless-regdb regulatory.db..."
    curl --fail --location --silent --show-error --retry 3 \
        --proto '=https' --proto-redir '=https' \
        -o "$KDIR/fw/regulatory.db" \
        "https://git.kernel.org/pub/scm/linux/kernel/git/wens/wireless-regdb.git/plain/regulatory.db"
fi

# 2. Download & extract Mainline Linux 7.3.9 source if not already present
if [ ! -d "$LINUX_SRC/arch/arm64" ]; then
    KTAR="$DL_DIR/linux-$LINUX_VER.tar.xz"
    if [ ! -f "$KTAR" ]; then
        echo "==> Downloading Linux $LINUX_VER source archive from kernel.org..."
        curl --fail --location --show-error --retry 3 \
            --proto '=https' --proto-redir '=https' \
            -o "$KTAR.part" \
            "https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-$LINUX_VER.tar.xz"
        mv -f "$KTAR.part" "$KTAR"
        if [ -f "$KTAR.sha256" ]; then
            (cd "$DL_DIR" && sha256sum -c "$(basename "$KTAR").sha256") || { echo "ERROR: kernel tarball sha256 mismatch" >&2; exit 1; }
        else
            echo "WARN: no $KTAR.sha256 sidecar found; kernel tarball integrity NOT verified."
        fi
    fi
    echo "==> Extracting Linux $LINUX_VER into $LINUX_SRC ..."
    mkdir -p "$LINUX_SRC"
    tar -xJf "$KTAR" --strip-components=1 -C "$LINUX_SRC"
fi

# 3. Apply unified core kernel patch + install U60 Pro (MU5250) standalone drivers & DTS
if [ ! -f "$LINUX_SRC/.u60-core-patch-applied" ]; then
    echo "==> Applying linux-7.3.9-u60pro-core.patch to $LINUX_SRC ..."
    if patch -d "$LINUX_SRC" -p1 --dry-run < "$KDIR/patches/linux-7.3.9-u60pro-core.patch" >/dev/null 2>&1; then
        patch -d "$LINUX_SRC" -p1 < "$KDIR/patches/linux-7.3.9-u60pro-core.patch" || { echo "ERROR: core kernel patch failed" >&2; exit 1; }
        touch "$LINUX_SRC/.u60-core-patch-applied"
    elif grep -q "U60_GUNYAH_EARLY_WDT" "$LINUX_SRC/arch/arm64/kernel/head.S" 2>/dev/null; then
        touch "$LINUX_SRC/.u60-core-patch-applied"
    else
        echo "ERROR: core kernel patch does not apply and tree is not patched" >&2
        exit 1
    fi
fi

cp -f "$KDIR/sdx75-zte-mu5250.dts"       "$LINUX_SRC/arch/arm64/boot/dts/qcom/sdx75-zte-mu5250.dts"
cp -f "$KDIR/qcom_gunyah_failsafe.c"     "$LINUX_SRC/drivers/watchdog/qcom_gunyah_failsafe.c"
cp -f "$KDIR/ipa_reg-v6.0.c"             "$LINUX_SRC/drivers/net/ipa/reg/ipa_reg-v6.0.c"
cp -f "$KDIR/ipa_data-v6.0.c"            "$LINUX_SRC/drivers/net/ipa/data/ipa_data-v6.0.c"
cp -f "$KDIR/ipa_wdi3_u60.h"             "$LINUX_SRC/include/linux/ipa_wdi3_u60.h"
cp -f "$KDIR/ipa_wdi3_u60.c"             "$LINUX_SRC/drivers/net/ipa/ipa_wdi3_u60.c"
cp -f "$KDIR/ath12k_wdi3_u60.c"          "$LINUX_SRC/drivers/net/wireless/ath/ath12k/wdi3_u60.c"
cp -f "$KDIR/aw9523b_bl.c"               "$LINUX_SRC/drivers/leds/aw9523b_bl.c"
cp -f "$KDIR/qcom_qpic_display.c"        "$LINUX_SRC/drivers/gpu/drm/tiny/qcom_qpic_display.c"
cp -f "$KDIR/sitronix_mu5250_ts.c"       "$LINUX_SRC/drivers/input/touchscreen/sitronix_mu5250_ts.c"
cp -f "$KDIR/mu5250_power.c"             "$LINUX_SRC/drivers/power/supply/mu5250_power.c"
cp -f "$KDIR/mu5250_qmi_thermal.c"       "$LINUX_SRC/drivers/thermal/qcom/mu5250_qmi_thermal.c"
cp -f "$KDIR/mu5250_glink_pkt.c"         "$LINUX_SRC/drivers/soc/qcom/mu5250_glink_pkt.c"
cp -f "$KDIR/mu5250_audio_bridge.c"      "$LINUX_SRC/drivers/soc/qcom/mu5250_audio_bridge.c"

# 4. Build WCN7850 board-2.bin & Stage-0/Stage-1 initramfs
python3 "$KDIR/mk_ath12k_board2.py"
python3 "$KDIR/mk_openwrt_initramfs.py" --mode "$MODE" --out "$KDIR/initramfs-mwrt-${MODE}.cpio"

# 5. Configure & compile Mainline Linux 7.3.9 Image + DTB
cp -f "$KDIR/kernel-7.3.9-u60pro.config" "$LINUX_SRC/.config"
"$LINUX_SRC/scripts/config" --file "$LINUX_SRC/.config" \
    --set-str INITRAMFS_SOURCE "$KDIR/initramfs-mwrt-${MODE}.cpio"

make -C "$LINUX_SRC" ARCH=arm64 LLVM=1 olddefconfig
make -C "$LINUX_SRC" ARCH=arm64 LLVM=1 -j"$JOBS" Image qcom/sdx75-zte-mu5250.dtb

# 6. Pack & sign AVB_LE Android Boot v2 image for Slot B
RAMOOPS_ARGS="ramoops.mem_address=0x9d200000 ramoops.mem_size=0x100000 ramoops.record_size=0x20000 ramoops.console_size=0x80000 ramoops.mem_type=0"
CMDLINE="console=ttyMSM0,115200n8 net.ifnames=0 panic=5 oops=panic hung_task_panic=1 softlockup_panic=1 ${RAMOOPS_ARGS} loglevel=6"

python3 "$KDIR/mk_bootimg.py" \
    --kernel "$LINUX_SRC/arch/arm64/boot/Image" \
    --dtb "$LINUX_SRC/arch/arm64/boot/dts/qcom/sdx75-zte-mu5250.dtb" \
    --cmdline "$CMDLINE" \
    --out "$KDIR/mwrt-7.3.9-boot.img"

mkdir -p "$ROOT/rootfs-overlay/lib/modules/7.3.9-u60pro"
cp -pf "$LINUX_SRC/modules.builtin.modinfo" "$ROOT/rootfs-overlay/lib/modules/7.3.9-u60pro/modules.builtin.modinfo" 2>/dev/null || true
echo "==> Signed Slot B boot image ready: $KDIR/mwrt-7.3.9-boot.img"
