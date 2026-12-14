#!/usr/bin/env python3
"""Differential test of C q20cli against Python games/q20 (spec 40 §1.2).

    python3 apps/q20/test_diff.py [--cli PATH] [--db PATH] [--quick]
"""
import argparse
import os
import random
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(REPO, "games", "q20"))
sys.path.insert(0, os.path.join(REPO, "tools", "q20card"))

import q20_engine as E      # noqa: E402
import q20_store as ST      # noqa: E402
import q20_sim as SIM       # noqa: E402


class Cli(object):
    def __init__(self, path, db):
        self.p = subprocess.Popen(
            [path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1
        )
        mode = 1 if sys.version_info >= (3, 12) else 0
        assert self.cmd("summode %d" % mode) == "ok"
        res = self.cmd("open %s" % db)
        assert res.startswith("ok "), "open failed: %s" % res

    def cmd(self, line):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        out = self.p.stdout.readline()
        if not out:
            raise RuntimeError("q20cli EOF on %r" % line)
        return out.rstrip("\r\n")

    def block(self, line):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        rows = []
        while True:
            out = self.p.stdout.readline()
            if not out:
                raise RuntimeError("q20cli EOF on %r" % line)
            s = out.rstrip("\r\n")
            if s == ".":
                return rows
            rows.append(s)

    def close(self):
        try:
            self.p.stdin.write("quit\n")
            self.p.stdin.flush()
        except Exception:
            pass
        self.p.wait()


def py_act_str(act, arg):
    if act == "kind":
        return "kind"
    if act == "giveup":
        return "giveup"
    return "%s %d" % (act, arg)


class FixedSeed(object):
    """E.Game draws its seed with rng.randrange; this hands it game_seed, the seed the C side gets."""
    def __init__(self, seed):
        self.seed = seed

    def randrange(self, n):
        return self.seed % n


def compare_game(model, book, cli, target, game_seed, player_rng, noise):
    pl = SIM.Player(model, target, player_rng, noise)
    g = E.Game(model, FixedSeed(game_seed), book=book)
    assert cli.cmd("new %d" % game_seed) == "ok"
    for step in range(200):
        py_a = py_act_str(*g.next_action())
        c_a = cli.cmd("next")
        if py_a != c_a:
            return "step %d action mismatch: py=%r c=%r" % (step, py_a, c_a)
        py_top = [(o, p) for p, o in g.ranking(5)]
        c_top_raw = cli.block("top 5")
        c_top = [(int(r.split()[0]), float(r.split()[1])) for r in c_top_raw]
        if len(py_top) != len(c_top):
            return "step %d top len mismatch: py=%r c=%r" % (step, py_top, c_top)
        for (po, pp), (co, cp) in zip(py_top, c_top):
            if po != co or abs(pp - cp) > 1e-9:
                return "step %d top mismatch: py=%r c=%r" % (step, py_top, c_top)
        act, arg = g.next_action()
        if act == "kind":
            k = pl.kind()
            g.answer_kind(k)
            assert cli.cmd("ev k %d" % (-1 if k is None else k)) == "ok"
        elif act == "ask":
            v = pl.answer(arg)
            g.answer(arg, v)
            assert cli.cmd("ev a %d %d" % (arg, int(round(v * 2)))) == "ok"
        elif act == "guess":
            ok = arg == target
            g.guess_result(arg, ok)
            assert cli.cmd("ev g %d %d" % (arg, 1 if ok else 0)) == "ok"
        else:
            break
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", default=os.path.join(REPO, "apps", "build", "host", "q20", "q20cli"))
    ap.add_argument("--db", default=os.path.join(REPO, "build", "q20", "q20_base.db"))
    ap.add_argument("--quick", action="store_true")
    args = ap.parse_args()

    st = ST.Store(args.db).open()
    model = st.load_model()
    book = st.book()
    cli = Cli(args.cli, args.db)

    t0 = time.time()
    mismatches = 0
    games = 0
    first_err = None

    aladdin = next(o for o, nm in enumerate(model.names) if nm.lower() == "aladdin")
    specs = [(0.0, [aladdin] * 5 + (list(range(model.n)) if not args.quick else list(range(0, model.n, 16)))),
             (0.05, [aladdin] * 5 + [i % model.n for i in range(60 if args.quick else 600)]),
             (0.10, [aladdin] * 5 + [(i * 7) % model.n for i in range(60 if args.quick else 600)])]

    rng = random.Random(42)
    for noise, targets in specs:
        for t in targets:
            games += 1
            seed = rng.randrange(1 << 30)
            err = compare_game(model, book, cli, t, seed, random.Random(rng.randrange(1 << 30)), noise)
            if err:
                mismatches += 1
                if first_err is None:
                    first_err = "game %d (target=%s noise=%.2f seed=%d): %s" % (
                        games, model.names[t], noise, seed, err
                    )

    cli.close()
    st.close()
    dt = time.time() - t0
    print("q20 diff: games=%d mismatches=%d elapsed=%.2fs" % (games, mismatches, dt))
    if first_err:
        print("FIRST MISMATCH:", first_err)
    return 0 if mismatches == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
