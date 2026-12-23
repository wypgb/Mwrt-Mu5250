#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check a final MU5250 installer offline with Python 3.12+ and binutils."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tarfile
import tempfile

SERVICES = """
boot system log rpcd dnsmasq dropbear firewall wpad network uhttpd done
u60-kmods u60-wifi u60-5g u60-modemd u60-voice u60-screen u60-ncm-ready u60-ram-keepalive
""".split()
STOP_REQUIRED = """
boot log dropbear wpad network u60-kmods u60-wifi u60-5g u60-modemd
u60-voice u60-screen u60-ram-keepalive
""".split()
EXECUTABLES = """
/bin/sh /etc/rc.common /sbin/procd /sbin/ubusd /sbin/netifd /sbin/uci
/usr/bin/ucode /usr/bin/unshare /usr/sbin/dnsmasq /usr/sbin/dropbear
/usr/sbin/uhttpd /usr/sbin/hostapd /usr/sbin/wpa_supplicant /usr/sbin/iw
/usr/sbin/u60-kmod-ctl /usr/bin/u60-ctl /usr/sbin/u60-ipa-accel /usr/sbin/u60-euicc /usr/libexec/u60-lpac /sbin/udevtrigger /usr/sbin/u60-wifi-mgr /usr/libexec/u60-wifi-hapd.sh
/usr/libexec/u60-wifi-sta.sh /usr/libexec/u60-wifi-dhcp.sh /usr/libexec/u60-5g-daemon.sh
/usr/sbin/u60-qmi-wwan /usr/sbin/u60-ipa-ctl /usr/sbin/u60-nas-ctl /usr/sbin/u60-sim
/usr/sbin/u60-modemd /usr/sbin/u60-bootsplash /usr/sbin/u60-screen-ui
/usr/libexec/u60-voiced /usr/libexec/u60-ram-keepalive.sh /lib/ld-musl-aarch64.so.1
""".split()
# Only these exact links point at files created after mounting procfs/tmpfs.
RUNTIME = {
    '/etc/mtab': '/proc/mounts', '/etc/resolv.conf': '/tmp/resolv.conf',
    '/etc/ppp/resolv.conf': '/tmp/resolv.conf.ppp', '/etc/TZ': '/tmp/TZ',
    '/etc/localtime': '/tmp/localtime',
}


# These programs must be compiled binaries, including multicall applets.
ELF_PROGRAMS = """
/lib/ld-musl-aarch64.so.1 /sbin/procd /sbin/netifd /usr/bin/ucode /usr/sbin/hostapd /usr/sbin/wpa_supplicant
/usr/sbin/u60-screen-ui /usr/sbin/u60-bootsplash /usr/sbin/u60-qmi-wwan
/usr/sbin/u60-ipa-ctl /usr/sbin/u60-nas-ctl /usr/sbin/u60-sim /usr/libexec/u60-voiced /usr/libexec/u60-lpac
""".split()


def extract(package, dest, errors):
    # Defer links so absolute OpenWrt targets never redirect extraction to the host.
    links = {}
    seen = set()
    with tarfile.open(package, 'r:gz') as tar:
        for m in tar:
            name = Path(m.name)
            if name.is_absolute() or '..' in name.parts or not (m.isdir() or m.isfile() or m.issym()):
                raise ValueError(f'unsafe tar member: {name}')
            if name in seen and not m.isdir():
                raise ValueError(f'duplicate member: {name}')
            seen.add(name)
            if m.uid or m.gid:
                errors.append(f'{name}: expected root:root')
            if m.issym():
                links[name] = m.linkname
            else:
                tar.extract(m, dest, filter='tar')
                if m.isfile() and (dest / name).stat().st_mode & 0o777 != m.mode & 0o777:
                    errors.append(f'{name}: mode changed during extraction')
    for name, target in links.items():
        # Do not allow links to redirect another member or the root itself.
        if name.parts[:1] != ('rootfs',) or len(name.parts) < 2 or any(p in links for p in name.parents):
            raise ValueError(f'invalid link location: {name}')
        if (dest / name).exists():
            raise ValueError(f'link collides with an extracted path: {name}')
        (dest / name).symlink_to(target)
    return links


def resolve(root, name):
    """Resolve a path as if chrooted, including absolute and chained links."""
    path = root
    todo = list(Path(name).parts)
    hops = 0
    while todo:
        part = todo.pop(0)
        if part in ('/', '//'):
            path = root
        elif part == '..':
            path = path.parent if path != root else root
        elif (path / part).is_symlink():
            hops += 1
            if hops > 40:
                raise ValueError(f'link loop: {name}')
            todo[:0] = (path / part).readlink().parts
        else:
            path /= part
    return path


def check_services(root, errors):
    expected = {}
    init = root / 'etc/init.d'
    for service in SERVICES:
        if (init / service).is_symlink() or not (init / service).is_file():
            errors.append(f'missing init.d/{service}')
    for script in init.iterdir():
        if script.is_symlink():
            raise ValueError(f'unexpected init link: {script.name}')
        if not script.is_file() or script.stat().st_mode & 0o777 != 0o755:
            errors.append(f'{script.name}: expected init.d mode 0755')
        source = script.read_text()
        if not source.startswith('#!/bin/sh /etc/rc.common\n'):
            errors.append(f'{script.name}: invalid rc.common shebang')
        tags = dict(re.findall(r'^(START|STOP)=([0-9]{2})$', source, re.M))
        if script.name in STOP_REQUIRED and 'STOP' not in tags:
            errors.append(f'{script.name}: missing STOP')
        if script.name in SERVICES and 'START' not in tags:
            errors.append(f'{script.name}: missing START')
        for key, value in tags.items():
            prefix = 'S' if key == 'START' else 'K'
            expected[prefix + value + script.name] = '../init.d/' + script.name
    for link in (root / 'etc/rc.d').iterdir():
        target = expected.pop(link.name, None)
        if not link.is_symlink() or os.readlink(link) != target:
            errors.append(f'{link.name}: unexpected, duplicate or misdirected rc.d entry')
    errors.extend(f'missing rc.d/{name}' for name in sorted(expected))


def check_elf(path, errors):
    result = subprocess.run(['readelf', '-W', '-h', '-l', '-d', path], text=True,
                            capture_output=True, env=dict(os.environ, LC_ALL='C'))
    info = result.stdout
    if result.returncode:
        raise ValueError(f'{path}: {result.stderr.strip()}')
    if 'little endian' not in info or not re.search(r'Machine:\s+AArch64', info) or 'ELF64' not in info:
        errors.append(f'{path.name}: expected AArch64 ELF64')
    for interp in re.findall(r'Requesting program interpreter: ([^\]]+)', info):
        if interp != '/lib/ld-musl-aarch64.so.1':
            errors.append(f'{path.name}: unexpected interpreter {interp}')
    return re.findall(r'\(NEEDED\).*?\[(.*?)\]', info)


def check(package, dest):
    errors = []
    links = extract(package, dest, errors)
    root = dest / 'rootfs'
    for name, target in links.items():
        rel = '/' + name.relative_to('rootfs').as_posix()
        if RUNTIME.get(rel) != target and not resolve(root, rel).exists():
            errors.append(f'dangling link: {rel} -> {target}')
    for name in ('etc', 'etc/init.d', 'etc/rc.d', 'etc/config', 'sbin', 'etc/inittab', 'sbin/procd'):
        if (root / name).is_symlink():
            raise ValueError(f'unexpected link: {name}')
    check_services(root, errors)
    for name in ('network', 'dhcp', 'firewall', 'dropbear', 'uhttpd', 'system', 'rpcd', 'u60_wifi'):
        if not resolve(root, '/etc/config/' + name).read_bytes().strip():
            errors.append(f'empty config: {name}')
    if 'br-lan' not in resolve(root, '/etc/config/network').read_text():
        errors.append('missing br-lan')
    for action in ('sysinit:/etc/init.d/rcS S boot', 'shutdown:/etc/init.d/rcS K shutdown'):
        if '::' + action not in (root / 'etc/inittab').read_text().splitlines():
            errors.append(f'missing inittab action {action}')
    if b'PROCD_SUBREAPER' not in (root / 'sbin/procd').read_bytes():
        errors.append('procd lacks subreaper support')
    if (dest / 'boot/mwrt-7.3.9-boot.img').read_bytes()[:8] != b'ANDROID!':
        errors.append('invalid boot image')
    executables = set(EXECUTABLES)
    elfs = {}
    for path in dest.rglob('*'):
        if path.is_symlink() or not path.is_file():
            continue
        with path.open('rb') as f:
            header = f.read(256)
        if header.startswith(b'\x7fELF'):
            elfs[path] = check_elf(path, errors)
        elif header.startswith(b'#!') and path.is_relative_to(root):
            args = header[2:].splitlines()[0].decode().split()
            executables.add(args[0])
            if args[0] == '/usr/bin/env':
                executables.add('/usr/bin/' + args[1])
    for path, needed in elfs.items():
        for lib in needed:
            candidates = (resolve(root, d + lib) for d in ('/lib/', '/usr/local/lib/', '/usr/lib/'))
            if next((p for p in candidates if p.is_file()), None) not in elfs:
                errors.append(f'{path.name}: missing or invalid ELF dependency {lib}')
    for name in ELF_PROGRAMS:
        if resolve(root, name) not in elfs:
            errors.append(f'expected ELF program: {name}')
    for name in sorted(executables):
        path = resolve(root, name)
        if not path.is_file() or not path.stat().st_mode & 0o100 or not path.stat().st_size:
            errors.append(f'missing or non-executable: {name}')
    for name in ('bin/unshare', 'bin/u60-bootctl', 'bin/u60-bootsplash', 'boot/decide-boot.sh'):
        if not (dest / name).is_file() or not os.access(dest / name, os.X_OK):
            errors.append(f'missing or non-executable: {name}')
    print(f'{len(links)} links, {len(elfs)} ELF files, {len(errors)} errors')
    return errors


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('installer', type=Path)
    args = parser.parse_args()
    try:
        with tempfile.TemporaryDirectory() as tmp:
            failures = check(args.installer, Path(tmp))
    except (OSError, ValueError, tarfile.TarError) as exc:
        parser.error(str(exc))
    for failure in failures:
        print(f'FAIL: {failure}')
    raise SystemExit(bool(failures))
