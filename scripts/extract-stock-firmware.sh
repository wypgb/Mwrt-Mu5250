#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ==============================================================================
# Extract Factory WCN7850 Wi-Fi 7 Firmware & Calibration from Your Own U60 Pro
#
# This repository is pure source code and does not distribute Qualcomm/ZTE
# binary firmware blobs. Before compiling Mainline Linux 7.3.9, run this script
# once against your own ZTE U60 Pro (Stock ZTE OS SSH or exported archive) to
# populate kernel-7.3.9/fw_raw/ and kernel-7.3.9/fw/ath12k/WCN7850/hw2.0/.
#
# Usage:
#   1) Pull directly over SSH from Stock ZTE OS:
#        ./scripts/extract-stock-firmware.sh root@192.168.0.1
#
#   2) Or pack on Stock ZTE WebSSH first:
#        tar -czf /tmp/u60-fw.tar.gz -C / \
#          firmware/image/kiwi/amss20.bin \
#          firmware/image/kiwi/phy_ucode20.elf \
#          firmware/image/kiwi/bdwlan.elf \
#          firmware/image/kiwi/regdb.bin \
#          lib/firmware/regulatory.db
#      then import locally:
#        ./scripts/extract-stock-firmware.sh --from-archive /path/to/u60-fw.tar.gz
# ==============================================================================
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KDIR="$REPO_ROOT/kernel-7.3.9"
RAW_DIR="$KDIR/fw_raw"
HW_DIR="$KDIR/fw/ath12k/WCN7850/hw2.0"
FW_DIR="$KDIR/fw"

TARGET_SSH="root@192.168.0.1"
FROM_ARCHIVE=""
FROM_DIR=""

usage() {
    cat <<'EOF'
Usage:
  ./scripts/extract-stock-firmware.sh [root@192.168.0.1]
  ./scripts/extract-stock-firmware.sh --from-archive /path/to/u60-fw.tar.gz
  ./scripts/extract-stock-firmware.sh --from-dir /path/to/extracted_dir
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --from-archive)
            [ "$#" -ge 2 ] || { echo "ERROR: --from-archive requires a path" >&2; exit 1; }
            FROM_ARCHIVE="$2"
            shift 2
            ;;
        --from-dir)
            [ "$#" -ge 2 ] || { echo "ERROR: --from-dir requires a directory" >&2; exit 1; }
            FROM_DIR="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            TARGET_SSH="$1"
            shift
            ;;
    esac
done

STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "$STAGE_DIR"' EXIT

if [ -n "$FROM_ARCHIVE" ]; then
    echo "==> Importing factory firmware from archive: $FROM_ARCHIVE"
    tar -xzf "$FROM_ARCHIVE" -C "$STAGE_DIR"
elif [ -n "$FROM_DIR" ]; then
    echo "==> Importing factory firmware from directory: $FROM_DIR"
    cp -a "$FROM_DIR"/. "$STAGE_DIR"/
else
    echo "==> Pulling factory WCN7850 firmware over SSH from $TARGET_SSH ..."
    ssh -o StrictHostKeyChecking=accept-new "$TARGET_SSH" '
        set -e
        R=""
        [ -d /proc/1/root/firmware/image/kiwi ] && [ ! / -ef /proc/1/root ] && R="/proc/1/root"
        MNT=""
        KIWI="${R}/firmware/image/kiwi"
        if [ -b /dev/mmcblk0p1 ]; then
            MNT="/tmp/.u60-modem-a-$$"
            mkdir -p "$MNT"
            if mount -t vfat -o ro /dev/mmcblk0p1 "$MNT" 2>/dev/null && [ -f "$MNT/image/kiwi/amss20.bin" ]; then
                KIWI="$MNT/image/kiwi"
            fi
        fi
        cleanup() {
            if [ -n "$MNT" ]; then
                umount "$MNT" 2>/dev/null || true
                rmdir "$MNT" 2>/dev/null || true
            fi
        }
        trap cleanup EXIT
        mkdir -p /tmp/.u60-fw-export-$$
        cp -pf "$KIWI/amss20.bin" /tmp/.u60-fw-export-$$/amss20.bin
        cp -pf "$KIWI/phy_ucode20.elf" /tmp/.u60-fw-export-$$/phy_ucode20.elf
        cp -pf "$KIWI/bdwlan.elf" /tmp/.u60-fw-export-$$/bdwlan.elf
        cp -pf "$KIWI/regdb.bin" /tmp/.u60-fw-export-$$/regdb.bin
        if [ -f "${R}/lib/firmware/regulatory.db" ]; then
            cp -pf "${R}/lib/firmware/regulatory.db" /tmp/.u60-fw-export-$$/regulatory.db
        fi
        tar -C /tmp/.u60-fw-export-$$ -cf - .
        rm -rf /tmp/.u60-fw-export-$$
    ' | tar -C "$STAGE_DIR" -xf -
fi

find_one() {
    local name="$1"
    find "$STAGE_DIR" -type f -name "$name" -print -quit
}

AMSS_SRC="$(find_one amss20.bin)"
[ -n "$AMSS_SRC" ] || AMSS_SRC="$(find_one amss.bin)"
M3_SRC="$(find_one phy_ucode20.elf)"
[ -n "$M3_SRC" ] || M3_SRC="$(find_one m3.bin)"
BDF_SRC="$(find_one bdwlan.elf)"
REGDB_SRC="$(find_one regdb.bin)"
WREG_SRC="$(find_one regulatory.db)"

for req_var in AMSS_SRC M3_SRC BDF_SRC REGDB_SRC; do
    if [ -z "${!req_var}" ] || [ ! -s "${!req_var}" ]; then
        echo "ERROR: Missing required factory firmware file ($req_var) in extracted files." >&2
        exit 1
    fi
done

mkdir -p "$RAW_DIR" "$HW_DIR" "$FW_DIR"
cp -pf "$AMSS_SRC"  "$HW_DIR/amss.bin"
cp -pf "$M3_SRC"    "$HW_DIR/m3.bin"
cp -pf "$BDF_SRC"   "$RAW_DIR/bdwlan.elf"
cp -pf "$REGDB_SRC" "$RAW_DIR/regdb.bin"
if [ -n "$WREG_SRC" ] && [ -s "$WREG_SRC" ]; then
    cp -pf "$WREG_SRC" "$FW_DIR/regulatory.db"
fi

python3 "$KDIR/mk_ath12k_board2.py"
echo "==> Factory WCN7850 firmware & board-2.bin prepared in $HW_DIR"
