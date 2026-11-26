#!/usr/bin/env python3
"""Write BUILD-METADATA.json into the package: source revision and tree
state, pinned inputs and the SHA-256 of every packaged file."""
import argparse
import hashlib
import json
import os
import subprocess


def git(source, *args):
    try:
        return subprocess.run(['git', '-C', source, *args], check=True, capture_output=True,
                              text=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return None


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument('--source', required=True)
    parser.add_argument('--package', required=True)
    parser.add_argument('--pin', action='append', default=[])
    args = parser.parse_args()
    # The build tree is usually an rsync copy; KAMITE_SOURCE_REVISION and
    # KAMITE_SOURCE_STATE carry the real worktree's identity in.
    revision = os.environ.get('KAMITE_SOURCE_REVISION') or git(args.source, 'rev-parse', 'HEAD')
    state = os.environ.get('KAMITE_SOURCE_STATE')
    if state is None:
        status = git(args.source, 'status', '--porcelain')
        state = 'unknown' if status is None else ('clean' if not status else 'dirty')
    files = {}
    for directory, _, names in os.walk(args.package):
        for name in sorted(names):
            path = os.path.join(directory, name)
            relative = os.path.relpath(path, args.package)
            if relative == 'BUILD-METADATA.json':
                continue
            with open(path, 'rb') as f:
                files[relative] = hashlib.sha256(f.read()).hexdigest()
    metadata = {
        'source_revision': revision or 'unknown',
        'source_state': state,
        'pins': dict(pin.split('=', 1) for pin in args.pin),
        'files': dict(sorted(files.items())),
    }
    with open(os.path.join(args.package, 'BUILD-METADATA.json'), 'w', encoding='utf-8') as out:
        json.dump(metadata, out, indent=2)
    print(f"metadata: {metadata['source_revision']} ({state}), {len(files)} files")
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
