#!/bin/sh
# restore-repeat.sh RUN IMAGE BEGIN ARG... - every fuzz iteration starts from the begin
# snapshot as the first did. The iterations begin at BEGIN (sym:NAME, the ELF symbol; or
# lst:LISTING:TEXT, the address of the first line of a NASM listing whose source holds TEXT; or
# at:ADDRESS, in hex, for an image without symbols)
# and run to the guest's own end (its test finisher). Four inputs (different bytes, which the
# guest never reads) are replayed on the interpreter and on the JIT (RUN ARG... --fuzz-begin
# BEGIN --fuzz-replay DIR IMAGE): each must give the first input's verdict, instruction count
# and coverage, and the first must be ok. An iteration that changes state the snapshot does
# not hold (a register page the board moves when the guest turns x2APIC mode on) and a
# restore that does not put it back give every input after the first another ending.
set -eu

run=$1
img=$2
spec=$3
shift 3
case $spec in
sym:*)
    v=$(sh "$(dirname "$0")/elf-sym.sh" "$img" "${spec#sym:}")
    v=${v#0x}
    ;;
lst:*)
    rest=${spec#lst:}
    v=$(awk -v t="${rest#*:}" 'index($0, t) && $2 ~ /^[0-9A-F]+$/ { print $2; exit }' "${rest%%:*}")
    ;;
at:0x*) v=${spec#at:0x} ;;
*) v= ;;
esac
[ -n "$v" ] || { echo "restore-repeat: no begin address for $spec" >&2; exit 1; }
begin=$(printf '0x%x' $((0x$v)))
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/in"
for i in 1 2 3 4; do
    printf 'in%s' "$i" > "$tmp/in/$i"
done
fail=0
for backend in "" --jit; do
    rc=0
    # shellcheck disable=SC2086
    "$run" "$@" $backend --fuzz-begin "$begin" --fuzz-replay "$tmp/in" "$img" >"$tmp/out" 2>"$tmp/err" || rc=$?
    grep '^replay: ' "$tmp/out" | sed 's/^replay: [^:]*: //' >"$tmp/lines" || true
    n=$(wc -l <"$tmp/lines")
    first=$(head -n 1 "$tmp/lines")
    if [ "$rc" -ne 0 ] || [ "$n" -ne 4 ]; then
        echo "restore-repeat: ${backend:-interpreter}: exit $rc, $n replay lines" >&2
        cat "$tmp/lines" "$tmp/err" >&2
        fail=1
        continue
    fi
    case $first in
    ok\ *) ;;
    *) echo "restore-repeat: ${backend:-interpreter}: the first input is not ok: $first" >&2; fail=1 ;;
    esac
    if [ "$(sort -u "$tmp/lines" | wc -l)" -ne 1 ]; then
        echo "restore-repeat: ${backend:-interpreter}: the inputs end differently:" >&2
        cat "$tmp/lines" >&2
        fail=1
    fi
    echo "restore-repeat: ${backend:-interpreter}: 4 x $first"
done
exit $fail
