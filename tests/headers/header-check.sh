#!/bin/sh
# header-check.sh MODE SRCROOT CC...: what code outside the core can see of ember.
#   headers   every installed header (include/uam, uam/dev, uam/isa) compiles on its own
#             with include/ alone and ember's strict flags, and so does a board-side
#             program that works through handles (tests/headers/board_side.c)
#   layout    that program, naming the machine's bus as a field (-DNAME_THE_BUS): exits 1
#             when the compiler refuses it because the machine's type is incomplete (the
#             test expects that failure), 0 when it compiles or fails for another reason
mode=$1; root=$2; shift 2
flags="-std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes -Wmissing-prototypes"
case $mode in
headers)
    bad=0
    for h in "$root"/include/uam/*.h "$root"/include/uam/dev/*.h "$root"/include/uam/isa/*.h; do
        rel=${h#"$root"/include/}
        if ! out=$(printf '#include "%s"\n' "$rel" | "$@" $flags -I"$root/include" -fsyntax-only -x c - 2>&1); then
            echo "header-check: $rel does not compile on its own:" >&2
            echo "$out" | head -10 >&2
            bad=1
        fi
    done
    if ! out=$("$@" $flags -I"$root/include" -fsyntax-only "$root/tests/headers/board_side.c" 2>&1); then
        echo "header-check: board_side.c does not compile with include/ alone:" >&2
        echo "$out" | head -10 >&2
        bad=1
    fi
    [ "$bad" = 0 ] && echo "header-check: every installed header compiles on its own"
    exit $bad ;;
layout)
    if out=$("$@" $flags -I"$root/include" -DNAME_THE_BUS -fsyntax-only \
             "$root/tests/headers/board_side.c" 2>&1); then
        echo "header-check: a board-side program can name m->bus" >&2
        exit 0
    fi
    if echo "$out" | grep -q "incomplete"; then
        echo "header-check: m->bus is refused outside the core (expected):"
        echo "$out" | grep "incomplete" | head -3
        exit 1
    fi
    echo "header-check: board_side.c failed for another reason:" >&2
    echo "$out" | head -10 >&2
    exit 0 ;;
*)
    echo "usage: header-check.sh headers|layout SRCROOT CC..." >&2
    exit 2 ;;
esac
