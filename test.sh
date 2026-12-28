#!/usr/bin/env bash
# test.sh — host tests of the 20 Questions app (spec 40 §2). Exit 0 = all pass.
#   ./test.sh                full differential test, timings, headless screen tests
#   ./test.sh --quick        quick differential test + headless screen tests
set -euo pipefail
D="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
B="$D/build/host/q20"
G80_FW_DIR="${G80_FW_DIR:-$HOME/Downloads/NaU/2017_G80_9_2_in_touch_USA_unpacked}"
export G80_FONT_DIR="${G80_FONT_DIR:-$G80_FW_DIR/rootfs/usr/share/fonts}"
QUICK=""; [ "${1:-}" = "--quick" ] && QUICK="--quick"
fail() { echo "FAIL: $*" >&2; exit 1; }

"$D/build.sh" host >/dev/null
echo "== differential test";  python3 "$D/test_diff.py" $QUICK --cli "$B/q20cli" --db "$B/data/q20.db"
echo "== timings (host, -O2)"; "$B/q20cli_O2" bench "$B/data/q20.db" 50

echo "== headless screens"
T="$B/screens"; rm -rf "$T"; mkdir -p "$T"
export G80_LOG_DIR="$T/log"

run() {
    local dir="$1" script="$2"; shift 2
    mkdir -p "$dir"
    env G80_PARKED=1 G80_APP_DIR="$B" G80_HEADLESS="$dir" G80_SCRIPT="$script" G80_DATA_DIR="$T/save_${dir##*/}" "$@" "$B/q20" ||
        fail "app exit $? in $dir"
}

cat > "$T/s1.txt" <<'S'
shot 01_title
expect-title 20 Questions
tap 900 550
shot 02_kind
expect-title Question 1
tap 200 430
shot 03_ask1
expect-title Question 2
key jog press 1
shot 04_ask_jog
key back press
shot 05_after_undo
expect-title Question 1
key back press
shot 06_back_to_title
key back press
S
run "$T/basic" "$T/s1.txt" G80_Q20_SEED=7
tail -1 "$T/basic/proto.txt" | grep -q '^back-unhandled' || fail "BACK on title must be back-unhandled"
for s in 01_title 02_kind 03_ask1 04_ask_jog 05_after_undo 06_back_to_title; do
    [ -s "$T/basic/$s.png" ] || fail "missing screen $s"
done
cmp -s "$T/basic/03_ask1.png" "$T/basic/04_ask_jog.png" && fail "jog did not change focus on ask screen"
[ -f "$T/save_basic/q20.db" ] || fail "save/q20.db was not created on first start"

# The side menu: MENU opens it over the question; BACK, MENU, LEFT and a tap beside it close it and undo nothing
cat > "$T/s3.txt" <<'S'
tap 900 550
wait 500
tap 200 430
wait 500
shot 01_ask
key menu press
shot 02_menu
key back press
shot 03_back
key menu press
key menu press
shot 04_menu_again
key menu press
key left press
shot 05_left
tap 1164 48
shot 06_button
wait 500
tap 300 300
shot 07_beside
expect-title Question 2
key menu press
key jog press 5
key push press
shot 08_quit_armed
key jog press -1
shot 09_new_game
key jog press 1
shot 10_disarmed
key jog press -1
key push press
expect-title Question 1
shot 11_new
wait 500
tap 200 430
expect-title Question 2
key menu press
wait 500
tap 900 200
wait 500
shot 12_armed_by_tap
tap 900 200
shot 13_never
S
run "$T/menu" "$T/s3.txt" G80_Q20_SEED=7
for s in 03_back 04_menu_again 05_left 07_beside; do cmp -s "$T/menu/01_ask.png" "$T/menu/$s.png" || fail "$s: the menu is still there, or the question changed"; done
cmp -s "$T/menu/02_menu.png" "$T/menu/01_ask.png" && fail "MENU did not open the menu"
cmp -s "$T/menu/02_menu.png" "$T/menu/06_button.png" || fail "the Menu button opens another menu than MENU"
cmp -s "$T/menu/08_quit_armed.png" "$T/menu/10_disarmed.png" && fail "Quit stayed armed after the dial moved"
[ -s "$T/menu/12_armed_by_tap.png" ] && [ ! -e "$T/menu/13_never.png" ] || fail "Quit must quit at the second tap, not at the first"
grep -q '^back-unhandled' "$T/menu/proto.txt" && fail "BACK in the menu left the app"

# Safety disclaimer (not in P, tap passenger, deposit file)
cat > "$T/s2.txt" <<'S'
shot 01_safety_not_parked
tap 640 455
shot 02_after_ack
key back press
S
run "$T/safety" "$T/s2.txt" G80_PARKED=0 G80_SAFETY_DEPOSIT="$T/safety_ack.json" G80_Q20_SEED=7
[ -f "$T/safety_ack.json" ] || fail "q20 missing passenger_ack.json deposit"
cmp -s "$T/safety/01_safety_not_parked.png" "$T/safety/02_after_ack.png" && fail "passenger tap did not dismiss q20 safety screen"

echo "screens: $T"
echo "ALL Q20 TESTS PASSED"
