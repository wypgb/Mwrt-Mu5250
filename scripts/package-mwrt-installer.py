#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Packages the distributable U60 Pro (MU5250) Mwrt 7.3.9 Dual-Slot Stock-OS Installer:
  - release/mwrt-u60pro-7.3.9-installer.tar.gz
  - release/mwrt-u60pro-7.3.9-installer.tar.gz.sha256
  - release/u60-install.sh
  - release/manifest.json  (consumed by the on-device online updater, u60-update)
"""
import argparse
import datetime
import gzip
import hashlib
import io
import json
import os
import pathlib
import stat
import sys
import struct
import tarfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
OVERLAY_DIR = ROOT / "rootfs-overlay"
BOOT_DUAL_DIR = ROOT / "boot-dual-slot"
BIN_DIR = ROOT / "bin"
KERNEL_DIR = ROOT / "kernel-7.3.9"

CUSTOM_BIN_MAP = {
    "usr/sbin/u60-qmi-wwan": BIN_DIR / "u60-qmi-wwan",
    "usr/sbin/u60-ipa-ctl": BIN_DIR / "u60-ipa-ctl",
    "usr/sbin/u60-nas-ctl": BIN_DIR / "u60-nas-ctl",
    "usr/sbin/u60-sim": BIN_DIR / "u60-sim",
    "usr/libexec/u60-lpac": BIN_DIR / "u60-lpac",
    "usr/sbin/u60-screen-ui": BIN_DIR / "u60-screen-ui",
    "usr/sbin/u60-bootsplash": BIN_DIR / "u60-bootsplash",
    "usr/libexec/u60-qmi-diag": BIN_DIR / "u60-qmi-diag",
    "usr/libexec/u60-voiced": BIN_DIR / "u60-voiced",
    "usr/libexec/u60-smtp-send": BIN_DIR / "u60-smtp-send",
    "usr/bin/unshare": BIN_DIR / "unshare",
    "usr/bin/nsmount": BIN_DIR / "u60-nsmount",
    "usr/lib/u60-signaling/libu60_nas_crypto.so": BIN_DIR / "libu60_nas_crypto.so",
}

OPTIONAL_BIN_MAP = {
    "sbin/procd": BIN_DIR / "procd",
    "usr/bin/dropbearconvert": BIN_DIR / "dropbearconvert",
    "usr/libexec/luci-speedtest/better-speedtest": BIN_DIR / "better-speedtest",
}

# Directories whose shebang scripts must ship executable even when the checkout
# lost the +x bit (Windows hosts, core.fileMode=false).
EXEC_DIRS = (
    "usr/sbin/", "usr/bin/", "usr/libexec/", "sbin/", "bin/",
    "etc/init.d/", "etc/hotplug.d/",
)


def is_exec_script(rel: str, sp: pathlib.Path) -> bool:
    if not rel.startswith(EXEC_DIRS):
        return False
    try:
        with open(sp, "rb") as f:
            return f.read(2) == b"#!"
    except OSError:
        return False


def read_member_bytes(sp: pathlib.Path) -> bytes:
    """Read a file for the device image, forcing LF on shebang scripts.

    Windows checkouts (core.autocrlf=true) otherwise ship `#!/bin/sh\\r`, which the
    kernel refuses to execute as an interpreter.
    """
    data = sp.read_bytes()
    if data[:2] == b"#!":
        data = data.replace(b"\r\n", b"\n")
    return data


def flattened_overlay_symlink_target(rel: str, sp: pathlib.Path) -> str | None:
    """Recover rc.d symlinks flattened by Windows core.symlinks=false.

    Git still records these entries with mode 120000, but a Windows checkout
    exposes the link text as a one-line regular file. Restrict recovery to the
    generated rc.d namespace and validate the target before emitting a link.
    """
    if not rel.startswith("etc/rc.d/") or sp.is_symlink() or not sp.is_file():
        return None
    try:
        raw = sp.read_bytes().replace(b"\r\n", b"\n")
    except OSError:
        return None
    if not raw.endswith(b"\n"):
        raw += b"\n"
    try:
        target = raw.decode("ascii").strip("\n")
    except UnicodeDecodeError:
        return None
    if target != f"../init.d/{sp.name[3:]}":
        return None
    return target


def verify_aarch64_elf_bytes(label: str, data: bytes) -> None:
    hdr = data[:20]
    if len(hdr) < 20 or hdr[:6] != b"\x7fELF\x02\x01":
        raise ValueError(
            f"{label} is not a 64-bit little-endian ELF executable/shared object (head={hdr[:8].hex(' ')})"
        )
    e_type, e_machine = struct.unpack_from("<HH", hdr, 16)
    if e_machine != 183 or e_type not in (2, 3):
        raise ValueError(
            f"{label} has unexpected ELF type={e_type} machine={e_machine} (expected ET_EXEC/ET_DYN aarch64=183)"
        )


def add_bytes(tf: tarfile.TarFile, name: str, data: bytes, mode: int = 0o755) -> None:
    ti = tarfile.TarInfo(name=name)
    ti.size = len(data)
    ti.mode = mode
    ti.uid = 0
    ti.gid = 0
    ti.uname = "root"
    ti.gname = "root"
    ti.mtime = 1766000000
    tf.addfile(ti, io.BytesIO(data))


def add_dir(tf: tarfile.TarFile, name: str, mode: int = 0o755) -> None:
    ti = tarfile.TarInfo(name=name.rstrip("/"))
    ti.type = tarfile.DIRTYPE
    ti.mode = mode
    ti.uid = 0
    ti.gid = 0
    ti.uname = "root"
    ti.gname = "root"
    ti.mtime = 1766000000
    tf.addfile(ti)


def main() -> None:
    default_base_tar = ROOT / "build" / "mwrt-base-rootfs.tar.gz"
    if not default_base_tar.is_file():
        default_base_tar = ROOT / "build" / "openwrt-25.12.6-stage5-raw-rootfs.tar.gz"
    ap = argparse.ArgumentParser()
    ap.add_argument("--base-rootfs", default=str(default_base_tar))
    ap.add_argument("--boot-img", default=str(KERNEL_DIR / "mwrt-7.3.9-boot.img"))
    ap.add_argument("--out-dir", default=str(ROOT / "release"))
    ap.add_argument("--base-url", default="")
    ap.add_argument("--version", default="7.3.9-25.12.6")
    ap.add_argument("--update-url", default="",
                    help="公开更新源根地址，用于 manifest.json 中的 url/installer_url（缺省沿用 --base-url）")
    ap.add_argument("--notes-file", default="",
                    help="更新说明文本文件，写入 manifest.json 的 notes 字段")
    ap.add_argument("--released", default="",
                    help="发布日期 YYYY-MM-DD（缺省取当天）")
    ap.add_argument("--min-version", default="",
                    help="允许升级的最低当前版本，低于该版本的设备需先升级")
    args = ap.parse_args()

    out_dir = pathlib.Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    pkg_name = "mwrt-u60pro-7.3.9-installer.tar.gz"
    pkg_path = out_dir / pkg_name

    # Collect overlay paths so base rootfs entries superseded by overlay are skipped cleanly
    overlay_rels = {}
    for r, dnames, fnames in os.walk(OVERLAY_DIR, followlinks=False):
        rp = pathlib.Path(r)
        for nm in dnames + fnames:
            sp = rp / nm
            rel = sp.relative_to(OVERLAY_DIR).as_posix()
            overlay_rels[rel] = sp

    emitted = set()

    def ensure_parents(tf: tarfile.TarFile, arc: str) -> None:
        parts = arc.split("/")[:-1]
        cur = ""
        for p in parts:
            cur = f"{cur}/{p}" if cur else p
            if cur not in emitted:
                add_dir(tf, cur, 0o755)
                emitted.add(cur)

    with open(pkg_path, "wb") as raw_f:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw_f, compresslevel=9, mtime=1766000000) as gz_f:
            with tarfile.open(mode="w", fileobj=gz_f, format=tarfile.PAX_FORMAT) as tf:
                for d in ("rootfs", "bin", "boot"):
                    add_dir(tf, d, 0o755)
                    emitted.add(d)

                # 1. Base OpenWrt 25.12.6 rootfs
                with tarfile.open(args.base_rootfs, "r:gz") as btf:
                    for m in btf:
                        rel = m.name.removeprefix("./").strip("/")
                        if not rel:
                            continue
                        if rel in overlay_rels or rel in CUSTOM_BIN_MAP or (rel in OPTIONAL_BIN_MAP and OPTIONAL_BIN_MAP[rel].is_file()):
                            continue
                        arc = f"rootfs/{rel}"
                        if arc in emitted:
                            continue
                        ensure_parents(tf, arc)
                        ti = tarfile.TarInfo(name=arc)
                        ti.uid = 0
                        ti.gid = 0
                        ti.uname = "root"
                        ti.gname = "root"
                        ti.mtime = 1766000000
                        if m.isdir():
                            ti.type = tarfile.DIRTYPE
                            ti.mode = 0o755
                            tf.addfile(ti)
                        elif m.issym():
                            ti.type = tarfile.SYMTYPE
                            ti.linkname = m.linkname
                            ti.mode = 0o777
                            tf.addfile(ti)
                        elif m.isfile():
                            data = btf.extractfile(m).read()
                            if rel == "www/luci-static/argon/css/cascade.css":
                                data = b"\n".join(ln for ln in data.splitlines() if b"services-" not in ln) + b"\n"
                            ti.size = len(data)
                            if m.mode & 0o7000:
                                print(f"WARN: stripping setuid/setgid/sticky bits from {rel}: {oct(m.mode)}", file=sys.stderr)
                            ti.mode = (m.mode & 0o777) & ~0o022
                            tf.addfile(ti, io.BytesIO(data))
                        else:
                            print(f"WARN: skipping special tar entry (hardlink/device/etc): {m.name} type={m.type!r}", file=sys.stderr)
                            continue
                        emitted.add(arc)

                # 2. Unified Mwrt 7.3.9 rootfs-overlay
                for rel in sorted(overlay_rels):
                    sp = overlay_rels[rel]
                    arc = f"rootfs/{rel}"
                    if arc in emitted:
                        continue
                    ensure_parents(tf, arc)
                    flattened_link = flattened_overlay_symlink_target(rel, sp)
                    if sp.is_symlink() or flattened_link:
                        ti = tarfile.TarInfo(name=arc)
                        ti.type = tarfile.SYMTYPE
                        ti.linkname = os.readlink(sp) if sp.is_symlink() else flattened_link
                        ti.mode = 0o777
                        ti.mtime = 1766000000
                        tf.addfile(ti)
                    elif sp.is_dir():
                        add_dir(tf, arc, 0o755)
                    elif sp.is_file():
                        st_mode = stat.S_IMODE(sp.stat().st_mode)
                        mode = 0o755 if (st_mode & 0o111) or is_exec_script(rel, sp) else 0o644
                        if rel == "etc/shadow":
                            mode = 0o600
                        add_bytes(tf, arc, read_member_bytes(sp), mode)
                    emitted.add(arc)

                # 3. Custom compiled ARM64 C daemons
                for rel, bp in sorted(CUSTOM_BIN_MAP.items()):
                    if not bp.is_file():
                        raise FileNotFoundError(f"Missing required binary: {bp}")
                    raw_bin = bp.read_bytes()
                    verify_aarch64_elf_bytes(str(bp), raw_bin)
                    arc = f"rootfs/{rel}"
                    ensure_parents(tf, arc)
                    add_bytes(tf, arc, raw_bin, 0o755)
                    emitted.add(arc)

                for rel, bp in sorted(OPTIONAL_BIN_MAP.items()):
                    if bp.is_file():
                        raw_bin = bp.read_bytes()
                        verify_aarch64_elf_bytes(str(bp), raw_bin)
                        arc = f"rootfs/{rel}"
                        ensure_parents(tf, arc)
                        add_bytes(tf, arc, raw_bin, 0o755)
                        emitted.add(arc)

                sig_zip = os.environ.get("U60_SIGNALING_RUNTIME_ZIP", "")
                if sig_zip and pathlib.Path(sig_zip).is_file():
                    arc = "rootfs/usr/lib/u60-signaling/pycrate.zip"
                    ensure_parents(tf, arc)
                    add_bytes(tf, arc, pathlib.Path(sig_zip).read_bytes(), 0o644)
                    emitted.add(arc)

                # 4. Top-level Dual-Slot & Fastboot tools + signed Mwrt 7.3.9 boot.img
                add_bytes(tf, "bin/u60-bootctl", read_member_bytes(BOOT_DUAL_DIR / "u60-bootctl"), 0o755)
                for top_arc, top_bp in (
                    ("bin/unshare", BIN_DIR / "unshare"),
                    ("bin/u60-bootsplash", BIN_DIR / "u60-bootsplash"),
                    ("bin/libu60_stock_hook.so", BIN_DIR / "libu60_stock_hook.so"),
                    ("bin/u60-slot-a-fastboot-patch", BIN_DIR / "u60-slot-a-fastboot-patch"),
                ):
                    top_bytes = top_bp.read_bytes()
                    verify_aarch64_elf_bytes(str(top_bp), top_bytes)
                    add_bytes(tf, top_arc, top_bytes, 0o755)
                add_bytes(tf, "boot/decide-boot.sh", read_member_bytes(BOOT_DUAL_DIR / "decide-boot.sh"), 0o755)
                add_bytes(tf, "boot/rc.common.wrapper", read_member_bytes(BOOT_DUAL_DIR / "rc.common.wrapper"), 0o755)
                add_bytes(tf, "boot/mwrt-7.3.9-boot.img", pathlib.Path(args.boot_img).read_bytes(), 0o644)

    sha = hashlib.sha256(pkg_path.read_bytes()).hexdigest()
    with open(out_dir / f"{pkg_name}.sha256", "w", encoding="utf-8", newline="\n") as f:
        f.write(f"{sha}  {pkg_name}\n")

    inst_tpl = (BOOT_DUAL_DIR / "u60-install.sh.in").read_text("utf-8")
    inst_tpl = inst_tpl.replace("\r\n", "\n")
    inst = (
        inst_tpl
        .replace("__DEFAULT_BASE_URL__", args.base_url.rstrip("/"))
        .replace("__PKG_FILENAME__", pkg_name)
        .replace("__EXPECTED_SHA256__", sha)
        .replace("__PKG_VERSION__", args.version)
    )
    inst_path = out_dir / "u60-install.sh"
    with open(inst_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(inst)
    inst_path.chmod(0o755)

    notes = ""
    if args.notes_file:
        notes = pathlib.Path(args.notes_file).read_text("utf-8").strip()

    base = (args.update_url or args.base_url or "").rstrip("/")

    def asset_url(name: str) -> str:
        return f"{base}/{name}" if base else name

    manifest = {
        "product": "mwrt-u60pro",
        "version": args.version,
        "released": args.released or datetime.date.today().isoformat(),
        "notes": notes,
        "size": pkg_path.stat().st_size,
        "url": asset_url(pkg_name),
        "sha256": sha,
        "installer_url": asset_url("u60-install.sh"),
        "installer_sha256": hashlib.sha256(inst_path.read_bytes()).hexdigest(),
        "min_version": args.min_version,
    }
    manifest_path = out_dir / "manifest.json"
    with open(manifest_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")

    print(f"[OK] Built {pkg_path} ({pkg_path.stat().st_size / (1024*1024):.2f} MiB)")
    print(f"[OK] SHA-256: {sha}")
    print(f"[OK] Wrote {inst_path}")
    print(f"[OK] Wrote {manifest_path}")


if __name__ == "__main__":
    main()
