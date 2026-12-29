#!/bin/sh
# guide-check.sh - The programs of a guide build and print what the guide says.
#
#   guide-check.sh GUIDE.md INCLUDE_DIR LIBUAM.a CC...
#
# A ```c block whose first line is "/* NAME - ..." is the file NAME; every NAME.c is built
# against the library, with no warning, and run; a ``` block that begins "$ ./NAME" holds its
# whole output. Both are wanted of every program.
set -u
guide=$1
inc=$2
lib=$3
shift 3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
awk -v dir="$tmp" '
    /^```/ && !open { open = 1; lang = $0; first = 1; next }
    /^```/ { open = 0; if (out) close(out); out = ""; next }
    open && first {
        first = 0
        if (lang == "```c" && $1 == "/*" && $3 == "-") out = dir "/" $2
        else if (lang == "```" && /^\$ \.\/[a-z0-9]+$/) { out = dir "/" substr($2, 3) ".want"; printf "" >out; next }
    }
    open && out { print >out }' "$guide"
bad=0
n=0
for c in "$tmp"/*.c; do
    [ -f "$c" ] || break
    x=${c%.c}
    name=${x##*/}
    n=$((n + 1))
    if ! "$@" -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wshadow -Werror -I"$inc" "$c" "$lib" \
            -lm -lpthread -o "$x" 2>"$x.err"; then
        echo "FAIL: $name does not build"
        head -20 "$x.err"
        bad=1
    elif ! "$x" >"$x.out" 2>&1; then
        echo "FAIL: $name: exit status"
        cat "$x.out"
        bad=1
    elif ! diff "$x.want" "$x.out"; then
        echo "FAIL: $name prints something else"
        bad=1
    else
        echo "ok: $name"
    fi
done
[ $n -gt 0 ] || { echo "FAIL: no program in $guide"; bad=1; }
exit $bad
