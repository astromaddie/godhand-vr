#!/usr/bin/env python3
"""Rewrite the sniper sysroot's absolute symlinks as relative ones.

The SDK sysroot is a real root filesystem, so links like
usr/lib/aarch64-linux-gnu/libm.so -> /lib/aarch64-linux-gnu/libm.so.6 point at
the build host. Relative links keep them inside the sysroot. Safe to rerun.
"""
import os
import sys


def main() -> int:
    root = os.path.realpath(sys.argv[1])
    rewritten = 0
    for directory, dirs, files in os.walk(root):
        for name in dirs + files:
            path = os.path.join(directory, name)
            if not os.path.islink(path):
                continue
            target = os.readlink(path)
            if not target.startswith('/'):
                continue
            inside = os.path.join(root, target.lstrip('/'))
            relative = os.path.relpath(inside, os.path.dirname(path))
            os.unlink(path)
            os.symlink(relative, path)
            rewritten += 1
    print(f'sysroot: {rewritten} absolute symlinks made relative')
    return 0


if __name__ == '__main__':
    sys.exit(main())
