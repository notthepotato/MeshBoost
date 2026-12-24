#!/usr/bin/env bash
# Puts the install page together. Usage: web-flasher/build.sh <folder with the meshboost-*.bin images> <output folder>
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
images="$(cd "${1:?}" && pwd)"
mkdir -p "${2:?}"
out="$(cd "$2" && pwd)"
version="$(sed -n 's/^#define MESHBOOST_VERSION "\(.*\)"/\1/p' "$here/../src/meshboost/MeshBoost.h")"
[ -n "$version" ]

sed "s/VERSION/$version/" "$here/index.html" > "$out/index.html"
cp "$images"/meshboost-*.bin "$out/"

# manifest <file> <image kind> <flash offset> <ask before erasing (otherwise it always erases)>
manifest() {
    cat > "$out/$1" <<JSON
{
  "name": "MeshBoost",
  "version": "$version",
  "new_install_prompt_erase": $4,
  "builds": [
    { "chipFamily": "ESP32", "parts": [{ "path": "meshboost-tbeam-$2.bin", "offset": $3 }] },
    { "chipFamily": "ESP32-S3", "parts": [{ "path": "meshboost-tbeam-s3-core-$2.bin", "offset": $3 }] }
  ]
}
JSON
}
manifest install.json factory 0 false
manifest update.json update 65536 true

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
(cd "$tmp" && npm pack --silent esp-web-tools@10.5.2 > /dev/null && tar xzf esp-web-tools-10.5.2.tgz)
rm -rf "$out/esp-web-tools"
cp -r "$tmp/package/dist/web" "$out/esp-web-tools"
cp "$tmp/package/LICENSE" "$out/esp-web-tools/"
