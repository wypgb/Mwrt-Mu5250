"""NAS cryptographic helpers backed by the pinned oxirush-security crate."""
from __future__ import annotations

import ctypes
import hashlib
import hmac
import json
import os
from pathlib import Path
import sys
import threading

_LIB = None
_LIB_ERROR = None
_LIB_LOCK = threading.Lock()
_SESSIONS = {}
_SESSION_KAMF = {}
_COUNT_STATE = {}
_SESSIONS_LOCK = threading.RLock()


def _load_library():
    global _LIB, _LIB_ERROR
    if _LIB is not None:
        return _LIB
    with _LIB_LOCK:
        if _LIB is not None:
            return _LIB
        base = Path(__file__).resolve().parent
        override = os.environ.get("U60_NAS_CRYPTO_LIB")
        names = [override] if override else []
        names.extend(str(base / name) for name in (
            "libu60_nas_crypto.so", "libu60_nas_crypto.dylib", "u60_nas_crypto.dll"))
        errors = []
        for name in names:
            if not name:
                continue
            try:
                lib = ctypes.CDLL(name)
                lib.u60_aes128_ecb.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
                lib.u60_aes128_ecb.restype = ctypes.c_int
                lib.u60_nas_cipher.argtypes = [ctypes.c_void_p, ctypes.c_uint8, ctypes.c_uint32,
                                               ctypes.c_uint8, ctypes.c_uint8, ctypes.c_void_p,
                                               ctypes.c_size_t]
                lib.u60_nas_cipher.restype = ctypes.c_int
                lib.u60_zuc_keystream.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                                  ctypes.c_void_p, ctypes.c_size_t]
                lib.u60_zuc_keystream.restype = ctypes.c_int
                lib.u60_milenage_opc.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]
                lib.u60_milenage_opc.restype = ctypes.c_int
                lib.u60_milenage_f2345.argtypes = [ctypes.c_void_p] * 7
                lib.u60_milenage_f2345.restype = ctypes.c_int
                _LIB = lib
                return lib
            except (OSError, AttributeError) as exc:
                errors.append(f"{name}: {exc}")
        _LIB_ERROR = "; ".join(errors) or "NAS crypto library not found"
        raise RuntimeError(_LIB_ERROR)


def _buf(value):
    return (ctypes.c_ubyte * len(value)).from_buffer_copy(value)


def aes128_ecb_block(key, block):
    key, block = bytes(key), bytes(block)
    if len(key) != 16 or len(block) != 16:
        raise ValueError("AES-128 key and block must each be 16 bytes")
    out = _buf(block)
    if _load_library().u60_aes128_ecb(_buf(key), out) != 0:
        raise ValueError("AES operation failed")
    return bytes(out)


def compute_opc(key, op):
    key, op = bytes(key), bytes(op)
    if len(key) != 16 or len(op) != 16:
        raise ValueError("Milenage K and OP must each be 16 bytes")
    out = (ctypes.c_ubyte * 16)()
    if _load_library().u60_milenage_opc(_buf(key), _buf(op), out) != 0:
        raise ValueError("Milenage OPc failed")
    return bytes(out)


def milenage_f2345(key, opc, rand):
    key, opc, rand = bytes(key), bytes(opc), bytes(rand)
    if any(len(value) != 16 for value in (key, opc, rand)):
        raise ValueError("Milenage K, OPc and RAND must each be 16 bytes")
    res, ck, ik, ak = ((ctypes.c_ubyte * n)() for n in (8, 16, 16, 6))
    status = _load_library().u60_milenage_f2345(
        _buf(key), _buf(opc), _buf(rand), res, ck, ik, ak)
    if status != 0:
        raise ValueError("Milenage f2-f5 failed")
    return bytes(res), bytes(ck), bytes(ik), bytes(ak), b"\x00" * 6


def _cipher(key, count, bearer, direction, data, algorithm):
    key = bytes(key)
    if len(key) != 16:
        raise ValueError("ciphering key must be 16 bytes")
    data = bytearray(data)
    if isinstance(direction, str):
        direction = {"uplink": 0, "downlink": 1}.get(direction.lower(), -1)
    else:
        direction = int(direction)
    if direction not in (0, 1):
        raise ValueError("NAS direction must be uplink/downlink or 0/1")
    status = _load_library().u60_nas_cipher(
        _buf(key), algorithm, int(count) & 0xFFFFFFFF, int(bearer),
        direction, (ctypes.c_ubyte * len(data)).from_buffer(data) if data else None,
        len(data))
    if status != 0:
        raise ValueError(f"NAS cipher failed ({status})")
    return bytes(data)


def nea1_eea1_crypt(key, count, bearer, direction, data):
    return _cipher(key, count, bearer, direction, data, 1)


def nea2_eea2_crypt(key, count, bearer, direction, data):
    return _cipher(key, count, bearer, direction, data, 2)


def nea3_eea3_crypt(key, count, bearer, direction, data):
    return _cipher(key, count, bearer, direction, data, 3)


def zuc_keystream(key, iv, words):
    key, iv = bytes(key), bytes(iv)
    if len(key) != 16 or len(iv) != 16:
        raise ValueError("ZUC key and IV must each be 16 bytes")
    count = int(words)
    if count < 0 or count > 1_000_000:
        raise ValueError("invalid ZUC word count")
    out = (ctypes.c_uint32 * count)()
    if _load_library().u60_zuc_keystream(_buf(key), _buf(iv), out, count) != 0:
        raise ValueError("ZUC keystream failed")
    return list(out)


def _kdf(key, fc, *params):
    s = bytes([fc])
    for value in params:
        value = bytes(value)
        if len(value) > 65535:
            raise ValueError("KDF parameter too long")
        s += value + len(value).to_bytes(2, "big")
    return hmac.new(bytes(key), s, hashlib.sha256).digest()


def derive_k_ausf(ck, ik, sn_name, sqn_xor_ak):
    return _kdf(bytes(ck) + bytes(ik), 0x6A, sn_name.encode(), sqn_xor_ak)[:32]


def derive_k_seaf(k_ausf, sn_name):
    return _kdf(k_ausf, 0x6C, sn_name.encode())[:32]


def derive_k_amf(k_seaf, supi, abba):
    return _kdf(k_seaf, 0x6D, supi.encode(), bytes(abba))[:32]


def derive_k_nas_5g(k_amf, algorithm_type, algorithm_id):
    # TS 33.501 Annex A.8: P0 is the one-octet algorithm type distinguisher
    # and P1 is the one-octet algorithm identity.  Algorithm keys are the
    # least significant 128 bits of the 256-bit KDF result.
    return _kdf(k_amf, 0x69, bytes([algorithm_type]), bytes([algorithm_id]))[16:]


def _load_config():
    path = os.environ.get("U60_SIGNALING_KEYS")
    if not path:
        return None, ""
    try:
        raw = Path(path).read_bytes()
        if len(raw) > 16384:
            return None, ""
        obj = json.loads(raw)
        if not isinstance(obj, dict):
            return None, ""
        return obj, hashlib.sha256(raw).hexdigest()
    except (OSError, ValueError, TypeError):
        return None, ""


def active_key_fingerprint():
    cfg, fingerprint = _load_config()
    if cfg is not None:
        return fingerprint
    with _SESSIONS_LOCK:
        return hashlib.sha256("".join(sorted(_SESSIONS)).encode()).hexdigest() if _SESSIONS else ""


def reset_session_cache():
    with _SESSIONS_LOCK:
        _SESSIONS.clear()
        _SESSION_KAMF.clear()
        _COUNT_STATE.clear()


def _nas_count(capture_id, rat, direction, key, algorithm, seq):
    """Estimate COUNT from the sequence number in a capture stream.

    NAS COUNT is a 16-bit overflow counter followed by the 8-bit sequence
    number.  A caller without a capture id has no ordering context, so its
    historical behavior (overflow zero) is retained.
    """
    seq = int(seq) & 0xFF
    if capture_id is None:
        return seq
    state_key = (str(capture_id), rat, direction)
    previous = _COUNT_STATE.get(state_key)
    if previous is None or previous[:2] != (key, algorithm):
        count = seq
        _COUNT_STATE[state_key] = (key, algorithm, count)
        return count
    previous_count = previous[2]
    previous_seq = previous_count & 0xFF
    overflow = previous_count >> 8
    if seq < previous_seq and previous_seq - seq > 128:
        overflow += 1
    elif seq > previous_seq and seq - previous_seq > 128 and overflow:
        overflow -= 1
    count = (overflow << 8) | seq
    if count > previous_count:
        _COUNT_STATE[state_key] = (key, algorithm, count)
    return count


def _observe_security_mode_command(capture_id, data):
    """Record the selected 5G NAS encryption algorithm from a plain SMC."""
    if not capture_id or len(data) < 4 or data[:3] != b"\x7e\x00\x5e":
        return
    # Selected NAS security algorithms: high nibble is 5G-EA, low nibble is
    # 5G-IA.  The first field is therefore enough for the ciphering key.
    algorithm = data[3] >> 4
    if algorithm not in (1, 2, 3):
        return
    with _SESSIONS_LOCK:
        session = _SESSIONS.get(str(capture_id))
        if session is not None:
            kamf = _SESSION_KAMF.get(str(capture_id))
            key = derive_k_nas_5g(kamf, 1, algorithm) if kamf is not None else session[0]
            _SESSIONS[str(capture_id)] = (key, algorithm)
            _COUNT_STATE.pop((str(capture_id), "NR", "uplink"), None)
            _COUNT_STATE.pop((str(capture_id), "NR", "downlink"), None)


def _parse_authentication_request(data):
    """Extract RAND, AUTN and ABBA from a plain 5GMM Authentication Request.

    RAND is a fixed-length IE (IEI 0x21); AUTN carries a length octet (IEI
    0x20).  Accept the fixed-length AUTN form as well because older captures
    and vendor tools omit the length octet.
    """
    if len(data) < 41 or data[:3] != b"\x7e\x00\x56":
        return None
    abba_len = data[4]
    abba_start = 5
    rand_iei = abba_start + abba_len
    if rand_iei >= len(data) or data[rand_iei] != 0x21:
        return None
    rand_start = rand_iei + 1
    # Prefer the layout whose next IE is AUTN.  This supports both the fixed
    # RAND used by TS 24.501 and vendor encoders that add an explicit length.
    if rand_start + 16 < len(data) and data[rand_start + 16] == 0x20:
        pass
    elif (rand_start + 17 < len(data) and data[rand_start] == 16
          and data[rand_start + 17] == 0x20):
        rand_start += 1
    else:
        return None
    rand = data[rand_start:rand_start + 16]
    autn_iei = rand_start + 16
    if autn_iei + 1 >= len(data) or data[autn_iei] != 0x20:
        return None
    autn_start = autn_iei + 1
    if data[autn_start] == 16:
        autn_start += 1
    if autn_start + 16 > len(data):
        return None
    return rand, data[autn_start:autn_start + 16], data[abba_start:rand_iei]


def _configured_keys(rat):
    cfg, _ = _load_config()
    if not cfg:
        return None
    suffix = "5g" if rat == "NR" else "lte"
    key = cfg.get(f"k_nas_enc_{suffix}")
    alg = cfg.get("nea" if rat == "NR" else "eea")
    try:
        key = bytes.fromhex(key) if isinstance(key, str) else bytes(key)
        alg = int(alg)
        if len(key) == 16 and alg in (1, 2, 3):
            return key, alg
    except (ValueError, TypeError):
        pass
    return None


def observe_nas_bytes(capture_id, rat, payload):
    if rat != "NR" or not capture_id:
        return
    try:
        data = bytes(payload)
        _observe_security_mode_command(capture_id, data)
        cfg, _ = _load_config()
        if not cfg or "ki" not in cfg or "op" not in cfg or "supi" not in cfg:
            return
        parsed = _parse_authentication_request(data)
        if parsed is None:
            return
        rand, autn, abba = parsed
        ki, op = bytes.fromhex(cfg["ki"]), bytes.fromhex(cfg["op"])
        opc = compute_opc(ki, op)
        _, ck, ik, _, _ = milenage_f2345(ki, opc, rand)
        plmn = str(cfg.get("plmn", ""))
        mcc, sep, mnc = plmn.partition("-")
        if not sep or len(mcc) != 3 or not mnc.isdigit() or len(mnc) not in (2, 3):
            return
        sn_name = f"5G:mnc{mnc.zfill(3)}.mcc{mcc}.3gppnetwork.org"
        kausf = derive_k_ausf(ck, ik, sn_name, autn[:6])
        kseaf = derive_k_seaf(kausf, sn_name)
        if len(abba) < 2:
            abba = bytes.fromhex(str(cfg.get("abba", "0000")))
        kamf = derive_k_amf(kseaf, str(cfg["supi"]), abba)
        algorithm = int(cfg.get("nea", 2))
        with _SESSIONS_LOCK:
            existing = _SESSIONS.get(str(capture_id))
            if existing is not None and existing[1] in (1, 2, 3):
                algorithm = existing[1]
        if algorithm not in (1, 2, 3):
            return
        key = derive_k_nas_5g(kamf, 1, algorithm)
        with _SESSIONS_LOCK:
            _SESSIONS[str(capture_id)] = (key, algorithm)
            _SESSION_KAMF[str(capture_id)] = kamf
            _COUNT_STATE.pop((str(capture_id), "NR", "uplink"), None)
            _COUNT_STATE.pop((str(capture_id), "NR", "downlink"), None)
    except (OSError, RuntimeError, ValueError, TypeError, KeyError, OverflowError):
        return


def try_decrypt_nas(payload, rat, direction, capture_id=None, validator=None):
    data = bytes(payload)
    if rat not in ("NR", "LTE") or len(data) < 7:
        return None
    try:
        if isinstance(direction, str):
            direction = direction.lower()
            if direction not in ("uplink", "downlink"):
                return None
        else:
            direction = {0: "uplink", 1: "downlink"}.get(int(direction))
            if direction is None:
                return None
    except (TypeError, ValueError):
        return None
    keys = _configured_keys(rat)
    if keys is None and capture_id is not None:
        with _SESSIONS_LOCK:
            keys = _SESSIONS.get(str(capture_id))
    if keys is None:
        return None
    key, algorithm = keys
    if rat == "NR":
        if data[0] != 0x7E or data[1] & 0x0F not in (2, 4):
            return None
    elif (data[0] >> 4) not in (2, 4):
        return None
    seq = data[6] if rat == "NR" else data[5]
    count = _nas_count(capture_id, rat, direction, key, algorithm, seq)
    cipher = data[7:] if rat == "NR" else data[6:]
    bit = 0 if direction == "uplink" else 1
    try:
        plain = _cipher(key, count, 1 if rat == "NR" else 0, bit, cipher, algorithm)
    except (OSError, RuntimeError, ValueError, TypeError):
        return None
    if validator is not None and not validator(plain):
        return None
    return {"plaintext": plain, "alg_name": ("128-NEA" if rat == "NR" else "128-EEA") + str(algorithm),
            "count": count, "bearer": 1 if rat == "NR" else 0,
            "direction_bit": bit, "key_source": "configured" if _configured_keys(rat) else "aka"}


__all__ = [name for name in globals() if name.startswith(("aes128", "compute_opc", "milenage_", "nea", "zuc_", "derive_", "active_key", "reset_session", "observe_", "try_decrypt"))]
