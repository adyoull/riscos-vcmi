#!/bin/bash
# Builds this test for RISC OS (tbbtest,ff8, an AIF), to run on the machine
# with MWC loaded and not, e.g. from an Obey file:
#   tbbtest { > tbbtest_out }            (MWC's helpers and task threads)
#   Set VCMI$MWC 0 / tbbtest { > out0 }  (all on core 0)
#   tests/tbbshim/build-riscos.sh [patched vcmi tree] [output dir]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../../build/env.sh"
. "$CROSSDEV/env.sh"
TREE=${1:-$WORK/vcmi}
OUT=${2:-$WORK/tbbtest}
mkdir -p "$OUT"
arm-riscos-gnueabihf-g++ $RISCOS_CFLAGS -std=c++20 -O2 -DRISCOS_MWC -I"$TREE/riscos" \
  "$HERE/test.cpp" -o "$OUT/tbbtest" -static -pthread
"$RISCOS_TOOLCHAIN/bin/elf2aif" -e "$OUT/tbbtest" "$OUT/tbbtest,ff8" >/dev/null
ls -l "$OUT/tbbtest,ff8"
