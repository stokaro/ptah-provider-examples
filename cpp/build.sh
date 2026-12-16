#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
output=${1:-"$root/build/cpp"}
mkdir -p "$output"
output=$(cd "$output" && pwd)
cmake -S "$root/cpp" -B "$output/cmake" -DCMAKE_BUILD_TYPE=Release
cmake --build "$output/cmake" --parallel "${PTAH_EXAMPLE_BUILD_JOBS:-2}"
cp "$output/cmake/ptah-provider-cpp" "$output/ptah-provider-cpp"
