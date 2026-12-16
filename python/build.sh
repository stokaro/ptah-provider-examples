#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
output=${1:-"$root/build/python"}
mkdir -p "$output"
output=$(cd "$output" && pwd)
"${PYTHON:-python3}" -m venv "$output/venv"
python="$output/venv/bin/python"
"$python" -m pip install -r "$root/python/requirements.txt"
mkdir -p "$output/generated"
"$python" -m grpc_tools.protoc -I "$root/proto" \
  --python_out="$output/generated" \
  "$root/proto/"*.proto
"$python" -m PyInstaller --onefile --noconfirm --name ptah-provider-python \
  --paths "$output/generated" --specpath "$output" --workpath "$output/pack" \
  --distpath "$output" "$root/python/bootstrap.py"
