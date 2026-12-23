#!/usr/bin/env python3
"""Decode U60 4G/5G RRC & NAS signalling JSONL records on demand or as a warm worker.

The C capture engine owns raw framing and de-duplication. This helper performs
3GPP ASN.1 UPER RRC & NAS decoding via pycrate without ever discarding raw PDUs.
"""
import base64
import hashlib
import importlib
import io
import json
import os
import re
import socket
import struct
import sys
import time
import warnings
import stat
import tempfile
import subprocess
import threading
from queue import PriorityQueue
from itertools import count
from itertools import islice
from contextlib import redirect_stdout

warnings.filterwarnings("ignore", category=SyntaxWarning)


def _import_nas_crypto():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    candidates = [
        "/usr/lib/u60-signaling",
        os.path.join(os.path.dirname(script_dir), "lib", "u60-signaling"),
        script_dir,
    ]
    for path in candidates:
        if os.path.isdir(path) and path not in sys.path:
            sys.path.insert(0, path)
    try:
        import u60_nas_crypto  # type: ignore
        return u60_nas_crypto
    except Exception:
        return None


NAS_CRYPTO = _import_nas_crypto()

NR_RRC_TYPES = {
    "BCCH_BCH": ["BCCH_BCH_Message"],
    "BCCH_DL_SCH": ["BCCH_DL_SCH_Message"],
    "DL_CCCH": ["DL_CCCH_Message"],
    "DL_DCCH": ["DL_DCCH_Message"],
    "MCCH": ["MCCH_Message"],
    "PCCH": ["PCCH_Message"],
    "UL_CCCH": ["UL_CCCH_Message"],
    "UL_CCCH1": ["UL_CCCH1_Message"],
    "UL_DCCH": ["UL_DCCH_Message"],
    "RRC_RECONF": ["RRCReconfiguration", "DL_DCCH_Message"],
    "RRC_RECONF_COMPLETE": ["RRCReconfigurationComplete", "UL_DCCH_Message"],
    "RADIO_BEARER_CONFIG": ["RadioBearerConfig"],
    "SIB1": ["SIB1"], "SIB2": ["SIB2"], "SIB3": ["SIB3"],
    "SIB4": ["SIB4"], "SIB5": ["SIB5"], "SIB6": ["SIB6"],
    "SIB7": ["SIB7"], "SIB8": ["SIB8"], "SIB9": ["SIB9"],
}

_FALLBACK_RRC_TYPES = {
    "NR": [
        "SIB5", "SIB4", "SIB3", "SIB2", "SIB1",
        "SIB6", "SIB7", "SIB8", "SIB9",
        "RadioBearerConfig", "RRCReconfiguration", "RRCReconfigurationComplete",
        "UE_NR_Capability", "UE_MRDC_Capability",
    ],
    "LTE": [
        "SystemInformationBlockType1", "UE_EUTRA_Capability",
    ],
}

_STANDALONE_UL_RRC_TYPES = {
    "RRCReconfigurationComplete", "UE_NR_Capability",
    "UE_MRDC_Capability", "UE_EUTRA_Capability",
}

LTE_RRC_TYPES = {
    "BCCH_BCH": ["BCCH_BCH_Message"],
    "BCCH_DL_SCH": ["BCCH_DL_SCH_Message"],
    "MCCH": ["MCCH_Message"],
    "PCCH": ["PCCH_Message"],
    "DL_CCCH": ["DL_CCCH_Message"],
    "DL_DCCH": ["DL_DCCH_Message"],
    "UL_CCCH": ["UL_CCCH_Message"],
    "UL_DCCH": ["UL_DCCH_Message"],
}

# 3GPP TS 24.501 Table 9.7.2: infer direction for B800 5GSM when vendor slot has none.
NAS_5GSM_DIRECTIONS = {
    0xC1: "uplink", 0xC6: "uplink", 0xC9: "uplink",
    0xCC: "uplink", 0xCD: "uplink", 0xD1: "uplink", 0xD4: "uplink",
    0xC2: "downlink", 0xC3: "downlink", 0xC5: "downlink",
    0xC7: "downlink", 0xCA: "downlink", 0xCB: "downlink",
    0xD2: "downlink", 0xD3: "downlink",
}

SEC_HDR_NAMES = {
    0: "Plain NAS",
    1: "Integrity protected",
    2: "Integrity protected and ciphered",
    3: "Integrity protected with new security context",
    4: "Integrity protected and ciphered with new security context",
}

SEC_HDR_ZH = {
    0: "SHT=0 明文 NAS（无安全保护）",
    1: "SHT=1 仅完整性保护（明文可见）",
    2: "SHT=2 完整性保护且加密（常规加密 NAS）",
    3: "SHT=3 新安全上下文完整性保护（通常为 Security Mode Command）",
    4: "SHT=4 新安全上下文完整性保护且加密（Security Mode Complete）",
}


def nas_security_header_type(payload, rat):
    if rat == "NR" and len(payload) >= 2 and payload[0] == 0x7E:
        return payload[1] & 0x0F
    if rat == "LTE" and len(payload) >= 1 and (payload[0] & 0x0F) == 7:
        return (payload[0] >> 4) & 0x0F
    if len(payload) >= 2 and payload[0] == 0x7E:
        return payload[1] & 0x0F
    if len(payload) >= 1 and (payload[0] & 0x0F) == 7:
        return (payload[0] >> 4) & 0x0F
    return None


def nas_security_header_label(sht):
    if sht is None:
        return None
    return SEC_HDR_ZH.get(sht, "SHT=%d %s" % (sht, SEC_HDR_NAMES.get(sht, "未知安全头类型")))

WORKER_SOCKET = '/tmp/u60-signaling-worker.sock'
CAPTURE_PATH = '/tmp/u60-signaling.jsonl'
MAX_COMMAND = 32
MAX_RESPONSE = 4 * 1024 * 1024
MAX_RECORD = 256 * 1024
INDEX_BATCH = 2 * 1024 * 1024
INDEX_LIMIT = 20000
WORKER_IDLE_SEC = 600
WORKER_STATUS = "/tmp/u60-signaling-decoder-status.json"
WORKER_LOCK = "/tmp/u60-signaling-decoder.lock"
CACHE_LIMIT = 512
CACHE_BYTES_LIMIT = 4 * 1024 * 1024
DETAIL_CACHE = {}  # compact JSON bytes, one writer (DecodeLane)
DETAIL_CACHE_BYTES = 0
CACHE_LOCK = threading.Lock()
INDEX_LOCK = threading.Lock()
STATE_LOCK = threading.RLock()
IPC_CLIENTS = 6
DETAIL_SLOTS = 3
PREWARM_MODULES = {'NAS5G': 'pycrate_mobile.NAS5G', 'NASLTE': 'pycrate_mobile.NASLTE',
                   'NR_RRC': 'pycrate_asn1dir.RRCNR', 'LTE_RRC': 'pycrate_asn1dir.RRCLTE'}
NAME_CACHE = {}
NAME_CACHE_LIMIT = 2048
NAME_CACHE_GEN = 0
NAMES_DECODE_BUDGET = 8
NAMES_RRC_CHANNELS = (
    "DL_DCCH",
    "UL_DCCH",
    "DL_CCCH",
    "UL_CCCH",
    "UL_CCCH1",
    "PCCH",
    "BCCH_DL_SCH",
    "BCCH_BCH",
    "RRC_RECONF",
    "RRC_RECONF_COMPLETE",
    "RADIO_BEARER_CONFIG",
    "SIB1", "SIB2", "SIB3", "SIB4", "SIB5", "SIB6", "SIB7", "SIB8", "SIB9",
    "UNKNOWN",
)
WORKER_STATE = {
    "pid": 0,
    "state": "stopped",
    "loaded": [],
    "requests": 0,
    "decoded_records": 0,
    "cache_hits": 0,
    "cache_entries": 0,
}


def json_value(value):
    """Convert pycrate values without leaking byte objects into JSON."""
    if value is None or isinstance(value, (bool, int, float, str)):
        return value
    if isinstance(value, (bytes, bytearray)):
        return {"hex": bytes(value).hex()}
    if isinstance(value, tuple):
        if len(value) == 2 and isinstance(value[0], str):
            return {"choice": value[0], "value": json_value(value[1])}
        if (
            len(value) == 2
            and isinstance(value[0], int)
            and isinstance(value[1], int)
            and not isinstance(value[0], bool)
            and not isinstance(value[1], bool)
            and value[0] >= 0
            and value[1] >= 0
        ):
            number, bits = value
            if bits == 0:
                if number == 0:
                    return {"value": 0, "bits": 0, "hex": ""}
                return [json_value(item) for item in value]
            width = (bits + 7) // 8
            if number.bit_length() <= width * 8:
                return {
                    "value": number,
                    "bits": bits,
                    "hex": number.to_bytes(width, "big", signed=False).hex(),
                }
        return [json_value(item) for item in value]
    if isinstance(value, list):
        return [json_value(item) for item in value]
    if isinstance(value, dict):
        return {str(key): json_value(item) for key, item in value.items()}
    return str(value)


def rrc_message_name(value):
    if not isinstance(value, dict):
        return None
    message = value.get("message")
    if isinstance(message, tuple) and len(message) == 2:
        branch, inner = message
        if branch == "c1" and isinstance(inner, tuple) and len(inner) == 2:
            return inner[0]
        if branch == "messageClassExtension" and isinstance(inner, tuple) and len(inner) == 2:
            if inner[0] == "c2" and isinstance(inner[1], tuple) and len(inner[1]) == 2:
                return inner[1][0]
            return inner[0]
        return branch
    if isinstance(message, dict):
        return "MasterInformationBlock"
    crit = value.get("criticalExtensions")
    if isinstance(crit, tuple) and len(crit) == 2:
        branch, inner = crit
        if branch in ("c1", "c2") and isinstance(inner, tuple) and len(inner) == 2:
            return inner[0]
        if branch != "criticalExtensionsFuture":
            return branch
    return None


def ciphered_nas(payload):
    # TS 24.501 / 24.301 security header types 2 and 4 include ciphering.
    if len(payload) >= 8 and payload[0] == 0x7E and (payload[1] & 0x0F) in (2, 4):
        return True
    return len(payload) >= 7 and (payload[0] & 0x0F) == 7 and ((payload[0] >> 4) & 0x0F) in (2, 4)


def parse_ciphered_nas_header(payload, rat):
    """Decode the unencrypted outer 3GPP TS 24.501 / TS 24.301 security header."""
    if rat == "NR" and len(payload) >= 8 and payload[0] == 0x7E:
        sht = payload[1] & 0x0F
        mac_hex = payload[2:6].hex()
        sqn = payload[6]
        enc_body = payload[7:]
        sht_desc = "%d (%s)" % (sht, SEC_HDR_NAMES.get(sht, "Ciphered"))
        tree = {
            "name": "5GS Security Protected NAS Message",
            "children": [
                {"name": "EPD", "value": "126 (5GS mobility management)"},
                {"name": "SecurityHeaderType", "value": sht_desc},
                {"name": "MessageAuthenticationCode", "value": "0x" + mac_hex},
                {"name": "SequenceNumber", "value": str(sqn)},
                {"name": "CipheredNASMessage", "value": "%d B (%s)" % (len(enc_body), enc_body.hex())},
            ],
        }
        text = (
            "### 5GS Security Protected NAS Message ###\n"
            "  <EPD : 126 (5GS mobility management)>\n"
            "  <SecurityHeaderType : %s>\n"
            "  <MessageAuthenticationCode : 0x%s>\n"
            "  <SequenceNumber : %d>\n"
            "  <CipheredNASMessage : %d bytes (%s)>"
        ) % (sht_desc, mac_hex, sqn, len(enc_body), enc_body.hex())
        return tree, text
    if len(payload) >= 7 and (payload[0] & 0x0F) == 7:
        sht = (payload[0] >> 4) & 0x0F
        mac_hex = payload[1:5].hex()
        sqn = payload[5]
        enc_body = payload[6:]
        sht_desc = "%d (%s)" % (sht, SEC_HDR_NAMES.get(sht, "Ciphered"))
        tree = {
            "name": "EPS Security Protected EMM NAS Message",
            "children": [
                {"name": "ProtocolDiscriminator", "value": "7 (EPS mobility management)"},
                {"name": "SecurityHeaderType", "value": sht_desc},
                {"name": "MessageAuthenticationCode", "value": "0x" + mac_hex},
                {"name": "SequenceNumber", "value": str(sqn)},
                {"name": "CipheredNASMessage", "value": "%d B (%s)" % (len(enc_body), enc_body.hex())},
            ],
        }
        text = (
            "### EPS Security Protected EMM NAS Message ###\n"
            "  <ProtocolDiscriminator : 7 (EPS mobility management)>\n"
            "  <SecurityHeaderType : %s>\n"
            "  <MessageAuthenticationCode : 0x%s>\n"
            "  <SequenceNumber : %d>\n"
            "  <CipheredNASMessage : %d bytes (%s)>"
        ) % (sht_desc, mac_hex, sqn, len(enc_body), enc_body.hex())
        return tree, text
    return None, ""


NAS_FIELD_PREFIXES = ("dedicatednas", "dedicatedinfonas", "nas-pdu", "nas-container")


def carries_ciphered_nas(value, in_nas=False):
    if isinstance(value, dict):
        return any(carries_ciphered_nas(v, in_nas or k.lower().startswith(NAS_FIELD_PREFIXES))
                   for k, v in value.items())
    if isinstance(value, (tuple, list)):
        if isinstance(value, tuple) and len(value) == 2 and isinstance(value[0], str):
            return carries_ciphered_nas(value[1], in_nas or value[0].lower().startswith(NAS_FIELD_PREFIXES))
        return any(carries_ciphered_nas(v, in_nas) for v in value)
    return in_nas and isinstance(value, (bytes, bytearray)) and ciphered_nas(value)



# NAS procedure context is derived from capture order and the device's
# monotonic receive time. Cached protocol decodes contain no context.
NAS_HINTS = {
    0x5D: (2000, 4, "Security Mode Complete"),
    0x42: (3000, 2, "Registration Complete"),
}

NAS_HINTS_LTE = {
    0x5D: (2000, 4, "Security Mode Complete"),
    0x42: (3000, 2, "Attach Complete"),
}


def extract_rrc_nas_pdus(value, in_nas=False):
    """Yield raw dedicated NAS octet blobs embedded inside a decoded RRC value."""
    if isinstance(value, dict):
        for key, child in value.items():
            yield from extract_rrc_nas_pdus(child, in_nas or key.lower().startswith(NAS_FIELD_PREFIXES))
    elif isinstance(value, (tuple, list)):
        if isinstance(value, tuple) and len(value) == 2 and isinstance(value[0], str):
            yield from extract_rrc_nas_pdus(value[1], in_nas or value[0].lower().startswith(NAS_FIELD_PREFIXES))
        else:
            for child in value:
                yield from extract_rrc_nas_pdus(child, in_nas)
    elif in_nas and isinstance(value, (bytes, bytearray)) and len(value) > 0:
        yield bytes(value)


def _dl_dcch_embedded_nas(rat, payload):
    """Fast UPER header extraction for DLInformationTransfer dedicatedNAS-Message without loading pycrate."""
    if len(payload) < 5:
        return b""
    total_bits = len(payload) * 8
    bit_off = None
    nlen = 0
    if rat == "NR" and (payload[0] >> 3) == 5 and (payload[1] & 0x80):
        # DL-DCCH c1(1+4) + txId(2) + critExt(1) + 3 optionals(3) = 11 bits
        if ((payload[1] >> 4) & 1) == 0:
            nlen = ((payload[1] & 0x0F) << 3) | (payload[2] >> 5)
            bit_off = 19
    elif rat == "LTE" and (payload[0] >> 3) == 1 and (payload[1] >> 6) == 0 and ((payload[1] >> 3) & 0x03) == 0:
        # DL-DCCH c1(1+4) + txId(2) + critExt(1) + c1(2) + nonCrit(1) + choice(2) = 13 bits
        if ((payload[1] >> 2) & 1) == 0:
            nlen = ((payload[1] & 0x03) << 5) | (payload[2] >> 3)
            bit_off = 21
    if bit_off is None or nlen < 2 or bit_off + nlen * 8 > total_bits:
        return b""
    shift = total_bits - (bit_off + nlen * 8)
    raw_int = int.from_bytes(payload, "big")
    return ((raw_int >> shift) & ((1 << (nlen * 8)) - 1)).to_bytes(nlen, "big")


def _nas_marker_from_bytes(rat, payload):
    if rat == "NR":
        if len(payload) >= 10 and payload[0] == 0x7E and (payload[1] & 0x0F) in (1, 3):
            if payload[7:9] == b"\x7e\x00":
                payload = payload[7:]
        if len(payload) >= 3 and payload[:2] == b"\x7e\x00" and payload[2] in NAS_HINTS:
            return payload[2]
        return 0
    if rat == "LTE":
        if (len(payload) >= 8 and (payload[0] & 0x0F) == 7 and ((payload[0] >> 4) in (1, 3))
                and (payload[6] & 0x0F) == 7 and (payload[6] >> 4) == 0):
            payload = payload[6:]
        if len(payload) >= 2 and payload[0] == 0x07 and payload[1] in NAS_HINTS_LTE:
            return payload[1]
        return 0
    return 0


def nas_context_marker(record, cached_name=None):
    rat = record.get("rat")
    if rat not in ("NR", "LTE") or record.get("diag_observed") or record.get("truncated") or record.get("incomplete_segments"):
        return None
    if record.get("layer") == "RRC":
        # A previous UL-DCCH may already contain the response. Treat it as
        # a boundary even when its payload has not been decoded yet.
        if record.get("direction") == "uplink" and record.get("channel") == "UL_DCCH":
            return 0
        if record.get("direction") == "downlink" and record.get("channel") == "DL_DCCH":
            if cached_name:
                low = cached_name.lower()
                if "security mode command" in low:
                    return 0x5D
                if (rat == "NR" and "registration accept" in low) or (rat == "LTE" and "attach accept" in low):
                    return 0x42
            try:
                payload = bytes.fromhex(record.get("payload_hex", ""))
            except (TypeError, ValueError):
                return None
            embedded = _dl_dcch_embedded_nas(rat, payload)
            if embedded:
                marker = _nas_marker_from_bytes(rat, embedded)
                if marker:
                    return marker
        return None
    if record.get("layer") not in ("NAS", "5GMM", "5GSM", "EMM", "ESM"):
        return None
    if record.get("direction") != "downlink":
        return 0
    try:
        payload = bytes.fromhex(record.get("payload_hex", ""))
    except (TypeError, ValueError):
        return 0
    return _nas_marker_from_bytes(rat, payload)


def diag_metadata_detail(record):
    dropped = bool(record.get("dropped_in_zlog"))
    msg = (
        "仅取得 DIAG 观测头，未关联到 ZLOG 正文。可能是共享槽覆写或关联失败，无法确定具体消息。"
        if dropped
        else "仅采集到 DIAG 日志头。消息载荷和具体类型不可用。"
    )
    detail = {
        "decoded": False,
        "reason": "diag_metadata_only",
        "name": record.get("name") or "DIAG 观测（内容未知）",
        "message": msg,
    }
    if dropped:
        detail["dropped_in_zlog"] = True
    return detail


def rrc_nas_security_types(value, in_nas=False, rat="NR"):
    if isinstance(value, dict):
        for key, child in value.items():
            yield from rrc_nas_security_types(child, in_nas or key.lower().startswith(NAS_FIELD_PREFIXES), rat)
    elif isinstance(value, tuple) and len(value) == 2 and isinstance(value[0], str):
        yield from rrc_nas_security_types(value[1], in_nas or value[0].lower().startswith(NAS_FIELD_PREFIXES), rat)
    elif isinstance(value, (tuple, list)):
        for child in value:
            yield from rrc_nas_security_types(child, in_nas, rat)
    elif in_nas and isinstance(value, (bytes, bytearray)):
        if rat == "NR" and len(value) >= 8 and value[0] == 0x7E:
            yield value[1] & 0x0F
        elif rat == "LTE" and len(value) >= 7 and (value[0] & 0x0F) == 7:
            yield (value[0] >> 4) & 0x0F


_TRUNCATED_RRC_C1 = {
    ("NR", 26, 9, "UL_DCCH", 0): {
        9: "ueCapabilityInformation",
    },
    ("NR", 26, 4, "DL_DCCH", 0): {
        0: "rrcReconfiguration",
        1: "rrcResume",
        2: "rrcRelease",
        3: "rrcReestablishment",
        4: "securityModeCommand",
        5: "dlInformationTransfer",
        6: "ueCapabilityEnquiry",
    },
    ("LTE", 30, 9, "DL_DCCH", 0): {
        4: "rrcConnectionReconfiguration",
    },
    ("LTE", 30, 11, "UL_DCCH", 0): {
        7: "ueCapabilityInformation",
    },
}


def _extract_nr_ue_cap_container(payload):
    """Extract the inner capability container from a truncated NR ueCapabilityInformation PDU."""
    if len(payload) < 8:
        return None
    try:
        from pycrate_core.charpy import Charpy
    except ImportError:
        return None
    definitions = decoder_module("NR_RRC", "pycrate_asn1dir.RRCNR").NR_RRC_Definitions
    ch = Charpy(payload)
    if ch.get_uint(1) != 0 or ch.get_uint(4) != 9:
        return None
    tx_id = ch.get_uint(2)
    if ch.get_uint(1) != 0:
        return None
    ies_cls = definitions.UECapabilityInformation_IEs
    if getattr(ies_cls, "_ext", None) is not None and ch.get_uint(1) != 0:
        return None
    root_opt = list(getattr(ies_cls, "_root_opt", ()) or ())
    if root_opt:
        opt_bits = ch.get_uint(len(root_opt))
        if "ue-CapabilityRAT-ContainerList" in root_opt:
            has_bit = 1 << (len(root_opt) - 1 - root_opt.index("ue-CapabilityRAT-ContainerList"))
            if not (opt_bits & has_bit):
                return None
    lst_cls = ies_cls._cont["ue-CapabilityRAT-ContainerList"]
    sz_const = getattr(lst_cls, "_const_sz", None)
    sz_lb = getattr(sz_const, "lb", None)
    sz_ub = getattr(sz_const, "ub", None)
    if sz_lb is None or sz_ub is None:
        sz_lb, sz_ub = 0, 8
    sz_bits = max(1, (int(sz_ub) - int(sz_lb)).bit_length())
    list_len = int(sz_lb) + ch.get_uint(sz_bits)
    if list_len < 1:
        return None
    rat_cls = definitions.UE_CapabilityRAT_Container
    if getattr(rat_cls, "_ext", None) is not None and ch.get_uint(1) != 0:
        return None
    rat_opt = list(getattr(rat_cls, "_root_opt", ()) or ())
    if rat_opt:
        ch.get_uint(len(rat_opt))
    rat_elem = rat_cls._cont["rat-Type"]
    rat_elem._from_per(ch)
    rat_type = str(rat_elem())
    b0 = ch.get_uint(8)
    if b0 < 0x80:
        decl_len = b0
    elif (b0 & 0xC0) == 0x80:
        decl_len = ((b0 & 0x3F) << 8) | ch.get_uint(8)
    else:
        return None
    rem_bytes = ch.len_bit() // 8
    if rem_bytes <= 0:
        return None
    return tx_id, rat_type, decl_len, ch.get_bytes(rem_bytes * 8)


def _decode_partial_nr_ue_cap(payload, declared_payload_len=None):
    """Best-effort UPER decode of the captured prefix of NR UE-NR-Capability."""
    extracted = _extract_nr_ue_cap_container(payload)
    if not extracted:
        return None
    tx_id, rat_type, decl_container_len, inner_bytes = extracted
    if rat_type != "nr" or len(inner_bytes) < 4:
        return None
    try:
        from pycrate_core.charpy import Charpy
    except ImportError:
        return None
    definitions = decoder_module("NR_RRC", "pycrate_asn1dir.RRCNR").NR_RRC_Definitions
    cap_cls = definitions.UE_NR_Capability
    ch = Charpy(inner_bytes)
    if getattr(cap_cls, "_ext", None) is not None:
        ch.get_uint(1)
    root_opt = list(getattr(cap_cls, "_root_opt", ()) or ())
    opt_bits = ch.get_uint(len(root_opt)) if root_opt else 0
    opt_map = {
        name: bool((opt_bits >> (len(root_opt) - 1 - idx)) & 1)
        for idx, name in enumerate(root_opt)
    }

    decoded_cap = {}
    decoded_fields = []
    stopped_at = None
    ue_nr_release = None
    ue_nr_bands = []

    for name in cap_cls._root:
        if name in opt_map and not opt_map[name]:
            continue
        elem = cap_cls._cont[name]
        start_cur = ch._cur
        try:
            elem._from_per(ch)
            val = json_value(elem())
            decoded_cap[name] = val
            decoded_fields.append(name)
            if name == "accessStratumRelease":
                ue_nr_release = str(val)
        except Exception:
            stopped_at = name
            if name == "rf-Parameters":
                try:
                    ch_rf = Charpy(inner_bytes)
                    ch_rf._cur = start_cur
                    if getattr(elem, "_ext", None) is not None:
                        ch_rf.get_uint(1)
                    rf_opt = list(getattr(elem, "_root_opt", ()) or ())
                    if rf_opt:
                        ch_rf.get_uint(len(rf_opt))
                    n_bands = ch_rf.get_uint(10) + 1
                    band_elem = elem._cont["supportedBandListNR"]._cont
                    bands_decoded = []
                    for _ in range(n_bands):
                        try:
                            band_elem._from_per(ch_rf)
                            bv = json_value(band_elem())
                            bands_decoded.append(bv)
                            if isinstance(bv, dict) and isinstance(bv.get("bandNR"), int):
                                ue_nr_bands.append(bv["bandNR"])
                        except Exception:
                            break
                    if bands_decoded:
                        decoded_cap["rf-Parameters"] = {
                            "_partial": True,
                            "declaredBandCount": n_bands,
                            "decodedBandCount": len(bands_decoded),
                            "supportedBandListNR": bands_decoded,
                        }
                except Exception:
                    pass
            break

    if not decoded_cap:
        return None

    value = {
        "rrc-TransactionIdentifier": tx_id,
        "rat-Type": rat_type,
        "declared_container_len": decl_container_len,
        "captured_container_len": len(inner_bytes),
        "decoded_root_fields": decoded_fields,
        "stopped_at_field": stopped_at,
        "ue-NR-Capability": decoded_cap,
    }
    lines = [
        "### UE-NR-Capability（基于已捕获前 %d / %d B 载荷局部解码） ###" % (len(inner_bytes), decl_container_len),
        "  rrc-TransactionIdentifier: %d" % tx_id,
        "  rat-Type: %s" % rat_type,
    ]
    if ue_nr_release:
        lines.append("  accessStratumRelease: %s" % ue_nr_release)
    lines.append("  已完整解码根字段: %s" % (", ".join(decoded_fields) or "--"))
    if ue_nr_bands:
        lines.append("  已解码支持 NR 频段 (%d): %s" % (
            len(ue_nr_bands), ", ".join("n%d" % b for b in ue_nr_bands)))
    if stopped_at:
        lines.append("  后续字段于 %s 处因基带 %d B 截断中止（总声明 %s B）" % (
            stopped_at, len(payload), declared_payload_len if declared_payload_len is not None else decl_container_len))

    out = {
        "partial_decoded": True,
        "value": value,
        "text": "\n".join(lines),
    }
    if ue_nr_release:
        out["ue_nr_release"] = ue_nr_release
    if ue_nr_bands:
        out["ue_nr_bands"] = ue_nr_bands
    return out


def _rrc_tx(value):
    """Only the outer RRC message's transaction ID; never borrow a nested one."""
    node = value.get('message') if isinstance(value, dict) else value
    while isinstance(node, (list, tuple)) and len(node) == 2 and isinstance(node[0], str):
        node = node[1]
    if isinstance(node, dict):
        tx = node.get('rrc-TransactionIdentifier')
        if type(tx) is int and 0 <= tx <= 3:
            return tx


def extract_qfis(detail):
    """Only use explicit QoS Flow Identifiers; never derive QFI from 5QI."""
    if not detail.get('decoded') or detail.get('nas_encrypted'):
        return []
    values, pending = set(), [detail.get('value')]
    while pending:
        node = pending.pop()
        if not isinstance(node, dict):
            continue
        if node.get('name') == 'QFI':
            value = str(node.get('value', ''))
            if re.fullmatch('[0-9]{1,2}', value) and 1 <= int(value) <= 63:
                values.add(int(value))
        pending.extend(node.get('children') or ())
    return sorted(values)


def link_bearers(records, metadata):
    """Join positive, capture-local evidence; never assign a default LCID.
    Reconfiguration describes commanded edges, not successful activation.
    Each edge retains its own record number; an absent identifier is unknown.
    """
    states, contexts = {}, {}
    for seq, r in records.items():
        cell = metadata.get(str(seq), {}).get('radio_context')
        if cell:
            contexts.setdefault(r.get('capture_id'), set()).add(cell['index'])
    for seq in sorted(records):
        r, m = records[seq], metadata.get(str(seq))
        cid = r.get('capture_id')
        if not m or not cid or r.get('rat') != 'NR':
            continue
        m.pop('bearer_chain', None)
        # In a mixed-cell window do not attach unscoped NAS to whichever
        # cell arrived last. Only an exact copy inherits its parent context.
        if len(contexts.get(cid, ())) > 1:
            context = m.get('radio_context') or metadata.get(str(m.get('parent_seq')), {}).get('radio_context')
            cid = (cid, context.get('index') if context else None)
        name = (m.get('rrc_name') or m.get('outer_name') or m.get('name') or r.get('name') or '').lower()
        radio = m.get('radio') or {}
        if name in ('rrcsetup','rrcreestablishment','rrcrelease','rrcresume') or radio.get('reset'):
            states.pop(cid, None)
        if (not m.get('decoded') or r.get('opaque') or r.get('diag_observed') or r.get('truncated')
                or r.get('incomplete_segments') or m.get('qxdm_backstep') and r.get('layer') == 'RRC'):
            if r.get('channel') == 'DL_DCCH' or 'reconfig' in name:
                states.pop(cid, None)
            continue
        nas, drbs, channels = states.setdefault(cid, ({}, {}, {}))
        changed, flows = set(), set()

        def release(drb):
            drbs.pop(drb, None)
            for key, (mapped, _) in list(channels.items()):
                if mapped == drb:
                    channels.pop(key)

        for n in (m.get('embedded_nas') or []) if r.get('layer') == 'RRC' else [m]:
            if not n.get('decoded') or n.get('nas_encrypted'):
                continue
            psi = n.get('psi')
            if type(psi) is not int or not 1 <= psi <= 15:
                continue
            label = str(n.get('inner_name') or n.get('name') or name).lower()
            if 'pdu session release complete' in label or 'pdu session establishment request' in label:
                for key in list(nas):
                    if key[0] == psi:
                        nas.pop(key)
                for drb, (p, _) in list(drbs.items()):
                    if p == psi:
                        release(drb)
                continue
            for qfi in n.get('qfis') or ():
                if type(qfi) is int and 1 <= qfi <= 63:
                    nas[psi, qfi] = seq
                    flows.add((psi, qfi))
        if r.get('layer') == 'RRC' and r.get('direction') == 'downlink':
            for drb in radio.get('release_drb', []):
                release(drb)
            for b in radio.get('bearers', []):
                drb, psi = b.get('id'), b.get('psi')
                if type(drb) is not int or not 1 <= drb <= 32:
                    continue
                if psi is not None and drb in drbs and drbs[drb][0] != psi:
                    release(drb)
                if type(psi) is int and 1 <= psi <= 15:
                    drbs.setdefault(drb, (psi, {}))
                if drb not in drbs:
                    continue
                psi, edges = drbs[drb]
                for qfi in b.get('qfi_release', []):
                    edges.pop(qfi, None)
                for qfi in b.get('qfi_add', []):
                    if type(qfi) is int and 1 <= qfi <= 63:
                        edges[qfi] = seq
                changed.add(drb)
            for g in radio.get('groups', []):
                gid = g.get('group_id')
                if type(gid) is not int:
                    continue
                for lcid in g.get('release_lcid', []):
                    channels.pop((gid, lcid), None)
                for ch in g.get('logical_channels', []):
                    channels[gid, ch['lcid']] = (ch['drb'], seq)
                    changed.add(ch['drb'])
        links = []
        for drb, (psi, mapping) in drbs.items():
            for qfi, drb_seq in mapping.items():
                if drb not in changed and (psi,qfi) not in flows:
                    continue
                for (gid, lcid), (mapped, lseq) in channels.items():
                    if mapped != drb:
                        continue
                    edge = dict(psi=psi, qfi=qfi, drb=drb, drb_seq=drb_seq,
                                group_id=gid, lcid=lcid, lcid_seq=lseq)
                    if (psi, qfi) in nas:
                        edge['qfi_seq'] = nas[psi,qfi]
                    links.append(edge)
        if links:
            m['bearer_chain'] = links[:32]


def _nas_summary(detail, rat, payload):
    """Compact protocol metadata. No raw octets or subscriber identities."""
    out = {k: detail[k] for k in ('name', 'decoded', 'psi', 'pti', 'cause_code', 'cause_text',
                                  'security_header_type', 'security_header_label', 'outer_name', 'inner_name')
           if detail.get(k) is not None}
    if rat == 'NR' and (qfis := extract_qfis(detail)):
        out['qfis'] = qfis
    out.update(nas_bytes=len(payload), nas_encrypted=bool(detail.get('nas_encrypted')),
               nas_decrypted=bool(detail.get('nas_decrypted')))
    if payload:
        if rat == 'NR':
            out['protocol'] = {0x7e: '5GMM', 0x2e: '5GSM'}.get(payload[0], 'NAS')
        else:
            out['protocol'] = {7: 'EMM', 2: 'ESM'}.get(payload[0] & 15, 'NAS')
    return out


def _radio_choice(encoded):
    if isinstance(encoded, dict):
        return encoded.get('choice'), encoded.get('value')
    return None, None


def _radio_fields(src, fields):
    return {dest: src[k] for k, dest in fields.items() if type(src.get(k)) in (int, bool, str)}


def _radio_report_rule(rule):
    _, report = _radio_choice(rule.get('reportConfig'))
    out = {'id': rule['reportConfigId']}
    if not isinstance(report, dict):
        return out
    trigger, body = _radio_choice(report.get('reportType') or report.get('triggerType'))
    if not isinstance(body, dict):
        return out
    if trigger in ('periodical', 'periodic'):
        out['event'] = 'periodical'
    interval = re.fullmatch(r'(ms|min)(\d+)', str(body.get('reportInterval', '')))
    if interval:
        out['interval_ms'] = int(interval[2]) * (60000 if interval[1] == 'min' else 1)
    if re.fullmatch(r'r\d+|infinity', str(body.get('reportAmount', ''))):
        out['amount'] = body['reportAmount']
    event, params = _radio_choice(body.get('eventId'))
    if not isinstance(params, dict):
        return out
    m = re.fullmatch(r'event([AB][1-6])(?:-r\d+)?', event or '')
    if not m:
        return out
    out['event'] = m[1]
    # NR puts these in the event choice, LTE in its parent SEQUENCE.
    ttt = params.get('timeToTrigger', body.get('timeToTrigger'))
    hyst = params.get('hysteresis', body.get('hysteresis'))
    if isinstance(ttt, str) and re.fullmatch('ms[0-9]{1,5}', ttt):
        out['ttt_ms'] = int(ttt[2:])
    if type(hyst) is int:
        out['hysteresis_db'] = hyst / 2
    for key, v in params.items():
        if '-Threshold' not in key and '-Offset' not in key:
            continue
        label, raw = _radio_choice(v)
        if type(v) is int:
            raw = v
        if type(raw) is not int:
            continue
        if '-Offset' in key:
            out['offset_db'] = raw / 2
            if label:
                out['offset_quantity'] = label
        else:
            # Configuration thresholds are not measurement result bins.
            out.setdefault('thresholds', []).append({'field': key, 'quantity': label, 'raw': raw})
    return out


def _radio_config(cfg):
    out = {}
    for field, label in (('measObject', 'objects'), ('reportConfig', 'reports'), ('measId', 'links')):
        removed = cfg.get(field + 'ToRemoveList')
        if removed:
            out['remove_' + label] = list(removed)
        for row in cfg.get(field + 'ToAddModList', []):
            if label == 'objects':
                kind, obj = _radio_choice(row.get('measObject'))
                item = {'id': row['measObjectId']}
                if kind in ('measObjectNR', 'measObjectNR-r15', 'measObjectEUTRA'):
                    item['rat'] = 'LTE' if kind == 'measObjectEUTRA' else 'NR'
                    item.update(_radio_fields(obj, {'ssbFrequency':'arfcn', 'carrierFreq':'arfcn',
                                                     'carrierFreq-r15':'arfcn', 'carrierFreq-r13':'arfcn',
                                                     'refFreqCSI-RS':'csi_arfcn', 'ssbSubcarrierSpacing':'scs'}))
            elif label == 'reports':
                item = _radio_report_rule(row)
            else:
                item = {'id': row['measId'], 'object_id': row['measObjectId'], 'report_id': row['reportConfigId']}
            out.setdefault(label, []).append(item)
    return out


def _radio_quantities(values, rat):
    # TS 38.133 / 36.133: indices represent intervals. Do not treat a
    # saturation bin or an event configuration threshold as a point sample.
    if rat == 'NR':
        bins = {'rsrp': (-156, 1, 127), 'rsrq': (-43, .5, 127), 'sinr': (-23, .5, 127)}
    else:
        bins = {'rsrp': (-140, 1, 97), 'rsrq': (-19.5, .5, 34), 'sinr': (-23, .5, 127)}
    out = {}
    for key, raw in values.items():
        metric = {'rsrpResult':'rsrp', 'rsrqResult':'rsrq', 'rs-sinr-Result-r13':'sinr',
                  'rsrpResult-r15':'rsrp', 'rsrqResult-r15':'rsrq', 'rs-sinr-Result-r15':'sinr'}.get(key, key)
        if metric not in bins or type(raw) is not int:
            continue
        low, step, last = bins[metric]
        if not 0 <= raw <= last:
            continue
        start = low + (raw - 1) * step
        unit = ' dBm' if metric == 'rsrp' else ' dB'
        bound = '<%g' % low if not raw else '>=%g' % start if raw == last else '[%g,%g)' % (start, start + step)
        out[metric] = raw
        out[metric + '_range'] = bound + unit
    return out


def _radio_measurements(results, rat):
    cells = []
    out = {'id': results.get('measId-v1250', results['measId']), 'cells': cells}

    def append_cell(role, tech, ref, pci, quantity, beams=(), serving=None):
        if len(cells) >= 12:
            out['partial'] = True
            return
        x = {'role': role, 'rat': tech, 'ref': ref}
        if type(pci) is int:
            x['pci'] = pci
        if serving is not None:
            x['serv_cell_id'] = serving
        x.update(_radio_quantities(quantity, tech))
        if beams:
            x['beams'] = []
            for beam in beams[:4]:
                b = _radio_fields(beam, {'ssb-Index':'index', 'csi-RS-Index':'index', 'ssb-Index-r15':'index'})
                b.update(_radio_quantities(beam.get('ssb-Results') or beam.get('csi-RS-Results')
                                            or beam.get('measResultSSB-Index-r15') or {}, tech))
                x['beams'].append(b)
            if len(beams) > 4:
                x['omitted_beams'] = len(beams) - 4
                out['partial'] = True
        cells.append(x)

    def nr(role, cell, serving=None):
        detail = cell['measResult']
        for ref in ('SSB', 'CSI-RS'):
            q = detail.get('cellResults', {}).get('results' + ref + '-Cell')
            beams = detail.get('rsIndexResults', {}).get('results' + ref + '-Indexes')
            if q is not None or beams:
                append_cell(role, 'NR', ref, cell.get('physCellId'), q or {}, beams, serving)

    if rat == 'NR':
        for row in results.get('measResultServingMOList', []):
            nr('serving', row['measResultServingCell'], row.get('servCellId'))
            if 'measResultBestNeighCell' in row:
                nr('best', row['measResultBestNeighCell'], row.get('servCellId'))
    elif 'measResultPCell' in results:
        append_cell('serving', 'LTE', 'CRS', None, results['measResultPCell'])
    kind, items = _radio_choice(results.get('measResultNeighCells'))
    for cell in items or []:
        if kind == 'measResultListNR':
            nr('neighbor', cell)
        elif kind == 'measResultListEUTRA':
            append_cell('neighbor', 'LTE', 'CRS', cell.get('physCellId', cell.get('eutra-PhysCellId')), cell['measResult'])
        elif kind == 'measResultNeighCellListNR-r15':
            append_cell('neighbor', 'NR', 'SSB', cell.get('pci-r15'), cell.get('measResultCell-r15', {}),
                        cell.get('measResultRS-IndexList-r15', []))
    return out


def _radio_cell_info(common, dedicated):
    x = _radio_fields(common, {'physCellId':'pci'})
    dl = common.get('downlinkConfigCommon', {}).get('frequencyInfoDL', {})
    x.update(_radio_fields(dl, {'absoluteFrequencySSB':'arfcn', 'absoluteFrequencyPointA':'point_a'}))
    x.update(_radio_fields(dedicated, {'firstActiveDownlinkBWP-Id':'dl_bwp', 'defaultDownlinkBWP-Id':'default_dl_bwp'}))
    uplink = dedicated.get('uplinkConfig', {})
    x.update(_radio_fields(uplink, {'firstActiveUplinkBWP-Id':'ul_bwp'}))
    for config, key, label in ((dedicated, 'downlinkBWP', 'dl'), (uplink, 'uplinkBWP', 'ul')):
        if config.get(key + '-ToAddModList'):
            x[label + '_bwp_ids'] = [v['bwp-Id'] for v in config[key + '-ToAddModList']]
        if config.get(key + '-ToReleaseList'):
            x[label + '_bwp_release'] = list(config[key + '-ToReleaseList'])
    return x


def _radio_group(g):
    sp = g.get('spCellConfig', {})
    sync = sp.get('reconfigurationWithSync', {})
    x = _radio_cell_info(sync.get('spCellConfigCommon', {}), sp.get('spCellConfigDedicated', {}))
    x['group_id'] = g['cellGroupId']
    if sync:
        x['sync'] = True
        x.update(_radio_fields(sync, {'t304':'t304'}))
    for row in g.get('sCellToAddModList', []):
        c = _radio_cell_info(row.get('sCellConfigCommon', {}), row.get('sCellConfigDedicated', {}))
        c['index'] = row['sCellIndex']
        x.setdefault('scells', []).append(c)
    if g.get('sCellToReleaseList'):
        x['release_scells'] = list(g['sCellToReleaseList'])
    if g.get('rlc-BearerToReleaseList'):
        x['release_lcid'] = list(g['rlc-BearerToReleaseList'])
    for row in g.get('rlc-BearerToAddModList', []):
        kind, ident = _radio_choice(row.get('servedRadioBearer'))
        if kind == 'srb-Identity':
            x.setdefault('release_lcid', []).append(row['logicalChannelIdentity'])
        if kind == 'drb-Identity':
            x.setdefault('logical_channels', []).append({'lcid': row['logicalChannelIdentity'], 'drb': ident})
    return x


def _radio_label(data):
    parts = []
    cfg = data.get('config') or {}
    if cfg:
        parts.append('测量配置：对象 %d / 规则 %d / 映射 %d' % tuple(len(cfg.get(k, ())) for k in ('objects', 'reports', 'links')))
        removed = sum(len(cfg.get('remove_' + k, ())) for k in ('objects', 'reports', 'links'))
        if removed:
            parts.append('删除 %d' % removed)
        labels = sorted({v['event'] for v in cfg.get('reports', ()) if v.get('event')})
        parts.extend(labels)
    if data.get('bearers'):
        parts.append('DRB ' + ','.join(str(b['id']) for b in data['bearers']))
        for b in data['bearers'][:2]:
            if 'psi' in b:
                parts.append('DRB %d → PDU %d' % (b['id'], b['psi']) +
                             (' QFI ' + ','.join(map(str, b['qfi_add'][:6])) if b.get('qfi_add') else ''))
    if data.get('release_drb'):
        parts.append('释放 DRB ' + ','.join(map(str, data['release_drb'])))
    for g in data.get('groups', ()):
        if g.get('sync'):
            parts.append('同步重配置')
        if g.get('group_id') is not None:
            parts.append('CellGroup %s' % g['group_id'])
        for key, label in [('pci','PCI'), ('arfcn','ARFCN'), ('dl_bwp','DL BWP'), ('ul_bwp','UL BWP')]:
            if key in g:
                parts.append('%s %s' % (label, g[key]))
        for key, label in [('dl_bwp_ids','DL BWP 配置'), ('ul_bwp_ids','UL BWP 配置')]:
            if key in g:
                parts.append(label + ' ' + ','.join(map(str, g[key])))
        if g.get('scells'):
            parts.append('SCell 配置 %d' % len(g['scells']))
    if data.get('measurement'):
        m = data['measurement']
        parts.append('measId %d' % m['id'])
        link = data.get('match', {})
        if link:
            parts.append('按配置关联 #%d' % link['link_seq'])
            if link.get('event'):
                parts.append(link['event'])
            if 'ttt_ms' in link:
                parts.append('TTT %d ms' % link['ttt_ms'])
            if link.get('event') == 'periodical' and link.get('interval_ms'):
                parts.append('周期 %d ms' % link['interval_ms'])
            if 'arfcn' in link:
                parts.append('ARFCN %d' % link['arfcn'])
        for c in m['cells'][:2]:
            parts.append('%s %s%s%s' % ({'serving':'服务', 'neighbor':'邻区', 'best':'最佳邻区'}[c['role']],
                         c['ref'], ' PCI %s' % c['pci'] if 'pci' in c else '',
                         ' RSRP ' + c['rsrp_range'] if 'rsrp_range' in c else ''))
    if data.get('reset'):
        parts.append('重置测量上下文')
    return ' · '.join(parts)


def radio_summary(value, rat, name):
    """Extract whitelisted fields from decoded ASN.1 only. No byte searching.

    pycrate resolves OCTET STRING (CONTAINING CellGroupConfig) into a named
    choice. Unresolved blobs, NAS, security keys and subscriber IDs stay out.
    """
    if rat not in ('NR', 'LTE') or not name:
        return {}
    msg = name.lower().split(' / ')[0].split('-r')[0].replace('_', '')
    if msg not in ('rrcreconfiguration','rrcconnectionreconfiguration','measurementreport',
                   'rrcsetup','rrcconnectionsetup','cellgroupconfig','radiobearerconfig'):
        return {}
    try:
        if not isinstance(value, dict):
            return {}
        node = value if isinstance(value.get('message'), dict) else json_value(value)
        if 'message' in node:
            node = node['message']
        for _ in range(6):
            if 'choice' in node:
                node = node['value']
            elif 'criticalExtensions' in node:
                node = node['criticalExtensions']
            else:
                break
        data = {}
        for _ in range(24):
            if not isinstance(node, dict):
                break
            if 'fullConfig' in node or 'fullConfig-r9' in node:
                data['reset'] = True
            if 'measConfig' in node:
                cfg = _radio_config(node['measConfig'])
                if cfg:
                    data['config'] = cfg
            if 'measResults' in node:
                data['measurement'] = _radio_measurements(node['measResults'], rat)
            bearer = node.get('radioBearerConfig') or node.get('radioResourceConfigDedicated') or node
            for row in bearer.get('drb-ToAddModList', []):
                b = _radio_fields(row, {'drb-Identity':'id','eps-BearerIdentity':'ebi','logicalChannelIdentity':'lcid'})
                kind, cn = _radio_choice(row.get('cnAssociation'))
                if kind == 'sdap-Config':
                    b.update(_radio_fields(cn, {'pdu-Session':'psi','defaultDRB':'default'}))
                    for k, label in (('mappedQoS-FlowsToAdd','qfi_add'),('mappedQoS-FlowsToRelease','qfi_release')):
                        if k in cn:
                            b[label] = list(cn[k])
                elif kind == 'eps-BearerIdentity':
                    b['ebi'] = cn
                data.setdefault('bearers', []).append(b)
            if 'drb-ToReleaseList' in bearer:
                data['release_drb'] = list(bearer['drb-ToReleaseList'])
            if 'cellGroupId' in node:
                data.setdefault('groups', []).append(_radio_group(node))
            for k in ('masterCellGroup','secondaryCellGroup'):
                kind, group = _radio_choice(node.get(k))
                if kind == 'CellGroupConfig' and isinstance(group, dict):
                    data.setdefault('groups', []).append(_radio_group(group))
            if 'mobilityControlInfo' in node:
                mobility = node['mobilityControlInfo']
                g = _radio_fields(mobility, {'targetPhysCellId':'pci', 't304':'t304'})
                g.update(_radio_fields(mobility.get('carrierFreq', {}), {'dl-CarrierFreq':'arfcn'}))
                data.setdefault('groups', []).append(dict(g, sync=True))
            if 'sCellToAddModList-r10' in node:
                scells = []
                for cell in node['sCellToAddModList-r10']:
                    c = _radio_fields(cell.get('cellIdentification-r10', {}), {'physCellId-r10':'pci', 'dl-CarrierFreq-r10':'arfcn'})
                    c['index'] = cell['sCellIndex-r10']
                    scells.append(c)
                data.setdefault('groups', []).append({'scells':scells})
            node = node.get('nonCriticalExtension')
        if data:
            data['summary'] = _radio_label(data)
        return data
    except (TypeError, AttributeError, KeyError, ValueError, RecursionError):
        return {}


def link_radio(records, metadata):
    """Resolve observed configuration deltas in sequence order, window-local.
    Only a complete ID -> object + rule is linked. This is not proof that the
    network accepted the configuration or the UE met a threshold.
    """
    states, previous = {}, {}
    for seq in sorted(records):
        r, meta = records[seq], metadata.get(str(seq), {})
        key = (r.get('capture_id'), r.get('rat'), (meta.get('radio_context') or {}).get('index'))
        if not key[0] or key[1] not in ('NR','LTE') or r.get('layer') != 'RRC':
            continue
        name = str(meta.get('rrc_name') or meta.get('rrc_prefix_type') or r.get('name') or '').lower().split(' / ')[0]
        info = meta.get('radio') or {}
        if (r.get('truncated') or r.get('incomplete_segments') or r.get('diag_observed') or
                r.get('opaque') or meta.get('decoded') is not True):
            # A missing downlink DCCH PDU could have replaced the mapping.
            if 'reconfig' in name or r.get('channel') == 'DL_DCCH':
                states.pop(key, None)
            continue
        if (name in ('rrcrelease','rrcconnectionrelease','rrcsetup','rrcconnectionsetup',
                     'rrcreestablishment','rrcconnectionreestablishment','rrcresume','rrcconnectionresume')
                or info.get('reset')):
            states.pop(key, None)
        if not info:
            continue
        state = states.setdefault(key, {'objects':{}, 'reports':{}, 'links':{}})
        cfg = info.get('config', {})
        if cfg and r.get('direction') != 'uplink':
            for field in ('objects','reports','links'):
                for ident in cfg.get('remove_' + field, ()):
                    state[field].pop(ident, None)
                    # References to removed rules/objects must not resurrect
                    # just because the network reuses the same numeric ID.
                    if field != 'links':
                        ref = 'object_id' if field == 'objects' else 'report_id'
                        state['links'] = {k:v for k,v in state['links'].items() if v[0][ref] != ident}
                for row in cfg.get(field, ()):
                    state[field][row['id']] = row, seq
        if 'measurement' not in info or r.get('direction') == 'downlink':
            continue
        radio = meta['radio'] = dict(info)
        radio.pop('match', None)
        link, ls = state['links'].get(radio['measurement']['id'], (None, None))
        if link:
            obj, osq = state['objects'].get(link['object_id'], (None, None))
            rule, rs = state['reports'].get(link['report_id'], (None, None))
            if obj and rule and obj.get('rat') and max(ls, osq, rs) < seq:
                match = {k:v for k,v in rule.items() if k != 'id'}
                match.update(object_id=link['object_id'], report_id=link['report_id'],
                             link_seq=ls, object_seq=osq, report_seq=rs, rat=obj['rat'])
                if 'arfcn' in obj:
                    match['arfcn'] = obj['arfcn']
                radio['match'] = match
                if match.get('event') == 'periodical' and match.get('interval_ms'):
                    clock_key = (key, link['object_id'], link['report_id'], ls, osq, rs)
                    stamp = _host_us(r)
                    before = previous.get(clock_key)
                    if stamp is not None and before and stamp > before[0]:
                        match.update(previous_seq=before[1], observed_gap_us=stamp-before[0],
                                     interval_delta_us=stamp-before[0]-match['interval_ms']*1000)
                    if stamp is not None:
                        previous[clock_key] = (stamp, seq)
        radio['summary'] = _radio_label(radio)


def decode_rrc(record):
    if record.get("incomplete_segments"):
        missing = int(record.get("missing_mask") or 0)
        return {
            "decoded": False,
            "reason": "incomplete_segments",
            "name": "RRC OTA (incomplete segments)",
            "incomplete_segments": True,
            "seg_mask": record.get("seg_mask"),
            "missing_mask": missing,
            "message": "分段 RRC 信令缺少分片（missing_mask=0x%x），已阻止畸形拼接。" % missing,
        }
    if record.get("truncated"):
        result = {"decoded": False, "reason": "truncated_rrc", "name": "RRC OTA (truncated)",
                  "message": "基带日志只返回了部分 RRC 载荷。"}
        c1_map = _TRUNCATED_RRC_C1.get((
            record.get("rat"), record.get("version"), record.get("pdu_id"),
            record.get("channel"), record.get("segment_id"),
        ))
        if c1_map:
            try:
                prefix = bytes.fromhex(record.get("payload_hex", "")[:2])
            except (TypeError, ValueError):
                prefix = b""
            if prefix and (prefix[0] & 0x80) == 0:
                ptype = c1_map.get(prefix[0] >> 3)
                if ptype:
                    msg = ("已从 RRC 消息选择位识别类型，能力字段仍待完整载荷。"
                           if ptype == "ueCapabilityInformation"
                           else "已从 RRC 消息选择位识别类型，完整字段仍待完整载荷。")
                    result.update(name="%s (truncated)" % ptype, rrc_prefix_type=ptype, message=msg)
                    if record.get("rat") == "NR" and ptype == "ueCapabilityInformation":
                        try:
                            full_prefix = bytes.fromhex(record.get("payload_hex", ""))
                            partial = _decode_partial_nr_ue_cap(
                                full_prefix, declared_payload_len=record.get("declared_payload_len"))
                        except Exception:
                            partial = None
                        if partial:
                            result.update(partial)
                            band_str = ", ".join("n%d" % b for b in partial.get("ue_nr_bands", []))
                            rel = partial.get("ue_nr_release") or "--"
                            decl = record.get("declared_payload_len") or "?"
                            result["message"] = (
                                "已基于前 %d / %s B 截断载荷局部解码 UE-NR-Capability（%s%s）；末尾字段受基带 969 B 上限截断。"
                                % (len(full_prefix), decl, rel, ("，已解出 NR 频段: " + band_str) if band_str else "")
                            )
        return result
    rat = record.get("rat")
    channel = record.get("channel")
    candidates = {"NR": NR_RRC_TYPES, "LTE": LTE_RRC_TYPES}.get(rat, {}).get(channel)
    strict_roundtrip = False
    if not candidates and rat == "NR" and record.get("pdu_id") == 22:
        candidates = ["SIB5"]
    elif not candidates:
        candidates = _FALLBACK_RRC_TYPES.get(rat)
        strict_roundtrip = True
    if not candidates:
        return {
            "decoded": False,
            "reason": "unsupported_rrc_channel",
            "message": "RRC 信道未映射（日志 %s，版本 %s，PDU %s），已保留原始数据。" % (
                record.get('log_id', '?'), record.get('version', '?'), record.get('pdu_id', '?')),
        }

    payload = bytes.fromhex(record.get("payload_hex", ""))
    if rat == "NR":
        definitions = decoder_module("NR_RRC", "pycrate_asn1dir.RRCNR").NR_RRC_Definitions
    else:
        definitions = decoder_module("LTE_RRC", "pycrate_asn1dir.RRCLTE").EUTRA_RRC_Definitions
    errors = []
    for type_name in candidates:
        try:
            pdu = getattr(definitions, type_name)
            pdu.from_uper(payload)
            if strict_roundtrip and pdu.to_uper() != payload:
                continue
            value = pdu()
            result = {
                "decoded": True,
                "decoder": "pycrate",
                "asn1_type": type_name,
                "value": json_value(value),
                "text": pdu.to_asn1(),
            }
            if record.get("direction") not in ("uplink", "downlink"):
                result["direction"] = "uplink" if type_name in _STANDALONE_UL_RRC_TYPES else "downlink"
            name = rrc_message_name(value) or (type_name.lower() if type_name.startswith("SIB") else type_name)
            if name:
                result["name"] = name
                result['rrc_name'] = name
                radio = radio_summary(result['value'], rat, name)
                if radio:
                    result['radio'] = radio
            tx = _rrc_tx(value)
            if tx is not None:
                result['rrc_tx'] = tx
            nas_pdus = list(extract_rrc_nas_pdus(value))
            if nas_pdus:
                embedded = []
                for blob in nas_pdus:
                    nas_rec = {
                        "rat": rat,
                        "direction": record.get("direction"),
                        "payload_hex": blob.hex(),
                    }
                    for ctx_k in ("capture_id", "seq", "recv_mono_ms"):
                        if ctx_k in record:
                            nas_rec[ctx_k] = record[ctx_k]
                    embedded.append(decode_nas(nas_rec))
                text_parts = [result["text"]]
                for idx, nas_det in enumerate(embedded, 1):
                    label = nas_det.get("name") or ("NAS #%d" % idx)
                    if nas_det.get("text"):
                        text_parts.append("\n=== Embedded NAS #%d: %s ===\n%s" % (idx, label, nas_det["text"]))
                result["text"] = "\n".join(text_parts)
                emb_trees = [d["value"] for d in embedded if d.get("value") is not None]
                if isinstance(result.get("value"), dict) and emb_trees:
                    result["value"]["_embeddedNAS"] = emb_trees[0] if len(emb_trees) == 1 else emb_trees
                result["embedded_nas"] = [_nas_summary(d, rat, blob)
                                          for d, blob in zip(embedded, nas_pdus)]
                primary_sht = next(
                    (d for d in embedded if d.get("nas_encrypted") and not d.get("nas_decrypted") and d.get("security_header_type") is not None),
                    next((d for d in embedded if d.get("security_header_type") is not None), None),
                )
                if primary_sht is not None:
                    result["security_header_type"] = primary_sht["security_header_type"]
                    result["security_header_label"] = primary_sht.get("security_header_label")
                for nas_det in embedded:
                    for field in ("psi", "pti", "cause_code", "cause_text", "dnn", "five_qi"):
                        if field in nas_det and field not in result:
                            result[field] = nas_det[field]
                still_ciphered = [d for d in embedded if d.get("nas_encrypted") and not d.get("nas_decrypted")]
                decrypted_any = any(d.get("nas_decrypted") for d in embedded)
                if still_ciphered:
                    result["nas_security_types"] = list(rrc_nas_security_types(value, rat=rat))
                    result.update(
                        name=(name or type_name) + " / NAS（已加密）",
                        nas_encrypted=True,
                        message="外层 RRC ASN.1 已完整解码；内嵌 dedicatedNAS-Message 载荷受安全加密保护（已解析外层安全头 MAC / SQN）。",
                    )
                else:
                    nas_names = []
                    for d in embedded:
                        lbl = d.get("name")
                        if lbl and lbl not in nas_names:
                            nas_names.append(lbl)
                    if nas_names:
                        result["name"] = (name or type_name) + " / " + " + ".join(nas_names)
                    if decrypted_any:
                        result["nas_encrypted"] = False
                        result["nas_decrypted"] = True
                        result["message"] = "外层 RRC ASN.1 与内嵌加密 NAS 已解密并完整解码。"
            return result
        except Exception as exc:
            errors.append({"asn1_type": type_name, "error": "%s: %s" % (type(exc).__name__, exc)})
    return {
        "decoded": False,
        "reason": "unsupported_rrc_channel" if strict_roundtrip else "rrc_decode_failed",
        "message": (
            "RRC 信道未映射（日志 %s，版本 %s，PDU %s），已保留原始数据。" % (
                record.get('log_id', '?'), record.get('version', '?'), record.get('pdu_id', '?'))
            if strict_roundtrip
            else "RRC ASN.1 解码失败，已保留原始数据。"
        ),
        "errors": errors,
    }


def nas_text_tree(text):
    """Turn pycrate's consistently indented NAS representation into a tree."""
    root = {"name": "NAS", "children": []}
    stack = [(-1, root)]
    for line in text.splitlines():
        if not line.strip():
            continue
        indent = len(line) - len(line.lstrip(" "))
        stripped = line.strip()
        container = re.match(r"^###\s*(.*?)\s*###$", stripped)
        field = re.match(r"^<([^:>]+?)(?:\s*:\s*(.*))?>$", stripped)
        if container:
            node = {"name": container.group(1), "children": []}
        elif field:
            node = {"name": field.group(1).strip(), "value": field.group(2) or ""}
        else:
            node = {"name": stripped}
        while len(stack) > 1 and stack[-1][0] >= indent:
            stack.pop()
        stack[-1][1].setdefault("children", []).append(node)
        if container:
            stack.append((indent, node))
    return root["children"][0] if len(root["children"]) == 1 else root


def gsm_metadata(msg):
    """Inspect only a parsed 5GSM message or N1 SM NAS transport container."""
    if msg._name in ('5GMMULNASTransport', '5GMMDLNASTransport'):
        if msg['PayloadContainerType']['V'].get_val() != 1:
            return {}
        # A successfully parsed N1 message replaces the raw V buffer in this IE.
        msg = next((item for item in msg['PayloadContainer']
                    if item._name.startswith('5GSM')), None)
    if msg is None or not msg._name.startswith('5GSM'):
        return {}
    fields = {item._name: item for item in msg}  # skips transparent (absent) IEs
    header = fields.get('5GSMHeader')
    if header is None:
        return {}
    metadata = {'psi': header['PDUSessID'].get_val(), 'pti': header['PTI'].get_val()}
    if '5GSMCause' in fields:
        for field in fields['5GSMCause']:
            if field._name == '5GSMCause':
                code = field.get_val()
                metadata['cause_code'] = code
                label = field.get_dic().get(code)
                if label:
                    metadata['cause_text'] = label
    return metadata


def _parse_plain_nas(rat, direction, payload):
    if rat == "NR":
        nas = decoder_module("NAS5G", "pycrate_mobile.NAS5G")
        msg, err = nas.parse_NAS5G(payload)
    elif rat == "LTE":
        nas = decoder_module("NASLTE", "pycrate_mobile.NASLTE")
        pd = payload[0] & 15 if payload else None
        if pd == 2:
            msg, err = nas.parse_NASLTE_MO(payload, sec_hdr=False)
        elif pd != 7:
            msg, err = None, 97
        elif direction == "downlink":
            msg, err = nas.parse_NASLTE_MT(payload)
        else:
            msg, err = nas.parse_NASLTE_MO(payload)
            if direction != "uplink":
                other, other_err = nas.parse_NASLTE_MT(payload)
                if not err and not other_err and msg.show() != other.show():
                    return {"decoded": False, "reason": "ambiguous_lte_nas_direction"}
                if err and not other_err:
                    msg, err = other, other_err
    else:
        return {"decoded": False, "reason": "unsupported_nas_rat"}
    text = msg.show() if msg is not None else ""
    result = {
        "decoded": bool(msg is not None and not err),
        "decoder": "pycrate",
        "decoder_class": type(msg).__name__ if msg is not None else None,
        "decode_error": err,
        "value": nas_text_tree(text) if text else None,
        "text": text,
    }
    if result['decoded'] and rat == 'NR':
        result.update(gsm_metadata(msg))
    # Only read an actual decoded cause IE in its own namespace. In
    # particular, an optional 5GSM cause on Accept is not a Reject.
    if result['decoded'] and 'cause_code' not in result:
        for ie in msg:
            if ie._name not in ('5GMMCause', 'EMMCause', 'ESMCause'):
                continue
            for atom in ie:
                if atom._name == ie._name and type(atom.get_val()) is int:
                    code = atom.get_val()
                    result['cause_code'] = code
                    label = (atom.get_dic() or {}).get(code)
                    if label:
                        result['cause_text'] = label
                    break
    labels = []

    def header_names(node):
        children = node.get("children", [])
        if node["name"] in ("5GMMHeader", "5GSMHeader", "EMMHeader", "ESMHeader"):
            for field in children:
                if field["name"] == "Type":
                    match = re.fullmatch(r"\d+\s*\((.+)\)", field.get("value", ""))
                    if match:
                        labels.append(match.group(1))
        for child in children:
            header_names(child)

    if text and result["value"]:
        header_names(result["value"])
    if labels:
        result["name"] = " / ".join(labels)
        if len(labels) > 1:
            result.update(outer_name=labels[0], inner_name=labels[-1])
    elif result["decoded"] and type(msg).__name__ == "EMMServiceRequest":
        result["name"] = "Service request"
    if not result["decoded"]:
        result["reason"] = "nas_decode_incomplete"
        result["message"] = "NAS 未能完整解码；安全保护或不支持的字段将以原始数据保留。"
    return result


def _plausible_null_cipher_inner(rat, inner):
    if rat == "NR":
        return len(inner) >= 3 and inner[0] == 0x7E and inner[1] == 0x00 and 0x41 <= inner[2] <= 0x6B
    if rat == "LTE":
        if len(inner) < 2:
            return False
        return (inner[0] == 0x07 and 0x41 <= inner[1] <= 0x64) or (
            (inner[0] & 0x0F) == 0x02 and 0xC1 <= inner[1] <= 0xE8)
    return False


def decode_nas(record):
    payload = bytes.fromhex(record.get("payload_hex", ""))
    rat = record.get("rat")
    direction = record.get("direction")
    sht = nas_security_header_type(payload, rat)
    sht_label = nas_security_header_label(sht)

    def _with_sht(out):
        if sht is not None:
            out["security_header_type"] = sht
            out["security_header_label"] = sht_label
        return out

    if ciphered_nas(payload):
        hdr_tree, hdr_text = parse_ciphered_nas_header(payload, rat)
        null_inner = payload[7:] if (rat == "NR" and len(payload) >= 10) else (
            payload[6:] if (rat == "LTE" and len(payload) >= 8) else b"")
        if null_inner and _plausible_null_cipher_inner(rat, null_inner):
            plain_res = _parse_plain_nas(rat, direction, null_inner)
            if plain_res.get("decoded"):
                inner_name = plain_res.get("name") or plain_res.get("decoder_class") or "NAS"
                alg = "NEA0" if rat == "NR" else "EEA0"
                out = {
                    "decoded": True,
                    "decoder": "pycrate+null-cipher",
                    "decoder_class": plain_res.get("decoder_class"),
                    "decode_error": plain_res.get("decode_error", 0),
                    "name": "%s（空加密明文）" % inner_name,
                    "nas_decrypted": True,
                    "nas_encrypted": False,
                    "cipher_alg": alg,
                    "value": {
                        "_securityHeader": hdr_tree,
                        "_decryption": {"alg": alg, "key_source": "null_cipher"},
                        "nas": plain_res.get("value"),
                    },
                    "text": "%s\n\n=== Null-Cipher Plaintext NAS (%s) ===\n%s" % (
                        hdr_text or "", alg, plain_res.get("text") or ""),
                    "message": "外层安全头标记加密（SHT=2/4），但内层为 %s 空加密明文，已完整解码。" % alg,
                }
                for extra in ("outer_name", "inner_name", "psi", "pti", "cause_code", "cause_text", "dnn", "five_qi"):
                    if extra in plain_res:
                        out[extra] = plain_res[extra]
                return _with_sht(out)
        if NAS_CRYPTO is not None and NAS_CRYPTO.active_key_fingerprint() and rat in ("NR", "LTE"):
            dec = NAS_CRYPTO.try_decrypt_nas(
                payload,
                rat,
                direction,
                capture_id=record.get("capture_id"),
                validator=lambda plain: bool(_parse_plain_nas(rat, direction, plain).get("decoded")),
            )
            if dec is not None:
                inner = _parse_plain_nas(rat, direction, dec["plaintext"])
                if inner.get("decoded"):
                    inner_name = inner.get("name") or inner.get("decoder_class") or "NAS"
                    dec_meta = {
                        "alg": dec["alg_name"],
                        "count": dec["count"],
                        "bearer": dec["bearer"],
                        "direction_bit": dec["direction_bit"],
                        "key_source": dec["key_source"],
                    }
                    combined_text = "%s\n\n=== Decrypted NAS (%s, COUNT=%d) ===\n%s" % (
                        hdr_text or "",
                        dec["alg_name"],
                        dec["count"],
                        inner.get("text") or "",
                    )
                    out = {
                        "decoded": True,
                        "decoder": "%s+decrypt" % (inner.get("decoder") or "pycrate"),
                        "decoder_class": inner.get("decoder_class"),
                        "decode_error": inner.get("decode_error", 0),
                        "name": "%s（已解密）" % inner_name,
                        "nas_decrypted": True,
                        "nas_encrypted": False,
                        "cipher_alg": dec["alg_name"],
                        "count": dec["count"],
                        "value": {
                            "_securityHeader": hdr_tree,
                            "_decryption": dec_meta,
                            "nas": inner.get("value"),
                        },
                        "text": combined_text,
                        "message": "已使用本地配置密钥（%s, COUNT=%d）解密并完整解析 NAS 载荷。" % (
                            dec["alg_name"], dec["count"]),
                    }
                    for extra in ("outer_name", "inner_name", "psi", "pti", "cause_code", "cause_text", "dnn", "five_qi"):
                        if extra in inner:
                            out[extra] = inner[extra]
                    return _with_sht(out)
        return _with_sht({
            "decoded": bool(hdr_tree is not None),
            "decoder": "3gpp-sec-hdr",
            "name": "NAS（已加密）",
            "nas_encrypted": True,
            "reason": "ciphered_nas",
            "value": hdr_tree,
            "text": hdr_text,
            "message": "NAS 安全头指示内层载荷已加密（内层消息类型不可见），以下展示外层明文安全头（MAC / SQN）与原始字节。",
        })
    return _with_sht(_parse_plain_nas(rat, direction, payload))


def inferred_nas_direction(record):
    """Infer only missing B800 5GSM direction; preserve known source direction."""
    if record.get("direction") not in (None, "", "unknown"):
        return None
    if record.get("rat") != "NR" or record.get("channel") != "5GSM":
        return None
    try:
        payload = bytes.fromhex(record.get("payload_hex", ""))
    except (TypeError, ValueError):
        return None
    if len(payload) < 4 or payload[0] != 0x2E:
        return None
    return NAS_5GSM_DIRECTIONS.get(payload[3])


def _observe_record_nas(capture_id, record):
    rat = record.get("rat")
    if rat not in ("NR", "LTE") or record.get("diag_observed") or record.get("truncated"):
        return
    try:
        payload = bytes.fromhex(record.get("payload_hex", ""))
    except (TypeError, ValueError):
        return
    if not payload:
        return
    layer = record.get("layer")
    if layer in ("NAS", "5GMM", "5GSM", "EMM", "ESM"):
        NAS_CRYPTO.observe_nas_bytes(capture_id, rat, payload)
    elif layer == "RRC" and record.get("channel") == "DL_DCCH":
        embedded = _dl_dcch_embedded_nas(rat, payload)
        if embedded:
            NAS_CRYPTO.observe_nas_bytes(capture_id, rat, embedded)


# Passive observations from the current session owner only. A new WDS client
# can report disconnected even when another client owns a working bearer.
NETWORK_FILE = '/tmp/u60-signaling-network.json'
STATUS_FILE = '/tmp/u60-signaling-status.json'
STATE_FILE = '/tmp/u60-state.json'
WDS_ENV = '/tmp/run/u60-5g.env'
WDS_NOTE = '/tmp/run/u60-wds-indication.json'
NETWORK_LIMIT = 128


def _small_file(path, limit=65536):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, 'rb') as f:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_uid != os.geteuid() or st.st_size > limit:
            raise ValueError('invalid state file')
        return f.read(limit + 1)


def _small_json(path):
    try:
        obj = json.loads(_small_file(path))
        if isinstance(obj, dict):
            return obj
    except (ValueError, OSError, RecursionError):
        pass
    return {}


def _wds_ready(path):
    try:
        pairs = dict(row.split(b'=', 1) for row in _small_file(path, 8192).splitlines() if b'=' in row)
    except FileNotFoundError:
        return 'missing'
    except (OSError, ValueError):
        return 'unknown'
    if pairs.get(b'READY') != b'1':
        return 'unknown'
    families = [i for i in ('4', '6') if re.fullmatch(rb'[1-9][0-9]{0,9}', pairs.get(b'PDH' + i.encode(), b''))]
    return 'ready' + ''.join(families)


def _network_sample(s, wds, now):
    # u60-modemd's Serving System state is polled and debounced. WAN.up is
    # interface readiness, not the modem's packet service status indication.
    out = {'wds_session': wds}
    if type(s.get('ts')) is not int or not 0 <= now - s['ts'] <= 15:
        return out
    modem, wan = s.get('modem'), s.get('wan')
    if isinstance(modem, dict):
        for k in ('registered', 'roaming'):
            if type(modem.get(k)) is bool:
                out[k] = modem[k]
        if modem.get('registered') is True:
            if modem.get('rat') in ('5G','4G','3G','2G','LTE','NR','5G NSA','5G SA'):
                out['rat'] = modem['rat']
            for k, maxval in (('pci', 1007), ('arfcn', 3279165)):
                if type(modem.get(k)) is int and 0 <= modem[k] <= maxval and (k != 'arfcn' or modem[k]):
                    out[k] = modem[k]
    if isinstance(wan, dict) and type(wan.get('up')) is bool:
        out['wan_up'] = wan['up']
    return out


def _parse_serving_system(text):
    # qmicli builds use both 'PS:' and 'PS attach state:'. Never retain
    # operator, area, phone number or any other serving-system fields.
    def field(label, allowed):
        m = re.search(r"(?im)^\s*" + label + r":\s*'([a-z0-9-]+)'", text)
        return m[1].lower() if m and m[1].lower() in allowed else None
    reg = field('Registration state', ('registered','not-registered','not-registered-searching',
                                        'registration-denied','unknown'))
    if not reg:
        return {}
    result = {'registration':reg}
    for part in ('PS', 'CS'):
        value = field(part + '(?: attach state)?', ('attached','detached','unknown'))
        if value:
            result[part.lower()+'_attach'] = value
    radios = re.findall(r"(?im)^\s*\[\d+\]:\s*'(5gnr|nr5g|lte)'", text)
    if radios:
        result['rat'] = 'NR' if any(x.lower() != 'lte' for x in radios) else 'LTE'
    return result


def _nas_direct_sample():
    try:
        proc = subprocess.run(['/usr/bin/qmicli','-d','qrtr://3','--nas-get-serving-system'],
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                              timeout=2, check=False, text=True, env=dict(os.environ, LC_ALL='C'))
        return {} if proc.returncode else _parse_serving_system(proc.stdout)
    except (OSError, subprocess.SubprocessError, UnicodeError):
        return {}


_WDS_REASONS = {1:'未指定', 2:'客户端结束'}
_WDS_INTERNAL = {
    201:'内部错误', 202:'会话已结束', 205:'正在关闭', 206:'网络侧发起终止',
    208:'不允许 IPv4 会话', 209:'IPv4 会话受限', 210:'不允许 IPv6 会话', 211:'IPv6 会话受限',
    212:'调制解调器重启', 215:'正在关闭物理链路', 219:'低功耗或关机', 220:'APN 已禁用',
    227:'PDN 空闲计时器到期', 230:'APN 不匹配', 231:'IP 版本不匹配', 233:'配置文件无效',
    237:'接口正在使用', 239:'漫游时禁止该 APN', 240:'APN 参数变化',
}


def _annotate_wds(event):
    if event.get('source') != 'wds_indication':
        return event
    event = dict(event)
    if event.get('reason') in _WDS_REASONS:
        event['reason_text'] = _WDS_REASONS[event['reason']]
    if event.get('verbose_type') == 2 and event.get('verbose_code') in _WDS_INTERNAL:
        event['verbose_text'] = _WDS_INTERNAL[event['verbose_code']]
    return event


class NetworkTimeline:
    """Single writer. All qmicli calls run off the IPC and acquisition lanes."""
    def __init__(self):
        self.cid = None
        self.events = []
        self.last = {}
        self.last_nas = None
        self.started = self.dropped = 0
        self.recent = []

    def update(self, cid, stamp, snapshot, note, nas=None, begin=None):
        if self.cid != cid:
            self.__init__()
            self.cid, self.started = cid, begin if begin is not None else stamp
        initial = not self.events
        count = len(self.events)
        changes = {k:v for k,v in snapshot.items() if self.last.get(k) != v}
        self.last = dict(snapshot)
        history = note.get('history')
        for n in (history[-16:] if isinstance(history,list) and history else [note]):
            if not isinstance(n,dict):
                continue
            t, family, status = n.get('mono_us'), n.get('family'), n.get('status')
            if not (type(t) is int and self.started <= t <= stamp and family in (4,6) and
                    status in ('connected','disconnected','suspended','authenticating','unknown')):
                continue
            identity = (t, family, status)
            if identity in self.recent:
                continue
            self.recent = (self.recent + [identity])[-32:]
            event = {'source':'wds_indication', 'at_us':t, 'family':family, 'status':status}
            for k in ('reason','verbose_type','verbose_code'):
                if type(n.get(k)) is int and n[k] != -1:
                    event[k] = n[k]
            self.events.append(_annotate_wds(event))
        if changes:
            self.events.append({'source':'state_sample','at_us':stamp,'baseline':initial,'changes':changes})
        if nas and nas != self.last_nas:
            self.events.append(dict(nas, source='nas_snapshot', at_us=stamp, begin_us=begin,
                                    baseline=self.last_nas is None))
            self.last_nas = dict(nas)
        if len(self.events) == count:
            return False
        self.events.sort(key=lambda e:e['at_us'])
        if len(self.events) > NETWORK_LIMIT:
            self.dropped += len(self.events) - NETWORK_LIMIT
            self.events = self.events[-NETWORK_LIMIT:]
        return True

    def poll(self):
        status = _small_json(STATUS_FILE)
        cid, pid = status.get('capture_id'), status.get('pid')
        if not (status.get('running') and status.get('capture_ready') and isinstance(cid,str) and cid
                and type(pid) is int and pid > 1 and os.path.isdir('/proc/%d' % pid)):
            return False
        begin = time.monotonic_ns() // 1000
        nas = _nas_direct_sample()
        now = _small_json(STATUS_FILE)
        if not now.get('running') or now.get('capture_id') != cid or now.get('pid') != pid:
            return False
        state = _network_sample(_small_json(STATE_FILE), _wds_ready(WDS_ENV), int(time.time()))
        note = _small_json(WDS_NOTE)
        stamp = time.monotonic_ns() // 1000
        if self.cid != cid:
            saved = _small_json(NETWORK_FILE)
            if saved.get('capture_id') == cid and isinstance(saved.get('events'), list):
                self.__init__()
                self.cid, self.started = cid, begin
                self.events = saved['events'][-NETWORK_LIMIT:]
                self.dropped = int(saved.get('dropped') or 0)
        if self.update(cid, stamp, state, note, nas, begin):
            tmp = None
            try:
                with tempfile.NamedTemporaryFile('w',dir=os.path.dirname(NETWORK_FILE),delete=False) as stream:
                    tmp = stream.name
                    json.dump({'capture_id':cid,'events':self.events,'dropped':self.dropped},stream)
                os.replace(tmp, NETWORK_FILE)
            finally:
                if tmp and os.path.exists(tmp):
                    os.unlink(tmp)
        return True

    def observe(self, stop, active):
        while not stop.is_set():
            try:
                running = self.poll()
            except (OSError, ValueError, TypeError):
                running = False
            if running:
                active.set()
            else:
                active.clear()
            # Bound background work; no second WDS client or busy poll.
            fast = running and (time.monotonic_ns()//1000 - self.started < 30000000 or
                                not self.last_nas or self.last_nas['registration'] != 'registered' or
                                self.last.get('wds_session') == 'missing')
            stop.wait(0.45 if fast else 1.0)


def _attach_network(path, records, metadata):
    if not records:
        return
    # A decoded JSONL is self-contained. Do not silently strip sidecar data
    # on re-export, or attach the live capture's events to another session.
    if os.fspath(path) != os.fspath(CAPTURE_PATH):
        for seq, record in records.items():
            events = record.get('network_events')
            if not isinstance(events, list):
                continue
            valid = [_annotate_wds(e) for e in events[-NETWORK_LIMIT:] if isinstance(e,dict)
                     and type(e.get('at_us')) is int and 0 <= e['at_us'] < 2**63
                     and e.get('source') in ('state_sample','nas_snapshot','wds_indication')
                     and len(json.dumps(e)) <= 4096]
            if valid:
                metadata[str(seq)]['network_events'] = valid
            if type(record.get('network_evicted')) is int:
                metadata[str(seq)]['network_evicted'] = record['network_evicted']
        return
    sample = _small_json(NETWORK_FILE)
    cid = sample.get('capture_id')
    if not cid or not isinstance(sample.get('events'), list):
        return
    times = sorted((_host_us(r), seq) for seq,r in records.items()
                   if r.get('capture_id') == cid and _host_us(r) is not None)
    if not times:
        return
    # Anchor to the next row only for serialization. Preserve actual observation
    # time; a state observation never proves the content of that row.
    from bisect import bisect_left
    for event in sample['events'][-NETWORK_LIMIT:]:
        if not isinstance(event, dict) or type(event.get('at_us')) is not int:
            continue
        i = min(len(times)-1,bisect_left(times, (event['at_us'],)))
        metadata[str(times[i][1])].setdefault('network_events', []).append(_annotate_wds(event))
    if sample.get('dropped'):
        metadata[str(times[0][1])]['network_evicted'] = sample['dropped']


def _host_us(record, stem='recv_mono'):
    us = record.get(stem + '_us')
    if type(us) is int and us >= 0:
        return us
    ms = record.get(stem + '_ms')
    return ms * 1000 if type(ms) is int and ms >= 0 else None


def _nr_cell_context(r, cells):
    """MU5250 B821 v26: context from the log header, not the active SIM.
    The upper 24 bits in the observed 60-bit field carry PLMN BCD. Keep
    the full field private; use a capture-local ordinal to distinguish reuse.
    """
    if (r.get('rat') != 'NR' or r.get('log_id') != 'B821' or r.get('version') != 26
            or not r.get('capture_id') or r.get('opaque') or r.get('diag_observed')):
        return None
    try:
        hdr = bytes.fromhex(r.get('raw_hex', '')[:94])
        if len(hdr) != 47 or hdr[2:4] != b'\x21\xb8' or hdr[12:16] != b'\x1a\0\0\0':
            return None
        pci, packed, freq = struct.unpack_from('<HQI', hdr, 19)
        if (pci > 1007 or not 0 < freq <= 3279165 or not 0 < packed < 1 << 60
                or r.get('pci') != pci or r.get('arfcn') != freq):
            return None
        digits = '%06x' % (packed >> 36)
        plmn = digits[1]+digits[0]+digits[3]+digits[5]+digits[4]+('' if digits[2]=='f' else digits[2])
        if not plmn.isdigit() or plmn.startswith('000'):
            return None
        mapping = cells.setdefault(r['capture_id'], {})
        index = mapping.setdefault((packed, pci, freq), len(mapping)+1)
        return dict(index=index, plmn=plmn, pci=pci, arfcn=freq, source='b821_v26')
    except (TypeError, ValueError):
        return None


class CaptureClocks:
    """Validate the candidate 1.25 ms coarse QXDM tick, never assume a UTC epoch.

    One independent domain per capture/RAT/source. Ignore unverified low bits.
    A relative origin is the first arrival, not an absolute transmit timestamp.
    """
    def __init__(self):
        self.domains = {}
        self.cells = {}

    def observe(self, r):
        host = _host_us(r)
        meta = {'host_precision': 'us' if type(r.get('recv_mono_us')) is int else 'ms',
                'qxdm_valid': False, 'clock_status': 'unavailable'}
        cell = _nr_cell_context(r, self.cells)
        if cell:
            meta['radio_context'] = cell
        if host is None:
            meta['host_precision'] = 'unknown'
        raw = r.get('qxdm_ts')
        if (host is None or r.get('opaque') or r.get('diag_observed') or r.get('qxdm_valid') is False
                or not isinstance(raw, str) or not re.fullmatch('[0-9a-fA-F]{16}', raw)):
            return meta
        q = int(raw, 16)
        ticks = q >> 16
        if not ticks:
            return meta
        name = '%s:%s' % (r.get('rat', 'unknown'), r.get('source') or 'zlog')
        key = (r.get('capture_id'), name)
        state = self.domains.get(key)
        back = bool(state and q < state['prev'])
        # A small inversion may be a delayed event. Do not silently clamp or
        # reorder it. A large discontinuity starts an independent epoch.
        reset = state and (host < state['last'] or
                           abs((ticks - (state['prev'] >> 16)) * 1250 - (host - state['last'])) > 2000000)
        if not state or reset:
            state = {'epoch': state['epoch'] + 1 if state else 0, 'anchor': ticks,
                     'origin': host, 'count': 0, 'residuals': []}
            self.domains[key] = state
        state.update(last=host, prev=q, count=state['count'] + 1)
        relative = (ticks - state['anchor']) * 1250
        elapsed = host - state['origin']
        residual = elapsed - relative
        samples = state['residuals']
        samples.append(residual)
        if len(samples) > 32:
            samples.pop(0)
        meta.update(qxdm_valid=True, clock_domain=name, clock_epoch=state['epoch'],
                    clock_status='pending', qxdm_backstep=back)
        if reset:
            meta['clock_status'] = 'discontinuity'
        elif back:
            meta['clock_status'] = 'backstep'
        elif elapsed >= 5000000 and state['count'] >= 8:
            # Bound both accumulated scale drift and local timing spread.
            # Median offset is only a presentation estimate, never a link key.
            ordered = sorted(samples)
            median = ordered[len(ordered) // 2]
            spread = ordered[-1] - ordered[0]
            if abs(residual) <= 500000 + elapsed // 100 and spread <= 1000000:
                meta.update(clock_status='estimated', modem_relative_us=relative,
                            modem_est_mono_us=state['origin'] + relative + median,
                            clock_spread_us=spread, clock_tick_us=1250)
            else:
                meta['clock_status'] = 'unstable'
        return meta


def _evidence(record, item, embedded=False):
    if record.get('diag_observed') or record.get('opaque'):
        return 'header_only'
    if record.get('incomplete_segments'):
        return 'incomplete'
    if record.get('truncated'):
        return 'prefix' if item.get('rrc_prefix_type') else 'truncated'
    if item.get('nas_encrypted') and not item.get('nas_decrypted') and record.get('layer') != 'RRC':
        return 'protected'
    if item.get('decoded') is not True:
        return 'undecoded' if item.get('decoded') is False else 'pending'
    if item.get('nas_decrypted') and record.get('layer') != 'RRC':
        return 'decrypted'
    return 'embedded' if embedded else 'decoded'


def _link_observations(records, metadata):
    """An independent DIAG header can corroborate, never supply, an embedded PDU.

    Compare NR standalone log size (12-byte log + 7-byte NAS header) only for
    decoded plain NAS with a known direction. No global time, sequence or
    body is manufactured for a header. Reject ambiguous and many-to-one links.
    """
    link_radio(records, metadata)
    link_bearers(records, metadata)
    heads, children = {}, []
    for seq, r in records.items():
        item = metadata.get(str(seq))
        if item is None:
            continue
        item['evidence'] = _evidence(r, item)
        if item.get('paired_plain_nas'):
            item['hint_evidence'] = 'time_pair'
        elif item.get('inferred_name'):
            item['hint_evidence'] = 'inferred'
        if item.get('diag_ambiguous') or r.get('diag_ambiguous'):
            item['diag_ambiguous'] = True
        cid = r.get('capture_id')
        timestamp = _host_us(r)
        direction = r.get('direction')
        eligible = (cid and r.get('rat') == 'NR' and timestamp is not None and
                    direction in ('uplink', 'downlink'))
        if eligible and r.get('diag_observed') and r.get('dropped_in_zlog'):
            key = (cid, direction, r.get('log_id'), r.get('diag_item_len'))
            heads.setdefault(key, []).append((seq, timestamp))
        for idx, child in enumerate(item.get('embedded_nas') or ()):
            child['evidence'] = _evidence(child, child, True)
            if (not eligible or r.get('layer') != 'RRC' or item['evidence'] != 'decoded' or
                    child['evidence'] != 'embedded' or child.get('direct_seq') or
                    child.get('security_header_type') not in (None, 0) or not child.get('name')):
                continue
            pair = {'5GMM': ('B80B', 'B80A'), '5GSM': ('B801', 'B800')}.get(child.get('protocol'))
            size = child.get('nas_bytes')
            if pair and type(size) is int and size >= 3:
                key = (cid, direction, pair[direction == 'downlink'], size + 19)
                children.append((seq, idx, timestamp, key))
    used, candidates = {}, []
    for parent, idx, stamp, key in children:
        choices = [(seq, ts - stamp) for seq, ts in heads.get(key, ()) if abs(ts - stamp) <= 600000]
        for seq, _ in choices:
            used[seq] = used.get(seq, 0) + 1
        if len(choices) == 1:
            candidates.append((parent, idx, *choices[0]))
    for parent, idx, seq, delta in candidates:
        if used[seq] != 1:
            continue
        child = metadata[str(parent)]['embedded_nas'][idx]
        child.update(observation_seq=seq, observation_delta_us=delta, observation_link='candidate')
        metadata[str(seq)].update(candidate_parent_seq=parent, candidate_child_index=idx,
                                  candidate_name=child['name'], observation_link='candidate')


class CaptureIndex:
    """Index complete JSONL records from one capture, advancing in bounded batches."""
    def __init__(self):
        self.identity = None
        self.offset = self.size = 0
        self.discard_line = False
        self.prefix = b''
        self.mtime = None
        self.crypto_fp = ''
        self.entries = {}
        self.clocks = CaptureClocks()
        self.signals = {}
        self.context = {}
        self.last_nas = None
        self.plain_nas = []
        self.rrc_candidates = []
        self._pair_cache = None
        self._pair_cache_sig = None
        self.pending = False

    def refresh(self, handle, max_bytes=None):
        info = os.fstat(handle.fileno())
        identity = (info.st_dev, info.st_ino)
        cur_fp = NAS_CRYPTO.active_key_fingerprint() if NAS_CRYPTO is not None else ''
        # The producer may truncate and regrow the same inode between polls.
        # Its first record begins with capture_id. Appending preserves this prefix.
        handle.seek(0)
        prefix = handle.read(min(info.st_size, 256))
        if (self.identity != identity or info.st_size < self.size or not prefix.startswith(self.prefix)
                or (info.st_size == self.size and self.mtime != info.st_mtime_ns)
                or cur_fp != self.crypto_fp):
            self.__init__()
            self.identity = identity
        self.crypto_fp = cur_fp
        self.prefix, self.mtime = prefix, info.st_mtime_ns
        self.size = min(info.st_size, max_bytes) if max_bytes is not None else info.st_size
        handle.seek(self.offset)
        stop = min(self.size, self.offset + INDEX_BATCH)
        scanned = 0
        while self.offset < stop and scanned < 2048:
            scanned += 1
            start = self.offset
            line = handle.readline(min(MAX_RECORD + 1, self.size - start))
            if not line:
                break
            complete = line.endswith(b'\n')
            if self.discard_line or len(line) > MAX_RECORD:
                self.discard_line = not complete
                self.offset = handle.tell()
                continue
            if not complete:
                break
            self.offset = handle.tell()
            try:
                record = json.loads(line)
                seq = record.get('seq') if isinstance(record, dict) else None
                if type(seq) is not int or seq <= 0:
                    continue
                key = detail_cache_key(record)
            except (ValueError, TypeError, RecursionError):
                continue
            eligible = not record.get('diag_observed') and (
                record.get('layer') != 'RRC' or record.get('channel') in NAMES_RRC_CHANNELS)
            self.entries[seq] = (start, len(line), key, eligible)
            # Store only scalar evidence, never full raw or decoded bodies.
            meta = {k:record[k] for k in ('capture_id','rat','layer','direction','log_id','diag_observed','channel','name',
                    'diag_item_len','dropped_in_zlog','truncated','incomplete_segments','diag_ambiguous',
                    'recv_mono_us','recv_mono_ms','source','opaque') if k in record}
            self.signals[seq] = (meta, self.clocks.observe(record))
            identity = record.get('capture_id')
            if cur_fp:
                _observe_record_nas(identity, record)
            received = record.get('recv_mono_ms')
            if isinstance(identity, str) and identity and type(received) is int and received >= 0:
                self.context[seq] = (identity, received, self.last_nas, record.get('direction'), record.get('layer'), record.get('rat'))
                cached_entry = NAME_CACHE.get(key)
                cached_name = cached_entry[0] if cached_entry else None
                marker = nas_context_marker(record, cached_name=cached_name)
                if marker is not None:
                    self.last_nas = (identity, seq, received, record.get('rat'), marker)
                if (not record.get('diag_observed') and not record.get('truncated')
                        and record.get('layer') in ('NAS', '5GMM', '5GSM', 'EMM', 'ESM')
                        and record.get('direction') in ('uplink', 'downlink')):
                    try:
                        nas_raw = bytes.fromhex(record.get('payload_hex', ''))
                    except (TypeError, ValueError):
                        nas_raw = b''
                    if nas_raw and not ciphered_nas(nas_raw):
                        nas_lbl = cached_name or record.get('name') or record.get('channel') or 'NAS'
                        self.plain_nas.append((seq, identity, received, record.get('rat'), record.get('direction'), nas_lbl, key, len(nas_raw)))
                        if len(self.plain_nas) > 1000:
                            self.plain_nas.pop(0)
                elif (not record.get('diag_observed') and not record.get('truncated')
                      and record.get('layer') == 'RRC'
                      and record.get('channel') in ('UL_DCCH', 'DL_DCCH')
                      and record.get('rat') in ('NR', 'LTE')
                      and record.get('direction') in ('uplink', 'downlink')):
                    try:
                        rrc_len = len(bytes.fromhex(record.get('payload_hex', '')))
                    except (TypeError, ValueError):
                        rrc_len = 0
                    if rrc_len > 0:
                        self.rrc_candidates.append((seq, identity, received, record.get('rat'), record.get('direction'), key, rrc_len))
                        if len(self.rrc_candidates) > 2000:
                            self.rrc_candidates.pop(0)
            else:
                self.context.pop(seq, None)
                self.last_nas = None
            if len(self.entries) > INDEX_LIMIT:
                oldest = next(iter(self.entries))
                self.entries.pop(oldest)
                self.signals.pop(oldest, None)
                self.context.pop(oldest, None)
        self.pending = (self.offset >= stop or scanned == 2048) and self.offset < self.size

    def nas_hint(self, seq, identity, received, rat=None):
        if not isinstance(identity, str) or not identity or type(received) is not int:
            return None
        source = self.context.get(seq)
        if source is None or source[:2] != (identity, received) or source[2] is None:
            return None
        capture, prior_seq, prior_time, prior_rat, marker = source[2]
        if rat is not None and prior_rat != rat:
            return None
        hints = NAS_HINTS if prior_rat == 'NR' else (NAS_HINTS_LTE if prior_rat == 'LTE' else {})
        if capture != identity or prior_seq >= seq or marker not in hints:
            return None
        window, security_type, label = hints[marker]
        delta = received - prior_time
        if 0 < delta <= window:
            return {'inferred_name': '可能是 ' + label, 'inference_seq': prior_seq,
                    'inference_delay_ms': delta, 'security_type': security_type}
        return None

    def _compute_pair_map(self, name_snapshot=None, nc_gen=0):
        sig = (len(self.plain_nas), len(self.rrc_candidates), nc_gen)
        if self._pair_cache is not None and self._pair_cache_sig == sig:
            return self._pair_cache
        cache_view = name_snapshot if name_snapshot is not None else {}
        edges = []
        for r_seq, r_cid, r_time, r_rat, r_dir, r_key, r_len in self.rrc_candidates:
            cached = cache_view.get(r_key)
            if cached is not None:
                fields = cached[2] or {}
                if not fields.get('nas_encrypted') or fields.get('nas_decrypted'):
                    continue
                if fields.get('nas_security_types') == [4] or fields.get('security_header_type') == 4:
                    continue
            min_overhead = 7 if r_rat == 'NR' else 6
            expected_overhead = 10 if r_rat == 'NR' else 9
            for n_seq, n_cid, n_time, n_rat, n_dir, n_lbl, n_key, n_len in self.plain_nas:
                if n_cid != r_cid or n_rat != r_rat or n_dir != r_dir or n_seq == r_seq:
                    continue
                if r_len < n_len + min_overhead:
                    continue
                delta = n_time - r_time
                if r_dir == 'uplink':
                    if not (-120 <= delta <= 20):
                        continue
                    pref = 0 if delta <= 0 else 1
                else:
                    if not (-20 <= delta <= 120):
                        continue
                    pref = 0 if delta >= 0 else 1
                len_diff = abs((r_len - n_len) - expected_overhead)
                score = (pref, abs(delta), len_diff, abs(r_seq - n_seq))
                edges.append((score, r_seq, n_seq, abs(delta), n_lbl, n_key))
        edges.sort(key=lambda item: item[0])
        pairs = {}
        used_rrc = set()
        used_nas = set()
        for _, r_seq, n_seq, abs_delta, n_lbl, n_key in edges:
            if r_seq in used_rrc or n_seq in used_nas:
                continue
            used_rrc.add(r_seq)
            used_nas.add(n_seq)
            pairs[r_seq] = {
                'nas_seq': n_seq,
                'nas_label': n_lbl,
                'nas_key': n_key,
                'inference_seq': n_seq,
                'inference_delay_ms': abs_delta,
                'paired_plain_nas': True,
            }
        self._pair_cache = pairs
        self._pair_cache_sig = sig
        return pairs

    def paired_plain_nas(self, seq, identity, received, rat, direction, name_snapshot=None, nc_gen=0):
        if (not isinstance(identity, str) or not identity or type(received) is not int
                or rat not in ('NR', 'LTE') or direction not in ('uplink', 'downlink')):
            return None
        pair = self._compute_pair_map(name_snapshot=name_snapshot, nc_gen=nc_gen).get(seq)
        if not pair:
            return None
        return dict(pair)

    def read(self, handle, seq):
        entry = self.entries.get(seq)
        if entry:
            handle.seek(entry[0])
            record = json.loads(handle.read(entry[1]))
            if isinstance(record, dict) and record.get('seq') == seq:
                return record
        return None


CAPTURE_INDEX = CaptureIndex()


def lookup_record(path, sequence):
    # Open under the lock: an fd from before a rotation must never switch the
    # shared index back to the old generation. Release between scan batches.
    deadline = time.monotonic() + 10
    while True:
        with INDEX_LOCK:
            try:
                with open(path, 'rb') as handle:
                    CAPTURE_INDEX.refresh(handle)
                    record = CAPTURE_INDEX.read(handle, sequence)
            except FileNotFoundError:
                CAPTURE_INDEX.__init__()
                return None, False
            if record is not None or not CAPTURE_INDEX.pending or time.monotonic() >= deadline:
                return record, CAPTURE_INDEX.pending


def load_record(path, sequence):
    return lookup_record(path, sequence)[0]


def update_worker_state(**changes):
    with STATE_LOCK:
        WORKER_STATE.update(changes)
        WORKER_STATE["cache_entries"] = len(DETAIL_CACHE)
        WORKER_STATE["updated_ts"] = int(time.time())
        with tempfile.NamedTemporaryFile(mode='w', encoding='utf-8', dir=os.path.dirname(WORKER_STATUS),
                                         prefix='.decoder-status-', delete=False) as handle:
            json.dump(WORKER_STATE, handle, ensure_ascii=False)
            handle.write('\n')
        os.replace(handle.name, WORKER_STATUS)


def detail_cache_key(record):
    parts = [
        12,
        record.get("direction"),
        record.get("rat"),
        record.get("layer"),
        record.get("channel"),
        record.get("version"),
        record.get("pdu_id"),
        record.get("truncated", False),
        record.get('declared_payload_len'), record.get('segment_id'),
        record.get('incomplete_segments'), record.get('seg_mask'), record.get('missing_mask'),
        record.get("payload_hex", ""),
    ]
    if NAS_CRYPTO is not None:
        key_fp = NAS_CRYPTO.active_key_fingerprint()
        if key_fp:
            parts.append(key_fp)
    raw = json.dumps(parts, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(raw).hexdigest()


def cached_detail(key):
    with CACHE_LOCK:
        encoded = DETAIL_CACHE.get(key)
    if encoded is not None:
        with STATE_LOCK:
            WORKER_STATE["cache_hits"] += 1
        return json.loads(encoded)


def _embedded_blobs(node, in_nas=False):
    if isinstance(node, dict):
        if in_nas and set(node) == {'hex'} and isinstance(node['hex'], str):
            yield bytes.fromhex(node['hex'])
        else:
            in_nas = in_nas or str(node.get('choice', '')).lower().startswith(NAS_FIELD_PREFIXES)
            for key, child in node.items():
                if key != '_embeddedNAS':
                    yield from _embedded_blobs(child, in_nas or key.lower().startswith(NAS_FIELD_PREFIXES))
    elif isinstance(node, list):
        for child in node:
            yield from _embedded_blobs(child, in_nas)


def _n1_key(raw, detail):
    # TS 24.501 plain UL/DL NAS Transport, payload container type N1 SM.
    # Require pycrate's parsed inner message too; do not scan ciphertext.
    if not detail.get('inner_name') or not detail.get('decoded') or detail.get('nas_encrypted'):
        return None
    if len(raw) < 10 or raw[:2] != b'\x7e\x00' or raw[2] not in (0x67, 0x68) or raw[3] & 15 != 1:
        return None
    size = int.from_bytes(raw[4:6], 'big')
    if 4 <= size <= len(raw) - 6 and raw[6] == 0x2e:
        return hashlib.sha256(raw[6:6+size]).digest()


def _flow_cache(record, detail):
    # Content-only fields: never store a capture ID, sequence or a pairing
    # in the shared decoder cache. Fingerprints stay inside the worker.
    fields = {k: detail[k] for k in ('decoded', 'reason', 'rrc_name', 'rrc_tx', 'rrc_prefix_type', 'radio',
                                     'outer_name', 'inner_name') if detail.get(k) is not None}
    if record.get('layer') == 'RRC' and detail.get('embedded_nas'):
        fields['embedded_nas'] = detail['embedded_nas']
        blobs = list(_embedded_blobs(detail.get('value')))
        if len(blobs) == len(fields['embedded_nas']):
            fields['_embedded_keys'] = [hashlib.sha256(b).digest() for b in blobs]
            fields['_inner_keys'] = [_n1_key(b, child) for b, child in zip(blobs, fields['embedded_nas'])]
    elif record.get('layer') != 'RRC' and detail.get('decoded') and not detail.get('nas_encrypted'):
        try:
            raw = bytes.fromhex(record.get('payload_hex', ''))
        except (TypeError, ValueError):
            raw = b''
        if raw:
            fields['_nas_key'] = hashlib.sha256(raw).digest()
            fields['_inner_key'] = _n1_key(raw, detail)
    return fields


def decode_record_cached(record):
    global DETAIL_CACHE_BYTES, NAME_CACHE_GEN
    if record.get('diag_observed') is True:
        return diag_metadata_detail(record), False
    key = detail_cache_key(record)
    cached = cached_detail(key)
    if cached is not None:
        return cached, True
    try:
        with redirect_stdout(sys.stderr):
            if record.get("layer") == "RRC":
                detail = decode_rrc(record)
            elif record.get("layer") == "NAS" or record.get("layer") in ("5GMM", "5GSM", "EMM", "ESM"):
                detail = decode_nas(record)
            else:
                detail = {"decoded": False, "reason": "unsupported_layer"}
    except Exception as exc:
        detail = {
            "decoded": False,
            "reason": "decoder_exception",
            "message": "解码器异常，原始信令仍可查看。",
            "error": "%s: %s" % (type(exc).__name__, exc),
        }
    direction = inferred_nas_direction(record)
    if direction:
        detail["direction"] = direction
    if record.get('rat') == 'NR' and record.get('layer') != 'RRC':
        qfis = extract_qfis(detail)
        if qfis:
            detail['qfis'] = qfis
    flow = _flow_cache(record, detail)
    encoded = json.dumps(detail, ensure_ascii=False, separators=(',', ':')).encode('utf-8')
    with CACHE_LOCK:
        if len(encoded) <= CACHE_BYTES_LIMIT:
            while (len(DETAIL_CACHE) >= CACHE_LIMIT or
                   DETAIL_CACHE_BYTES + len(encoded) > CACHE_BYTES_LIMIT):
                DETAIL_CACHE_BYTES -= len(DETAIL_CACHE.pop(next(iter(DETAIL_CACHE))))
            DETAIL_CACHE[key] = encoded
            DETAIL_CACHE_BYTES += len(encoded)
        fields = {k: detail[k] for k in (
            'psi', 'pti', 'qfis', 'cause_code', 'cause_text', 'nas_encrypted', 'nas_decrypted',
            'nas_security_types', 'security_header_type', 'security_header_label') if k in detail}
        fields['_flow'] = flow
        NAME_CACHE[key] = (detail.get('name'), detail.get('direction'), fields)
        NAME_CACHE_GEN += 1
        if len(NAME_CACHE) > NAME_CACHE_LIMIT:
            NAME_CACHE.pop(next(iter(NAME_CACHE)))
    with STATE_LOCK:
        WORKER_STATE["decoded_records"] += 1
    return detail, False


class DecodeLane:
    """One pycrate owner. The IPC slots bound detail waiters and each queued record."""
    def __init__(self):
        self.jobs = PriorityQueue(maxsize=DETAIL_SLOTS + NAMES_DECODE_BUDGET + 2)
        self.order = count()
        self.detail_slots = threading.BoundedSemaphore(DETAIL_SLOTS)
        self.names = set()
        self.names_lock = threading.Lock()
        self.thread = threading.Thread(target=self.run, name='pycrate')
        self.thread.start()

    def submit(self, priority, function, *args):
        done, outcome = threading.Event(), []
        self.jobs.put_nowait((priority, next(self.order), done, outcome, function, args))
        return done, outcome

    def run(self):
        while True:
            _, _, done, outcome, function, args = self.jobs.get()
            if function is None:
                return
            try:
                outcome.append(function(*args))
            except Exception as exc:
                outcome.append(exc)
            finally:
                done.set()
            del done, outcome, function, args

    def enqueue_name(self, key, record):
        with self.names_lock:
            if key in self.names or len(self.names) >= NAMES_DECODE_BUDGET:
                return
            self.names.add(key)
        self.submit(1, self.decode_name, key, record)

    def decode_name(self, key, record):
        try:
            decode_record_cached(record)
        finally:
            with self.names_lock:
                self.names.remove(key)

    def close(self):
        self.submit(2, None)
        self.thread.join()


def _link_embedded(row_contexts, snapshot, metadata, records=None):
    """Only collapse unique, byte-identical copies within the visible window.

    This is independent of the encrypted/plain timing heuristic. Keep both
    source sequences accessible and do not export payload fingerprints.
    """
    direct, children = {}, []
    for seq, key, context in row_contexts:
        if context is None or str(seq) not in metadata:
            continue
        cid, stamp, _, direction, layer, rat = context
        if not cid:
            continue
        r = (records or {}).get(seq, {})
        if r.get('truncated') or r.get('incomplete_segments') or r.get('opaque'):
            continue
        stamp = _host_us(r) if type(r.get('recv_mono_us')) is int else stamp * 1000
        direction = snapshot.get(key, (None, None))[1] or direction
        if direction not in ('uplink', 'downlink'):
            continue
        fields = (snapshot.get(key) or (None, None, {}))[2] or {}
        flow = fields.get('_flow', {})
        if not flow.get('decoded'):
            continue
        group = (cid, rat, direction)
        if layer == 'RRC':
            for idx, digest in enumerate(flow.get('_embedded_keys', ())):
                child = flow['embedded_nas'][idx]
                if child.get('decoded') and not child.get('nas_encrypted'):
                    children.append((seq, idx, stamp, group + (digest,), 'direct_seq'))
                    inner = flow['_inner_keys'][idx]
                    if inner:
                        children.append((seq, idx, stamp, group + (inner,), 'inner_seq'))
        elif flow.get('_nas_key'):
            direct.setdefault(group + (flow['_nas_key'],), []).append((seq, stamp))
            if flow.get('_inner_key'):
                children.append((seq, None, stamp, group + (flow['_inner_key'],), 'inner_seq'))
    # Resolve outer copies first. An already linked NAS Transport must not
    # compete against its own RRC parent for the same inner 5GSM copy.
    for field in ('direct_seq', 'inner_seq'):
        candidates, uses = [], {}
        for parent, idx, stamp, key, target in children:
            if target != field or 'parent_seq' in metadata[str(parent)]:
                continue
            # Preserve the 120 ms window. Extend to 300 ms only for NR RRC
            # copies with precise receive times and no competing copy either way.
            matches = []
            for seq, ts in direct.get(key, ()):
                delta = ts - stamp
                extended = (field == 'direct_seq' and key[1] == 'NR' and records and
                            all(type(records.get(i, {}).get('recv_mono_us')) is int for i in (seq,parent)))
                if abs(delta) <= (300000 if extended else 120000):
                    matches.append((seq, delta))
            for seq, _ in matches:
                uses[seq] = uses.get(seq, 0) + 1
            if len(matches) == 1:
                candidates.append((parent, idx, *matches[0]))
        for parent, idx, seq, delta in candidates:
            if uses[seq] != 1 or 'parent_seq' in metadata[str(seq)]:
                continue
            owner = metadata[str(parent)]
            if idx is not None:
                owner = owner['embedded_nas'][idx]
            owner[field] = seq
            tag = 'extended' if abs(delta) > 120000 else 'strict'
            metadata[str(seq)].update(parent_seq=parent, copy_window=tag, copy_delta_us=delta)
            if tag == 'extended':
                owner.update(copy_window=tag, copy_delta_us=delta)


def decode_names(path, limit, lane=None, *, cached_only=False):
    names, directions, metadata = {}, {}, {}
    misses = []
    row_contexts, signals = [], {}
    with INDEX_LOCK:
        try:
            with open(path, 'rb') as handle:
                CAPTURE_INDEX.refresh(handle)
                rows = [(seq, CAPTURE_INDEX.entries[seq]) for seq in islice(reversed(CAPTURE_INDEX.entries), limit)]
                for seq, (_, _, key, eligible) in rows:
                    row_contexts.append((seq, key, CAPTURE_INDEX.context.get(seq)))
                    if seq in CAPTURE_INDEX.signals:
                        signals[seq] = CAPTURE_INDEX.signals[seq]
                    if not cached_only and eligible and key not in NAME_CACHE and len(misses) < NAMES_DECODE_BUDGET:
                        record = CAPTURE_INDEX.read(handle, seq)
                        if record is not None:
                            misses.append((key, record))
        except FileNotFoundError:
            CAPTURE_INDEX.__init__()
            rows = []
        pending = CAPTURE_INDEX.pending
    for key, record in misses:
        if lane is None:
            decode_record_cached(record)
        else:
            lane.enqueue_name(key, record)
    with CACHE_LOCK:
        name_snap = dict(NAME_CACHE)
        nc_gen = NAME_CACHE_GEN
    contexts = {}
    with INDEX_LOCK:
        for seq, _, context in row_contexts:
            if context is not None:
                identity, received, _, direction, layer, rat = context
                paired = CAPTURE_INDEX.paired_plain_nas(
                    seq, identity, received, rat, direction, name_snapshot=name_snap, nc_gen=nc_gen
                ) if layer == 'RRC' else None
                hint = paired or (CAPTURE_INDEX.nas_hint(seq, identity, received, rat=rat) if (direction, layer) == ('uplink', 'RRC') else None)
                contexts[seq] = (identity, hint)
    with CACHE_LOCK:
        for seq, (_, _, key, _) in rows:
            name, direction, fields = name_snap.get(key, (None, None, None))
            if name:
                names[str(seq)] = name
            if direction:
                directions[str(seq)] = direction
            identity, hint = contexts.get(seq, (None, None))
            if name or direction or fields:
                item = dict(fields or {})
                flow = item.pop('_flow', {})
                if identity is not None:
                    item['capture_id'] = identity
                    item.update({k: v for k, v in flow.items() if not k.startswith('_')})
                    if 'embedded_nas' in item:
                        item['embedded_nas'] = [dict(v) for v in item['embedded_nas']]
                if hint and hint.get('paired_plain_nas'):
                    if item.get('nas_encrypted') and not item.get('nas_decrypted'):
                        n_lbl = (name_snap.get(hint['nas_key']) or (None,))[0] or hint['nas_label']
                        item.update(
                            inferred_name='关联明文 NAS #%d: %s' % (hint['nas_seq'], n_lbl),
                            inference_seq=hint['inference_seq'],
                            inference_delay_ms=hint['inference_delay_ms'],
                            paired_plain_nas=True,
                        )
                elif hint and name and name.startswith('ulInformationTransfer / ') and item.get('nas_security_types') == [hint['security_type']]:
                    item.update({k: v for k, v in hint.items() if k != 'security_type'})
                item.pop('nas_security_types', None)
                metadata[str(seq)] = item
    scoped = {}
    for seq, (record, clock) in signals.items():
        if record.get('capture_id'):
            item = metadata.setdefault(str(seq), {})
            item.update(clock, capture_id=record['capture_id'])
            scoped[seq] = record
    _link_embedded(row_contexts, name_snap, metadata, scoped)
    _link_observations(scoped, metadata)
    _attach_network(path, scoped, metadata)
    return {'ok': True, 'names': names, 'directions': directions, 'metadata': metadata,
            'records': len(rows), 'index_pending': pending, 'cache_entries': len(DETAIL_CACHE)}


def decoder_module(label, module_name):
    if label in WORKER_STATE["loaded"]:
        return sys.modules[module_name]
    worker = WORKER_STATE["pid"] != 0
    if worker:
        update_worker_state(state="loading", loading=label)
    try:
        module = importlib.import_module(module_name)
    except Exception as exc:
        error = '%s: %s' % (type(exc).__name__, exc)
        with STATE_LOCK:
            WORKER_STATE.setdefault('import_errors', {})[label] = error
            if worker:
                update_worker_state(state='error', loading=None, last_error=error)
        raise
    with STATE_LOCK:
        WORKER_STATE['loaded'].append(label)
        errors = WORKER_STATE.get('import_errors', {})
        errors.pop(label, None)
        if worker:
            update_worker_state(state='error' if errors else 'ready', loading=None,
                                last_error=next(iter(errors.values()), None))
    return module


def parse_command(frame):
    if len(frame) > MAX_COMMAND or not re.fullmatch(
            rb'(?:PING|NAMES(?: [1-9][0-9]{0,3})?|[1-9][0-9]{0,9})\n', frame):
        raise ValueError('invalid_command')
    command = frame[:-1].decode('ascii')
    if command.startswith('NAMES ') and int(command[6:]) > 2000:
        raise ValueError('invalid_limit')
    return command


def with_nas_hint(record, detail, path=None):
    if (record.get('rat') not in ('NR', 'LTE') or record.get('layer') != 'RRC'
            or record.get('channel') not in ('UL_DCCH', 'DL_DCCH')
            or not detail.get('nas_encrypted') or detail.get('nas_decrypted')):
        return detail
    with CACHE_LOCK:
        name_snap = dict(NAME_CACHE)
        nc_gen = NAME_CACHE_GEN
    with INDEX_LOCK:
        paired = CAPTURE_INDEX.paired_plain_nas(
            record['seq'], record.get('capture_id'), record.get('recv_mono_ms'),
            record.get('rat'), record.get('direction'), name_snapshot=name_snap, nc_gen=nc_gen,
        )
        hint = None
        if paired is None and (record.get('channel'), record.get('direction')) == ('UL_DCCH', 'uplink') and (detail.get('name') or '').startswith('ulInformationTransfer / '):
            hint = CAPTURE_INDEX.nas_hint(record['seq'], record.get('capture_id'), record.get('recv_mono_ms'), rat=record.get('rat'))
    if paired is not None:
        with CACHE_LOCK:
            n_lbl = (NAME_CACHE.get(paired['nas_key']) or (None,))[0]
        if not n_lbl:
            target_path = path or CAPTURE_PATH
            nas_rec = None
            with INDEX_LOCK:
                try:
                    with open(target_path, 'rb') as handle:
                        CAPTURE_INDEX.refresh(handle)
                        nas_rec = CAPTURE_INDEX.read(handle, paired['nas_seq'])
                except OSError:
                    nas_rec = None
            if nas_rec is not None:
                try:
                    nas_det, _ = decode_record_cached(nas_rec)
                    n_lbl = nas_det.get('name')
                except Exception:
                    n_lbl = None
        n_lbl = n_lbl or paired['nas_label']
        return dict(
            detail,
            inferred_name='关联明文 NAS #%d: %s' % (paired['nas_seq'], n_lbl),
            inference_seq=paired['inference_seq'],
            inference_delay_ms=paired['inference_delay_ms'],
            paired_plain_nas=True,
        )
    if hint and detail.get('nas_security_types') == [hint['security_type']]:
        return dict(detail, **{k: v for k, v in hint.items() if k != 'security_type'})
    return detail


def _detail_evidence(record, detail):
    # Cache entries are shared across captures: only attach window-dependent
    # fields to a copy. Do not trigger background decoding from a detail call.
    out = dict(detail, evidence=_evidence(record, detail))
    seq = record.get('seq')
    if record.get('capture_id') and type(seq) is int:
        with INDEX_LOCK:
            entry = CAPTURE_INDEX.signals.get(seq)
            if entry and entry[0].get('capture_id') == record['capture_id']:
                out.update(entry[1])
        if record.get('diag_observed') or detail.get('embedded_nas') or detail.get('radio') or record.get('layer') == 'NAS':
            meta = decode_names(CAPTURE_PATH, 2000, cached_only=True)['metadata'].get(str(seq), {})
            if meta.get('capture_id') == record['capture_id']:
                for k in ('qfis', 'bearer_chain', 'copy_window', 'copy_delta_us', 'parent_seq', 'inner_seq', 'embedded_nas', 'radio', 'candidate_parent_seq',
                          'candidate_child_index', 'candidate_name', 'observation_link', 'hint_evidence'):
                    if k in meta:
                        out[k] = meta[k]
    return out


def worker_response(command, lane):
    if command == 'PING':
        with STATE_LOCK:
            state = dict(WORKER_STATE)
            state['loaded'] = list(state['loaded'])
            if 'import_errors' in state:
                state['import_errors'] = dict(state['import_errors'])
            return {'ok': True, 'worker': state}
    if command.startswith('NAMES'):
        return decode_names(CAPTURE_PATH, int(command[6:]) if ' ' in command else 500, lane)
    sequence = int(command)
    record, pending = lookup_record(CAPTURE_PATH, sequence)
    if record is None:
        return {'ok': False, 'error': 'index_pending' if pending else 'record_not_found',
                'seq': sequence}
    if record.get('diag_observed') is True:
        return {'ok': True, 'record': record, 'detail': _detail_evidence(record, diag_metadata_detail(record))}
    detail = cached_detail(detail_cache_key(record))
    cache_hit = detail is not None
    if not cache_hit:
        if not lane.detail_slots.acquire(blocking=False):
            return {'ok': False, 'error': 'worker_busy', 'seq': sequence}
        try:
            done, outcome = lane.submit(0, decode_record_cached, record)
            done.wait()
            if isinstance(outcome[0], Exception):
                raise outcome[0]
            detail, cache_hit = outcome[0]
        finally:
            lane.detail_slots.release()
    detail = _detail_evidence(record, with_nas_hint(record, detail))
    if detail.get("name"):
        record["name"] = detail["name"]
    if detail.get("direction"):
        record["direction"] = detail["direction"]
    return {
        "ok": True,
        "record": record,
        "detail": detail,
        "worker": {"cache_hit": cache_hit, "pid": os.getpid()},
    }


def receive_frame(conn, limit, timeout):
    """One frame per connection: require the sender to finish its write side."""
    deadline = time.monotonic() + timeout
    data = bytearray()
    while len(data) <= limit:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('frame_timeout')
        conn.settimeout(remaining)
        chunk = conn.recv(min(65536, limit + 1 - len(data)))
        if not chunk:
            if data.endswith(b'\n') and data.count(b'\n') == 1:
                return bytes(data)
            raise ValueError('incomplete_frame')
        data.extend(chunk)
    raise ValueError('oversized_frame')


def client_main():
    try:
        frame = sys.stdin.buffer.read(MAX_COMMAND + 1)
        parse_command(frame)
        info = os.lstat(WORKER_SOCKET)
        if (not stat.S_ISSOCK(info.st_mode) or info.st_uid != os.geteuid()
                or stat.S_IMODE(info.st_mode) != 0o600):
            raise ValueError('invalid_worker_socket')
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as conn:
            conn.settimeout(2)
            conn.connect(WORKER_SOCKET)
            conn.sendall(frame)
            conn.shutdown(socket.SHUT_WR)
            response = receive_frame(conn, MAX_RESPONSE, 45)
        sys.stdout.buffer.write(response)
        return 0
    except (OSError, ValueError) as exc:
        print(json.dumps({'ok': False, 'error': str(exc)}))
        return 1


def _response_frame(response):
    def encode(obj):
        return json.dumps(obj, ensure_ascii=False, separators=(',', ':')).encode('utf-8') + b'\n'
    wire = encode(response)
    if len(wire) > MAX_RESPONSE and 'metadata' in response:
        # Long windows may carry thousands of per-beam arrays. Compact the
        # list only; retain full evidence in the detail API and JSONL.
        for item in response['metadata'].values():
            radio = item.get('radio')
            if radio:
                item['radio'] = {'summary':radio['summary'], 'compact':True}
        wire = encode(response)
    if len(wire) > MAX_RESPONSE:
        return b'{"ok":false,"error":"response_too_large"}\n'
    return wire


def serve_client(conn, lane, slots):
    try:
        with conn:
            try:
                frame = receive_frame(conn, MAX_COMMAND, 2)
                response = worker_response(parse_command(frame), lane)
            except Exception as exc:
                response = {'ok': False, 'error': '%s: %s' % (type(exc).__name__, exc)}
            with STATE_LOCK:
                update_worker_state(requests=WORKER_STATE['requests'] + 1, last_request_ts=int(time.time()))
            wire = _response_frame(response)
            conn.settimeout(2)
            conn.sendall(wire)
    except OSError:
        pass
    finally:
        slots.release()


def serve_connections(server):
    lane = DecodeLane()
    slots = threading.BoundedSemaphore(IPC_CLIENTS)
    clients = []
    try:
        prewarm = os.environ.get('U60_SIGNALING_PREWARM', '')
        if prewarm in PREWARM_MODULES:
            lane.submit(1, decoder_module, prewarm, PREWARM_MODULES[prewarm])
        server.settimeout(1.0)
        last_active = time.monotonic()
        stop, active = threading.Event(), threading.Event()
        observer = threading.Thread(target=NetworkTimeline().observe, args=(stop, active), daemon=True)
        observer.start()
        while time.monotonic() - last_active < WORKER_IDLE_SEC:
            if active.is_set():
                last_active = time.monotonic()
            try:
                conn, _ = server.accept()
            except socket.timeout:
                continue
            last_active = time.monotonic()
            if not slots.acquire(blocking=False):
                with conn:
                    try:
                        conn.settimeout(0.05)
                        conn.sendall(b'{"ok":false,"error":"worker_busy"}\n')
                    except OSError:
                        pass
                continue
            clients = [client for client in clients if client.is_alive()]
            client = threading.Thread(target=serve_client, args=(conn, lane, slots))
            clients.append(client)
            client.start()
    finally:
        if 'observer' in locals() and observer.is_alive():
            stop.set()
            observer.join(timeout=3)
        for client in clients:
            client.join()
        lane.close()


def worker_main():
    import fcntl
    os.umask(0o077)
    fd = os.open(WORKER_LOCK, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600)
    info = os.fstat(fd)
    if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or info.st_nlink != 1:
        os.close(fd)
        raise ValueError('invalid_worker_lock')
    lock_file = os.fdopen(fd, 'r+')
    try:
        fcntl.flock(lock_file.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        lock_file.close()
        return 0

    WORKER_STATE["pid"] = os.getpid()
    update_worker_state(state="starting", started_ts=int(time.time()), last_error=None)
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    bound = False
    try:
        try:
            stale = os.lstat(WORKER_SOCKET)
        except FileNotFoundError:
            pass
        else:
            if not stat.S_ISSOCK(stale.st_mode) or stale.st_uid != os.geteuid():
                raise ValueError('invalid_stale_socket')
            os.unlink(WORKER_SOCKET)
        server.bind(WORKER_SOCKET)
        bound = True
        os.chmod(WORKER_SOCKET, 0o600)
        server.listen(8)
        update_worker_state(state="ready", loading=None)
        serve_connections(server)
        update_worker_state(state="idle_timeout")
        return 0
    except Exception as exc:
        error = "%s: %s" % (type(exc).__name__, exc)
        print("worker failed: %s" % error, file=sys.stderr)
        update_worker_state(state="error", last_error=error)
        return 1
    finally:
        server.close()
        if bound:
            os.unlink(WORKER_SOCKET)
        lock_file.close()


_PCAP_RRC_DISSECTORS = {
    ("NR", "UL_CCCH"): "nr-rrc.ul.ccch",
    ("NR", "UL_CCCH1"): "nr-rrc.ul.ccch1",
    ("NR", "DL_CCCH"): "nr-rrc.dl.ccch",
    ("NR", "UL_DCCH"): "nr-rrc.ul.dcch",
    ("NR", "DL_DCCH"): "nr-rrc.dl.dcch",
    ("NR", "BCCH_BCH"): "nr-rrc.bcch.bch",
    ("NR", "BCCH_DL_SCH"): "nr-rrc.bcch.dl.sch",
    ("NR", "PCCH"): "nr-rrc.pcch",
    ("NR", "MCCH"): "nr-rrc.mcch",
    ("NR", "RRC_RECONF"): "nr-rrc.rrc_reconf",
    ("NR", "RRC_RECONF_COMPLETE"): "nr-rrc.rrc_reconf_comp",
    ("NR", "RADIO_BEARER_CONFIG"): "nr-rrc.rb_config",
    ("NR", "SIB1"): "nr-rrc.sib1",
    ("NR", "SIB2"): "nr-rrc.sib2",
    ("NR", "SIB3"): "nr-rrc.sib3",
    ("NR", "SIB4"): "nr-rrc.sib4",
    ("NR", "SIB5"): "nr-rrc.sib5",
    ("NR", "SIB6"): "nr-rrc.sib6",
    ("NR", "SIB7"): "nr-rrc.sib7",
    ("NR", "SIB8"): "nr-rrc.sib8",
    ("NR", "SIB9"): "nr-rrc.sib9",
    ("LTE", "UL_CCCH"): "lte-rrc.ul.ccch",
    ("LTE", "DL_CCCH"): "lte-rrc.dl.ccch",
    ("LTE", "UL_DCCH"): "lte-rrc.ul.dcch",
    ("LTE", "DL_DCCH"): "lte-rrc.dl.dcch",
    ("LTE", "BCCH_BCH"): "lte-rrc.bcch.bch",
    ("LTE", "BCCH_DL_SCH"): "lte-rrc.bcch.dl.sch",
    ("LTE", "PCCH"): "lte-rrc.pcch",
    ("LTE", "MCCH"): "lte-rrc.mcch",
}


def _pcap_dissector_name(record):
    rat = record.get("rat")
    layer = record.get("layer")
    if layer == "RRC":
        if rat == "NR" and record.get("channel") == "UNKNOWN" and record.get("pdu_id") == 22:
            return "nr-rrc.sib5"
        return _PCAP_RRC_DISSECTORS.get((rat, record.get("channel")))
    if layer in ("NAS", "5GMM", "5GSM", "EMM", "ESM"):
        if rat == "NR":
            return "nas-5gs"
        if rat == "LTE":
            return "nas-eps"
    return None


def _load_records_and_details(path, decode_details=True):
    # Bound reads to the initial file length. The worker's sliding index can
    # evict earlier sequences, so never treat it as the export manifest.
    try:
        handle = open(path, 'rb')
    except FileNotFoundError:
        return []
    records, groups = [], {}
    clocks = CaptureClocks()
    with handle:
        size = os.fstat(handle.fileno()).st_size
        with INDEX_LOCK:
            CAPTURE_INDEX.refresh(handle, size)
            while CAPTURE_INDEX.pending and CAPTURE_INDEX.offset < size:
                before = CAPTURE_INDEX.offset
                CAPTURE_INDEX.refresh(handle, size)
                if CAPTURE_INDEX.offset <= before:
                    break
        handle.seek(0)
        while handle.tell() < size:
            line = handle.readline(size - handle.tell())
            if not line or not line.endswith(b'\n'):
                break
            try:
                record = json.loads(line)
            except (ValueError, RecursionError):
                continue
            if isinstance(record, dict):
                records.append(record)
    if not decode_details:
        return [(r, None) for r in records]
    pairs = []
    for record in records:
        seq = record.get('seq')
        cid = record.get('capture_id')
        key = detail_cache_key(record)
        item = clocks.observe(record)
        pairs.append((record, item))
        contexts, snapshot, metadata, by_seq = groups.setdefault(cid, ([], {}, {}, {}))
        detail, _ = decode_record_cached(record)
        # Avoid retaining ASN.1 trees and text for the entire capture.
        item.update({k: v for k, v in detail.items() if k not in ('value','text','message','errors')})
        item['evidence'] = _evidence(record, item)
        if 'embedded_nas' in item:
            item['embedded_nas'] = [dict(v) for v in item['embedded_nas']]
        if type(seq) is not int or seq <= 0:
            continue
        by_seq[seq] = record
        metadata[str(seq)] = item
        received = record.get('recv_mono_ms')
        if cid and type(received) is int:
            contexts.append((seq, key, (cid, received, None, record.get('direction'),
                                        record.get('layer'), record.get('rat'))))
        if not record.get('diag_observed'):
            snapshot[key] = (detail.get('name'), detail.get('direction'),
                             {'_flow': _flow_cache(record, detail)})
    for contexts, snapshot, metadata, by_seq in groups.values():
        for seq, r in by_seq.items():
            item = metadata[str(seq)]
            if len(groups) == 1 and r.get('layer') == 'RRC' and item.get('nas_encrypted'):
                item.update(with_nas_hint(r, item, path=path))
        _link_embedded(contexts, snapshot, metadata, by_seq)
        _link_observations(by_seq, metadata)
        _attach_network(path, by_seq, metadata)
    return pairs


def export_decoded_jsonl(path, out_stream):
    pairs = _load_records_and_details(path, decode_details=True)
    written = 0
    for record, detail in pairs:
        out = dict(record)
        out['schema_version'] = 3
        out.setdefault('source', 'diag_secure' if record.get('diag_observed') else 'zlog')
        for stale in ('radio_context', 'qfis', 'bearer_chain', 'copy_window', 'copy_delta_us', 'radio', 'network_events', 'network_evicted', 'inferred_name', 'inference_seq', 'inference_delay_ms', 'paired_plain_nas',
                      'parent_seq', 'inner_seq', 'candidate_parent_seq', 'candidate_child_index', 'candidate_name',
                      'observation_link', 'hint_evidence', 'clock_domain', 'clock_epoch', 'qxdm_backstep',
                      'modem_relative_us', 'modem_est_mono_us', 'clock_spread_us', 'clock_tick_us'):
            out.pop(stale, None)
        raw_name = record.get('name')
        if detail.get('name'):
            if raw_name and detail['name'] != raw_name:
                out['raw_name'] = raw_name
            out['name'] = detail['name']
        if detail.get('direction'):
            out['direction'] = detail['direction']
        out['decoded'] = bool(detail.get('decoded'))
        for field in (
            'asn1_type', 'decoder_class', 'nas_encrypted', 'nas_decrypted',
            'cipher_alg', 'inferred_name', 'inference_seq', 'inference_delay_ms',
            'psi', 'pti', 'cause_code', 'cause_text', 'rrc_prefix_type',
            'embedded_nas', 'security_header_type', 'security_header_label',
            'partial_decoded', 'ue_nr_release', 'ue_nr_bands',
            'radio_context', 'qfis', 'bearer_chain', 'copy_window', 'copy_delta_us', 'radio', 'rrc_tx', 'rrc_name', 'parent_seq', 'inner_seq', 'outer_name', 'inner_name', 'paired_plain_nas',
            'network_events', 'network_evicted', 'evidence', 'hint_evidence', 'candidate_parent_seq', 'candidate_child_index', 'candidate_name',
            'observation_link', 'host_precision', 'qxdm_valid', 'clock_status', 'clock_domain', 'clock_epoch',
            'qxdm_backstep', 'modem_relative_us', 'modem_est_mono_us', 'clock_spread_us', 'clock_tick_us',
        ):
            if field in detail and detail[field] is not None:
                out[field] = detail[field]
        out_stream.write(json.dumps(out, ensure_ascii=False) + '\n')
        written += 1
    out_stream.flush()
    return written


def _build_exported_pdu_tlvs(dissector, direction):
    dis_bytes = dissector.encode('ascii')
    # Wireshark EXPORTED_PDU tags are big-endian and 32-bit aligned:
    # 0x000C = EXP_PDU_TAG_DISSECTOR_NAME (4-byte NUL padded), 0x0023 = EXP_PDU_TAG_P2P_DIRECTION
    dis_padded = dis_bytes + (b'\x00' * ((-len(dis_bytes)) % 4))
    tlvs = [struct.pack('>HH', 0x000C, len(dis_padded)) + dis_padded]
    if direction == 'uplink':
        tlvs.append(struct.pack('>HHI', 0x0023, 4, 0))
    elif direction == 'downlink':
        tlvs.append(struct.pack('>HHI', 0x0023, 4, 1))
    tlvs.append(struct.pack('>HH', 0x0000, 0))
    return b''.join(tlvs)


def _build_exported_pdu_parts(record):
    if record.get('diag_observed') is True:
        return None
    hex_str = record.get('payload_hex') or ''
    if not hex_str:
        return None
    dissector = _pcap_dissector_name(record)
    if not dissector:
        return None
    try:
        payload = bytes.fromhex(hex_str)
    except ValueError:
        return None
    if not payload:
        return None
    direction = inferred_nas_direction(record) or record.get('direction')
    if direction not in ('uplink', 'downlink') and dissector.startswith(('nr-rrc.sib', 'nr-rrc.bcch', 'lte-rrc.bcch')):
        direction = 'downlink'
    tlvs = _build_exported_pdu_tlvs(dissector, direction)
    return tlvs, payload, dissector, direction


def _build_exported_pdu_frame(record):
    parts = _build_exported_pdu_parts(record)
    if not parts:
        return None
    tlvs, payload, _, _ = parts
    return tlvs + payload


def export_pcap(path, out_bin_stream):
    # Global PCAP header (LE): magic 0xA1B2C3D4, v2.4, snaplen 65535, LINKTYPE_WIRESHARK_UPPER_PDU (252)
    out_bin_stream.write(struct.pack('<IHHiIII', 0xA1B2C3D4, 2, 4, 0, 0, 65535, 252))
    if not os.path.exists(path):
        out_bin_stream.flush()
        return 0
    written = 0
    with open(path, 'r', encoding='utf-8', errors='replace') as handle:
        for line in handle:
            if not line.endswith('\n'):
                continue
            stripped = line.strip()
            if not stripped:
                continue
            try:
                record = json.loads(stripped)
            except Exception:
                continue
            if not isinstance(record, dict):
                continue
            frame = _build_exported_pdu_frame(record)
            if not frame:
                continue
            ts_sec, ts_usec = divmod(_host_us(record, 'ts') or 0, 1000000)
            out_bin_stream.write(struct.pack('<IIII', ts_sec, ts_usec, len(frame), len(frame)))
            out_bin_stream.write(frame)
            written += 1
    out_bin_stream.flush()
    return written


def _pcapng_opt(code, raw_bytes):
    pad = b'\x00' * ((-len(raw_bytes)) % 4)
    return struct.pack('<HH', code, len(raw_bytes)) + raw_bytes + pad


def _pcapng_block(block_type, body):
    total = 12 + len(body)
    return struct.pack('<II', block_type, total) + body + struct.pack('<I', total)


def _format_pcapng_comment(record, detail):
    det = detail or {}
    parts = []
    if record.get('seq') is not None:
        parts.append('#%s' % record['seq'])
    rat = record.get('rat') or ''
    layer = record.get('layer') or ''
    chan = record.get('channel') or ''
    if rat or chan:
        parts.append(('%s %s/%s' % (rat, layer, chan)).strip())
    radio = []
    if record.get('pci'):
        radio.append('PCI=%s' % record['pci'])
    if record.get('arfcn'):
        radio.append('ARFCN=%s' % record['arfcn'])
    if radio:
        parts.append(' '.join(radio))
    name = det.get('name') or record.get('name')
    if name:
        parts.append(str(name))
    if det.get('radio', {}).get('summary'):
        parts.append(det['radio']['summary'])
    context = det.get('radio_context')
    if context:
        parts.append('B821 context C%d / PLMN %s' % (context['index'], context['plmn']))
    if det.get('bearer_chain'):
        parts.append('bearer_chain=' + json.dumps(det['bearer_chain'], separators=(',', ':')))
    for field in ('qfis','copy_window','copy_delta_us'):
        if field in det:
            parts.append('%s=%s' % (field, det[field]))
    parts.append('source=' + str(record.get('source') or 'zlog'))
    parts.append('time=' + ('host-us' if type(record.get('ts_us')) is int else 'host-ms'))
    for field in ('evidence', 'hint_evidence', 'rrc_tx', 'parent_seq', 'inner_seq', 'inference_seq',
                  'outer_name', 'inner_name', 'psi', 'pti', 'clock_status', 'clock_epoch', 'modem_relative_us'):
        if det.get(field) is not None:
            parts.append('%s=%s' % (field, det[field]))
    for child in det.get('embedded_nas') or ():
        parts.append('embedded=' + str(child.get('name') or 'NAS'))
        for field in ('direct_seq', 'inner_seq', 'observation_seq', 'observation_link', 'evidence', 'qfis', 'copy_window', 'copy_delta_us'):
            if child.get(field) is not None:
                parts.append('child.%s=%s' % (field, child[field]))
    if record.get('diag_ambiguous'):
        parts.append('ambiguous DIAG match')
    if det.get('security_header_label'):
        parts.append(str(det['security_header_label']))
    if det.get('inferred_name'):
        parts.append(str(det['inferred_name']))
    if det.get('cause_code') is not None:
        ctext = det.get('cause_text') or ''
        parts.append(('cause=#%s %s' % (det['cause_code'], ctext)).strip())
    if record.get('incomplete_segments'):
        parts.append('缺片 mask=0x%x' % int(record.get('missing_mask') or 0))
    if record.get('dropped_in_zlog'):
        parts.append('仅日志头，未匹配 diag_seq=%s' % record.get('diag_seq'))
    if record.get('truncated') and record.get('declared_payload_len'):
        plen = len(record.get('payload_hex') or '') // 2
        parts.append('截断 %d/%s B' % (plen, record['declared_payload_len']))
        cap_bits = []
        if det.get('ue_nr_release'):
            cap_bits.append(str(det['ue_nr_release']))
        if det.get('ue_nr_bands'):
            cap_bits.append('NR频段:' + ','.join('n%d' % b for b in det['ue_nr_bands']))
        if cap_bits:
            parts.append(' '.join(cap_bits))
    return ' | '.join(parts)[:15000]


def _write_pcapng_epb(out_bin_stream, ts_high, ts_low, frame, orig_len, comment, interface=0):
    pkt_pad = b'\x00' * ((-len(frame)) % 4)
    opts = (_pcapng_opt(1, comment.encode('utf-8')) + struct.pack('<HH', 0, 0)) if comment else b''
    epb_body = struct.pack('<IIIII', interface, ts_high, ts_low, len(frame), orig_len) + frame + pkt_pad + opts
    out_bin_stream.write(_pcapng_block(0x00000006, epb_body))


def export_pcapng(path, out_bin_stream):
    shb_opts = _pcapng_opt(4, b'U60 Pro 3GPP Signaling') + struct.pack('<HH', 0, 0)
    shb_body = struct.pack('<IHHq', 0x1A2B3C4D, 1, 0, -1) + shb_opts
    out_bin_stream.write(_pcapng_block(0x0A0D0D0A, shb_body))

    idb_opts = (
        _pcapng_opt(2, b'u60-3gpp-ota')
        + _pcapng_opt(9, b'\x06')
        + struct.pack('<HH', 0, 0)
    )
    idb_body = struct.pack('<HHI', 252, 0, 65535) + idb_opts
    out_bin_stream.write(_pcapng_block(0x00000001, idb_body))

    if not os.path.exists(path):
        out_bin_stream.flush()
        return 0
    try:
        pairs = _load_records_and_details(path, decode_details=True)
    except Exception:
        pairs = _load_records_and_details(path, decode_details=False)
    written = 0
    # Separate JSON Exported PDU interface, never fabricate a zero-byte OTA
    # packet or assign a monotonic clock value directly as a Unix timestamp.
    events = []
    for r, d in pairs:
        for e in (d or {}).get('network_events', ()):
            mono, wall = _host_us(r), _host_us(r, 'ts')
            if mono is None or wall is None or type(e.get('at_us')) is not int:
                continue
            ts = wall + e['at_us'] - mono
            if 0 <= ts < 2**64:
                events.append((e['at_us'],ts,r.get('seq'),e))
    # The stack below pops from the end. Sort ascending first, then reverse
    # the entire stack so ties retain the JSONL/worker order (e.g. baseline
    # and the first independent NAS snapshot share the same microsecond).
    events.sort(key=lambda v:v[0])
    events.reverse()
    if events:
        opts = (_pcapng_opt(2, b'u60-network-state') + _pcapng_opt(9, b'\x06') +
                _pcapng_opt(3, b'Host status observations only, NOT OTA; wall time estimated via anchor') + b'\x00'*4)
        out_bin_stream.write(_pcapng_block(1, struct.pack('<HHI',252,0,65535) + opts))

    def flush_events(through=None):
        nonlocal written
        while events and (through is None or events[-1][0] <= through):
            _, ts, anchor, event = events.pop()
            payload = json.dumps(event, ensure_ascii=False, separators=(',',':')).encode('utf8')
            frame = _build_exported_pdu_tlvs('json', None) + payload
            comment = 'status-observation=' + payload.decode('utf8') + ' | not OTA | anchor=#%s' % anchor
            _write_pcapng_epb(out_bin_stream, ts >> 32, ts & 0xffffffff, frame, len(frame), comment, 1)
            written += 1
    for record, detail in pairs:
        if _host_us(record) is not None:
            flush_events(_host_us(record))
        if detail and detail.get('direction'):
            record = dict(record, direction=detail['direction'])
        parts = _build_exported_pdu_parts(record)
        if not parts:
            continue
        tlvs, payload, _, _ = parts
        frame = tlvs + payload
        orig_len = len(frame)
        decl_payload_len = record.get('declared_payload_len')
        if record.get('truncated') and isinstance(decl_payload_len, int) and decl_payload_len > len(payload):
            orig_len = len(tlvs) + decl_payload_len
        ts_us = _host_us(record, 'ts') or 0
        ts_high = (ts_us >> 32) & 0xFFFFFFFF
        ts_low = ts_us & 0xFFFFFFFF
        comment = _format_pcapng_comment(record, detail)
        _write_pcapng_epb(out_bin_stream, ts_high, ts_low, frame, orig_len, comment)
        written += 1

        if record.get('truncated') and record.get('rat') == 'NR' and record.get('channel') == 'UL_DCCH':
            try:
                cap = _extract_nr_ue_cap_container(payload)
            except Exception:
                cap = None
            if cap and cap[1] == 'nr' and len(cap[3]) >= 16:
                _, _, decl_cap_len, inner_bytes = cap
                cap_tlvs = _build_exported_pdu_tlvs('nr-rrc.ue_nr_cap', 'uplink')
                cap_frame = cap_tlvs + inner_bytes
                cap_orig_len = len(cap_tlvs) + max(len(inner_bytes), decl_cap_len)
                det = detail or {}
                cap_parts = ['#%s (内层前段能力)' % record.get('seq', '?'), 'NR RRC/UE-NR-Capability']
                if record.get('pci'):
                    cap_parts.append('PCI=%s ARFCN=%s' % (record['pci'], record.get('arfcn') or '--'))
                if det.get('ue_nr_release'):
                    cap_parts.append(str(det['ue_nr_release']))
                if det.get('ue_nr_bands'):
                    cap_parts.append('NR频段:' + ','.join('n%d' % b for b in det['ue_nr_bands']))
                cap_parts.append('截断 %d/%d B' % (len(inner_bytes), max(len(inner_bytes), decl_cap_len)))
                _write_pcapng_epb(out_bin_stream, ts_high, ts_low, cap_frame, cap_orig_len, ' | '.join(cap_parts))
                written += 1
    flush_events()
    out_bin_stream.flush()
    return written


def main():
    if len(sys.argv) == 2 and sys.argv[1] == "--worker":
        return worker_main()
    if len(sys.argv) == 2 and sys.argv[1] == '--client':
        return client_main()
    if len(sys.argv) == 3 and sys.argv[1] == '--export-jsonl':
        export_decoded_jsonl(sys.argv[2], sys.stdout)
        return 0
    if len(sys.argv) == 3 and sys.argv[1] == '--export-pcap':
        export_pcap(sys.argv[2], sys.stdout.buffer)
        return 0
    if len(sys.argv) == 3 and sys.argv[1] == '--export-pcap-b64':
        buf = io.BytesIO()
        export_pcap(sys.argv[2], buf)
        sys.stdout.write(base64.b64encode(buf.getvalue()).decode('ascii') + '\n')
        sys.stdout.flush()
        return 0
    if len(sys.argv) == 3 and sys.argv[1] == '--export-pcapng':
        export_pcapng(sys.argv[2], sys.stdout.buffer)
        return 0
    if len(sys.argv) == 3 and sys.argv[1] == '--export-pcapng-b64':
        buf = io.BytesIO()
        export_pcapng(sys.argv[2], buf)
        sys.stdout.write(base64.b64encode(buf.getvalue()).decode('ascii') + '\n')
        sys.stdout.flush()
        return 0
    if len(sys.argv) != 3:
        print(json.dumps({'ok': False, 'error': 'usage: u60-signaling-decode.py JSONL SEQ | --export-jsonl JSONL | --export-pcap JSONL | --export-pcap-b64 JSONL | --export-pcapng JSONL | --export-pcapng-b64 JSONL | --worker | --client'}))
        return 2
    try:
        sequence = int(sys.argv[2], 10)
        if sequence <= 0:
            raise ValueError("sequence must be positive")
        record = load_record(sys.argv[1], sequence)
        while record is None and CAPTURE_INDEX.pending:
            record = load_record(sys.argv[1], sequence)
        if record is None:
            print(json.dumps({"ok": False, "error": "record_not_found", "seq": sequence}))
            return 3
        detail, _ = decode_record_cached(record)
        detail = with_nas_hint(record, detail)
        if detail.get("name"):
            record["name"] = detail["name"]
        if detail.get("direction"):
            record["direction"] = detail["direction"]
        print(json.dumps({"ok": True, "record": record, "detail": detail}, ensure_ascii=False))
        return 0
    except Exception as exc:
        print(json.dumps({"ok": False, "error": "%s: %s" % (type(exc).__name__, exc)}, ensure_ascii=False))
        return 1


if __name__ == "__main__":
    sys.exit(main())
