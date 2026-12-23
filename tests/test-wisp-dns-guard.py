#!/usr/bin/env python3
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
src = (ROOT / 'rootfs-overlay/usr/libexec/u60-udhcpc-sta.script').read_text(encoding='utf-8')
assert "case \"$(head -n 1 \"$RESOLV_AUTO\"" in src
assert 'A lease without DNS must not leave the previous repeater resolver active.' in src
assert 'else\n\t\t\t# DHCP may renew successfully without option 6.' in src
assert src.count('restore_5g_dns') >= 5
print('WISP resolver stale-DNS guards passed')
