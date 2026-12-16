#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
output=${1:-"$root/build/rust"}
mkdir -p "$output"
output=$(cd "$output" && pwd)
cd "$root/rust"
export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-"$output/target"}"
cargo build --locked --release
cp "$CARGO_TARGET_DIR/release/ptah-provider-rust" "$output/ptah-provider-rust"
