#!/usr/bin/env bash
# build.sh — 20 Questions app (spec 40 §2).
#   apps/q20/build.sh          target: apps/build/q20/{app.json,bin/q20,data/q20.db,data/icon.png}
#                                      + apps/build/q20_tools/q20cli (i686 CLI for unit timings)
#   apps/q20/build.sh host     host:   apps/build/host/q20/{q20,q20cli,q20cli_O2}
set -euo pipefail
D="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APPS="$(dirname "$D")"
REPO="$(dirname "$APPS")"
# shellcheck source=../tools/toolchain.sh
source "$APPS/tools/toolchain.sh"
SDK="$APPS/sdk"
APP_SRCS=(q20app q20model q20game q20search q20store)
CLI_SRCS=(q20cli q20model q20game q20search q20store)
what="${1:-target}"

ensure_base_db() {
    local dst="$1"
    local cached="$REPO/build/q20/q20_base.db"
    local rebuild=0
    if [ ! -f "$cached" ]; then
        rebuild=1
    elif [ "$REPO/tools/q20card/build_db.py" -nt "$cached" ]; then
        rebuild=1
    else
        local f
        for f in "$REPO"/games/q20/seed/*.q20; do
            if [ "$f" -nt "$cached" ]; then rebuild=1; break; fi
        done
    fi
    if [ "$rebuild" = 1 ]; then
        python3 "$REPO/tools/q20card/build_db.py" --out "$cached"
    fi
    cp -f "$cached" "$dst"
}

build_target() {
    local out="$APPS/build/q20" tools="$APPS/build/q20_tools" objs=() cli_objs=() s
    [ -f "$APPS/build/sdk/libg80app.a" ] || "$SDK/build.sh" target
    mkdir -p "$out/obj" "$out/bin" "$out/data" "$tools"
    for s in q20app q20cli q20model q20game q20search q20store; do
        xcc -c "$D/$s.c" -I"$D" $("$SDK/flags.sh" target-cflags) -o "$out/obj/$s.o"
    done
    for s in "${APP_SRCS[@]}"; do objs+=("$out/obj/$s.o"); done
    for s in "${CLI_SRCS[@]}"; do cli_objs+=("$out/obj/$s.o"); done
    # shellcheck disable=SC2046
    xlink "$out/bin/q20.tmp" "${objs[@]}" "$("$SDK/flags.sh" target-lib)" -- $("$SDK/flags.sh" target-xlibs) sqlite3
    mv -f "$out/bin/q20.tmp" "$out/bin/q20"
    xlink "$tools/q20cli.tmp" "${cli_objs[@]}" "$("$SDK/flags.sh" target-lib)" -- sqlite3 m rt
    mv -f "$tools/q20cli.tmp" "$tools/q20cli"
    rm -rf "$out/obj"
    cp "$D/app.json" "$out/app.json"
    python3 "$D/make_icon.py" "$out/data/icon.png"
    ensure_base_db "$out/data/q20.db"
    echo "NEEDED: $(elf_needed "$out/bin/q20" | tr '\n' ' ')"
    echo "target: $out/bin/q20 ($(wc -c < "$out/bin/q20") bytes), $out/data/q20.db, $tools/q20cli"
}

build_host() {
    local out="$APPS/build/host/q20" srcs=() clis=() s sql_lib=""
    [ -f "$APPS/build/host/sdk/libg80app.a" ] || "$SDK/build.sh" host
    mkdir -p "$out" "$out/data"
    if [ -d "$G80_BREW/opt/sqlite/lib" ]; then sql_lib="-L$G80_BREW/opt/sqlite/lib"; fi
    for s in "${APP_SRCS[@]}"; do srcs+=("$D/$s.c"); done
    for s in "${CLI_SRCS[@]}"; do clis+=("$D/$s.c"); done
    # shellcheck disable=SC2046,SC2086
    hcc -I"$D" -o "$out/q20" "${srcs[@]}" $("$SDK/flags.sh" host-cflags) $("$SDK/flags.sh" host-libs) $sql_lib -lsqlite3
    # shellcheck disable=SC2086
    hcc -I"$D" -I"$SDK" -o "$out/q20cli" "${clis[@]}" "$SDK/g80_rng.c" $sql_lib -lsqlite3 -lm
    # shellcheck disable=SC2086
    clang -std=gnu99 -O2 -ffp-contract=off -I"$D" -I"$SDK" -I"$G80_BREW/opt/sqlite/include" \
        -o "$out/q20cli_O2" "${clis[@]}" "$SDK/g80_rng.c" $sql_lib -lsqlite3 -lm
    ensure_base_db "$out/data/q20.db"
    cp "$D/app.json" "$out/app.json"
    python3 "$D/make_icon.py" "$out/data/icon.png"
    echo "host: $out/{q20,q20cli,q20cli_O2}"
}

case "$what" in
    target) build_target ;;
    host) build_host ;;
    all) build_host; build_target ;;
    *) echo "usage: build.sh [target|host|all]" >&2; exit 2 ;;
esac
