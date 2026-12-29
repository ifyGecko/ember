#!/bin/sh
# record-link.sh - uam-run --record and --replay where messages arrive on a link port or a host
# network port (uam/record.h, REDESIGN 23.8), with tests/firmware/linktest.c: two guests
# passing a counted message back and forth through net0.
#
#   record-link.sh UAM_TEST_RUN LINKTEST.ELF UAM_LINK_HUB
#
#   world  a board of two machines on a bus of the world's own (two thread groups), the console
#          of one fed from a file on stdin: the console's bytes are recorded and the bus's frames are
#          not (each machine sends them again); replayed on the turn runner and, five times,
#          with --threads, interpreter and JIT: the recording's digests each time. --record
#          with --threads is refused (decision 9)
#   hub    a port on a hub of another process, whose messages are the log's: net0 (a guest that
#          sleeps, one that polls), the console and the device's own port msg0, on a hub that
#          keeps no time, loose and exact time; run to the guest's end, and cut by --max-time at
#          several ticks (messages under way at some, none at others). Replayed with the port on
#          none and no hub, interpreter and JIT: the recording's exit status, digest and console
#   lost   the hub killed in the middle: exit 132 in the recording and in its replay
#   snap   a replay cut short and saved, and replayed on from its snapshot
#   other  a replay of a world whose node is not the log's is refused; a node on no hub records
#          and replays; a hub named for a replay is not contacted
#   udp    net0 on a host socket (--nic net0=udp:...): recorded, replayed with the port on null
#          (where the host has /proc/net/udp, to see when the peer listens)
set -u
run=$1
elf=$2
hub=$3
tmp=$(mktemp -d)
pids=
trap 'for p in $pids; do kill "$p" 2>/dev/null; done; rm -rf "$tmp"' EXIT
bad=0
ok() { echo "ok: $1"; }
fail() { echo "FAIL: $1"; bad=1; }
digests() { grep 'state digest [0-9a-f]*$' "$tmp/$1.err"; }
# go NAME ARGS...: a run; its console in $tmp/NAME.out, stderr in $tmp/NAME.err, status in $rc
go() {
    name=$1
    shift
    timeout 60 "$run" "$@" --state-digest "$elf" >"$tmp/$name.out" 2>"$tmp/$name.err"
    rc=$?
}
# agrees NAME REF WHAT: run NAME, a replay, ended as REF did with its digests and console
agrees() {
    if [ "$rc" = "$2" ] && grep -q "every machine's state digest agrees" "$tmp/$1.err" \
        && [ "$(digests "$1")" = "$(digests "$3")" ] && cmp -s "$tmp/$1.out" "$tmp/$3.out"; then
        ok "$4"
    else
        fail "$4: exit $rc (want $2), stderr:"
        sed 's/^/    /' "$tmp/$1.err" | head -8
    fi
}
entries() { sed -n 's/^uam-run: recorded \([0-9]*\) entries.*/\1/p' "$tmp/$1.err"; }

# ---- world -------------------------------------------------------------------------------
# (no image on the command line: the board's machines have their own)
w() {
    name=$1
    shift
    timeout 60 "$run" -b pair-test -o join=none --image "a=$elf" --image "b=$elf" \
        -o a/net0.bus=wire -o a/net0.latency=50us -o b/net0.bus=wire -o b/net0.latency=50us \
        -o a/net0.mac=02:00:00:64:00:01 -o b/net0.mac=02:00:00:64:00:02 \
        --console a/null --console b/stdio --max-time 3ms --state-digest "$@" \
        >"$tmp/$name.out" 2>"$tmp/$name.err"
    rc=$?
}
printf 'abc' >"$tmp/abc"
w rec --record "$tmp/w.log" <"$tmp/abc"
if [ "$rc" = 124 ] && [ "$(entries rec)" = 1 ]; then
    ok "world: recorded, the console's entry alone"
else
    fail "world: recording: exit $rc, $(entries rec) entries, stderr:"
    sed 's/^/    /' "$tmp/rec.err" | head -8
fi
for j in "" --jit; do
    # shellcheck disable=SC2086
    w "rep$j" --replay "$tmp/w.log" $j </dev/null
    agrees "rep$j" 124 rec "world: replayed on the turn runner${j:+ ($j)}"
    for k in 1 2 3 4 5; do
        # shellcheck disable=SC2086
        w "thr$j$k" --replay "$tmp/w.log" --threads=2 $j </dev/null
        agrees "thr$j$k" 124 rec "world: replayed on threads${j:+ ($j)}, run $k"
    done
done
w no --record "$tmp/no.log" --threads <"$tmp/abc"
if [ "$rc" = 2 ] && grep -q "recording on threads is refused" "$tmp/no.err"; then
    ok "world: --record --threads refused"
else
    fail "world: --record --threads: exit $rc: $(cat "$tmp/no.err")"
fi

# ---- hub ---------------------------------------------------------------------------------
# start_hub NAME ARGS...: a hub at $tmp/NAME, listening; its pid in $hubpid
start_hub() {
    n=$1
    shift
    rm -f "$tmp/$n"
    "$hub" "unix:$tmp/$n" "$@" >"$tmp/$n.hub" 2>&1 &
    hubpid=$!
    pids="$pids $hubpid"
    i=0
    while [ ! -S "$tmp/$n" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
}
# drop_hub: the hub and the peer are gone (a hub removes its socket as it goes: the next one's)
drop_hub() {
    kill "$hubpid" "$peer" 2>/dev/null
    wait "$hubpid" "$peer" 2>/dev/null
}
# on KIND HUB LAST: the arguments of a machine whose port of KIND is on HUB; LAST: 01 or 02
on() {
    case $1 in
    sleep) echo "--link net0=$2,bus=wire,latency=50us --nic net0=link:net0 -o net0.mac=02:00:00:14:00:$3" ;;
    poll)  echo "--link net0=$2,bus=wire,latency=50us --nic net0=link:net0 -o net0.mac=02:00:00:14:02:$3" ;;
    com)   echo "--link com=$2,bus=wire,latency=50us --console link:com --nic net0=null -o net0.mac=02:00:00:14:01:$3" ;;
    msg0)  echo "--link msg0=$2,bus=words,latency=20us --nic net0=null -o net0.mac=02:00:00:14:08:$3" ;;
    esac
}
# record NAME KIND ARGS...: two machines on hub $tmp/h, the second recorded with ARGS
record() {
    name=$1
    kind=$2
    shift 2
    # shellcheck disable=SC2046
    timeout 60 "$run" -b rv32-test $(on "$kind" "unix:$tmp/h" 02) --link-name p "$elf" \
        </dev/null >"$tmp/peer.out" 2>"$tmp/peer.err" &
    peer=$!
    pids="$pids $peer"
    # shellcheck disable=SC2046
    go "$name" -b rv32-test $(on "$kind" "unix:$tmp/h" 01) --link-name q \
        --record "$tmp/$name.log" "$@" </dev/null
    want=$rc
}
# replay NAME KIND WHAT: its replays, with no hub
replay() {
    for j in "" --jit; do
        # shellcheck disable=SC2046,SC2086
        go "$1-r$j" -b rv32-test $(on "$2" none 01) --link-name q --replay "$tmp/$1.log" $j \
            </dev/null
        agrees "$1-r$j" "$want" "$1" "$3${j:+ ($j)}"
    done
}
for sync in free loose exact; do
    for kind in sleep poll com msg0; do
        k=$sync-$kind
        start_hub h --sync $sync --nodes 2
        record "$k" $kind
        if [ "$rc" = 0 ] && [ "$(entries "$k")" -ge 10 ]; then
            ok "hub: $sync, $kind: recorded, $(entries "$k") entries"
        else
            fail "hub: $sync, $kind: recording: exit $rc, stderr:"
            sed 's/^/    /' "$tmp/$k.err" | head -8
        fi
        replay "$k" $kind "hub: $sync, $kind: replayed without a hub"
        drop_hub
        for t in 137us 263us 811us 1503us; do
            start_hub h --sync $sync --nodes 2
            record "$k-$t" $kind --max-time $t
            # (or the guest is through by then)
            [ "$rc" = 124 ] || [ "$rc" = 0 ] \
                || fail "hub: $sync, $kind, stopped at $t: exit $rc"
            replay "$k-$t" $kind "hub: $sync, $kind: stopped at $t, $(entries "$k-$t") entries, replayed"
            drop_hub
        done
    done
done

# ---- lost --------------------------------------------------------------------------------
# Nobody else on the hub: the polling guest runs on, the hub is killed under it.
for sync in free loose exact; do
    start_hub h --sync $sync --keep
    (sleep 0.5; kill -9 "$hubpid") &
    k=lost-$sync
    # shellcheck disable=SC2046
    go $k -b rv32-test $(on poll "unix:$tmp/h" 01) --link-name q --record "$tmp/$k.log" </dev/null
    want=$rc
    if [ "$rc" = 132 ] && [ "$(entries $k)" = 1 ]; then
        ok "lost: $sync: recorded, exit 132"
    else
        fail "lost: $sync: recording: exit $rc, $(entries $k) entries, stderr:"
        sed 's/^/    /' "$tmp/$k.err" | head -8
    fi
    replay $k poll "lost: $sync: replayed to its loss"
done

# ---- snap --------------------------------------------------------------------------------
# shellcheck disable=SC2046
go cut -b rv32-test $(on poll none 01) --link-name q --replay "$tmp/exact-poll.log" --max-time 263us \
    --save-snapshot "$tmp/cut.snap" </dev/null
[ "$rc" = 124 ] && grep -q "stopped short" "$tmp/cut.err" || fail "snap: a replay cut short: exit $rc"
# shellcheck disable=SC2046
timeout 60 "$run" -b rv32-test $(on poll none 01) --link-name q --replay "$tmp/exact-poll.log" \
    --load-snapshot "$tmp/cut.snap" --state-digest "$elf" </dev/null >/dev/null 2>"$tmp/on.err"
rc=$?
if [ "$rc" = 0 ] && grep -q "every machine's state digest agrees" "$tmp/on.err" \
    && [ "$(digests on)" = "$(digests exact-poll)" ]; then
    ok "snap: replayed on from a snapshot of the replay"
else
    fail "snap: replayed on: exit $rc: $(head -3 "$tmp/on.err")"
fi

# ---- other -------------------------------------------------------------------------------
# no_rep NAME WHY WHAT ARGS...: --replay of the exact hub's log with ARGS refused with WHY
no_rep() {
    name=$1
    why=$2
    what=$3
    shift 3
    go "$name" -b rv32-test "$@" --link-name q --replay "$tmp/exact-poll.log" </dev/null
    if [ "$rc" = 2 ] && grep -q "refused: .*$why" "$tmp/$name.err" && [ ! -s "$tmp/$name.out" ]; then
        ok "other: $what refused"
    else
        fail "other: $what: exit $rc, stderr:"
        sed 's/^/    /' "$tmp/$name.err" | head -8
    fi
}
mac="-o net0.mac=02:00:00:14:02:01"
# shellcheck disable=SC2086
no_rep lat "port net0 has latency 50 us in the log, 20 us in the world" "another latency" \
    --link net0=none,bus=wire,latency=20us --nic net0=link:net0 $mac
# shellcheck disable=SC2086
no_rep bus "port net0 is on the bus wire in the log, line in the world" "another bus" \
    --link net0=none,bus=line,latency=50us --nic net0=link:net0 $mac
# shellcheck disable=SC2086
no_rep gone "the log's link node q is no node of machine" "a world without the node" --nic net0=null $mac
# shellcheck disable=SC2046
go away -b rv32-test $(on poll "unix:$tmp/nobody" 01) --link-name q --replay "$tmp/exact-poll.log" </dev/null
agrees away 0 exact-poll "other: a hub named for a replay is not contacted"
# The console's guest never touches msg0: a run with the port on no hub is recorded as any.
none() { echo "$(on msg0 none 01) -o net0.mac=02:00:00:14:00:01 --console stdio"; }
# shellcheck disable=SC2046
go mrec -b rv32-test $(none) --max-ticks 50000 --record "$tmp/m.log" </dev/null
mrc=$rc
# shellcheck disable=SC2046
go mrep -b rv32-test $(none) --max-ticks 50000 --replay "$tmp/m.log" </dev/null
agrees mrep "$mrc" mrec "other: a node on no hub: recorded and replayed"

# ---- udp ---------------------------------------------------------------------------------
if [ -r /proc/net/udp ]; then
    up=0
    for try in 1 2 3 4 5; do
        p1=$((20000 + ($$ * 7 + try * 997) % 40000))
        p2=$((p1 + 1))
        timeout 60 "$run" -b rv32-test --nic "net0=udp:$p1:127.0.0.1:$p2" \
            -o net0.mac=02:00:00:14:04:02 "$elf" </dev/null >"$tmp/peer.out" 2>"$tmp/peer.err" &
        peer=$!
        pids="$pids $peer"
        i=0
        while kill -0 "$peer" 2>/dev/null && [ $i -lt 50 ]; do
            grep -qi ":$(printf %04X "$p1") " /proc/net/udp && up=1 && break
            sleep 0.1
            i=$((i + 1))
        done
        [ $up = 1 ] && break   # (else the port was taken: another)
    done
    go urec -b rv32-test --nic "net0=udp:$p2:127.0.0.1:$p1" -o net0.mac=02:00:00:14:04:01 \
        --record "$tmp/u.log" </dev/null
    if [ "$rc" = 0 ] && [ "$(entries urec)" = 10 ] && grep -q "PASS rounds=20" "$tmp/urec.out"; then
        ok "udp: recorded, the ten frames that came"
    else
        fail "udp: recording: exit $rc, stderr:"
        sed 's/^/    /' "$tmp/urec.err" | head -8
    fi
    go urep -b rv32-test --nic net0=null -o net0.mac=02:00:00:14:04:01 --replay "$tmp/u.log" \
        </dev/null
    agrees urep 0 urec "udp: replayed without the socket"
fi
exit $bad
