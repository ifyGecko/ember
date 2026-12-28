#!/bin/sh
# elf-sym.sh ELF NAME - the pc at which the function NAME of ELF runs, as the runner prints
# pcs (0x and no leading zeros): the symbol's value, with the ISA mode bit of MIPS16e and
# microMIPS code, and of a 64-bit PowerPC function its local entry point, which every call
# reaches (uam/loader.h, uam_elf_symbol). Status 1 without such a symbol.
set -eu
v=$("${READELF:-readelf}" -sW "$1" | awk -v n="$2" '$NF == n {
        at = 0   # readelf adds a column for each of these
        if ($0 ~ /\[(MIPS16|MICROMIPS)\]/) at = 1
        if (match($0, /<localentry>: [0-9]+/)) at = substr($0, RSTART + 14, RLENGTH - 14)
        print $2, at; exit }')
[ -n "$v" ] || { echo "elf-sym: no symbol $2 in $1" >&2; exit 1; }
printf '0x%x\n' $(( 0x${v% *} + ${v#* } ))
