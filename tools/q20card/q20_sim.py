#!/usr/bin/env python
"""Simulated players for 20 Questions v2: win rate, question count, timing.

    q20_sim.py [--db PATH] [--games N] [--noise 0.05[,0.1...]] [--seed N]
               [--target NAME] [--bench] [--eps E] [--set NAME=VALUE ...] [--verbose]
               [--no-book]

Runs on py2.7 and py3 (the tests import it). The player model is DESIGN.md 8.1. Targets
are drawn in proportion to pop (the same prior the engine assumes), or the one named
with --target. --set changes an engine tunable for this run (e.g. --set GUESS_P=0.85)
for tuning (--no-book then ignores the stored opening book, which was computed with
the build's constants). --bench prints the next_action / answer / load timing table of DESIGN 8.
Prints one line per noise level:
    noise 0.05: won 87.3% of 300 | avg 15.8 q (wins) | 1.21 guesses | next_action ms med 3.1 p95 9.8 max 21.0
and with --verbose the lost games (target, questions, the top 3 at the end).
"""
from __future__ import division, print_function

import bisect
import os
import random
import shutil
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, os.path.join(REPO, 'games', 'q20'))
import q20_engine as E      # noqa: E402
import q20_store as ST      # noqa: E402

DB = os.path.join(REPO, 'build', 'cache', 'q20_base.db')


class Player(object):
    """A simulated player thinking of target (DESIGN 8.1)."""

    def __init__(self, model, target, rng, noise=0.05):
        """model: Model; target: oid; rng: random.Random; noise: flip probability."""
        self.model = model
        self.target = target
        self.rng = rng
        self.noise = noise

    def kind(self):
        """Kind index of the target with probability 0.95, else None (Not sure)."""
        if self.rng.random() < 0.95:
            return self.model.kind[self.target]
        return None

    def answer(self, qid):
        """An answer value for qid: yes with probability p (p = model.p(target, qid));
        Don't know half the time when 0.4 < p < 0.6; else Probably / Probably not with
        probability 0.15; then flipped (value -> -value) with probability noise."""
        r = self.rng
        p = self.model.p(self.target, qid)
        yes = r.random() < p
        if 0.4 < p < 0.6 and r.random() < 0.5:
            v = E.UNSURE
        else:
            v = E.YES if yes else E.NO
            if r.random() < 0.15:
                v = E.PROBABLY if yes else E.PROBABLY_NOT
        if self.noise and r.random() < self.noise:
            v = -v
        return v


def play(model, target, rng, noise=0.05, book=None, times=None):
    """Play one full game. times: optional dict of lists ('next_action', 'answer') the
    per-call seconds are appended to. Returns (game, won)."""
    pl = Player(model, target, rng, noise)
    g = E.Game(model, random.Random(rng.random()), book=book)
    clock = time.time
    for _ in range(300):
        t0 = clock()
        act, arg = g.next_action()
        if times is not None:
            times['next_action'].append(clock() - t0)
        if act == 'kind':
            g.answer_kind(pl.kind())
        elif act == 'ask':
            v = pl.answer(arg)
            t0 = clock()
            g.answer(arg, v)
            if times is not None:
                times['answer'].append(clock() - t0)
        elif act == 'guess':
            g.guess_result(arg, arg == target)
        else:
            return g, act == 'won'
    raise RuntimeError('game did not end')


def pick_targets(model, n, rng, name=None):
    """n target oids: drawn with probability proportional to pop (bisect on the cumulative
    sums), or the oid whose name matches name (exact, case-insensitive) n times."""
    if name:
        low = name.lower()
        for o, nm in enumerate(model.names):
            if nm.lower() == low:
                return [o] * n
        raise ValueError('no thing named %r' % name)
    acc, tot = [], 0.0
    for p in model.pop:
        tot += p
        acc.append(tot)
    out = []
    for _ in range(n):
        i = bisect.bisect_right(acc, rng.random() * tot)
        out.append(min(i, len(acc) - 1))
    return out


def _pct(xs, f):
    if not xs:
        return 0.0
    xs = sorted(xs)
    i = int(round(f * (len(xs) - 1)))
    return xs[i]


def run(model, games=300, noise=0.05, seed=1, book=None, target=None, verbose=False):
    """Simulate games and return a summary dict: rate, n, avg_q (wins), avg_guesses,
    lost [(name, count, top3 names)], and timing percentiles in ms for next_action and
    answer (med, p95, max)."""
    rng = random.Random(seed)
    targets = pick_targets(model, games, rng, target)
    times = {'next_action': [], 'answer': []}
    wins, qs, gs, lost = 0, [], [], []
    for t in targets:
        g, won = play(model, t, rng, noise, book, times)
        gs.append(g.guesses)
        if won:
            wins += 1
            qs.append(g.count)
        else:
            top = [model.names[o] for p, o in g.ranking(3)]
            lost.append((model.names[t], g.count, top))
    s = {'rate': wins / float(games or 1), 'n': games,
         'avg_q': sum(qs) / float(len(qs) or 1),
         'avg_guesses': sum(gs) / float(len(gs) or 1), 'lost': lost}
    for k in ('next_action', 'answer'):
        ms = [x * 1000.0 for x in times[k]]
        s[k] = (_pct(ms, 0.5), _pct(ms, 0.95), max(ms) if ms else 0.0)
    return s


def summary_line(noise, s):
    """The one-line text in the module docstring."""
    na = s['next_action']
    return ('noise %.2f: won %.1f%% of %d | avg %.1f q (wins) | %.2f guesses | '
            'next_action ms med %.1f p95 %.1f max %.1f'
            % (noise, 100.0 * s['rate'], s['n'], s['avg_q'], s['avg_guesses'],
               na[0], na[1], na[2]))


def load(db):
    """(store, model, book, tmpdir) from a temporary copy of db (never written)."""
    tmpd = tempfile.mkdtemp(prefix='q20sim')
    path = os.path.join(tmpd, 'q20.db')
    shutil.copyfile(db, path)
    st = ST.Store(path)
    st.open()
    model = st.load_model()
    return st, model, st.book(), tmpd


def _set(name, value):
    cur = getattr(E, name)
    if isinstance(cur, tuple):
        v = tuple(float(x) if '.' in x else int(x) for x in value.split(','))
    elif isinstance(cur, int) and not isinstance(cur, bool):
        v = int(float(value))
    else:
        v = float(value)
    setattr(E, name, v)


def main(argv):
    """CLI (module docstring). Loads the model with q20_store.Store(read-only use of a
    temporary copy of --db, so the base DB is never written). Returns the exit status."""
    opts = {'db': DB, 'games': 300, 'noise': '0,0.05,0.1', 'seed': 1, 'target': None,
            'bench': False, 'eps': None, 'verbose': False, 'no-book': False}
    sets = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a in ('--bench', '--verbose', '--no-book'):
            opts[a[2:]] = True
        elif a == '--set':
            sets.append(argv[i + 1])
            i += 1
        elif a.startswith('--') and a[2:] in opts:
            opts[a[2:]] = argv[i + 1]
            i += 1
        else:
            print(__doc__)
            return 2
        i += 1
    for s in sets:
        k, v = s.split('=', 1)
        _set(k, v)
    if opts['eps'] is not None:
        E.set_eps(float(opts['eps']))
    t0 = time.time()
    st, model, book, tmpd = load(opts['db'])
    if opts['no-book']:
        book = None
    load_ms = (time.time() - t0) * 1000.0
    try:
        if opts['bench']:
            print('load: %.0f ms (Store.open + load_model %.0f ms), %d things, %d questions'
                  % (load_ms, st.load_ms, model.n, model.nq))
        for nz in [float(x) for x in str(opts['noise']).split(',')]:
            s = run(model, int(opts['games']), nz, int(opts['seed']), book, opts['target'],
                    opts['verbose'])
            print(summary_line(nz, s))
            if opts['bench']:
                print('    answer ms med %.2f p95 %.2f max %.2f' % s['answer'])
            if opts['verbose']:
                for name, c, top in s['lost']:
                    print('    lost %s after %d: top %s' % (name, c, ', '.join(top)))
    finally:
        st.close()
        shutil.rmtree(tmpd, ignore_errors=True)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
