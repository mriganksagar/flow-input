#!/usr/bin/env bash
# End-to-end test in a private headless Mango, with a simulated tablet.
# Never touches the real session or a real device.
# usage: tests/run.sh FLOW_INPUT DRIVER [EDGE]
set -u
bin=$(realpath "$1") driver=$(realpath "$2") edge=${3:-right}
here=$(dirname "$(realpath "$0")")
T=$(mktemp -d "${TMPDIR:-/tmp}/fi.XXXXXX")
export XDG_RUNTIME_DIR=$T HOME=$T XDG_CONFIG_HOME=$T/cfg FAKE_TABLET_LOG=$T/log
unset WAYLAND_DISPLAY DISPLAY MANGO_INSTANCE_SIGNATURE
chmod 700 "$T"; mkdir "$T/bin"; cp "$here/fake-adb" "$T/bin/adb"; chmod +x "$T/bin/adb"
export PATH=$T/bin:$PATH
: >"$T/log"; : >"$T/mango.conf"
WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1 \
	mango -c "$T/mango.conf" >"$T/mango.log" 2>&1 & mpid=$!
fpid=
cleanup() { kill $fpid ${dpid:-} $mpid 2>/dev/null; wait 2>/dev/null; }
trap cleanup EXIT
for _ in $(seq 50); do s=$(ls "$T" | grep -E '^wayland-[0-9]+$'); [ -n "$s" ] && break; sleep .1; done
[ -n "${s:-}" ] || { echo "FAIL: mango did not start"; tail "$T/mango.log"; exit 1; }
export WAYLAND_DISPLAY=$s
sig=$(ls "$T"/*.sock | head -1)
mode() { MANGO_INSTANCE_SIGNATURE=$sig mmsg get keymode 2>&1; }
MANGO_INSTANCE_SIGNATURE=$sig "$bin" --verbose --natural-scroll "${NATURAL:-no}" --edge "$edge" 2>"$T/out" & fpid=$!
sleep 1.2

case $edge in
right) ox=1 oy=0;; left) ox=-1 oy=0;; top) ox=0 oy=-1;; bottom) ox=0 oy=1;; esac
go() { # go N STEP: N steps outward (negative = back)
	for _ in $(seq "$1"); do echo "m $(($2 * ox)) $(($2 * oy))"; done; }
mkfifo "$T/in" "$T/ack"
"$driver" <"$T/in" >"$T/ack" 2>/dev/null & dpid=$!
exec 8>"$T/in" 9<"$T/ack"
drive() { cat >&8; echo p >&8; read -r -t 15 _ <&9; }
echo "w 100" | drive
fails=0
check() { if eval "$2"; then echo "ok   $edge: $1"; else echo "FAIL $edge: $1"; fails=$((fails + 1)); fi; }
near_edge() { # monitor is 1280x720; the pointer must be within 40 px of the edge
	python3 - "$edge" "$pos" <<'P'
import re, sys
x, y = [float(v) for v in re.findall(r'"[xy]":\s*(-?[\d.]+)', sys.argv[2])[:2]]
W, H = 1280, 720
d = {"right": W - x, "left": x, "top": y, "bottom": H - y}[sys.argv[1]]
sys.exit(not 0 <= d < 40)
P
}
pad_ok() {
	python3 - "$T/log" "${NATURAL:-no}" <<'P'
import json, sys
ys, lifted, up = [], 0, sys.argv[2] == "yes"
for l in open(sys.argv[1]):
    if not l.startswith("pad "): continue
    m = json.loads(l[4:])
    if m["command"] != "inject": continue
    e = m["events"]; t = list(zip(e[::3], e[1::3], e[2::3]))
    ys += [v for ty, c, v in t if (ty, c) == (3, 54)][:1]
    lifted += (3, 57, -1) in t
sys.exit(not (len(ys) >= 5 and ys == sorted(ys, reverse=up) and abs(ys[-1] - ys[0]) == 100 and lifted == 1))
P
}
crossings() { grep -c -- "$1" "$T/out"; }

{ go 60 60; echo "w 1100"; } | drive
check "pushing the edge enters the tablet" '[ "$(crossings "-> tablet")" = 1 ]'
check "Mango gesture bindings are paused" 'mode | grep -q flow-input'
check "acceleration is turned off" 'grep -q "^accel +" "$T/log"'
check "touchpad is registered" 'grep "^pad" "$T/log" | head -1 | cut -c5- | python3 -m json.tool >/dev/null'
{ go 20 10; echo "w 50"; echo "b 272 1"; echo "b 272 0"; echo "s 120"
  echo "k 42 1"; echo "k 30 1"; echo "k 30 0"; echo "k 42 0"
  echo "k 125 1"; echo "k 16 1"; echo "k 16 0"; echo "k 125 0"
  echo "k 115 1"; echo "k 115 0"; echo "w 100"; } | drive
check "motion arrives" 'awk "/^mouse/ && (\$3||\$4) && \$3>-9999 && \$3<9999 && \$4>-9999 && \$4<9999{n++} END{exit !n}" "$T/log"'
check "click arrives" 'grep -q "^mouse 1 " "$T/log"'
check "scroll down arrives" 'grep -qE "^mouse 0 0 0 -1 0" "$T/log"'
check "Shift+A arrives" 'grep -q "^keys 02 040000000000" "$T/log"'
check "volume up arrives" 'grep -q "^media 0002" "$T/log"'
{ for _ in 1 2 3 4; do echo "f 10"; done; echo "f 0"; echo "w 150"; } | drive
check "two-finger scroll (natural: ${NATURAL:-no}) goes the right way, then lifts" 'pad_ok'
check "Super+Q arrives (shortcuts inhibited)" 'grep -q "^keys 08 140000000000" "$T/log"'
for _ in $(seq 40); do # stop as soon as control is back
	{ go 1 -15; echo "w 40"; } | drive
	[ "$(crossings "crossed back")" = 1 ] && break
done
check "pushing back returns to the laptop" '[ "$(crossings "crossed back")" = 1 ]'
pos=$(MANGO_INSTANCE_SIGNATURE=$sig mmsg get cursorpos 2>&1)
check "Mango gesture bindings are back" 'mode | grep -q default'
check "laptop pointer is put back near the edge" 'near_edge'
check "everything is released on return" '[ "$(grep ^keys "$T/log" | tail -1)" = "keys 00 000000000000" ]'
n=$(wc -l <"$T/log")
{ go 4 -40; echo "k 30 1"; echo "k 30 0"; echo "w 100"; } | drive
check "laptop input stays on the laptop" '[ "$(wc -l <"$T/log")" = "$n" ]'
{ go 30 40; echo "w 300"; echo "k 29 1"; echo "k 56 1"; echo "k 1 1"
  echo "k 1 0"; echo "k 56 0"; echo "k 29 0"; echo "w 100"; } | drive
check "Ctrl+Alt+Escape returns" '[ "$(crossings "(hotkey)")" = 1 ]'
{ go 4 -40; go 30 40; echo "w 300"; } | drive
check "can enter again" '[ "$(crossings "-> tablet")" = 3 ]'
touch "$T/log.hang"
{ go 5 10; echo "w 3300"; } | drive
check "a dead link gives the input back" '[ "$(crossings "<- laptop")" = 3 ]'
kill $fpid; wait $fpid; rc=$?; fpid=
check "exits cleanly" '[ $rc = 0 ]'
rm "$T/log.hang"; : >"$T/log"
MANGO_INSTANCE_SIGNATURE=$sig "$bin" --verbose --edge "$edge" 2>"$T/out2" & fpid=$!
sleep 1.2; { go 4 -40; go 30 40; echo "w 400"; } | drive
check "paused again before the crash test" 'mode | grep -q flow-input'
kill -9 $fpid; wait $fpid 2>/dev/null; fpid=; sleep .4
check "kill -9 still restores the bindings" 'mode | grep -q default'
[ $fails = 0 ] || { echo "--- log"; echo "pos: $pos"; head -14 "$T/out"; tail -12 "$T/log"; }
[ -n "${KEEP:-}" ] && echo "kept $T" || rm -rf "$T"
exit $((fails > 0))
