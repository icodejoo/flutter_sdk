#!/usr/bin/env bash
# Fails if wrapper.cc got dead-stripped out of the product gen_snapshot.
#
# Compiling is not landing. sim_bridge.cc produced a .o for months while
# `nm gen_snapshot` found zero of its symbols, because no call site referenced
# it. Expect this check to FAIL until plan #2 wires WrapEntryPoint into the
# simulator -- that is the point of it.
set -euo pipefail

BIN=${1:-$HOME/dart-3122/sdk/xcodebuild/ProductARM64/gen_snapshot}
[ -x "$BIN" ] || { echo "missing binary: $BIN" >&2; exit 2; }

n=$(nm -a "$BIN" 2>/dev/null | c++filt \
    | grep -cE 'shorebird::(WrapperAllocator|Layout|CPUToSimConfig|SimToCPUConfig)' || true)

echo "wrapper.cc symbols in $(basename "$BIN"): $n"
if [ "$n" -eq 0 ]; then
  echo "FAIL: dead-stripped -- compiled but not referenced by anything" >&2
  exit 1
fi
echo "PASS: wrapper.cc is present in the product artifact"
