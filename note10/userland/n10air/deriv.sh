#!/bin/sh
# deriv.sh <mesa tree> <out file>: the NIR builder's derivative calls (ALU fddx / fddy before Mesa turned them into intrinsics ddx / ddy)
set -eu
if grep -qw fddx "$1/src/compiler/nir/nir_opcodes.py"; then p=f; else p=; fi
printf '#define n10_ddx(b, x) nir_%sddx(b, x)\n#define n10_ddy(b, x) nir_%sddy(b, x)\n' "$p" "$p" > "$2"
