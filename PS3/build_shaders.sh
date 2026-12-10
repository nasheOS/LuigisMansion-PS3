#!/bin/bash
# Compile the RSX back end's Cg shaders offline (sce-cgc) and embed them as binary objects
# (objcopy -I binary), producing _binary_<name>_start/_end symbols — the SDK samples' pattern
# (graphics/gcm/basic). Usage: build_shaders.sh <outdir> [cell_sdk]
set -e
OUT=${1:-objs}
CELL_SDK=${2:-/C/usr/local/cell}
CGC=$CELL_SDK/host-win32/Cg/bin/sce-cgc.exe
OBJCOPY=$CELL_SDK/host-win32/ppu/bin/ppu-lv2-objcopy.exe
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SHADERS=$ROOT/Source/gxrsx/shaders
mkdir -p "$OUT"
cd "$OUT"

build() { # profile srcfile outfile [defs...]
  local profile=$1 src=$2 out=$3; shift 3
  "$CGC" -profile "$profile" "$@" -o "$out" "$SHADERS/$src"
  "$OBJCOPY" -I binary -O elf64-powerpc-celloslv2 -B powerpc "$out" "${out%.*}.o"
}

build sce_vp_rsx lm_vs.cg lm_vs.vpo
build sce_vp_rsx blit_vs.cg blit_vs.vpo
build sce_fp_rsx blit_fp.cg blit_fp.fpo
build sce_fp_rsx clear_fp.cg clear_fp.fpo
build sce_fp_rsx depthpack_fp.cg depthpack_fp.fpo
for spec in "1 0" "2 0" "3 0" "4 0" "6 0" "8 0" "1 1" "2 1" "3 1" "4 1"; do
  set -- $spec
  build sce_fp_rsx lm_fp.cg "lm_fp$1_$2.fpo" -DNUM_STAGES=$1 -DWITH_IND=$2
done
echo "shaders built in $OUT"
