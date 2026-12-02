#!/usr/bin/env bash
# Put the Steam Frame release together from a package build.sh made:
#
#   tools/steam_frame/release/make_release.sh VERSION PACKAGE_DIR OUT_DIR
#
# OUT_DIR gets GodHandVR-v<VERSION>-SteamFrame-install.zip (the package as GodHandVR/, the installer, steam_shortcut.py
# and README.txt) and SHA256SUMS. The package holds nothing from the disc, and this adds nothing from it either.
set -euo pipefail

version="${1:?version, like 0.1.0}"
package="$(cd -- "${2:?package dir}" && pwd)"
out="${3:?output dir}"
here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
[[ -f "$package/GHR" && -f "$package/BUILD-METADATA.json" ]] || { echo "not a package: $package" >&2; exit 2; }
revision=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["source_revision"])' "$package/BUILD-METADATA.json")

name="GodHandVR-v$version-SteamFrame"
mkdir -p -- "$out"
out="$(cd -- "$out" && pwd)"
stage="$out/stage"
rm -rf -- "$stage"
mkdir -p -- "$stage/$name/steam"
cp -r -- "$package" "$stage/$name/GodHandVR"
cp -- "$here/install-godhand-vr.sh" "$stage/$name/"
cp -- "$here/steam_shortcut.py" "$stage/$name/steam/"
sed -e "s/@VERSION@/$version/" -e "s/@REVISION@/$revision/" "$here/README.txt" > "$stage/$name/README.txt"
chmod +x "$stage/$name/install-godhand-vr.sh" "$stage/$name/GodHandVR/GHR" "$stage/$name/GodHandVR/LAUNCH-STEAM-FRAME.sh"
bash -n "$stage/$name/install-godhand-vr.sh"

# Nothing from the disc: no images, no ELF from it, nothing generated from it.
if find "$stage" -iname '*.iso' -o -iname 'SLUS_*' -o -iname 'disc*' | grep -q .; then
    echo "something from the disc is in the release" >&2; exit 1
fi

zip="$out/$name-install.zip"
rm -f -- "$zip"
(cd "$stage" && python3 - "$zip" "$name" <<'EOF'
import os, sys, zipfile
zip_path, top = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for directory, dirs, files in os.walk(top):
        dirs.sort()
        for f in sorted(files):
            z.write(os.path.join(directory, f))   # keeps the unix modes (exec bits)
EOF
)
rm -rf -- "$stage"
(cd "$out" && sha256sum -- "$name-install.zip" > SHA256SUMS)
ls -la -- "$out"
cat -- "$out/SHA256SUMS"
