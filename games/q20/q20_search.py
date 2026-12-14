# -*- coding: utf-8 -*-
"""Name search for 20 Questions v2: autocomplete and typo-tolerant lookup.

Typing on a car touchscreen is slow, so the keyboard shows up to 4 suggestions after
each key. "ala" finds Aladdin, "potter" finds Harry Potter, and "alladin" still finds
Aladdin. Python 2.6+ and 3.x. Budgets: DESIGN.md section 8 (warm search <= 5 ms on the
host, index build <= 150 ms, built lazily the first time the keyboard opens).
"""
from __future__ import division

import bisect
import unicodedata

ARTICLES = (u'the ', u'a ', u'an ')
FUZZY_MAX = 300                 # at most this many fuzzy candidates get the distance check
CACHE_MAX = 256

try:
    _unicode = unicode          # noqa: F821  (py2)
except NameError:               # py3
    _unicode = str


def _u(s):
    """Return s as unicode text on Python 2 and 3."""
    if isinstance(s, _unicode):
        return s
    if isinstance(s, (bytes, bytearray)):
        return bytes(s).decode('utf-8', 'replace')
    return _unicode(s)


def normalize(s):
    """Search key: NFKD, combining marks dropped (é -> e), lowercase, '&' -> ' and ',
    every char that is not a letter or digit -> space, spaces collapsed, stripped.
    'The Doctor' -> 'the doctor', 'Pokémon' -> 'pokemon', 'R2-D2' -> 'r2 d2'."""
    s = unicodedata.normalize('NFKD', _u(s))
    out = []
    combining = unicodedata.combining
    for ch in s:
        if combining(ch):
            continue
        if ch == u'&':
            out.append(u' and ')
        elif ch.isalnum():
            out.append(ch.lower())
        else:
            out.append(u' ')
    return u' '.join(u''.join(out).split())


def strip_article(key):
    """Normalized key without a leading 'the '/'a '/'an ' ('the doctor' -> 'doctor')."""
    for a in ARTICLES:
        if key.startswith(a) and len(key) > len(a):
            return key[len(a):]
    return key


def compact(key):
    """Normalized key without spaces ('r2 d2' -> 'r2d2'), so 'r2d2' and 'spider man'
    find 'R2-D2' and 'Spider-Man'."""
    return key.replace(u' ', u'')


def bigrams(key):
    """Set of 2-letter substrings of '^' + compact(key) + '$'."""
    s = u'^' + compact(key) + u'$'
    return set([s[i:i + 2] for i in range(len(s) - 1)])


def bounded_distance(a, b, k):
    """Optimal-string-alignment (Damerau) distance between a and b if <= k, else k + 1.
    Returns early: when abs(len(a) - len(b)) > k, and as soon as a whole DP row is > k."""
    la, lb = len(a), len(b)
    if abs(la - lb) > k:
        return k + 1
    row = _osa_rows(a, b, k)
    if row is None:
        return k + 1
    d = row[lb]
    return d if d <= k else k + 1


def _osa_rows(a, b, k):
    """Last DP row of the OSA distance of a against every prefix of b (row[j] =
    distance(a, b[:j])), or None as soon as a whole row exceeds k."""
    lb = len(b)
    prev2 = None
    prev = list(range(lb + 1))
    for i in range(1, len(a) + 1):
        ca = a[i - 1]
        cur = [i] + [0] * lb
        for j in range(1, lb + 1):
            cb = b[j - 1]
            cost = 0 if ca == cb else 1
            v = prev[j - 1] + cost
            x = prev[j] + 1
            if x < v:
                v = x
            x = cur[j - 1] + 1
            if x < v:
                v = x
            if (prev2 is not None and j > 1 and ca == b[j - 2] and a[i - 2] == cb
                    and prev2[j - 2] + 1 < v):
                v = prev2[j - 2] + 1
            cur[j] = v
        if min(cur) > k:
            return None
        prev2, prev = prev, cur
    return prev


def prefix_distance(q, s, k):
    """Smallest OSA distance between q and a prefix of s whose length is within k of
    len(q) (s is cut to len(q) + k chars), if <= k, else k + 1. Used by the fuzzy tier:
    'alladi' is 1 edit from 'aladdi', a prefix of 'aladdin'."""
    lq = len(q)
    s = s[:lq + k]
    if len(s) < lq - k:
        return k + 1
    row = _osa_rows(q, s, k)
    if row is None:
        return k + 1
    lo = max(0, lq - k)
    d = min(row[lo:])
    return d if d <= k else k + 1


def keys_of(key):
    """(full keys, word-suffix keys) of one normalized alias: full = the key, its form
    without article and its compact form (deduped); suffixes = every word suffix
    ('harry potter' -> 'potter') not already a full key."""
    full = [key]
    na = strip_article(key)
    if na != key:
        full.append(na)
    c = compact(key)
    if c not in full:
        full.append(c)
    words = key.split(u' ')
    suf = []
    for i in range(1, len(words)):
        s = u' '.join(words[i:])
        if s not in full and s not in suf:
            suf.append(s)
    return full, suf


def fuzzy_keys(key):
    """Compact keys the fuzzy tier compares against: the alias, the alias without its
    article, and its word suffixes."""
    full, suf = keys_of(key)
    out = []
    for k in [key, strip_article(key)] + suf:
        c = compact(k)
        if c not in out:
            out.append(c)
    return out


def index_rows(oid, alias):
    """Rows for the SQL name index (q20_store.NameSearch) of one alias, or None when it
    has no letters or digits: (key, nkey rows [(key, tier, alen, oid)], fuzzy rows
    [(compact key, alen, [bigram, ...])]). Tier 1 = full keys, 2 = word suffixes."""
    key = normalize(alias)
    if not key:
        return None
    alen = len(key)
    full, suf = keys_of(key)
    nk = [(k, 1, alen, oid) for k in full] + [(k, 2, alen, oid) for k in suf]
    fz = [(c, alen, sorted(bigrams(c))) for c in fuzzy_keys(key)]
    return key, nk, fz


def rank_key(best, bget, name):
    """Sort key shared by both indexes: tier, -boost, fuzzy distance, alias length, name."""
    return lambda o: (best[o][0], -bget(o), best[o][1], best[o][2], name(o), o)


def boost_getter(boost):
    """boost (None, dict or list of floats) -> callable(oid) -> float."""
    if boost is None:
        return lambda o: 0.0
    if isinstance(boost, dict):
        return lambda o: boost.get(o, 0.0)
    nb = len(boost)
    return lambda o: boost[o] if 0 <= o < nb else 0.0


class NameIndex(object):
    """Search over every alias of every thing, held in RAM. The game uses the SQL index
    (q20_store.NameSearch, same API) and falls back to this one on a database without
    the nkey/nfz/nbig tables; the tests use it as the reference.

    rows: [(oid, alias)] (Store.name_rows()); display: list of display names by oid,
    used to break ties alphabetically and to return names in exact()."""

    def __init__(self, rows, display):
        """Build the prefix index now: a sorted list of (key, oid) holding, for each alias,
        its normalized key, its key without article, its compact key and every word
        suffix ('harry potter' -> also 'potter'). The fuzzy index (bigram -> list of alias
        ids) is built on the first fuzzy search (_build_fuzzy)."""
        self.display = list(display)
        self._lower = None
        self.aliases = []           # alias id -> (oid, full key)
        self._ent = []              # sorted (key, tier, alias length, oid); tier 1 / 2
        self._exact = {}            # key (normalized / no article / compact) -> [oids]
        self._fuzzy = None          # bigram -> [fuzzy key ids]
        self._fkeys = []            # fuzzy key id -> (oid, compact key, alias length)
        self._cache = {}
        ent = []
        for oid, alias in rows:
            self._add_alias(oid, alias, ent)
        ent.sort()
        self._ent = ent

    def _keys_of(self, key):
        """(full keys, word-suffix keys) of one normalized alias (keys_of())."""
        return keys_of(key)

    def _add_alias(self, oid, alias, ent):
        key = normalize(alias)
        if not key:
            return None
        self.aliases.append((oid, key))
        alen = len(key)
        full, suf = self._keys_of(key)
        for k in full:
            ent.append((k, 1, alen, oid))
        for k in suf:
            ent.append((k, 2, alen, oid))
        for k in (key, strip_article(key), compact(key)):
            lst = self._exact.setdefault(k, [])
            if oid not in lst:
                lst.append(oid)
        return key

    def _display_key(self, oid):
        if oid < len(self.display):
            return normalize(self.display[oid])
        return u''

    def add(self, oid, alias):
        """Add one alias (a taught thing) to both indexes (if the fuzzy one exists).
        Clears the result cache."""
        while len(self.display) <= oid:
            self.display.append(u'')
        if not self.display[oid]:
            self.display[oid] = _u(alias)
        ent = []
        key = self._add_alias(oid, alias, ent)
        for e in ent:
            bisect.insort(self._ent, e)
        if key is not None and self._fuzzy is not None:
            self._add_fuzzy(oid, key)
        self._lower = None
        self._cache = {}

    def _add_fuzzy(self, oid, key):
        alen = len(key)
        for c in fuzzy_keys(key):
            fid = len(self._fkeys)
            self._fkeys.append((oid, c, alen))
            for bg in bigrams(c):
                lst = self._fuzzy.get(bg)
                if lst is None:
                    self._fuzzy[bg] = [fid]
                else:
                    lst.append(fid)

    def _build_fuzzy(self):
        """Bigram inverted index over the full normalized aliases."""
        self._fuzzy = {}
        self._fkeys = []
        for oid, key in self.aliases:
            self._add_fuzzy(oid, key)

    def exact(self, query):
        """oid whose alias equals query after normalize() (or after strip_article on both
        sides, or compact on both sides), else None. Prefer the lowest oid on ties."""
        k = normalize(query)
        if not k:
            return None
        found = []
        for kk in (k, strip_article(k), compact(k)):
            found.extend(self._exact.get(kk, ()))
        return min(found) if found else None

    def _name(self, oid):
        if self._lower is None:
            self._lower = [normalize(d) for d in self.display]
        if oid < len(self._lower):
            return self._lower[oid]
        return u''

    def search(self, query, limit=4, boost=None):
        """Up to limit distinct oids for the keyboard suggestions.

        Tiers (best first): exact match; prefix of a full key; prefix of a word suffix;
        fuzzy (only when the query has >= 3 chars and fewer than limit results so far:
        candidates share >= len(bigrams(q)) - 2 * k bigrams, then bounded_distance <= k
        against the alias key cut to len(query) + k chars, k = 1 for <= 5 chars else 2).
        Inside a tier: higher boost[oid] first (boost: dict or list of floats, e.g. the
        game posterior), then shorter alias, then display name. Empty query -> [].
        Results are cached per (query, limit) until add() is called, but the boost is
        part of the key only by identity (pass the same object for the same game).
        Fuzzy details: keys are compared without spaces (compact), the distance is the
        best over the alias prefixes within k of the query length (prefix_distance), word
        suffixes are indexed too ('poter' -> Harry Potter), and inside the fuzzy tier the
        distance breaks boost ties before the alias length."""
        q = normalize(query)
        if not q or limit <= 0:
            return []
        ck = (q, limit, id(boost) if boost is not None else None)
        hit = self._cache.get(ck)
        if hit is not None:
            return list(hit)
        bget = boost_getter(boost)
        best = {}                       # oid -> (tier, dist, alias length)
        cq = compact(q)
        for kk in (q, strip_article(q), cq):
            for o in self._exact.get(kk, ()):
                best[o] = (0, 0, len(kk))
        ent = self._ent
        for qq in ((q, cq) if cq != q else (q,)):
            i = bisect.bisect_left(ent, (qq,))
            n = len(ent)
            while i < n:
                e = ent[i]
                if not e[0].startswith(qq):
                    break
                cur = best.get(e[3])
                t = (e[1], 0, e[2])
                if cur is None or t < cur:
                    best[e[3]] = t
                i += 1
        if len(q) >= 3 and len(best) < limit:
            self._fuzzy_into(cq, best)
        order = sorted(best, key=rank_key(best, bget, self._name))
        res = order[:limit]
        if len(self._cache) > CACHE_MAX:
            self._cache = {}
        self._cache[ck] = tuple(res)
        return res

    def _fuzzy_into(self, cq, best):
        if self._fuzzy is None:
            self._build_fuzzy()
        k = 1 if len(cq) <= 5 else 2
        bq = bigrams(cq)
        need = len(bq) - 2 * k
        if need < 1:
            need = 1
        counts = {}
        get = counts.get
        for bg in bq:
            for fid in self._fuzzy.get(bg, ()):
                counts[fid] = get(fid, 0) + 1
        cands = [fid for fid, c in counts.items() if c >= need]
        if len(cands) > FUZZY_MAX:
            cands.sort(key=lambda f: -counts[f])
            cands = cands[:FUZZY_MAX]
        fkeys = self._fkeys
        for fid in cands:
            oid, key, alen = fkeys[fid]
            if oid in best and best[oid][0] < 3:
                continue
            d = prefix_distance(cq, key, k)
            if d <= k:
                t = (3, d, alen)
                cur = best.get(oid)
                if cur is None or t < cur:
                    best[oid] = t
