#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the Rust NAS crypto bridge for the OpenWrt ARM64 musl target.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OPENWRT_DIR="${OPENWRT_DIR:-${REPO_ROOT}/build/work/openwrt}"
OUT_BIN_DIR="${OUT_BIN_DIR:-${REPO_ROOT}/bin}"
CRATE_DIR="$REPO_ROOT/src/u60-nas-crypto"
TARGET="aarch64-unknown-linux-musl"

command -v cargo >/dev/null 2>&1 || { echo "ERROR: cargo is required to build NAS crypto" >&2; exit 1; }
command -v rustc >/dev/null 2>&1 || { echo "ERROR: rustc is required to build NAS crypto" >&2; exit 1; }

command -v rustup >/dev/null 2>&1 || { echo "ERROR: rustup is required to install the ARM64 Rust target" >&2; exit 1; }

TC_DIR="$(find "$OPENWRT_DIR/staging_dir" -maxdepth 1 -type d -name 'toolchain-aarch64_generic_gcc-*_musl' -print -quit)"
[ -n "$TC_DIR" ] || { echo "ERROR: OpenWrt ARM64 toolchain not found under $OPENWRT_DIR/staging_dir" >&2; exit 1; }
CC="$TC_DIR/bin/aarch64-openwrt-linux-musl-gcc"
[ -x "$CC" ] || { echo "ERROR: target linker not found: $CC" >&2; exit 1; }

if ! rustup target list --installed 2>/dev/null | grep -qx "$TARGET"; then
    echo "==> Installing Rust target $TARGET"
    rustup target add "$TARGET"
fi

mkdir -p "$OUT_BIN_DIR"
echo "==> Building u60-nas-crypto for $TARGET"
CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER="$CC" \
    cargo build --manifest-path "$CRATE_DIR/Cargo.toml" --release --target "$TARGET"

src="$CRATE_DIR/target/$TARGET/release/libu60_nas_crypto.so"
[ -f "$src" ] || { echo "ERROR: missing NAS crypto output: $src" >&2; exit 1; }
cp -f "$src" "$OUT_BIN_DIR/libu60_nas_crypto.so"
"$TC_DIR/bin/aarch64-openwrt-linux-musl-strip" "$OUT_BIN_DIR/libu60_nas_crypto.so"
chmod 0755 "$OUT_BIN_DIR/libu60_nas_crypto.so"
echo "==> Wrote $OUT_BIN_DIR/libu60_nas_crypto.so"
