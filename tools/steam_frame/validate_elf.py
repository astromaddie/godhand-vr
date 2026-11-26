#!/usr/bin/env python3
"""Check the Frame ELFs: AArch64, the glibc interpreter, the symbol-version
floor and that every NEEDED library is either in the package or part of the
base runtime.

The floor is glibc 2.31 (zig's target, the same as the x86-64 portable
build). libc++ is linked statically, so no GLIBCXX version may appear at all.
The Frame runs titles in Steam Linux Runtime 4 (glibc 2.41), and its own
SteamOS has glibc 2.43, so anything at or under the floor runs in both.

  validate_elf.py --sysroot DIR [--output report.json] name=path ...
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys

GLIBC_MAX = (2, 31)
GLIBCXX_MAX = (0,)  # static libc++: no libstdc++ symbol versions at all
INTERPRETER = '/lib/ld-linux-aarch64.so.1'
BASE_RUNTIME = {
    'libc.so.6', 'libm.so.6', 'libdl.so.2', 'libpthread.so.0', 'librt.so.1',
    'ld-linux-aarch64.so.1',
}


def readelf() -> str:
    for name in ('llvm-readelf', 'llvm-readelf-18', 'aarch64-linux-gnu-readelf'):
        found = shutil.which(name)
        if found:
            return found
    sys.exit('no readelf for AArch64 (install binutils-aarch64-linux-gnu)')


def run(tool, *args):
    return subprocess.run([tool, *args], check=True, capture_output=True, text=True).stdout


def version(text):
    return tuple(int(part) for part in text.split('.'))


def check(tool, name, path, package_dir):
    problems = []
    header = run(tool, '-h', path)
    machine = re.search(r'Machine:\s+(.*)', header).group(1).strip()
    if 'AArch64' not in machine:
        problems.append(f'machine is {machine}')
    kind = re.search(r'Type:\s+(\S+)', header).group(1)
    programs = run(tool, '-l', path)
    interp = re.search(r'Requesting program interpreter: ([^\]]+)\]', programs)
    interpreter = interp.group(1) if interp else None
    if kind in ('EXEC', 'DYN') and interpreter is None and not name.startswith('lib'):
        problems.append('executable without an interpreter')
    if interpreter and interpreter != INTERPRETER:
        problems.append(f'interpreter is {interpreter}')
    dynamic = run(tool, '-d', path)
    needed = re.findall(r'\(NEEDED\)\s+Shared library: \[([^\]]+)\]', dynamic)
    runpath = re.findall(r'\((?:RUNPATH|RPATH)\)\s+Library (?:runpath|rpath): \[([^\]]+)\]', dynamic)
    for library in needed:
        if library in BASE_RUNTIME:
            continue
        if not os.path.exists(os.path.join(package_dir, library)):
            problems.append(f'NEEDED {library} is neither base runtime nor in the package')
        elif '$ORIGIN' not in ''.join(runpath):
            problems.append(f'NEEDED {library} is bundled but there is no $ORIGIN runpath')
    versions = run(tool, '-V', path)
    glibc = sorted({version(v) for v in re.findall(r'GLIBC_([0-9.]+)', versions)})
    glibcxx = sorted({version(v) for v in re.findall(r'GLIBCXX_([0-9.]+)', versions)})
    if glibc and glibc[-1] > GLIBC_MAX:
        problems.append(f'needs GLIBC_{".".join(map(str, glibc[-1]))}')
    if glibcxx and glibcxx[-1] > GLIBCXX_MAX:
        problems.append(f'needs GLIBCXX_{".".join(map(str, glibcxx[-1]))}')
    return {
        'name': name,
        'machine': machine,
        'type': kind,
        'interpreter': interpreter,
        'needed': needed,
        'runpath': runpath,
        'max_glibc': '.'.join(map(str, glibc[-1])) if glibc else None,
        'max_glibcxx': '.'.join(map(str, glibcxx[-1])) if glibcxx else None,
        'problems': problems,
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument('--sysroot', required=True)
    parser.add_argument('--output')
    parser.add_argument('files', nargs='+')
    args = parser.parse_args()
    tool = readelf()
    results = []
    for item in args.files:
        name, path = item.split('=', 1)
        results.append(check(tool, name, path, os.path.dirname(os.path.abspath(path))))
    for r in results:
        status = 'ok' if not r['problems'] else 'FAIL: ' + '; '.join(r['problems'])
        print(f"{r['name']}: {r['machine']}, interp {r['interpreter']}, GLIBC {r['max_glibc']}, "
              f"GLIBCXX {r['max_glibcxx']}, NEEDED {' '.join(r['needed'])}: {status}")
    if args.output:
        with open(args.output, 'w', encoding='utf-8') as out:
            json.dump(results, out, indent=2)
    return 1 if any(r['problems'] for r in results) else 0


if __name__ == '__main__':
    sys.exit(main())
