#!/bin/sh
# deriv.sh <mesa tree> <out file>: the NIR builder's derivative calls (ALU fddx / fddy before Mesa turned them into intrinsics ddx / ddy)
set -eu
if grep -qE '[("]ddx' "$1/src/compiler/nir/nir_intrinsics.py"; then p=; else p=f; fi
printf '#define n10_ddx(b, x) nir_%sddx(b, x)\n#define n10_ddy(b, x) nir_%sddy(b, x)\n' "$p" "$p" > "$2"
