#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ==============================================================================
# End-to-End Pure-Source Build Script for U60 Pro (MU5250) Mwrt 7.3.9
# (Mainline Linux 7.3.9 + OpenWrt 25.12.7 + Dual-Slot Stock-OS Installer)
#
# Usage (Ubuntu 22.04 / 24.04 x86_64 or arm64 with clang / lld / llvm):
#   1. ./scripts/extract-stock-firmware.sh root@192.168.0.1
#   2. ./scripts/build-from-source.sh
#
# Optional flags:
#   --bins-only          Skip OpenWrt base rootfs build (reuse existing $OPENWRT_DIR)
#   --skip-kernel        Skip Linux 7.3.9 kernel build (reuse existing mwrt-7.3.9-boot.img)
#   --base-url <URL>     Embed optional local LAN HTTP server URL into release/u60-install.sh
#   --update-url <URL>   Public update-source root for release/manifest.json (defaults to --base-url)
#   --notes-file <PATH>  Release notes text embedded into release/manifest.json
# ==============================================================================
set -euo pipefail
umask 022

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [ -z "${WORK_DIR:-}" ]; then
    case "$REPO_ROOT" in
        *[[:space:]]*) WORK_DIR="${HOME:-/tmp}/.cache/u60-mwrt-work" ;;
        *) WORK_DIR="$REPO_ROOT/build/work" ;;
    esac
fi
OPENWRT_DIR="${OPENWRT_DIR:-$WORK_DIR/openwrt}"
FT_DIR="${FT_DIR:-$WORK_DIR/freetype-musl}"
OUT_BIN_DIR="$REPO_ROOT/bin"
OUT_BUILD_DIR="$REPO_ROOT/build"
KDIR="$REPO_ROOT/kernel-7.3.9"
OPENWRT_TAG="${OPENWRT_TAG:-v25.12.7}"
FT_VER="2.13.3"
JOBS="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}"

BINS_ONLY=0
SKIP_KERNEL=0
DOWNLOAD_ONLY=0
BASE_URL=""
UPDATE_URL=""
NOTES_FILE=""

while [ "$#" -gt 0 ]; do
    case "$1" in
        --download-only) DOWNLOAD_ONLY=1; shift ;;
        --bins-only)     BINS_ONLY=1; shift ;;
        --skip-kernel)   SKIP_KERNEL=1; shift ;;
        --base-url)
            [ "$#" -ge 2 ] || { echo "--base-url requires a URL argument" >&2; exit 1; }
            BASE_URL="$2"
            shift 2
            ;;
        --update-url)
            [ "$#" -ge 2 ] || { echo "--update-url requires a URL argument" >&2; exit 1; }
            UPDATE_URL="$2"
            shift 2
            ;;
        --notes-file)
            [ "$#" -ge 2 ] || { echo "--notes-file requires a path argument" >&2; exit 1; }
            NOTES_FILE="$2"
            shift 2
            ;;
        *) echo "Unknown option: $1" >&2; exit 1 ;;
    esac
done

mkdir -p "$WORK_DIR" "$OUT_BIN_DIR" "$OUT_BUILD_DIR" "$KDIR/bin"

if [ "$SKIP_KERNEL" = "0" ] && [ "$DOWNLOAD_ONLY" = "0" ]; then
    if [ ! -f "$KDIR/fw/ath12k/WCN7850/hw2.0/amss.bin" ] || \
       [ ! -f "$KDIR/fw/ath12k/WCN7850/hw2.0/m3.bin" ] || \
       [ ! -f "$KDIR/fw_raw/bdwlan.elf" ] || \
       [ ! -f "$KDIR/fw_raw/regdb.bin" ]; then
        cat >&2 <<'EOF'
ERROR: Missing factory WCN7850 wireless firmware/calibration files.
Before running ./scripts/build-from-source.sh, extract them once from your own
U60 Pro (Stock OS):

  ./scripts/extract-stock-firmware.sh root@192.168.0.1
EOF
        exit 1
    fi
fi

# Verify and cache FreeType source archive before starting long OpenWrt builds
DL_DIR="${DL_DIR:-$OUT_BUILD_DIR/cache/dl}"
mkdir -p "$DL_DIR"
export DL_DIR="$(cd "$DL_DIR" && pwd)"
FT_ARCHIVE="$DL_DIR/freetype-$FT_VER.tar.xz"
FT_SHA256="0550350666d427c74daeb85d5ac7bb353acba5f76956395995311a9c6f063289"

verify_freetype() {
    if command -v sha256sum >/dev/null 2>&1; then
        printf '%s  %s\n' "$FT_SHA256" "$1" | sha256sum -c - >/dev/null 2>&1
    else
        printf '%s  %s\n' "$FT_SHA256" "$1" | shasum -a 256 -c - >/dev/null 2>&1
    fi
}

download_freetype() (
    set -e
    if [ -f "$FT_ARCHIVE" ] && verify_freetype "$FT_ARCHIVE"; then
        echo "==> FreeType download cache verified ($FT_ARCHIVE)"
        exit 0
    fi
    rm -f "$FT_ARCHIVE"
    tmp="$(mktemp "$FT_ARCHIVE.part.XXXXXX")"
    trap 'rm -f "$tmp"' EXIT
    for url in \
        "https://download.savannah.gnu.org/releases/freetype/freetype-$FT_VER.tar.xz" \
        "https://downloads.sourceforge.net/project/freetype/freetype2/$FT_VER/freetype-$FT_VER.tar.xz" \
        "https://sources.buildroot.net/freetype/freetype-$FT_VER.tar.xz"; do
        echo "==> Downloading FreeType from $url"
        if curl --fail --location --show-error --silent --proto '=https' --proto-redir '=https' \
            --connect-timeout 15 --max-time 120 --retry 3 --retry-delay 2 --retry-all-errors \
            -o "$tmp" "$url" && verify_freetype "$tmp"; then
            mv -f "$tmp" "$FT_ARCHIVE"
            exit 0
        fi
        echo "WARNING: FreeType download or checksum failed: $url" >&2
        rm -f "$tmp"
    done
    echo "ERROR: all FreeType download sources failed" >&2
    exit 1
)

if [ "$DOWNLOAD_ONLY" = "1" ] || [ ! -f "$FT_DIR/lib/libfreetype.a" ]; then
    echo "==> Preflight: verifying FreeType source archive"
    download_freetype
fi
if [ "$DOWNLOAD_ONLY" = "1" ]; then
    exit 0
fi

# ------------------------------------------------------------------------------
# Step 1: Build OpenWrt 25.12.7 Base Rootfs & Toolchain (aarch64_generic / musl)
# ------------------------------------------------------------------------------
if [ "$BINS_ONLY" = "0" ]; then
    echo "==> [1/6] Preparing OpenWrt ($OPENWRT_TAG) source tree in $OPENWRT_DIR ..."
    if [ ! -d "$OPENWRT_DIR/.git" ]; then
        git clone --depth 1 -b "$OPENWRT_TAG" https://github.com/openwrt/openwrt.git "$OPENWRT_DIR"
    elif [ "$(git -C "$OPENWRT_DIR" describe --tags --exact-match 2>/dev/null || true)" != "$OPENWRT_TAG" ]; then
        git -C "$OPENWRT_DIR" fetch --depth 1 origin "refs/tags/$OPENWRT_TAG:refs/tags/$OPENWRT_TAG"
        git -C "$OPENWRT_DIR" checkout -f "$OPENWRT_TAG"
    fi

    pushd "$OPENWRT_DIR" >/dev/null
    ./scripts/feeds update -a
    ./scripts/feeds install -a

    if [ ! -d package/luci-theme-argon ]; then
        git clone --depth 1 https://github.com/jerrykuku/luci-theme-argon.git package/luci-theme-argon
    fi

    # Inject PR_SET_CHILD_SUBREAPER patch into procd for single-userspace namespace takeover
    mkdir -p package/system/procd/patches
    if ! cmp -s "$REPO_ROOT/patches/900-u60-subreaper-init.patch" package/system/procd/patches/900-u60-subreaper-init.patch; then
        cp -f "$REPO_ROOT/patches/900-u60-subreaper-init.patch" package/system/procd/patches/
        rm -rf build_dir/target-*/procd-*
    fi

    cp -f "$REPO_ROOT/configs/u60-b31-stage5.config" .config
    make defconfig

    echo "==> Compiling OpenWrt toolchain, target packages & rootfs (-j$JOBS)..."
    make download -j"$JOBS" || make download -j1 V=s
    make -j"$JOBS"

    RAW_ROOTFS="$(ls -1t bin/targets/armsr/armv8/*rootfs.tar.gz 2>/dev/null | head -n 1 || true)"
    if [ -z "$RAW_ROOTFS" ]; then
        echo "ERROR: Built OpenWrt rootfs.tar.gz not found under bin/targets/armsr/armv8/" >&2
        exit 1
    fi
    cp -f "$RAW_ROOTFS" "$OUT_BUILD_DIR/openwrt-25.12.7-stage5-raw-rootfs.tar.gz"

    TGT_ROOT="$(ls -d build_dir/target-aarch64_generic_musl*/root-armsr | head -n 1)"
    cp -f "$TGT_ROOT/sbin/procd" "$OUT_BIN_DIR/procd"
    if ! grep -qa 'PROCD_SUBREAPER' "$OUT_BIN_DIR/procd"; then
        echo "ERROR: Built procd ($OUT_BIN_DIR/procd) is missing PROCD_SUBREAPER patch!" >&2
        exit 1
    fi
    if [ -f "$TGT_ROOT/usr/bin/dropbearconvert" ]; then
        cp -f "$TGT_ROOT/usr/bin/dropbearconvert" "$OUT_BIN_DIR/dropbearconvert"
    else
        DBC_BIN="$(ls -1 build_dir/target-aarch64_generic_musl*/dropbear-*/dropbearconvert 2>/dev/null | head -n 1 || true)"
        [ -n "$DBC_BIN" ] && cp -f "$DBC_BIN" "$OUT_BIN_DIR/dropbearconvert" || true
    fi
    popd >/dev/null
else
    TGT_ROOT="$(ls -d "$OPENWRT_DIR"/build_dir/target-aarch64_generic_musl*/root-armsr 2>/dev/null | head -n 1 || true)"
    if [ -n "$TGT_ROOT" ]; then
        [ -f "$OUT_BIN_DIR/procd" ] || [ ! -f "$TGT_ROOT/sbin/procd" ] || cp -f "$TGT_ROOT/sbin/procd" "$OUT_BIN_DIR/procd"
        if [ ! -f "$OUT_BIN_DIR/dropbearconvert" ]; then
            if [ -f "$TGT_ROOT/usr/bin/dropbearconvert" ]; then
                cp -f "$TGT_ROOT/usr/bin/dropbearconvert" "$OUT_BIN_DIR/dropbearconvert"
            else
                DBC_BIN="$(ls -1 "$OPENWRT_DIR"/build_dir/target-aarch64_generic_musl*/dropbear-*/dropbearconvert 2>/dev/null | head -n 1 || true)"
                [ -n "$DBC_BIN" ] && cp -f "$DBC_BIN" "$OUT_BIN_DIR/dropbearconvert" || true
            fi
        fi
    fi
fi

TC_DIR="$(ls -d "$OPENWRT_DIR"/staging_dir/toolchain-aarch64_generic_gcc-*_musl | head -n 1)"
TGT_DIR="$(ls -d "$OPENWRT_DIR"/staging_dir/target-aarch64_generic_musl* | head -n 1)"
export STAGING_DIR="$OPENWRT_DIR/staging_dir"
CC="$TC_DIR/bin/aarch64-openwrt-linux-musl-gcc"
AR="$TC_DIR/bin/aarch64-openwrt-linux-musl-ar"
STRIP="$TC_DIR/bin/aarch64-openwrt-linux-musl-strip"

# ------------------------------------------------------------------------------
# Step 2: Cross-Compile Static FreeType 2.13.3 for Native 60 FPS LCD UI
# ------------------------------------------------------------------------------
if [ ! -f "$FT_DIR/lib/libfreetype.a" ]; then
    echo "==> [2/6] Cross-compiling FreeType $FT_VER static library..."
    FT_SRC="$WORK_DIR/freetype-$FT_VER"
    if [ ! -d "$FT_SRC" ]; then
        verify_freetype "$FT_ARCHIVE"
        tar -xJf "$FT_ARCHIVE" -C "$WORK_DIR"
    fi
    pushd "$FT_SRC" >/dev/null
    CC="$CC" CFLAGS="-O2 -ffunction-sections -fdata-sections -I$TGT_DIR/usr/include" \
    LDFLAGS="-L$TGT_DIR/usr/lib" \
    ./configure \
        --host=aarch64-openwrt-linux-musl \
        --prefix="$FT_DIR" \
        --enable-static --disable-shared \
        --with-zlib=yes --without-png --without-harfbuzz --without-bzip2 --without-brotli
    make -j"$JOBS"
    make install
    popd >/dev/null
else
    echo "==> [2/6] Reusing cached FreeType static library at $FT_DIR"
fi

# ------------------------------------------------------------------------------
# Step 3: Cross-Compile Custom C Daemons, Slot-A Fastboot Patcher & Screen UI
# ------------------------------------------------------------------------------
echo "==> [3/6] Cross-compiling U60 Pro custom C binaries & 60 FPS LCD UI..."
COMMON_CFLAGS=(-std=c11 -O2 -mno-outline-atomics -Wall -Wextra -ffunction-sections -fdata-sections -D_GNU_SOURCE)
QMI_CFLAGS=(
    "-I$TGT_DIR/usr/include/libqmi-glib"
    "-I$TGT_DIR/usr/include/libqrtr-glib"
    "-I$TGT_DIR/usr/include/libmbim-glib"
    "-I$TGT_DIR/usr/include/glib-2.0"
    "-I$TGT_DIR/usr/lib/glib-2.0/include"
    "-I$TGT_DIR/usr/include/gio-unix-2.0"
    "-I$TGT_DIR/usr/include"
)
QMI_LIBS=(
    "-L$TGT_DIR/usr/lib"
    "-Wl,-rpath-link,$TGT_DIR/usr/lib"
    -lqmi-glib -lqrtr-glib -lgio-2.0 -lgobject-2.0 -lglib-2.0 -pthread
)

"$CC" "${COMMON_CFLAGS[@]}" -static "$REPO_ROOT/src/u60-unshare.c" -Wl,--gc-sections -o "$OUT_BIN_DIR/unshare"
"$CC" "${COMMON_CFLAGS[@]}" -static "$REPO_ROOT/src/u60-slot-a-fastboot-patch.c" -Wl,--gc-sections -o "$OUT_BIN_DIR/u60-slot-a-fastboot-patch"
"$CC" "${COMMON_CFLAGS[@]}" -static "$REPO_ROOT/src/u60-reboot-bootloader.c" -Wl,--gc-sections -o "$OUT_BIN_DIR/u60-reboot-bootloader"
"$CC" "${COMMON_CFLAGS[@]}" "$REPO_ROOT/src/u60-ipa-ctl.c"  -Wl,--gc-sections -o "$OUT_BIN_DIR/u60-ipa-ctl"
"$CC" "${COMMON_CFLAGS[@]}" "$REPO_ROOT/src/u60-nsmount.c"  -Wl,--gc-sections -o "$OUT_BIN_DIR/u60-nsmount"

DIAG_CFLAGS=()
if [ "${U60_BUILD_DIAG_AUX:-1}" = "1" ]; then
    DIAG_CFLAGS+=(-DSIG_ENABLE_DIAG_AUX)
fi
"$CC" "${COMMON_CFLAGS[@]}" "${DIAG_CFLAGS[@]}" "$REPO_ROOT/src/u60-qmi-diag.c" -Wl,--gc-sections -ldl -lpthread -lm -o "$OUT_BIN_DIR/u60-qmi-diag"
"$CC" "${COMMON_CFLAGS[@]}" -I"$TGT_DIR/usr/include" "$REPO_ROOT/src/u60-voiced.c" \
    -Wl,--gc-sections -L"$TGT_DIR/usr/lib" -Wl,-rpath-link,"$TGT_DIR/usr/lib" \
    -lssl -lcrypto -ldl -lpthread -lm -o "$OUT_BIN_DIR/u60-voiced"
"$CC" "${COMMON_CFLAGS[@]}" "${QMI_CFLAGS[@]}" "$REPO_ROOT/src/u60-qmi-wwan.c" -Wl,--gc-sections "${QMI_LIBS[@]}" -o "$OUT_BIN_DIR/u60-qmi-wwan"
"$CC" "${COMMON_CFLAGS[@]}" "${QMI_CFLAGS[@]}" "$REPO_ROOT/src/u60-nas-ctl.c"  -Wl,--gc-sections "${QMI_LIBS[@]}" -o "$OUT_BIN_DIR/u60-nas-ctl"
"$CC" "${COMMON_CFLAGS[@]}" "$REPO_ROOT/src/u60-sim.c"                         -Wl,--gc-sections -o "$OUT_BIN_DIR/u60-sim"
"$CC" "${COMMON_CFLAGS[@]}" "$REPO_ROOT/src/u60-smtp-send.c"                   -Wl,--gc-sections -ldl -o "$OUT_BIN_DIR/u60-smtp-send"
"$CC" "${COMMON_CFLAGS[@]}" -shared -fPIC "$REPO_ROOT/src/u60-ipacm-shim.c"    -Wl,--gc-sections -ldl -lpthread -o "$OUT_BIN_DIR/libu60_ipacm_shim.so"

# Build built-in eUICC LPA (u60-lpac = lpac 2.3.0 + AF_QIPCRTR UIM APDU + OpenSSL 3 HTTPS)
LPAC_VER="2.3.0"
LPAC_SHA256="661dffbd1e9e5732dab4a0bb0a9837d4906c8c66bd748bda262fe3e8d3e420f6"
LPAC_TAR="$DL_DIR/lpac-$LPAC_VER.tar.gz"
_lpac_verify() {
    if command -v sha256sum >/dev/null 2>&1; then
        printf '%s  %s\n' "$LPAC_SHA256" "$LPAC_TAR" | sha256sum -c - >/dev/null 2>&1
    else
        printf '%s  %s\n' "$LPAC_SHA256" "$LPAC_TAR" | shasum -a 256 -c - >/dev/null 2>&1
    fi
}
if [ ! -f "$LPAC_TAR" ] || ! _lpac_verify; then
    rm -f "$LPAC_TAR"
    curl --fail --location --silent --show-error --retry 3 \
        --proto '=https' --proto-redir '=https' \
        -o "$LPAC_TAR" "https://codeload.github.com/estkme-group/lpac/tar.gz/refs/tags/v$LPAC_VER"
fi
_lpac_verify || { echo "ERROR: lpac tarball sha256 mismatch after re-download" >&2; exit 1; }
LPAC_WORK="$(mktemp -d)"
tar -xzf "$LPAC_TAR" --strip-components=1 -C "$LPAC_WORK"
patch -d "$LPAC_WORK" -p1 < "$REPO_ROOT/patches/euicc/lpac-2.3.0-stdin-and-verified-https.patch"
printf '#ifndef LPAC_VERSION_H_\n#define LPAC_VERSION_H_\n#define LPAC_VERSION "%s"\n#endif\n' "$LPAC_VER" > "$LPAC_WORK/src/version.h"
mkdir -p "$LPAC_WORK/obj"
lpac_idx=0
for lf in \
    "$LPAC_WORK"/cjson/*.c \
    "$LPAC_WORK"/euicc/*.c \
    "$LPAC_WORK"/utils/lpac/utils.c \
    "$LPAC_WORK"/driver/driver.c \
    "$LPAC_WORK"/driver/apdu/stdio.c \
    "$LPAC_WORK"/driver/apdu/at_common.c \
    "$LPAC_WORK"/driver/apdu/at.c \
    "$LPAC_WORK"/driver/http/stdio.c \
    "$LPAC_WORK"/src/*.c \
    "$LPAC_WORK"/src/applet/*.c \
    "$LPAC_WORK"/src/applet/chip/*.c \
    "$LPAC_WORK"/src/applet/notification/*.c \
    "$LPAC_WORK"/src/applet/profile/*.c \
    "$REPO_ROOT/src/u60-lpac-qmi-qrtr.c" \
    "$REPO_ROOT/src/u60-lpac-http-openssl.c"
do
    lpac_idx=$((lpac_idx + 1))
    "$CC" "${COMMON_CFLAGS[@]}" -std=gnu99 \
        -DLPAC_WITH_APDU_QMI_QRTR -DLPAC_WITH_APDU_AT -DLPAC_WITH_HTTP_CURL \
        -I"$LPAC_WORK" -I"$LPAC_WORK/euicc" -I"$LPAC_WORK/cjson" -I"$LPAC_WORK/utils" \
        -I"$LPAC_WORK/driver" -I"$LPAC_WORK/src" -I"$TGT_DIR/usr/include" \
        -c "$lf" -o "$LPAC_WORK/obj/o_${lpac_idx}.o"
done
"$CC" "${COMMON_CFLAGS[@]}" "$LPAC_WORK"/obj/*.o \
    -Wl,--gc-sections -L"$TGT_DIR/usr/lib" -Wl,-rpath-link,"$TGT_DIR/usr/lib" \
    -lssl -lcrypto -o "$OUT_BIN_DIR/u60-lpac"
rm -rf "$LPAC_WORK"

for b in unshare u60-slot-a-fastboot-patch u60-reboot-bootloader u60-ipa-ctl u60-nsmount \
         u60-qmi-diag u60-voiced u60-qmi-wwan u60-nas-ctl u60-sim u60-smtp-send \
         libu60_ipacm_shim.so u60-lpac; do
    [ -f "$OUT_BIN_DIR/$b" ] && "$STRIP" "$OUT_BIN_DIR/$b" && chmod 0755 "$OUT_BIN_DIR/$b"
done
for b in procd dropbearconvert; do
    if [ -f "$OUT_BIN_DIR/$b" ]; then
        "$STRIP" "$OUT_BIN_DIR/$b" 2>/dev/null || true
        chmod 0755 "$OUT_BIN_DIR/$b"
    fi
done
if [ -f "$OUT_BIN_DIR/procd" ] && ! grep -qa 'PROCD_SUBREAPER' "$OUT_BIN_DIR/procd"; then
    echo "ERROR: $OUT_BIN_DIR/procd is missing PROCD_SUBREAPER patch!" >&2
    exit 1
fi

verify_aarch64_elf() {
    python3 - "$@" <<'PY'
import pathlib, struct, sys
for p_str in sys.argv[1:]:
    p = pathlib.Path(p_str)
    if not p.is_file():
        raise SystemExit(f"ERROR: Expected aarch64 ELF binary missing: {p}")
    hdr = p.read_bytes()[:20]
    if len(hdr) < 20 or hdr[:6] != b"\x7fELF\x02\x01":
        raise SystemExit(
            f"ERROR: {p} is not a 64-bit little-endian ELF (first 8 bytes: {hdr[:8].hex(' ')})"
        )
    e_type, e_machine = struct.unpack_from("<HH", hdr, 16)
    if e_machine != 183 or e_type not in (2, 3):
        raise SystemExit(
            f"ERROR: {p} has unexpected ELF type={e_type} machine={e_machine} (expected ET_EXEC/ET_DYN aarch64=183)"
        )
PY
}

# Build better-speedtest from Go source if Go compiler is available
GO_BIN=""
if command -v go >/dev/null 2>&1; then
    GO_BIN="go"
elif [ -x "$OPENWRT_DIR/staging_dir/hostpkg/lib/go-cross/bin/go" ]; then
    GO_BIN="$OPENWRT_DIR/staging_dir/hostpkg/lib/go-cross/bin/go"
fi
if [ -n "$GO_BIN" ]; then
    BS_SRC="$WORK_DIR/better-speedtest-src"
    if [ ! -d "$BS_SRC/.git" ]; then
        git clone --depth 1 -b "${BS_VER:-v0.0.3}" https://github.com/Gaimoydev/better-speedtest.git "$BS_SRC"
    fi
    pushd "$BS_SRC" >/dev/null
    BS_PKG="."
    if [ -f "./cmd/better-speedtest/main.go" ]; then
        BS_PKG="./cmd/better-speedtest"
    fi
    CGO_ENABLED=0 GOOS=linux GOARCH=arm64 "$GO_BIN" build -trimpath -ldflags="-s -w" \
        -o "$OUT_BIN_DIR/better-speedtest" "$BS_PKG"
    chmod 0755 "$OUT_BIN_DIR/better-speedtest"
    popd >/dev/null
    verify_aarch64_elf "$OUT_BIN_DIR/better-speedtest"
else
    echo "NOTE: 'go' compiler not found on host; skipping optional better-speedtest backend build."
fi

OPENWRT_DIR="$OPENWRT_DIR" FT_DIR="$FT_DIR" bash "$REPO_ROOT/native-screen/build.sh" \
    "$REPO_ROOT/native-screen" \
    "$OUT_BIN_DIR/u60-screen-ui" \
    "$OUT_BIN_DIR/u60-bootsplash" \
    "$OUT_BIN_DIR/libu60_stock_hook.so"

verify_aarch64_elf \
    "$OUT_BIN_DIR/unshare" \
    "$OUT_BIN_DIR/u60-slot-a-fastboot-patch" \
    "$OUT_BIN_DIR/u60-reboot-bootloader" \
    "$OUT_BIN_DIR/u60-ipa-ctl" \
    "$OUT_BIN_DIR/u60-nsmount" \
    "$OUT_BIN_DIR/u60-qmi-diag" \
    "$OUT_BIN_DIR/u60-voiced" \
    "$OUT_BIN_DIR/u60-qmi-wwan" \
    "$OUT_BIN_DIR/u60-nas-ctl" \
    "$OUT_BIN_DIR/u60-sim" \
    "$OUT_BIN_DIR/u60-smtp-send" \
    "$OUT_BIN_DIR/libu60_ipacm_shim.so" \
    "$OUT_BIN_DIR/u60-lpac" \
    "$OUT_BIN_DIR/u60-screen-ui" \
    "$OUT_BIN_DIR/u60-bootsplash" \
    "$OUT_BIN_DIR/libu60_stock_hook.so"

# ------------------------------------------------------------------------------
# Step 4: Build NAS crypto bridge and package 3GPP pycrate Runtime
# ------------------------------------------------------------------------------
echo "==> [4/6] Building NAS crypto bridge & packaging 3GPP pycrate runtime..."
OPENWRT_DIR="$OPENWRT_DIR" OUT_BIN_DIR="$OUT_BIN_DIR" bash "$REPO_ROOT/scripts/build-nas-crypto.sh"
QRTR_SRC="$WORK_DIR/linux-msm-qrtr"
RMTFS_SRC="$WORK_DIR/linux-msm-rmtfs"
[ -d "$QRTR_SRC/.git" ]  || git clone --depth 1 https://github.com/linux-msm/qrtr.git  "$QRTR_SRC"
[ -d "$RMTFS_SRC/.git" ] || git clone --depth 1 https://github.com/linux-msm/rmtfs.git "$RMTFS_SRC"

QRTR_OBJ="$(mktemp -d)"
"$CC" -O2 -mno-outline-atomics -Wall -I"$QRTR_SRC/include" -I"$QRTR_SRC/src" -c "$QRTR_SRC/lib/logging.c" -o "$QRTR_OBJ/logging.o"
"$CC" -O2 -mno-outline-atomics -Wall -I"$QRTR_SRC/include" -I"$QRTR_SRC/src" -c "$QRTR_SRC/lib/qrtr.c"    -o "$QRTR_OBJ/qrtr.o"
"$CC" -O2 -mno-outline-atomics -Wall -I"$QRTR_SRC/include" -I"$QRTR_SRC/src" -c "$QRTR_SRC/lib/qmi.c"     -o "$QRTR_OBJ/qmi.o"
"$AR" rcs "$QRTR_OBJ/libqrtr.a" "$QRTR_OBJ/logging.o" "$QRTR_OBJ/qrtr.o" "$QRTR_OBJ/qmi.o"

"$CC" -static -O2 -mno-outline-atomics -Wall -I"$QRTR_SRC/include" -I"$QRTR_SRC/src" \
    "$QRTR_SRC/src/lookup.c" "$QRTR_OBJ/libqrtr.a" -o "$KDIR/bin/qrtr-lookup"
"$CC" -static -O2 -mno-outline-atomics -Wall -I"$QRTR_SRC/include" -I"$QRTR_SRC/src" \
    "$QRTR_SRC/src/cfg.c" "$QRTR_SRC/src/addr.c" "$QRTR_OBJ/libqrtr.a" -o "$KDIR/bin/qrtr-cfg"

RMTFS_BUILD="$(mktemp -d)"
cp -a "$RMTFS_SRC"/. "$RMTFS_BUILD"/
sed -i.bak 's|#include <sys/endian.h>|#include <endian.h>|g' "$RMTFS_BUILD"/*.c "$RMTFS_BUILD"/*.h 2>/dev/null || true
"$CC" -static -O2 -mno-outline-atomics -Wall -DANDROID -I"$QRTR_SRC/include" \
    "$RMTFS_BUILD/qmi_rmtfs.c" \
    "$RMTFS_BUILD/rmtfs.c" \
    "$RMTFS_BUILD/rproc.c" \
    "$RMTFS_BUILD/sharedmem.c" \
    "$RMTFS_BUILD/storage.c" \
    "$RMTFS_BUILD/util.c" \
    "$QRTR_OBJ/libqrtr.a" -lpthread -o "$KDIR/bin/rmtfs"
rm -rf "$QRTR_OBJ" "$RMTFS_BUILD"
for kb in qrtr-lookup qrtr-cfg rmtfs; do
    "$STRIP" "$KDIR/bin/$kb"
    chmod 0755 "$KDIR/bin/$kb"
done
cp -pf "$OUT_BIN_DIR/u60-reboot-bootloader" "$KDIR/bin/u60-reboot-bootloader"
verify_aarch64_elf \
    "$KDIR/bin/qrtr-lookup" \
    "$KDIR/bin/qrtr-cfg" \
    "$KDIR/bin/rmtfs" \
    "$KDIR/bin/u60-reboot-bootloader"

PYCRATE_SRC="$WORK_DIR/pycrate"
[ -d "$PYCRATE_SRC/.git" ] || git clone --depth 1 https://github.com/pycrate-org/pycrate.git "$PYCRATE_SRC"
PYCRATE_RAW_ZIP="$OUT_BUILD_DIR/pycrate-src.zip"
python3 "$REPO_ROOT/scripts/package-pycrate-runtime.py" "$PYCRATE_SRC" "$PYCRATE_RAW_ZIP"

SDK_PYTHON="$OPENWRT_DIR/staging_dir/hostpkg/bin/python3"
if [ -x "$SDK_PYTHON" ]; then
    "$SDK_PYTHON" -W ignore::SyntaxWarning "$REPO_ROOT/scripts/compile-signaling-runtime.py" \
        "$PYCRATE_RAW_ZIP" "$OUT_BUILD_DIR/pycrate-runtime.zip"
    export U60_SIGNALING_RUNTIME_ZIP="$OUT_BUILD_DIR/pycrate-runtime.zip"
else
    export U60_SIGNALING_RUNTIME_ZIP="$PYCRATE_RAW_ZIP"
fi

# ------------------------------------------------------------------------------
# Step 5: Build & Sign Mainline Linux 7.3.9 Boot Image (Slot B)
# ------------------------------------------------------------------------------
if [ "$SKIP_KERNEL" = "0" ]; then
    echo "==> [5/6] Building & signing Mainline Linux 7.3.9 Slot-B boot image..."
    DL_DIR="$DL_DIR" JOBS="$JOBS" bash "$KDIR/build_kernel_7_3_9.sh" prod
else
    echo "==> [5/6] Skipping kernel build (--skip-kernel); reusing $KDIR/mwrt-7.3.9-boot.img"
fi

# ------------------------------------------------------------------------------
# Step 6: Package Distributable Stock-OS Dual-Slot Installer Bundle in release/
# ------------------------------------------------------------------------------
echo "==> [6/6] Packaging Dual-Slot Stock-OS installer bundle..."
PKG_ARGS=(--base-url "$BASE_URL")
if [ -n "$UPDATE_URL" ]; then
    PKG_ARGS+=(--update-url "$UPDATE_URL")
fi
if [ -n "$NOTES_FILE" ]; then
    PKG_ARGS+=(--notes-file "$NOTES_FILE")
fi
python3 "$REPO_ROOT/scripts/package-mwrt-installer.py" "${PKG_ARGS[@]}"
echo "==> Self-compilation complete! Flashable outputs are in $REPO_ROOT/release/"
