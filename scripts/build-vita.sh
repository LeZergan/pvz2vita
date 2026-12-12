#!/usr/bin/env bash
# Linux/macOS build of the release VPK with a softfp VitaSDK.
# Usage: VITASDK=/opt/vitasdk scripts/build-vita.sh [Release|Debug]
set -euo pipefail
config="${1:-Release}"
repo="$(cd "$(dirname "$0")/.." && pwd)"
: "${VITASDK:?set VITASDK to a softfp VitaSDK}"
export PATH="$VITASDK/bin:$PATH"
abi="$(arm-vita-eabi-gcc -Q --help=target 2>/dev/null | grep -m1 -- '-mfloat-abi=' || true)"
case "$abi" in
  *softfp*) ;;
  *) echo "Selected VitaSDK does not default to softfp: $abi" >&2; exit 1 ;;
esac
python3 "$repo/scripts/prepare-livearea.py"
cmake -S "$repo/vita/direct" -B "$repo/build-vita-direct" -G Ninja \
  -DCMAKE_BUILD_TYPE="$config" -DPVZ2_STRESS_READ_KIB=0 -DPVZ2_STRESS_READ_LATENCY_US=0 \
  -DPVZ2_INPUT_REPLAY=OFF -DPVZ2_SKIP_BOOT_CHECKS=OFF
cmake --build "$repo/build-vita-direct"
mkdir -p "$repo/out"
cp -f "$repo/build-vita-direct/pvz2-vita-452.vpk" "$repo/out/pvz2-vita-latest.vpk"
sha256sum "$repo/out/pvz2-vita-latest.vpk"
