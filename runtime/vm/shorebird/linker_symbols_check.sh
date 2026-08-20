#!/usr/bin/env bash
# Fails if linker.cc got dead-stripped out of the product gen_snapshot.
#
# Unlike wrapper_symbols_check.sh -- which expects 0 because nothing references
# WrapperAllocator yet -- this one is expected to PASS: gen_snapshot.cc calls
# InitializeShorebirdLinkData() from CreateAndWritePrecompiledSnapshot, so there
# is a real call site and the linker cannot be stripped.
#
# WHAT THIS PROVES, AND WHAT IT DOES NOT. A symbol count proves the code is
# LINKED IN. It says nothing about whether it RAN CORRECTLY. The functional half
# is the two-step gen_snapshot run recorded in the plan (valid link files load
# and exit 0; bogus path / empty / truncated / absurd count each fail loudly).
# Cite both together or neither -- on its own, either half overstates.
#
# NAMESPACE MATTERS HERE. Their symbols demangle to `dart::ShorebirdLinker`, NOT
# `dart::shorebird::ShorebirdLinker`; they use dart::shorebird:: only for the
# WrapperAllocator family. An earlier draft of this check grepped
# `shorebird::ShorebirdLinker`, which would have matched ours and could never
# have matched theirs -- reporting success in exactly the case where we had
# diverged. So this script asserts the correct namespace is present AND that the
# wrong one is absent.
set -euo pipefail

SDK=${SDK:-$HOME/dart-3122/sdk}
BIN=${1:-$SDK/xcodebuild/ProductARM64/gen_snapshot}
SRC=$SDK/runtime/vm/shorebird/linker.cc

[ -x "$BIN" ] || { echo "missing binary: $BIN" >&2; exit 2; }

# Staleness first: a stale binary yields a number that looks like an answer
# whichever way it comes out, so refuse to report one.
#
# But only for OUR build output. "Older than linker.cc" is meaningless for a
# third-party binary -- Shorebird's own gen_snapshot is legitimately older than
# our source, and applying the rule to it made this script unable to check
# theirs at all while returning a plausible-looking exit 3.
case "$BIN" in
  "$SDK"/*)
    if [ -f "$SRC" ] && [ "$BIN" -ot "$SRC" ]; then
      echo "STALE: $(basename "$BIN") is older than linker.cc -- rebuild" \
           "before trusting any count" >&2
      exit 3
    fi
    ;;
  *)
    echo "note: $BIN is outside $SDK; skipping the staleness check" >&2
    ;;
esac

syms=$(nm -a "$BIN" 2>/dev/null | c++filt || true)

n=$(printf '%s\n' "$syms" | grep -cE \
    'dart::(ShorebirdLinker|Read(Class|Field|Dispatch)TableLinkInfo)' || true)

# Must be zero: this is the divergence the original spelling would have hidden.
wrong_ns=$(printf '%s\n' "$syms" | grep -cE 'dart::shorebird::ShorebirdLinker' \
           || true)

echo "linker.cc symbols in $(basename "$BIN"): $n"
echo "wrong-namespace (dart::shorebird::ShorebirdLinker) symbols: $wrong_ns"

if [ "$n" -eq 0 ]; then
  echo "FAIL: dead-stripped, or the gen_snapshot.cc call site is missing" >&2
  exit 1
fi
if [ "$wrong_ns" -ne 0 ]; then
  echo "FAIL: ShorebirdLinker is in dart::shorebird::, but their binary puts" \
       "it in dart:: -- symbol-level comparison against theirs is broken" >&2
  exit 1
fi

echo "PASS: ShorebirdLinker is present in the product artifact, in dart::"
