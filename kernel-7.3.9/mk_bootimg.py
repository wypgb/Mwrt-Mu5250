#!/usr/bin/env python3
"""
Packages a compiled arm64 Linux `Image` + `sdx75-zte-mu5250.dtb` into an Android
Boot Image v2 matching `stock_boot_a.img` layout, and signs it with `vble-qti.key`
(256-byte AVB_LE RSA-2048 PKCS#1 v1.5 SHA-256 signature + 4096-byte page tail)
for zero-write `fastboot boot` RAM testing on ZTE U60 Pro (securestatus=1).
"""

import argparse
import hashlib
import pathlib
import struct
import subprocess
import tempfile

KEY_DEFAULT = str(pathlib.Path(__file__).resolve().parent / "keys" / "vble-qti.key")
PKCS1_SHA256_PREFIX = bytes.fromhex("3031300d060960864801650304020105000420")


def rsa_sign_avble_sha256(body: bytes, key_path: str) -> bytes:
    digest = hashlib.sha256(body).digest()
    sig = subprocess.check_output(
        ["openssl", "rsautl", "-sign", "-inkey", key_path, "-pkcs"],
        input=PKCS1_SHA256_PREFIX + digest,
        stderr=subprocess.DEVNULL,
    )
    if len(sig) != 256:
        raise RuntimeError(f"Unexpected RSA signature size: {len(sig)}")

    pub_pem = subprocess.check_output(
        ["openssl", "rsa", "-in", key_path, "-pubout"],
        stderr=subprocess.DEVNULL,
    )
    with tempfile.NamedTemporaryFile(suffix=".pem", delete=False) as _pf:
        _pf.write(pub_pem)
        pub_tmp = pathlib.Path(_pf.name)
    try:
        recovered = subprocess.check_output(
            ["openssl", "rsautl", "-verify", "-pubin", "-inkey", str(pub_tmp), "-pkcs"],
            input=sig,
            stderr=subprocess.DEVNULL,
        )
    finally:
        pub_tmp.unlink(missing_ok=True)
    if recovered != PKCS1_SHA256_PREFIX + digest:
        raise RuntimeError("RSA signature verification failed!")
    return sig


def align_up(val: int, page: int) -> int:
    return ((val + page - 1) // page) * page


def pad_page(data: bytes, page: int) -> bytes:
    rem = len(data) % page
    return data if rem == 0 else data + (b"\x00" * (page - rem))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", required=True, help="Path to arm64 Linux Image")
    ap.add_argument("--dtb", required=True, help="Path to compiled sdx75-zte-mu5250.dtb")
    ap.add_argument("--out", required=True, help="Output signed boot.img path")
    ap.add_argument("--key", default=KEY_DEFAULT, help="Path to vble-qti.key")
    ap.add_argument(
        "--cmdline",
        default="console=ttyMSM0,115200n8 clk_ignore_unused pd_ignore_unused regulator_ignore_unused panic=5 oops=panic hung_task_panic=1 softlockup_panic=1 loglevel=7",
        help="Kernel command line ( <= 511 chars )",
    )
    args = ap.parse_args()

    k_bytes = pathlib.Path(args.kernel).read_bytes()
    dtb_bytes = pathlib.Path(args.dtb).read_bytes()

    assert k_bytes[56:60] == b"ARMd", f"Invalid ARM64 Image magic: {k_bytes[56:60]!r}"
    assert dtb_bytes[:4] == b"\xd0\x0d\xfe\xed", f"Invalid DTB magic: {dtb_bytes[:4].hex()}"

    pgsz = 4096
    ksz = len(k_bytes)
    kaddr = 0x80008000
    rsz = 0
    raddr = 0x00000000
    ssz = 0
    saddr = 0x00000000
    tags_addr = 0x80000100
    hdr_ver = 2
    os_ver = 0
    rdtbo_sz = 0
    rdtbo_off = 0
    hdr_sz = 1660
    dtb_sz = len(dtb_bytes)
    dtb_addr = 0x81F00000

    cmd_b = args.cmdline.encode("ascii")
    if len(cmd_b) >= 512:
        raise ValueError(f"cmdline exceeds 511 bytes ({len(cmd_b)})")

    hdr = bytearray(pgsz)
    hdr[0:8] = b"ANDROID!"
    struct.pack_into(
        "<10I", hdr, 8,
        ksz, kaddr, rsz, raddr, ssz, saddr, tags_addr, pgsz, hdr_ver, os_ver
    )
    hdr[64 : 64 + len(cmd_b)] = cmd_b
    # boot image ID (SHA-1 of kernel + ramdisk + dtb lengths/contents)
    id_sha = hashlib.sha1(k_bytes + struct.pack("<I", ksz) + dtb_bytes + struct.pack("<I", dtb_sz)).digest()
    hdr[576 : 576 + 20] = id_sha
    struct.pack_into("<IQIIQ", hdr, 1632, rdtbo_sz, rdtbo_off, hdr_sz, dtb_sz, dtb_addr)

    body = bytes(hdr) + pad_page(k_bytes, pgsz) + pad_page(dtb_bytes, pgsz)
    img_sz = pgsz + align_up(ksz, pgsz) + align_up(dtb_sz, pgsz)
    assert len(body) == img_sz

    sig = rsa_sign_avble_sha256(body, args.key)
    final_img = body + sig + (b"\x00" * (pgsz - len(sig)))
    assert len(final_img) <= 73400320, f"Boot image too large ({len(final_img)} > 70 MiB)"

    out_p = pathlib.Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_bytes(final_img)
    print(f"[OK] Signed Android Boot v2 image: {out_p}")
    print(f"     Kernel Image : {ksz} B ({ksz / (1024*1024):.2f} MiB)")
    print(f"     DTB          : {dtb_sz} B")
    print(f"     Total signed : {len(final_img)} B ({len(final_img) / (1024*1024):.2f} MiB)")
    print(f"     AVB_LE sig   : {sig[:16].hex()}...")


if __name__ == "__main__":
    main()
