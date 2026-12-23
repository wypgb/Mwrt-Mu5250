#!/usr/bin/env python3
"""
Encapsulates U60 Pro (MU5250) factory WCN7850 calibration BDF (`bdwlan.elf`)
and regulatory database (`regdb.bin`) into a mainline-compliant `ath12k` API-2
`board-2.bin` (`QCA-ATH12K-BOARD`) for `/lib/firmware/ath12k/WCN7850/hw2.0/`.

Hardware identity verified from running Stock 5.15.194 `cnss` QMI WLFW log & sysfs:
  - PCI IDs: vendor=17cb, device=1107, subsystem-vendor=17cb, subsystem-device=1107
  - QMI Target Cap: chip_id=0x2 (2), chip_family=0x4, board_id=0xff (255), soc_id=0x40170200
"""

import pathlib
import struct

KDIR = pathlib.Path(__file__).resolve().parent
RAW_DIR = KDIR / "fw_raw"
OUT_HW_DIR = KDIR / "fw" / "ath12k" / "WCN7850" / "hw2.0"

ATH12K_BOARD_MAGIC = b"QCA-ATH12K-BOARD\x00"

# enum ath12k_bd_ie_type
ATH12K_BD_IE_BOARD = 0
ATH12K_BD_IE_REGDB = 1

# enum ath12k_bd_ie_board_type / ath12k_bd_ie_regdb_type
ATH12K_BD_IE_NAME = 0
ATH12K_BD_IE_DATA = 1


def pad4(b: bytes) -> bytes:
    rem = len(b) % 4
    return b + (b"\x00" * (4 - rem) if rem else b"")


def pack_ie(ie_id: int, payload: bytes) -> bytes:
    return struct.pack("<II", ie_id, len(payload)) + pad4(payload)


def validate_regdb(regdb_bytes: bytes) -> None:
    """
    Validate Qualcomm WCN7850 binary regulatory database (`regdb.bin`).
    Bytes [0:2] are a 16-bit little-endian XOR checksum (e.g. 0xf7e9 on Stock B27,
    0x7b7d on Stock B31) such that XORing all 16-bit words across the file yields
    0xffff, followed by the table format version at bytes [2:4].
    """
    hdr_hex = regdb_bytes[:16].hex(" ")
    if len(regdb_bytes) < 1024:
        raise ValueError(
            f"WCN7850 regdb.bin is empty or truncated ({len(regdb_bytes)} B, head={hdr_hex})"
        )
    if regdb_bytes[:4] == b"\x7fELF" or regdb_bytes.startswith(b"QCA-ATH12K-BOARD"):
        raise ValueError(
            f"WCN7850 regdb.bin has unexpected container magic (size={len(regdb_bytes)} B, head={hdr_hex})"
        )
    if len(set(regdb_bytes[:64])) <= 1:
        raise ValueError(
            f"WCN7850 regdb.bin appears blank/corrupted (size={len(regdb_bytes)} B, head={hdr_hex})"
        )

    padded = regdb_bytes + (b"\x00" if (len(regdb_bytes) % 2) else b"")
    xor16 = 0
    for (word,) in struct.iter_unpack("<H", padded):
        xor16 ^= word
    csum, ver = struct.unpack_from("<HH", regdb_bytes, 0)
    if xor16 == 0xFFFF:
        print(
            f"[OK] Verified WCN7850 regdb.bin (checksum=0x{csum:04x}, ver={ver}, xor16=0xffff, size={len(regdb_bytes)} B)"
        )
    elif 1 <= ver <= 32:
        print(
            f"[WARN] WCN7850 regdb.bin has non-standard xor16=0x{xor16:04x} "
            f"(hdr=0x{csum:04x}, ver={ver}, size={len(regdb_bytes)} B); proceeding as raw ATH12K_BD_IE_REGDB payload"
        )
    else:
        raise ValueError(
            f"Invalid WCN7850 regdb.bin (size={len(regdb_bytes)} B, xor16=0x{xor16:04x}, head={hdr_hex})"
        )


def build_board2(bdf_bytes: bytes, regdb_bytes: bytes) -> bytes:
    if len(bdf_bytes) < 4096 or bdf_bytes[:4] != b"\x7fELF":
        raise ValueError(
            f"Expected valid ELF header on WCN7850 bdwlan.elf (size={len(bdf_bytes)} B, head={bdf_bytes[:8].hex(' ')})"
        )
    validate_regdb(regdb_bytes)

    out = bytearray(pad4(ATH12K_BOARD_MAGIC))

    board_names = [
        "bus=pci,vendor=17cb,device=1107,subsystem-vendor=17cb,subsystem-device=1107,qmi-chip-id=2,qmi-board-id=255",
        "bus=pci,qmi-chip-id=2,qmi-board-id=255",
    ]
    for bname in board_names:
        inner = pack_ie(ATH12K_BD_IE_NAME, bname.encode("ascii")) + pack_ie(
            ATH12K_BD_IE_DATA, bdf_bytes
        )
        out.extend(pack_ie(ATH12K_BD_IE_BOARD, inner))

    regdb_names = [
        "bus=pci,vendor=17cb,device=1107,subsystem-vendor=17cb,subsystem-device=1107,qmi-chip-id=2,qmi-board-id=255",
        "bus=pci",
    ]
    for rname in regdb_names:
        inner = pack_ie(ATH12K_BD_IE_NAME, rname.encode("ascii")) + pack_ie(
            ATH12K_BD_IE_DATA, regdb_bytes
        )
        out.extend(pack_ie(ATH12K_BD_IE_REGDB, inner))

    return bytes(out)


def verify_board2_like_kernel(blob: bytes, target_name: str, target_ie: int) -> bytes:
    """Exact port of drivers/net/wireless/ath/ath12k/core.c::ath12k_core_fetch_board_data_api_n."""
    magic_len = len(ATH12K_BOARD_MAGIC)
    assert blob[:magic_len] == ATH12K_BOARD_MAGIC
    pos = (magic_len + 3) & ~3
    rem = len(blob) - pos

    while rem > 8:
        ie_id, ie_len = struct.unpack_from("<II", blob, pos)
        pos += 8
        rem -= 8
        aligned_outer = (ie_len + 3) & ~3
        assert rem >= aligned_outer, f"outer rem={rem} < {aligned_outer}"
        if ie_id == target_ie:
            sub = blob[pos : pos + ie_len]
            spos = 0
            srem = len(sub)
            matched = False
            while srem > 8:
                sid, slen = struct.unpack_from("<II", sub, spos)
                spos += 8
                srem -= 8
                saligned = (slen + 3) & ~3
                assert srem >= saligned, f"inner srem={srem} < {saligned}"
                sdata = sub[spos : spos + slen]
                if sid == ATH12K_BD_IE_NAME:
                    if slen == len(target_name) and sdata == target_name.encode("ascii"):
                        matched = True
                elif sid == ATH12K_BD_IE_DATA and matched:
                    return sdata
                spos += saligned
                srem -= saligned
        pos += aligned_outer
        rem -= aligned_outer
    raise RuntimeError(f"Failed to match ie={target_ie} name={target_name!r}")


def main() -> None:
    OUT_HW_DIR.mkdir(parents=True, exist_ok=True)
    bdf = (RAW_DIR / "bdwlan.elf").read_bytes()
    regdb = (RAW_DIR / "regdb.bin").read_bytes()

    board2 = build_board2(bdf, regdb)

    primary = "bus=pci,vendor=17cb,device=1107,subsystem-vendor=17cb,subsystem-device=1107,qmi-chip-id=2,qmi-board-id=255"
    assert verify_board2_like_kernel(board2, primary, ATH12K_BD_IE_BOARD) == bdf
    assert verify_board2_like_kernel(board2, "bus=pci,qmi-chip-id=2,qmi-board-id=255", ATH12K_BD_IE_BOARD) == bdf
    assert verify_board2_like_kernel(board2, primary, ATH12K_BD_IE_REGDB) == regdb
    assert verify_board2_like_kernel(board2, "bus=pci", ATH12K_BD_IE_REGDB) == regdb

    b2_path = OUT_HW_DIR / "board-2.bin"
    reg_path = OUT_HW_DIR / "regdb.bin"
    b2_path.write_bytes(board2)
    reg_path.write_bytes(regdb)
    print(f"[OK] Wrote {b2_path} ({len(board2)} B) and {reg_path} ({len(regdb)} B)")
    print("     Kernel-exact API-2 round-trip verification PASSED for both BDF and REGDB!")


if __name__ == "__main__":
    main()
