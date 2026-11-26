#!/usr/bin/env python3
"""Print the Steam shortcut app id of a devkit title. Runs on the Frame.

  python3 frame_appid.py GodHandFrame

Reads every userdata/*/config/shortcuts.vdf (binary VDF) and matches the
title's folder in Exe or StartDir. Keeps the id in Python: bash's signed
64-bit shifts have produced a bogus steam.app.-N key before.
"""
import glob
import os
import re
import struct
import sys


def parse(data, at=0):
    out = {}
    while at < len(data):
        kind = data[at]
        at += 1
        if kind == 0x08:
            return out, at
        end = data.index(b'\0', at)
        key = data[at:end].decode('utf-8', 'replace')
        at = end + 1
        if kind == 0x00:
            out[key], at = parse(data, at)
        elif kind == 0x01:
            end = data.index(b'\0', at)
            out[key] = data[at:end].decode('utf-8', 'replace')
            at = end + 1
        elif kind == 0x02:
            out[key] = struct.unpack_from('<I', data, at)[0]
            at += 4
        else:
            raise ValueError(f'unknown VDF type {kind}')
    return out, at


def main() -> int:
    title = sys.argv[1]
    folder = f'devkit-game/{title}'
    base = os.path.expanduser('~/.local/share/Steam/userdata')
    found = set()
    for path in glob.glob(os.path.join(base, '*', 'config', 'shortcuts.vdf')):
        with open(path, 'rb') as f:
            tree, _ = parse(f.read())
        shortcuts = next((v for k, v in tree.items() if k.lower() == 'shortcuts'), {})
        for entry in shortcuts.values():
            exe = str(entry.get('Exe', entry.get('exe', '')))
            start = str(entry.get('StartDir', ''))
            # Whole folder names only: GodHandFrame must not match a later GodHandFrameVR.
            if any(re.search(re.escape(folder) + r'(?![\w.-])', s) for s in (exe, start)):
                found.add(entry.get('appid', entry.get('AppID')))
    if len(found) != 1:
        print(f'expected one shortcut for {title}, found {sorted(found)}', file=sys.stderr)
        return 1
    appid = found.pop()
    print(appid, (appid << 32) | 0x02000000)
    return 0


if __name__ == '__main__':
    sys.exit(main())
