#!/usr/bin/env bash
# TranslateNX overlay 一键编译。详见 BUILD.md
set -euo pipefail

DKP="D:/Program_Files/mysys2/opt/devkitpro"
export PATH="/d/Program_Files/mysys2/opt/devkitpro/devkitA64/bin:/d/Program_Files/mysys2/usr/bin:$PATH"

cd "$(dirname "$0")/overlay"
make -j4 DEVKITPRO="$DKP" "$@"

echo "=== 产物 ==="
ls -l translatenx.ovl
sha256sum translatenx.ovl
