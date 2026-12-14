# -*- coding: utf-8 -*-
"""20 Questions v2 engine for the G80 head unit (Python 2.6+ and 3.x, no dependencies).

The player thinks of anything (a person, a character, an animal, a food or plant, a
thing, a place, or something else). The engine keeps a Bayesian posterior over every
thing it knows, asks the question with the most mutual information about the leaders,
guesses when it is sure, and learns from every game. Spec: games/q20/DESIGN.md (the
section numbers below refer to it).

No I/O here: q20_store.Store loads a Model from SQLite and saves what a Game learned.

Lineage: v1 was a port of rouge8/20questions (Andy Freeland and Dan Levy, 2010, MIT,
see LICENSE). v2 is a new engine. It keeps v1's event list + replay undo and its
guess milestones at 20/25/30.
"""
from __future__ import division

import bisect
import heapq
import math
import random
from operator import mul

try:                                    # py2: lazy map/zip (no throwaway lists)
    from itertools import imap as _map, izip as _zip
except ImportError:                     # py3: map and zip are already lazy
    _map = map
    _zip = zip

# ---------------------------------------------------------------- kinds and answers
KINDS = 'PCAFTLO'
KIND_NAMES = (u'Person', u'Character', u'Animal', u'Food or plant', u'Thing', u'Place',
              u'Something else')
# root question keys per kind (DESIGN 4.3); F uses the larger of the two
KIND_ROOTS = (('person',), ('fictional',), ('animal',), ('edible', 'plant'), ('manmade',),
              ('place',), ())

YES = 1.0
PROBABLY = 0.5
UNSURE = 0.0
PROBABLY_NOT = -0.5
NO = -1.0
ANSWERS = (YES, PROBABLY, UNSURE, PROBABLY_NOT, NO)

# ---------------------------------------------------------------- tunables (DESIGN 4.9)
EPS = 0.03
KIND_HIT, KIND_SOFT, KIND_FLOOR = 0.90, 0.45, 0.004
K_MIN, K_MAX, K_SAMPLE, MASS = 12, 96, 32, 0.995
UNSURE_POW = 1.0
VARIETY, VARIETY_EARLY = 0.06, 0.15
GUESS_P, GUESS_STEP, GUESS_CAP, MIN_GUESS_Q = 0.80, 0.06, 0.97, 6
GUESS_AT = (20, 25, 30)
MAX_ASKED = 45
MIN_MI = 0.02
STAGE1_N, STAGE2_N = 16, 32  # two-stage question scoring (DESIGN 4.5)
END_P, END_GUESSES = 0.15, 2    # end game: extra guesses on a strong runner-up (DESIGN 4.6)
PLAY_W, RECENT_N, RECENT_BOOST, TAUGHT_POP = 1.0, 10, 1.5, 2.0
S_SEED, S_TAUGHT, NEW_SCALE = 3.0, 1.0, 2
KNN_BLEND, KNN_MAX = 0.6, 32
LEVELS = 250                    # p byte: b = round(250 * p), 0..250
DEAD = -1e9                     # log weight of an excluded (wrongly guessed) thing
TINY = 1e-12                    # relative weight below which a thing can't be a candidate

_exp = math.exp
_log = math.log

try:
    _unicode = unicode          # noqa: F821  (py2)
except NameError:               # py3
    _unicode = str


def _u(s):
    """Return s as unicode text on Python 2 and 3 (UTF-8 bytes are decoded)."""
    if isinstance(s, _unicode):
        return s
    if isinstance(s, (bytes, bytearray)):
        return bytes(s).decode('utf-8', 'replace')
    return _unicode(s)


def share(value):
    """Yes share t of an answer value: (value + 1) / 2, so YES 1.0 ... NO 0.0."""
    return (value + 1.0) / 2.0


def quantize(p):
    """Probability -> byte: int(round(p * LEVELS)) clamped to 0..LEVELS."""
    b = int(round(p * LEVELS))
    if b < 0:
        return 0
    if b > LEVELS:
        return LEVELS
    return b


def unquantize(b):
    """Byte -> probability b / LEVELS (not clipped)."""
    return b / LEVELS


def binary_entropy(p):
    """H2(p) in bits; 0.0 for p <= 0 or p >= 1."""
    if p <= 0.0 or p >= 1.0:
        return 0.0
    return -(p * _log(p) + (1.0 - p) * _log(1.0 - p)) / _LN2


_LN2 = math.log(2.0)


def make_tables(eps=EPS):
    """Build the lookup tables over the 251 byte levels (DESIGN 4.2 and 4.5).

    Returns (PT, HB, LT):
      PT[b] = clip(b / LEVELS, eps, 1 - eps)
      HB[b] = binary_entropy(PT[b])
      LT    = {answer value: [log(t * PT[b] + (1 - t) * (1 - PT[b])) for b in 0..LEVELS]}
              for every value in ANSWERS (t = share(value)). LT[UNSURE] is all log(0.5).
    Module globals PT, HB, LT are built from this at import and rebuilt by set_eps().
    """
    pt = []
    for b in range(LEVELS + 1):
        p = b / LEVELS
        if p < eps:
            p = eps
        elif p > 1.0 - eps:
            p = 1.0 - eps
        pt.append(p)
    hb = [binary_entropy(p) for p in pt]
    lt = {}
    for v in ANSWERS:
        t = share(v)
        lt[v] = [_log(t * p + (1.0 - t) * (1.0 - p)) for p in pt]
    return pt, hb, lt


def set_eps(eps):
    """Change EPS and rebuild the module tables (used by q20_sim.py for tuning)."""
    global EPS, PT, HB, LT
    EPS = eps
    PT, HB, LT = make_tables(eps)


PT = HB = LT = None             # filled at the bottom of the module


def _mi(ws, col):
    """I(answer; thing) in bits for one question: H2(sum ws*PT) - sum ws*HB (DESIGN 4.5)."""
    py = sum(_map(mul, ws, _map(PT.__getitem__, col)))
    if py <= 0.0 or py >= 1.0:
        return 0.0
    hc = sum(_map(mul, ws, _map(HB.__getitem__, col)))
    return -(py * _log(py) + (1.0 - py) * _log(1.0 - py)) / _LN2 - hc


def _kind_index(k):
    if isinstance(k, int):
        return k
    return KINDS.index(k)


class Model(object):
    """Everything the engine knows, held in RAM (DESIGN 3.2).

    Attributes (all lists are indexed by qid or oid; both are dense, from 0):
      qkey, qtext, qscope   question key / text (unicode) / scope string
      kdef                  per question: bytearray(7), its seed default byte for each kind
      asked, unsure         per question: games it was asked in / Don't know answers
      key2q                 {key: qid}
      names                 per object: display name (unicode)
      kind, cls, pop        per object: kind index 0..6, class id or None, popularity
      played, won, taught   per object: times played / times guessed / True if taught
      cols                  per question: bytearray(n) of p bytes
      rows                  per object: bytearray(nq) of p bytes (same values as cols)
      learned               {(oid, qid): [yes, no, b0]} quarter-vote counts + base byte
      n_seed                number of seed objects (oids >= n_seed are taught)
      roots                 per kind: tuple of root qids (from KIND_ROOTS, missing keys skipped)
    """

    def __init__(self, questions, objects, cols, rows, learned=None, n_seed=None):
        """questions: list of dicts {key, text, scope, kdef(bytes/bytearray 7), asked, unsure}
        in qid order; objects: list of dicts {name, kind, cls, pop, played, won, taught} in
        oid order (or, to save RAM and time, tuples (name, kind, cls, pop, played, won,
        taught) in that order, with unicode names and int kinds); cols / rows: lists of
        bytearray (used as they are; other byte strings are copied into bytearrays).
        learned: optional dict as above. n_seed: default = number of non-taught objects.
        Checks that len(cols) == nq, len(rows) == n, every col has length n and every row
        length nq (ValueError otherwise). Builds key2q and roots."""
        self.qkey = [str(q['key']) for q in questions]
        self.qtext = [_u(q.get('text', q['key'])) for q in questions]
        self.qscope = [str(q.get('scope', '*')) for q in questions]
        self.kdef = [bytearray(q.get('kdef') or bytearray(7)) for q in questions]
        self.asked = [int(q.get('asked', 0) or 0) for q in questions]
        self.unsure = [int(q.get('unsure', 0) or 0) for q in questions]
        if objects and isinstance(objects[0], tuple):
            # fast path (Store.load_model): names already unicode, kinds already indexes
            cols7 = list(zip(*objects))
            self.names = list(cols7[0])
            self.kind = list(map(int, cols7[1]))
            self.cls = list(cols7[2])
            self.pop = list(map(float, cols7[3]))
            self.played = list(map(int, cols7[4]))
            self.won = list(map(int, cols7[5]))
            self.taught = list(map(bool, cols7[6]))
            del cols7
        else:
            self.names = [_u(o['name']) for o in objects]
            self.kind = [_kind_index(o['kind']) for o in objects]
            self.cls = [o.get('cls') for o in objects]
            self.pop = [float(o.get('pop', 1.0)) for o in objects]
            self.played = [int(o.get('played', 0) or 0) for o in objects]
            self.won = [int(o.get('won', 0) or 0) for o in objects]
            self.taught = [bool(o.get('taught', False)) for o in objects]
        nq, n = len(questions), len(objects)
        if len(cols) != nq or len(rows) != n:
            raise ValueError('matrix shape: %d cols for %d questions, %d rows for %d objects'
                             % (len(cols), nq, len(rows), n))
        ba = set([bytearray])
        self.cols = list(cols) if set(map(type, cols)) <= ba else list(map(bytearray, cols))
        self.rows = list(rows) if set(map(type, rows)) <= ba else list(map(bytearray, rows))
        if set(map(len, self.cols)) - set([n]):
            raise ValueError('a column length is not %d (objects)' % n)
        if set(map(len, self.rows)) - set([nq]):
            raise ValueError('a row length is not %d (questions)' % nq)
        self.learned = learned if learned is not None else {}
        if n_seed is None:
            n_seed = len([t for t in self.taught if not t])
        self.n_seed = n_seed
        self.key2q = dict((k, i) for i, k in enumerate(self.qkey))
        roots = []
        for keys in KIND_ROOTS:
            roots.append(tuple([self.key2q[k] for k in keys if k in self.key2q]))
        self.roots = tuple(roots)

    @classmethod
    def from_dense(cls, qkeys, names, kinds, matrix, pops=None):
        """Small model for tests: qkeys list of str, names list, kinds list of letters or
        indexes, matrix[o][q] = probability float. Question text = key + '?', scope '*',
        kdef all quantize(0.05), asked = unsure = 0, pop = pops[o] or 1.0."""
        d = quantize(0.05)
        questions = [{'key': k, 'text': k + '?', 'scope': '*', 'kdef': bytearray([d] * 7),
                      'asked': 0, 'unsure': 0} for k in qkeys]
        objects = []
        for o, name in enumerate(names):
            pop = 1.0
            if pops is not None and pops[o]:
                pop = float(pops[o])
            objects.append({'name': name, 'kind': _kind_index(kinds[o]), 'cls': None,
                            'pop': pop, 'played': 0, 'won': 0, 'taught': False})
        rows = [bytearray([quantize(p) for p in r]) for r in matrix]
        cols = [bytearray([rows[o][q] for o in range(len(rows))]) for q in range(len(qkeys))]
        return cls(questions, objects, cols, rows)

    @property
    def n(self):
        """Number of objects."""
        return len(self.rows)

    @property
    def nq(self):
        """Number of questions."""
        return len(self.cols)

    def p(self, oid, qid):
        """Probability (unclipped float) that a player says yes to qid for oid."""
        return self.rows[oid][qid] / LEVELS

    def set_cell(self, oid, qid, b):
        """Write byte b (clamped 0..LEVELS) into cols[qid][oid] and rows[oid][qid]."""
        b = int(b)
        if b < 0:
            b = 0
        elif b > LEVELS:
            b = LEVELS
        self.cols[qid][oid] = b
        self.rows[oid][qid] = b

    def cell_from_counts(self, oid, yes, no, b0):
        """Byte for a learned cell (DESIGN 3.4) from its counts and base byte."""
        s = S_TAUGHT if self.taught[oid] else S_SEED
        return quantize((s * b0 / LEVELS + yes / 4.0) / (s + (yes + no) / 4.0))

    def learn_cell(self, oid, qid, dyes, dno):
        """Add quarter-votes to a cell and recompute it (DESIGN 3.4).

        First learning of a cell records b0 = current byte. Then
        p = (S * b0/LEVELS + yes/4) / (S + (yes + no)/4), S = S_TAUGHT if taught[oid]
        else S_SEED, written with set_cell. Returns the new byte."""
        key = (oid, qid)
        rec = self.learned.get(key)
        if rec is None:
            rec = [0, 0, self.rows[oid][qid]]
            self.learned[key] = rec
        rec[0] += dyes
        rec[1] += dno
        b = self.cell_from_counts(oid, rec[0], rec[1], rec[2])
        self.set_cell(oid, qid, b)
        return b

    def add_object(self, name, kind, row, pop=TAUGHT_POP):
        """Append a taught object: names/kind/... lists grow, rows gets bytearray(row), every
        cols[q] gets row[q] appended. cls None, played = won = 0, taught True. Returns oid."""
        row = bytearray(row)
        if len(row) != self.nq:
            raise ValueError('row length %d != %d questions' % (len(row), self.nq))
        oid = len(self.rows)
        self.names.append(_u(name))
        self.kind.append(_kind_index(kind))
        self.cls.append(None)
        self.pop.append(float(pop))
        self.played.append(0)
        self.won.append(0)
        self.taught.append(True)
        self.rows.append(row)
        for q, col in enumerate(self.cols):
            col.append(row[q])
        return oid

    def drop_last_object(self, oid):
        """Undo add_object() for the newest oid (used when saving it failed)."""
        if oid != len(self.rows) - 1:
            raise ValueError('can only drop the newest object')
        for lst in (self.names, self.kind, self.cls, self.pop, self.played, self.won,
                    self.taught, self.rows):
            lst.pop()
        for col in self.cols:
            del col[-1]
        for key in [k for k in self.learned if k[0] == oid]:
            del self.learned[key]

    def prior_logs(self, recent=()):
        """Log prior per object (DESIGN 3.3): log(pop + PLAY_W * played), plus
        log(RECENT_BOOST) for oids in recent[:RECENT_N]. Returns a new list."""
        lp = [_log(max(1e-6, a + PLAY_W * b)) for a, b in _zip(self.pop, self.played)]
        boost = _log(RECENT_BOOST)
        n = len(lp)
        seen = set()
        for o in list(recent)[:RECENT_N]:
            if o is not None and 0 <= o < n and o not in seen:
                seen.add(o)
                lp[o] += boost
        return lp

    def root_p(self, oid, kind):
        """Kind root probability for DESIGN 4.3: max p over roots[kind]; 0.0 when none."""
        best = 0.0
        row = self.rows[oid]
        for q in self.roots[kind]:
            p = row[q] / LEVELS
            if p > best:
                best = p
        return best

    def unsure_rate(self, qid):
        """(unsure + 1) / (asked + 10) for the obscurity penalty (DESIGN 4.5)."""
        return (self.unsure[qid] + 1.0) / (self.asked[qid] + 10.0)


class Game(object):
    """One round. Drive it with next_action() and answer_kind() / answer() /
    guess_result() / undo(). All state is rebuilt from self.events (DESIGN 4.1).

    Public state after every event (read by the UI and the store):
      events      list of ('k', kind|None) | ('a', qid, value) | ('g', oid, correct)
      asked       {qid: value}, order: qids in asking order
      kind_answer kind index, None (Not sure) or the string 'unset' before the kind event
      count       counted questions (DESIGN 4.6)
      excluded    set of wrongly guessed oids; guesses (int); wrong (int)
      guess_at    list of self.count at each guess; won: oid or None
      implied     root qids of the kind answer (never asked); best_score, last_score
    """

    def __init__(self, model, rng=None, recent=(), book=None, use_kind=True):
        """model: Model. rng: random.Random used only to draw self.seed. recent: oids of
        recent games (prior boost). book: {prefix: [(qid, score), ...]} (DESIGN 4.5) or
        None. use_kind: if False the kind screen is skipped (next_action never returns
        'kind'). Builds the prior once (self.lp0) and replays the empty event list."""
        self.model = model
        self.seed = (rng or random).randrange(1 << 30)
        self.recent = tuple(recent or ())
        self.book = book or {}
        self.use_kind = use_kind
        self.lp0 = model.prior_logs(self.recent)
        pw = UNSURE_POW
        self.pen = [(1.0 - model.unsure_rate(q)) ** pw for q in range(model.nq)]
        self.events = []
        self._memo = {}             # tuple(events) -> next_action() result
        self._qmemo = {}            # tuple(events) -> (qid, score, best score)
        self.last_score = 0.0
        self._replay()

    # ---------------------------------------------------------- replay
    def _replay(self):
        """Reset state to lp0 and apply every event in self.events in order. Clears the
        per-state caches (weights, candidates, next_action memo for other states)."""
        self.lp = list(self.lp0)
        self.asked = {}
        self.order = []
        self.kind_answer = 'unset'
        self.implied = ()           # root qids of the kind answer: never asked (DESIGN 4.5)
        self.count = 0
        self.excluded = set()
        self.guesses = 0
        self.wrong = 0
        self.guess_at = []
        self.won = None
        self._w = None
        self._cand = None
        for ev in self.events:
            self._apply(ev)

    def _apply(self, ev):
        if ev[0] == 'k':
            self._apply_kind(ev[1])
        elif ev[0] == 'a':
            self._apply_answer(ev[1], ev[2])
        else:
            self._apply_guess(ev[1], ev[2])
        self._w = None
        self._cand = None

    def _apply_kind(self, kind):
        """Kind evidence (DESIGN 4.3) on self.lp; kind None changes nothing. Counts as a
        question unless None. Sets kind_answer."""
        self.kind_answer = kind
        if kind is None:
            return
        self.implied = tuple(self.model.roots[kind])
        self.count += 1
        m = self.model
        roots = m.roots[kind]
        kinds = m.kind
        hit = max(KIND_FLOOR, KIND_HIT)
        lhit = _log(hit)
        if not roots:
            lmiss = _log(KIND_FLOOR)
            self.lp = [a + (lhit if k == kind else lmiss) for a, k in _zip(self.lp, kinds)]
            return
        # soft term per object: KIND_SOFT * max root p; table by byte level
        soft = [_log(max(KIND_FLOOR, KIND_SOFT * b / LEVELS)) for b in range(LEVELS + 1)]
        softh = [_log(max(hit, KIND_SOFT * b / LEVELS)) for b in range(LEVELS + 1)]
        if len(roots) == 1:
            rb = m.cols[roots[0]]
        else:
            rb = list(_map(max, *[m.cols[q] for q in roots]))
        self.lp = [a + (softh[b] if k == kind else soft[b])
                   for a, k, b in _zip(self.lp, kinds, rb)]

    def _apply_answer(self, qid, value):
        """Posterior update lp[o] += LT[value][cols[qid][o]] (one list comprehension),
        record asked/order, count it unless UNSURE."""
        if value != UNSURE:
            tab = LT[value]
            self.lp = [a + b for a, b in _zip(self.lp, _map(tab.__getitem__,
                                                            self.model.cols[qid]))]
            self.count += 1
        if qid not in self.asked:
            self.order.append(qid)
        self.asked[qid] = value

    def _apply_guess(self, oid, correct):
        """guesses += 1, guess_at.append(count); correct -> won = oid; else excluded,
        wrong += 1, lp[oid] = DEAD."""
        self.guesses += 1
        self.guess_at.append(self.count)
        if correct:
            self.won = oid
        else:
            self.excluded.add(oid)
            self.wrong += 1
            self.lp[oid] = DEAD

    def _rng(self):
        """random.Random(self.seed * 1000003 + len(self.events)): the turn rng."""
        return random.Random(self.seed * 1000003 + len(self.events))

    def prefix_key(self):
        """Book prefix of the current state (DESIGN 6) if it is a book state: the kind
        event first, then at most one YES/NO answer; else None. Examples: 'k1', 'k-',
        'k1|17:1', 'k1|17:-1'."""
        ev = self.events
        if not ev or ev[0][0] != 'k' or len(ev) > 2:
            return None
        k = ev[0][1]
        key = 'k-' if k is None else 'k%d' % k
        if len(ev) == 1:
            return key
        e = ev[1]
        if e[0] != 'a' or e[2] not in (YES, NO):
            return None
        return '%s|%d:%d' % (key, e[1], 1 if e[2] == YES else -1)

    # ---------------------------------------------------------- posterior queries
    def weights(self):
        """(w, W, m): w[o] = exp(lp[o] - m) with m = max(lp) over live objects (0.0 for
        DEAD), W = sum(w). Cached until the next event."""
        if self._w is None:
            lp = self.lp
            m = max(lp) if lp else DEAD
            if m <= DEAD / 2:
                w = [0.0] * len(lp)
                self._w = (w, 0.0, 0.0)
            else:
                cut = m - 700.0         # exp underflows below this anyway
                w = [_exp(x - m) if x > cut else 0.0 for x in lp]
                self._w = (w, sum(w), m)
        return self._w

    def ranking(self, n=None):
        """[(probability, oid)] best first over live objects (excluded left out),
        probability = w / W. n = None returns all (sorted); n uses heapq.nlargest."""
        w, W, m = self.weights()
        if W <= 0:
            return []
        ex = self.excluded
        if n is None:
            res = [(x / W, o) for o, x in enumerate(w) if o not in ex]
            res.sort(key=lambda t: (-t[0], t[1]))
            return res
        top = heapq.nlargest(n + len(ex), range(len(w)), key=w.__getitem__)
        return [(w[o] / W, o) for o in top if o not in ex][:n]

    def top_probability(self):
        """Posterior probability of the best live object (0.0 if none)."""
        w, W, m = self.weights()
        if W <= 0:
            return 0.0
        return max(w) / W

    def best(self):
        """oid of the most likely live object, or None."""
        w, W, m = self.weights()
        if W <= 0:
            return None
        return w.index(max(w))

    def candidates(self):
        """(oids, ws) for question choice (DESIGN 4.4): top set by weight until MASS of W
        (K_MIN..K_MAX), plus K_SAMPLE weighted draws from the rest when the top K_MAX hold
        less than MASS (draws use self._rng(); each stands for residual/K_SAMPLE). ws
        sums to 1. Cached until the next event."""
        if self._cand is not None:
            return self._cand
        w, W, m = self.weights()
        if W <= 0:
            self._cand = ([], [])
            return self._cand
        n = len(w)
        # pre-filter with a threshold from a strided sample, so nlargest sees ~2 K_MAX
        # things instead of all of them (falls back to the full scan when it cuts too deep)
        top = None
        if n > 4 * K_MAX:
            stride = 8
            smp = sorted(w[::stride], reverse=True)
            k = (2 * K_MAX) // stride
            thr = max(TINY, smp[k] if k < len(smp) else 0.0)
            pre = [o for o, x in enumerate(w) if x >= thr]
            if len(pre) >= K_MAX:
                top = heapq.nlargest(K_MAX, pre, key=w.__getitem__)
        if top is None:
            live = [o for o, x in enumerate(w) if x > TINY]
            if len(live) > K_MAX:
                top = heapq.nlargest(K_MAX, live, key=w.__getitem__)
            else:
                top = sorted(live, key=w.__getitem__, reverse=True)
        goal = MASS * W
        cum = 0.0
        oids = []
        for o in top:
            oids.append(o)
            cum += w[o]
            if cum >= goal and len(oids) >= K_MIN:
                break
        ws = [w[o] / W for o in oids]
        resid = W - cum
        if len(oids) == len(top) == K_MAX and cum < goal and resid > TINY * W:
            counts = self._sample_rest(w, set(top), w[top[-1]], resid)
            each = resid / W / K_SAMPLE
            for o in sorted(counts):
                oids.append(o)
                ws.append(each * counts[o])
        s = sum(ws)
        if s > 0:
            ws = [x / s for x in ws]
        self._cand = (oids, ws)
        return self._cand

    def _sample_rest(self, w, taken, wmax, resid):
        """{oid: count} of K_SAMPLE draws in proportion to w among the things not in taken
        (all of them weigh <= wmax). Rejection sampling with the turn rng; after too many
        rejections it finishes with cumulative sums + bisect (exact either way)."""
        rng = self._rng()
        rnd = rng.random
        n = len(w)
        counts = {}
        got = 0
        tries = 0
        limit = 20 * K_SAMPLE
        while got < K_SAMPLE and tries < limit:
            tries += 1
            o = int(rnd() * n)
            if o in taken or rnd() * wmax >= w[o]:
                continue
            counts[o] = counts.get(o, 0) + 1
            got += 1
        if got < K_SAMPLE:
            rest = [o for o in range(n) if o not in taken and w[o] > 0.0]
            acc = []
            tot = 0.0
            for o in rest:
                tot += w[o]
                acc.append(tot)
            while got < K_SAMPLE and rest:
                i = bisect.bisect_right(acc, rnd() * tot)
                o = rest[min(i, len(rest) - 1)]
                counts[o] = counts.get(o, 0) + 1
                got += 1
        return counts

    def question_scores(self, limit=None):
        """[(score, qid)] best first for unasked questions with score > 0 (DESIGN 4.5:
        MI over candidates(), times (1 - unsure_rate) ** UNSURE_POW).
        The root questions of the kind answer (self.implied) count as asked: after
        "Character" the game never asks "Is it a fictional character?". limit cuts the
        list.

        Two stages (DESIGN 4.5, speed): stage 1 scores every question on a systematic
        subsample of STAGE1_N candidates (each standing for the summed weight of its
        block, via zip(*rows)); stage 2 computes the exact MI over all candidates for the
        STAGE2_N best of stage 1 only. With <= STAGE1_N candidates stage 1 is exact."""
        oids, ws = self.candidates()
        if len(oids) < 2:
            return []
        rows = self.model.rows
        skip = self.asked
        if self.implied:
            skip = dict(skip)
            for q in self.implied:
                skip[q] = YES
        pen = self.pen
        n = len(oids)
        if n <= STAGE1_N:
            sub, sws = oids, ws
        else:
            sub, sws = [], []
            for b in range(STAGE1_N):
                lo = (b * n) // STAGE1_N
                hi = ((b + 1) * n) // STAGE1_N
                sub.append(oids[lo])
                sws.append(sum(ws[lo:hi]))
        stage1 = self._mi_rows([rows[o] for o in sub], sws, skip, pen)
        if n <= STAGE1_N:
            out = stage1
        else:
            stage1.sort(key=lambda t: (-t[0], t[1]))
            cols = self.model.cols
            out = []
            for sc, q in stage1[:STAGE2_N]:
                mi = _mi(ws, list(_map(cols[q].__getitem__, oids)))
                if mi > 1e-9:
                    out.append((mi * pen[q], q))
        out.sort(key=lambda t: (-t[0], t[1]))
        if limit is not None:
            out = out[:limit]
        return out

    def _mi_rows(self, R, ws, skip, pen):
        """[(MI * pen, qid)] for every question not in skip, over rows R with weights ws."""
        out = []
        q = -1
        for col in _zip(*R):
            q += 1
            if q in skip or col.count(col[0]) == len(col):
                continue                    # asked, or the same for every row: MI 0
            mi = _mi(ws, col)
            if mi > 1e-9:
                out.append((mi * pen[q], q))
        return out

    def choose_question(self):
        """Next qid, or None if no unasked question scores above 0 (DESIGN 4.5).

        Book first (prefix_key() in self.book: use its choices still unasked and not
        implied by the kind answer), else
        question_scores(). Variety pick: among choices with score >= best * (1 - v)
        (v = VARIETY_EARLY while len(self.asked) < 2, else VARIETY), keep at most 3 and
        take one with self._rng(). Memoised per state (tuple(events)). Sets
        self.last_score to the chosen question's score (book: its stored score)."""
        key = tuple(self.events)
        hit = self._qmemo.get(key)
        if hit is None:
            choices = None
            pk = self.prefix_key()
            if pk is not None and pk in self.book:
                choices = [(s, q) for q, s in self.book[pk]
                           if q not in self.asked and q not in self.implied
                           and 0 <= q < self.model.nq]
                choices.sort(key=lambda t: (-t[0], t[1]))
                if not choices:
                    choices = None
            if choices is None:
                choices = self.question_scores(limit=8)
            if not choices:
                hit = (None, 0.0, 0.0)
            else:
                best = choices[0][0]
                v = VARIETY_EARLY if len(self.asked) < 2 else VARIETY
                near = [c for c in choices if c[0] >= best * (1.0 - v)][:3]
                pick = near[self._rng().randrange(len(near))] if len(near) > 1 else near[0]
                hit = (pick[1], pick[0], best)
            self._qmemo[key] = hit
        self.last_score = hit[1]
        self.best_score = hit[2]
        return hit[0]

    def _guessed_since_answer(self):
        return bool(self.events) and self.events[-1][0] == 'g'

    def _tail_guesses(self):
        """Guesses since the last answer (or kind) event."""
        n = 0
        for ev in reversed(self.events):
            if ev[0] != 'g':
                break
            n += 1
        return n

    def next_action(self):
        """('kind', None) | ('ask', qid) | ('guess', oid) | ('won', oid) | ('giveup', None)

        'kind' first if use_kind and no kind event yet. Then the rules in DESIGN 4.6, in
        order. Pure: calling it twice in the same state returns the same thing and changes
        nothing a replay would not rebuild."""
        key = tuple(self.events)
        r = self._memo.get(key)
        if r is None:
            r = self._decide()
            self._memo[key] = r
        return r

    def _decide(self):
        if self.use_kind and self.kind_answer == 'unset':
            return ('kind', None)
        if self.won is not None:
            return ('won', self.won)
        w, W, m = self.weights()
        if W <= 0:
            return ('giveup', None)
        best = self.best()
        since = self._guessed_since_answer()
        c = self.count
        due = [g for g in GUESS_AT if g <= c]
        if due and (not self.guess_at or self.guess_at[-1] < due[-1]):
            return ('guess', best)
        p1 = w[best] / W
        strong = p1 >= END_P
        if c >= GUESS_AT[-1] and self.guesses and self.won is None and \
                self.guess_at[-1] >= GUESS_AT[-1]:
            extra = len([g for g in self.guess_at if g >= GUESS_AT[-1]]) - 1
            if strong and extra < END_GUESSES:
                return ('guess', best)
            return ('giveup', None)
        if len(self.asked) >= MAX_ASKED:
            tail = self._tail_guesses()
            if tail == 0 or (strong and tail - 1 < END_GUESSES):
                return ('guess', best)
            return ('giveup', None)
        if c >= MIN_GUESS_Q:
            need = min(GUESS_CAP, GUESS_P + GUESS_STEP * self.wrong)
            if p1 >= need:
                return ('guess', best)
        q = self.choose_question()
        if q is None or (self.best_score < MIN_MI and c >= 8):
            tail = self._tail_guesses()
            if tail == 0 or (strong and tail < END_GUESSES):
                return ('guess', best)
            return ('giveup', None)
        return ('ask', q)

    # ---------------------------------------------------------- actions
    def _push(self, ev):
        self.events.append(ev)
        self._apply(ev)

    def answer_kind(self, kind):
        """Record the kind screen answer: kind index 0..6 or None (Not sure). ValueError if
        a kind event already exists or kind is out of range."""
        if self.kind_answer != 'unset' or [e for e in self.events if e[0] == 'k']:
            raise ValueError('kind already answered')
        if kind is not None and not (isinstance(kind, int) and 0 <= kind < len(KINDS)):
            raise ValueError('bad kind %r' % (kind,))
        self._push(('k', kind))

    def answer(self, qid, value):
        """Record an answer. ValueError for a value not in ANSWERS or a qid out of range."""
        if value not in ANSWERS:
            raise ValueError('bad answer %r' % (value,))
        if not (0 <= qid < self.model.nq):
            raise ValueError('bad question %r' % (qid,))
        self._push(('a', qid, float(value)))

    def guess_result(self, oid, correct):
        """Record whether the guess oid was right."""
        if not (0 <= oid < self.model.n):
            raise ValueError('bad object %r' % (oid,))
        self._push(('g', oid, bool(correct)))

    def can_undo(self):
        """True if there is an event to undo."""
        return bool(self.events)

    def undo(self):
        """Drop the last event and replay. No-op without events."""
        if self.events:
            self.events.pop()
            self._replay()

    # ---------------------------------------------------------- after the game
    def contradictions(self, oid, limit=2):
        """[(qid, value, p)] answers that disagree strongly with what the KB says about oid
        (DESIGN 4.7), biggest |t - p| first, at most limit. Call before learning."""
        out = []
        for i, q in enumerate(self.order):
            v = self.asked[q]
            t = share(v)
            p = self.model.p(oid, q)
            if (t >= 0.75 and p <= 0.25) or (t <= 0.25 and p >= 0.75):
                out.append((-abs(t - p), i, q, v, p))
        out.sort()
        return [(q, v, p) for _, i, q, v, p in out[:limit]]

    def learn_deltas(self, scale=1):
        """[(qid, dyes, dno)] quarter-votes for every answered question in asking order,
        Don't know left out: dyes = int(round(4 * t)) * scale, dno = (4 - round(4t)) * scale."""
        out = []
        for q in self.order:
            v = self.asked[q]
            if v == UNSURE:
                continue
            y = int(round(4 * share(v)))
            out.append((q, y * scale, (4 - y) * scale))
        return out

    def apply_learning(self, oid, scale=1):
        """Apply learn_deltas(scale) to the model (Model.learn_cell) and bump
        model.played[oid] (and model.won[oid] if self.won == oid). Returns the deltas so
        the store can persist them."""
        m = self.model
        deltas = self.learn_deltas(scale)
        for q, dy, dn in deltas:
            m.learn_cell(oid, q, dy, dn)
        m.played[oid] += 1
        if self.won == oid:
            m.won[oid] += 1
        return deltas

    def new_object_row(self, kind):
        """Prior row (bytearray(nq)) for a thing the player is about to teach (DESIGN 4.8):
        KNN_BLEND * weighted mean over the top live candidates (at most KNN_MAX, by
        weight) + (1 - KNN_BLEND) * kdef[q][kind], quantized."""
        m = self.model
        nq = m.nq
        oids, ws = self.candidates()
        w, W, _ = self.weights()
        top = [o for o in oids if o not in self.excluded and w[o] > 0]
        # candidates() lists the top set first (by weight), samples after
        seen = set()
        uniq = []
        for o in top:
            if o not in seen:
                seen.add(o)
                uniq.append(o)
        uniq.sort(key=lambda o: -w[o])
        uniq = uniq[:KNN_MAX]
        kd = [m.kdef[q][kind] / LEVELS for q in range(nq)]
        if not uniq:
            return bytearray([quantize(p) for p in kd])
        tw = sum([w[o] for o in uniq])
        mean = [0.0] * nq
        for o in uniq:
            f = w[o] / tw
            row = m.rows[o]
            mean = [a + f * b for a, b in _zip(mean, row)]
        return bytearray([quantize(KNN_BLEND * a / LEVELS + (1.0 - KNN_BLEND) * b)
                          for a, b in zip(mean, kd)])

    def infer_kind(self):
        """Kind index for a taught thing when the kind answer was Not sure or unset:
        kind_answer if it is an index; else the kind whose root question got the strongest
        yes among the answers (ties: KINDS order); else 6 ('O')."""
        if isinstance(self.kind_answer, int) and not isinstance(self.kind_answer, bool):
            return self.kind_answer
        best, bk = 0.0, 6
        for k, roots in enumerate(self.model.roots):
            for q in roots:
                v = self.asked.get(q)
                if v is not None and v > best:
                    best, bk = v, k
        return bk

    def answers_compact(self):
        """'qid:v,qid:v' for the games table, v = int(round(value * 2)) (-2..2), in asking
        order; the kind event is written as 'k:<idx>' or 'k:-' first when present."""
        parts = []
        if self.kind_answer != 'unset':
            parts.append('k:-' if self.kind_answer is None else 'k:%d' % self.kind_answer)
        for q in self.order:
            parts.append('%d:%d' % (q, int(round(self.asked[q] * 2))))
        return ','.join(parts)


PT, HB, LT = make_tables(EPS)
