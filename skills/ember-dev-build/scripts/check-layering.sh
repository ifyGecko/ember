#!/usr/bin/env bash
# check-layering.sh - enforce ember's dependency rules (docs/architecture.md section 3) on
# the project's emulation/ sources. Run by rebuild.sh; runnable standalone.
#
#   board files   *_board.[ch], *_hle.[ch], *_heap.[ch], main.c   may include any public
#                 ember header except uam/host.h (the runner owns the host side)
#   device files  everything else                    may include only the device-side
#                 interfaces: common.h access.h device.h regs.h signal.h wire.h port.h clock.h
#                 backend.h chardev.h netdev.h link.h video.h audio.h input.h blockdev.h
#                 media.h i2c.h spi.h slot.h dma_map.h state.h space.h, machine.h (its create
#                 function places it in its machine with uam_device_new or uam_reg_device_new
#                 and takes the machine's clock), stock device headers (uam/dev/*.h), an ISA's port types
#                 (uam/isa/*_port.h), and other device headers of this project - never an
#                 ISA, a hart, the CPU, the executor, the IR, the loader, the host, or a
#                 board header.
#
# A device that needs something else from the machine (stop the run, reset the chip) gets
# it as a port end the board joins, a uam_signal or a number from the board instead.
#
# Usage: check-layering.sh [--proj DIR]
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/_common.sh"
P=""
while [[ $# -gt 0 ]]; do
    case "$1" in --proj) P="$2"; shift 2;; -h|--help) sed -n '2,19p' "$0"; exit 0;; *) _die "unknown argument: $1";; esac
done
PROJ="$(resolve_proj "$P")"
ALLOWED='^uam/(common|access|device|regs|signal|wire|port|clock|backend|chardev|netdev|link|video|audio|input|dma_map|blockdev|media|i2c|spi|slot|state|space|machine)\.h$|^uam/dev/[A-Za-z0-9_]+\.h$|^uam/isa/[A-Za-z0-9]+_port\.h$'
bad=0
shopt -s nullglob
for f in "$PROJ"/emulation/*.[ch]; do
    base="$(basename "$f")"
    while IFS= read -r inc; do
        case "$base" in
            *_board.[ch]|*_hle.[ch]|*_heap.[ch]|main.c)
                [[ "$inc" == "uam/host.h" ]] && { echo "layering: $base includes $inc (host side belongs to the runner)"; bad=1; }
                ;;
            *)
                if [[ "$inc" == uam/* ]]; then
                    [[ "$inc" =~ $ALLOWED ]] || { echo "layering: device file $base includes \"$inc\""; bad=1; }
                elif [[ "$inc" == *_board.h || "$inc" == *_hle.h || "$inc" == *_heap.h ]]; then
                    echo "layering: device file $base includes board header \"$inc\""; bad=1
                fi
                ;;
        esac
    done < <(sed -n 's/^[[:space:]]*#[[:space:]]*include[[:space:]]*"\([^"]*\)".*/\1/p' "$f")
done
[[ "$bad" -eq 0 ]] || _die "fix the includes above (see references/organization.md, rule 3)"
