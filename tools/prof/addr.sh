#!/bin/zsh
# addr.sh: print symbol for one profile address. Usage: addr.sh <MTLBASE> <OP2METALBASE> <SLIDE> <kernel macho> <addr>...
H=${0:A:h}; R=$H/../..
m=$1 o=$2 s=$3 k=$4; shift 4
for a in $@; do
  if ((a >= 0xfffffff000000000)) 2>/dev/null || [[ $a == 0xfffffff* ]]; then atos -o $k -arch arm64 $a
  elif ((a >= m && a < m + 0x788000)); then printf '%s ' $a; llvm-symbolizer-mp-15 --obj=$R/out/mesa-ios15/build/src/gallium/drivers/freedreno/op2mtl.dylib $(printf '0x%x' $((a-m))) | head -1
  elif ((a >= o && a < o + 0x1c000)); then atos -o $R/out/op2metal-ios15/OP2Metal.bundle/OP2Metal -arch arm64 $(printf '0x%x' $((a-o)))
  else python3 -I $H/dsc.py $(printf '%x' $((a-s))); fi
done
