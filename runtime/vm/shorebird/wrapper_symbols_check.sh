#!/usr/bin/env bash
# Is WrapperAllocator actually in the product artifact, or only compiled?
#
# wrapper.cc builds fine but has no caller, so -dead_strip discards it. This
# reports whether that is still true.
#
# The pattern matches WrapperAllocator and nothing else, on purpose. An earlier
# version also accepted CPUToSimConfig|SimToCPUConfig, and reported success on a
# count of 2 that turned out to be one config getter listed twice (a FUN debug
# entry plus its text symbol) while every allocator symbol was still stripped.
# A check that a config accessor can satisfy is not a check on the allocator.
set -euo pipefail

BIN=${1:-$HOME/dart-3122/sdk/xcodebuild/ProductARM64/gen_snapshot}
[ -x "$BIN" ] || { echo "missing binary: $BIN" >&2; exit 2; }

n=$(nm -a "$BIN" 2>/dev/null | c++filt | sort -u \
    | grep -c 'shorebird::WrapperAllocator' || true)

echo "WrapperAllocator symbols in $(basename "$BIN"): $n"

if [ "$n" -eq 0 ]; then
  cat >&2 <<'EOF'
FAIL: dead-stripped -- compiled, but nothing in the product call graph calls it.

This is the expected state until a real caller exists. A real caller means code
on the CPU<->Sim transition path that actually wraps an entry point. Calling
into wrapper.cc from an init hook purely to keep the symbols alive satisfies
this script without making the allocator reachable from anything that matters,
so it does not count -- it was tried, and it did not even move this number.
EOF
  exit 1
fi

echo "PASS: WrapperAllocator survives into the product artifact"
