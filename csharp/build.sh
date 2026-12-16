#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
output=${1:-"$root/build/csharp"}
mkdir -p "$output"
output=$(cd "$output" && pwd)
case "$(uname -s)-$(uname -m)" in
  Linux-x86_64) platform=linux-x64 ;;
  Linux-aarch64) platform=linux-arm64 ;;
  Darwin-x86_64) platform=osx-x64 ;;
  Darwin-arm64) platform=osx-arm64 ;;
  *) echo "Unsupported .NET runtime platform" >&2; exit 1 ;;
esac
cd "$root/csharp"
dotnet publish Provider.csproj --nologo --configuration Release \
  --runtime "$platform" --self-contained --artifacts-path "$output/artifacts" \
  -p:RestoreLockedMode=true --output "$output"
