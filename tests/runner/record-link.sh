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
#   hub    net0 on a --link port of a hub in another process that keeps no time (its messages
#          arrive as the host delivers them): the frames are recorded; replayed with such a
#          hub and nobody else on it. Without a hub the replay is refused: the port's state is
#          another
#   com    the console on such a port: its bytes recorded and replayed
#   refused  what no log can give back (record.h, "Refused"), refused as the recording begins, no
#          log made and nothing run: a stream on a hub that keeps exact or loose time, a
#          device's own port (msg0) on any hub, a port nothing takes; a replay with such a
#          port. A port on no hub records and replays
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
# start_hub NAME ARGS...: a hub (--sync free, unless ARGS say) at $tmp/NAME, listening
start_hub() {
    n=$1
    shift
    "$hub" "unix:$tmp/$n" --sync free "$@" >"$tmp/$n.hub" 2>&1 &
    pids="$pids $!"
    i=0
    while [ ! -S "$tmp/$n" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
}
port() { echo "--link net0=$1,bus=wire,latency=50us --nic net0=link:net0"; }
start_hub h1 --nodes 2
# shellcheck disable=SC2046
timeout 60 "$run" -b rv32-test $(port "unix:$tmp/h1") -o net0.mac=02:00:00:14:00:02 --link-name p \
    "$elf" </dev/null >"$tmp/peer.out" 2>"$tmp/peer.err" &
pids="$pids $!"
# shellcheck disable=SC2046
go hrec -b rv32-test $(port "unix:$tmp/h1") -o net0.mac=02:00:00:14:00:01 --link-name q \
    --record "$tmp/h.log" </dev/null
if [ "$rc" = 0 ] && [ "$(entries hrec)" = 10 ] && grep -q "PASS rounds=20" "$tmp/hrec.out"; then
    ok "hub: recorded, the ten frames that came"
else
    fail "hub: recording: exit $rc, stderr:"
    sed 's/^/    /' "$tmp/hrec.err" | head -8
fi
start_hub h2 --keep
# shellcheck disable=SC2046
go hrep -b rv32-test $(port "unix:$tmp/h2") -o net0.mac=02:00:00:14:00:01 --link-name q \
    --replay "$tmp/h.log" </dev/null
agrees hrep 0 hrec "hub: replayed, nobody else on the hub"
# shellcheck disable=SC2046
go hnone -b rv32-test $(port none) -o net0.mac=02:00:00:14:00:01 --link-name q \
    --replay "$tmp/h.log" </dev/null
if [ "$rc" = 2 ] && grep -q "the world's state differs from the log's start" "$tmp/hnone.err"; then
    ok "hub: a replay without a hub refused"
else
    fail "hub: a replay without a hub: exit $rc: $(head -3 "$tmp/hnone.err")"
fi

# ---- com ---------------------------------------------------------------------------------
com() { echo "--link com=$1,bus=wire,latency=50us --console link:com --nic net0=null"; }
start_hub h3 --nodes 2
# shellcheck disable=SC2046
timeout 60 "$run" -b rv32-test $(com "unix:$tmp/h3") -o net0.mac=02:00:00:14:01:02 --link-name p \
    "$elf" </dev/null >"$tmp/peer.out" 2>"$tmp/peer.err" &
pids="$pids $!"
# shellcheck disable=SC2046
go crec -b rv32-test $(com "unix:$tmp/h3") -o net0.mac=02:00:00:14:01:01 --link-name q \
    --record "$tmp/c.log" </dev/null
if [ "$rc" = 0 ] && [ "$(entries crec)" -ge 1 ]; then
    ok "com: recorded, the console's bytes that came"
else
    fail "com: recording: exit $rc, stderr:"
    sed 's/^/    /' "$tmp/crec.err" | head -8
fi
# shellcheck disable=SC2046
go crep -b rv32-test $(com "unix:$tmp/h2") -o net0.mac=02:00:00:14:01:01 --link-name q \
    --replay "$tmp/c.log" </dev/null
agrees crep 0 crec "com: replayed, nobody else on the hub"

# ---- refused -----------------------------------------------------------------------------
timed="a hub that keeps time cannot be replayed from a recording yet"
untaken="what a hub sends to a port no recorded stream takes cannot be replayed from a recording yet"
# no_rec NAME PORT WHY WHAT ARGS...: --record with ARGS refused, one line naming PORT and WHY
no_rec() {
    name=$1
    line="link port $2: $3"
    what=$4
    shift 4
    rm -f "$tmp/$name.log"
    go "$name" -b rv32-test "$@" --max-ticks 100000 --record "$tmp/$name.log" </dev/null
    if [ "$rc" = 2 ] && [ "$(grep -c "link port [a-z0-9]*: " "$tmp/$name.err")" = 1 ] \
        && grep -q "$line\$" "$tmp/$name.err" && [ ! -e "$tmp/$name.log" ] \
        && [ ! -s "$tmp/$name.out" ] && ! grep -q "instructions" "$tmp/$name.err"; then
        ok "refused: $what"
    else
        fail "refused: $what: exit $rc, stderr:"
        sed 's/^/    /' "$tmp/$name.err" | head -8
    fi
}
# no_rep NAME PORT WHY LOG WHAT ARGS...: --replay LOG with ARGS refused the same way
no_rep() {
    name=$1
    line="link port $2: $3"
    log=$4
    what=$5
    shift 5
    go "$name" -b rv32-test "$@" --replay "$tmp/$log" </dev/null
    if [ "$rc" = 2 ] && grep -q "refused: $line\$" "$tmp/$name.err" && [ ! -s "$tmp/$name.out" ]; then
        ok "refused: $what"
    else
        fail "refused: $what: exit $rc, stderr:"
        sed 's/^/    /' "$tmp/$name.err" | head -8
    fi
}
msg() { echo "--link msg0=$1,bus=words,latency=20us --nic net0=null -o net0.mac=02:00:00:14:$2:01"; }
nic="-o net0.mac=02:00:00:14:00:01"
start_hub hx --keep --sync exact
start_hub hl --keep --sync loose=1ms
for h in hx hl; do
    # shellcheck disable=SC2046,SC2086
    no_rec "n$h" net0 "$timed" "net0 on a hub that keeps time ($h)" $(port "unix:$tmp/$h") $nic
    # shellcheck disable=SC2046,SC2086
    no_rec "c$h" com "$timed" "the console on a hub that keeps time ($h)" $(com "unix:$tmp/$h") $nic
    # shellcheck disable=SC2046
    no_rec "m$h" msg0 "$timed" "msg0 on a hub that keeps time ($h)" $(msg "unix:$tmp/$h" 08)
done
# shellcheck disable=SC2046
no_rec mfree msg0 "$untaken" "a device's own port on a hub that keeps no time" $(msg "unix:$tmp/h2" 08)
# shellcheck disable=SC2046,SC2086
no_rec idle spare "$untaken" "a port nothing takes" --link "spare=unix:$tmp/h2,bus=s" --nic net0=null $nic
# shellcheck disable=SC2046
no_rep rtimed net0 "$timed" h.log "a replay with net0 on a hub that keeps time" \
    $(port "unix:$tmp/hx") -o net0.mac=02:00:00:14:00:01 --link-name q
# The console's guest never touches msg0: a run with the port on no hub is recorded as any.
none() { echo "$(msg none 00) --console stdio"; }
# shellcheck disable=SC2046
go mrec -b rv32-test $(none) --max-ticks 50000 --record "$tmp/m.log" </dev/null
mrc=$rc
# shellcheck disable=SC2046
go mrep -b rv32-test $(none) --max-ticks 50000 --replay "$tmp/m.log" </dev/null
agrees mrep "$mrc" mrec "msg0 on no hub: recorded and replayed"
# shellcheck disable=SC2046
no_rep rmsg msg0 "$untaken" m.log "a replay with msg0 on a hub" $(msg "unix:$tmp/h2" 00) --console stdio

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
