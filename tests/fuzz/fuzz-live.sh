#!/bin/sh
# fuzz-live.sh UAM_TEST_RUN FUZZTARGET.ELF - a fuzz run of one machine takes no live input,
# as a fuzz run of a board of several does not: a console that the host feeds as the run
# goes (stdio, pty) and a --nic to a host socket are refused (exit 2, the stream named);
# scripted input (string:, file:PATH,in=) and output-only consoles (null, stdout) are taken;
# the default console of a fuzz run is output only, so bytes on stdin change no verdict;
# --fuzz-snapshot refuses live input too (and saves no snapshot).
set -u
run=$1
fw=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
bad=0
ok() { echo "ok: $1"; }
fail() { echo "FAIL: $1"; bad=1; }

mkdir "$tmp/in"
printf 'hello' >"$tmp/in/1-ok"
printf 'FUZ!' >"$tmp/in/2-store"
printf 'abc' >"$tmp/cin"
fz="-b rv32-test --fuzz-begin fuzz_iteration --fuzz-crash-pc fuzz_panic --fuzz-input uart0"

# fuzz WHAT EXPECT_RC [OPTIONS...]: replay the inputs; stdin from $tmp/stdin
fuzz() {
    what=$1
    want=$2
    shift 2
    # shellcheck disable=SC2086
    "$run" $fz "$@" --fuzz-replay "$tmp/in" "$fw" <"$tmp/stdin" >"$tmp/out" 2>"$tmp/err"
    rc=$?
    if [ "$rc" = "$want" ]; then
        ok "$what (exit $rc)"
    else
        fail "$what: exit $rc, want $want"
        sed 's/^/    /' "$tmp/err" | head -5
    fi
}

: >"$tmp/stdin"
fuzz "the default console" 20
grep '^replay: ' "$tmp/out" >"$tmp/plain"
fuzz "--console null" 20 --console null
grep '^replay: ' "$tmp/out" | cmp -s - "$tmp/plain" && ok "null: the same verdicts" ||
    fail "null: other verdicts"
fuzz "--console stdout" 20 --console stdout
printf 'abc' >"$tmp/stdin"    # as string:abc, which changes the verdicts (below)
fuzz "the default console, bytes on stdin" 20
grep '^replay: ' "$tmp/out" | cmp -s - "$tmp/plain" && ok "stdin: not read, the same verdicts" ||
    fail "stdin: other verdicts"
: >"$tmp/stdin"
# scripted bytes before each input change the run (no crash here: exit 0), and are taken
fuzz "--console string:" 0 --console string:abc
fuzz "--console file:PATH,in=" 0 --console "file:$tmp/cout,in=$tmp/cin"

for spec in stdio pty; do
    fuzz "--console $spec refused" 2 --console $spec
    grep -q "fit: /console (chardev-$spec) and fuzzing: is live" "$tmp/err" &&
        grep -q "fuzzing: live input is refused" "$tmp/err" && ok "$spec: the stream named" ||
        { fail "$spec: no refusal line"; sed 's/^/    /' "$tmp/err" | head -3; }
done
fuzz "--nic to a host socket refused" 2 --console null --nic net0=udp:0:127.0.0.1:9
grep -q "fit: /net0 (netdev-udp) and fuzzing: is live" "$tmp/err" && ok "nic: the stream named" ||
    { fail "nic: no refusal line"; sed 's/^/    /' "$tmp/err" | head -3; }
fuzz "--nic null taken" 20 --console null --nic net0=null

fuzz "--fuzz-snapshot with --console stdio refused" 2 --console stdio \
    --fuzz-snapshot "$tmp/begin.snap"
[ -e "$tmp/begin.snap" ] && fail "fuzz-snapshot: a snapshot was saved" ||
    ok "fuzz-snapshot: no snapshot saved"
fuzz "--fuzz-snapshot with the default console" 20 --fuzz-snapshot "$tmp/begin.snap"
[ -e "$tmp/begin.snap" ] && ok "fuzz-snapshot: saved" || fail "fuzz-snapshot: not saved"

exit $bad
