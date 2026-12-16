#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
output=${1:-"$root/build/typescript"}
mkdir -p "$output"
output=$(cd "$output" && pwd)
node_executable=$(node -p 'process.execPath')
npm --prefix "$root/typescript" ci
protoc -I "$root/proto" --include_imports --descriptor_set_out="$output/protocol.pb" "$root/proto/"*.proto
"$root/typescript/node_modules/.bin/esbuild" "$root/typescript/bootstrap.ts" \
  --bundle --platform=node --format=cjs --target=node24 --outfile="$output/bootstrap.cjs"
(cd "$output" && printf '%s\n' '{"main":"bootstrap.cjs","output":"provider.blob","disableExperimentalSEAWarning":true,"execArgvExtension":"none","assets":{"protocol":"protocol.pb"}}' > sea.json && node --experimental-sea-config sea.json)

executable="$output/ptah-provider-typescript"
cp "$node_executable" "$executable"
extra=()
if [[ $(uname -s) == Darwin ]]; then
  codesign --remove-signature "$executable"
  extra=(--macho-segment-name NODE_SEA)
fi
"$root/typescript/node_modules/.bin/postject" "$executable" NODE_SEA_BLOB "$output/provider.blob" \
  --sentinel-fuse NODE_SEA_FUSE_fce680ab2cc467b6e072b8b5df1996b2 "${extra[@]}"
if [[ $(uname -s) == Darwin ]]; then
  # Apple Silicon requires an ad-hoc Mach-O signature to run the local file.
  codesign --sign - "$executable"
fi
