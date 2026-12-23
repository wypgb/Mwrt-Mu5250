#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the production SIM poll and dial selection offline with ucode and sh."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

USR = Path(__file__).resolve().parents[1] / 'rootfs-overlay/usr'
modemd = (USR / 'sbin/u60-modemd').read_text(encoding='utf-8')
daemon = (USR / 'libexec/u60-5g-daemon.sh').read_text(encoding='utf-8').replace('\r\n', '\n')


def snippet(start, end):
    return modemd[modemd.index(start):modemd.index(end, modemd.index(start))]


code = """
let sj, restarts = 0, reads = [], cached_slow = {}, cached_modem = {};
let fs = { access: () => false }, QMI_DIAG = '', g_unreg_strikes, g_last_op_plmn_key, g_scc_sig_cache;
function safe_json(x, fallback) { return x; }
function read_first() { return {enabled:false}; }
function sh(cmd) {
    if (cmd == '/usr/sbin/u60-sim info') return sj;
    push(reads, cmd);
    if (index(cmd, 'external iccid') >= 0) return '111111111111111111';
    if (index(cmd, 'internal iccid') >= 0) return '222222222222222222';
    return '';
}
function mock_system(cmd) { if (index(cmd, 'u60-5g restart') >= 0) restarts++; }
"""
code += snippet('let prev_iccid =', 'let cached_modem =')
code += snippet('function hex_to_bytes(', 'function cp_to_utf8(')
code += snippet('function decode_iccid_bcd(', 'function poll_operator_names(')
code += snippet('function clear_sim_session_cache(', 'function normalize_apn_name(').replace('system(', 'mock_system(')
code += """
function poll(session, current, expected, id, count) {
    sj = {ok:true, session, current, has_external:true, has_internal:true, int_ready:true, ext_ready:true};
    reads = [];
    poll_sim_hotswap();
    if (current_sim != expected || cached_slow.iccid != id || restarts != count)
        die(sprintf('poll %s/%s => %s %s %d', session, current, current_sim, cached_slow.iccid, restarts));
    if (expected == 'unknown' && (length(reads) || length(read_sim_ef('iccid')) || length(reads)))
        die('read a card without a confirmed slot');
}
let ext = '111111111111111111', intid = '222222222222222222';
poll('both', 'unknown', 'unknown', '', 0);
poll('both', 'internal', 'internal', intid, 0);
poll('both', null, 'unknown', '', 0);
poll('both', 'internal', 'internal', intid, 0);
poll('internal', 'internal', 'internal', intid, 0);
poll('both', 'internal', 'internal', intid, 0);
poll('both', 'external', 'external', ext, 1);
poll('both', 'unknown', 'unknown', '', 1);
poll('internal', 'internal', 'internal', intid, 2);
poll('none', 'none', 'none', '', 3);
poll('external', 'external', 'external', ext, 4);
"""
ucode = os.environ.get('U60_TEST_UCODE') or shutil.which('ucode')
if ucode:
    subprocess.run([ucode, '-'], input=code, text=True, check=True)
else:
    print('SKIP: ucode is unavailable on this host')

selection = daemon[daemon.index('# Resolve live GW provisioning'):daemon.index('unset U60_CALL_USER')]
with tempfile.TemporaryDirectory() as tmp:
    script = 'log() { :; }\nu60-sim() { case "$1" in status) echo "$SESSION";; current) echo "$CURRENT";; esac; }\n' + selection.replace('if [ -x /usr/sbin/u60-sim ]; then', 'if true; then').replace('/usr/sbin/u60-sim', 'u60-sim') + 'echo "$SUB/$PROFILE"\n'
    for session, current, expected in [('external', '', '1/1'), ('internal', '', '2/0'),
                                      ('both', 'internal', '2/0'), ('both', 'external', '1/1'),
                                      ('both', 'unknown', '0/1')]:
        result = subprocess.run(['wsl.exe', '-d', 'Ubuntu-24.04', '--exec', 'bash', '--noprofile', '--norc', '-c', 'SESSION='+session+' CURRENT='+current+' bash -s'], input=script.encode(), capture_output=True, timeout=4)
        if result.returncode:
            raise RuntimeError(result.stderr.decode('utf-8', 'replace'))
        output = result.stdout.decode('utf-8', 'replace').strip()
        assert output == expected, (session, current, output)
print('11 SIM polls and 5 dial scenarios passed')
