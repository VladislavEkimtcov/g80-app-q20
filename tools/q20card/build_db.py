#!/usr/bin/env python3
"""Compile the 20 Questions v2 seed (games/q20/seed/*.q20) into q20_base.db.

    build_db.py [--seed DIR] [--out PATH] [--report] [--strict] [--no-book]

Seed language: games/q20/DESIGN.md section 5. Database: section 6. Prints the
validation report (5.3) always in short form (counts, errors, number of twins/weak
entries); --report prints every warning. Exit status 1 on any error, and with --strict
also on twins. Writes PATH + '.tmp' and renames it, so a failed build never leaves a
half-written database. The question vocabulary file is the one named 00_*.q20.

Runs on the Mac (python3); it imports games/q20/q20_engine.py and q20_search.py for
quantize(), normalize() and the opening book (4.5).
"""
import argparse
import collections
import datetime
import hashlib
import os
import random
import sqlite3
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, os.path.join(REPO, 'games', 'q20'))
import q20_engine as E      # noqa: E402
import q20_search as S      # noqa: E402
import q20_store as ST      # noqa: E402

SEED_DIR = os.path.join(REPO, 'games', 'q20', 'seed')
OUT = os.path.join(REPO, 'build', 'cache', 'q20_base.db')
STRENGTH = {'': 0.95, '?': 0.75, '~': 0.5, '-?': 0.25, '-': 0.05}
IMPLY_MIN = 0.70
DESC_MAX = 110
WEAK_FACTS = 8
# part of build_id: bump when the database layout changes, so learned DBs get migrated
# (3 = SQL name index tables nkey/nfz/nbig, 1 KB pages)
BUILD_FORMAT = 3
POP = {'': 1.0, '*': 3.0, '**': 9.0}
SIGN_HI = E.quantize(0.7)       # sign vectors (5.3): p >= .7 -> +, p <= .3 -> -
SIGN_LO = E.quantize(0.3)


class SeedError(Exception):
    """One error, with its position: str(e) == 'file:line: message'."""


class Seed(object):
    """Everything parsed from the seed files.

      questions   [{key, scope, defaults: (in_scope, {K: p}, out), text}] in file order
      key2q       {key: qid}
      macros      {name: [token, ...]}
      implies     {source tag: [token, ...]}   ('@P'... included)
      classes     [{name, kind (0..6), tags: [token...], file, line}]
      items       [{names: [display, alias...], pop, cls (index), tags, desc, file, line}]
      errors, warnings   lists of 'file:line: message' strings
      text_hash   sha1 hex of BUILD_FORMAT + every seed file's bytes (sorted names), for
                build_id
    """

    def __init__(self):
        """Empty seed (fields above, empty)."""
        self.questions = []
        self.key2q = {}
        self.macros = {}
        self.implies = {}
        self.classes = []
        self.items = []
        self.errors = []
        self.warnings = []
        self.text_hash = ''
        self.class_names = {}
        self.imply_pos = {}         # source tag -> 'file:line'


def _num(s):
    v = float(s)
    if not (0.0 <= v <= 1.0):
        raise ValueError('value %s outside 0..1' % s)
    return v


def parse_defaults(s):
    """'.05,C=.85,out=.2' -> (0.05, {'C': 0.85}, 0.2); out defaults to 0.03. ValueError
    on a bad number, an unknown kind letter or a value outside 0..1."""
    parts = s.split(',')
    if not parts or not parts[0]:
        raise ValueError('empty defaults')
    in_scope = _num(parts[0])
    over = {}
    out = 0.03
    for p in parts[1:]:
        if '=' not in p:
            raise ValueError('bad default %r' % p)
        k, v = p.split('=', 1)
        if k == 'out':
            out = _num(v)
        elif len(k) == 1 and k in E.KINDS:
            over[k] = _num(v)
        else:
            raise ValueError('unknown kind letter %r' % k)
    return in_scope, over, out


def kdef_for(question):
    """bytearray(7): the default byte for each kind (DESIGN 5.1): override, else in-scope
    value when the kind letter is in scope (or scope is '*'), else out."""
    in_scope, over, out = question['defaults']
    scope = question['scope']
    res = bytearray(7)
    for i, k in enumerate(E.KINDS):
        if k in over:
            p = over[k]
        elif scope == '*' or k in scope:
            p = in_scope
        else:
            p = out
        res[i] = E.quantize(p)
    return res


def parse_tag(tok):
    """'key' / 'key?' / '~key' / '-key?' / '-key' / 'key=.6' -> (key, p, modified) where
    modified is False only for the plain 'key' form. ValueError on an empty key or a bad
    number."""
    if '=' in tok:
        key, v = tok.split('=', 1)
        if not key or key[0] in '-~' or key.endswith('?'):
            raise ValueError('bad tag %r' % tok)
        return key, _num(v), True
    if tok.startswith('~'):
        key = tok[1:]
        if key.endswith('?'):
            raise ValueError('bad tag %r' % tok)
        p = STRENGTH['~']
    elif tok.startswith('-'):
        key = tok[1:]
        if key.endswith('?'):
            key, p = key[:-1], STRENGTH['-?']
        else:
            p = STRENGTH['-']
    elif tok.endswith('?'):
        key, p = tok[:-1], STRENGTH['?']
    else:
        key, p = tok, STRENGTH['']
        if not key:
            raise ValueError('empty tag')
        return key, p, False
    if not key or key[0] in '-~?' or '?' in key:
        raise ValueError('bad tag %r' % tok)
    return key, p, True


def _pos(path, line):
    return '%s:%d' % (os.path.basename(path), line)


def _check_tokens(seed, tokens, where):
    """Errors for tokens that are not question keys or macros (or macros modified)."""
    ok = True
    for tok in tokens:
        try:
            key, p, mod = parse_tag(tok)
        except ValueError as e:
            seed.errors.append('%s: %s' % (where, e))
            ok = False
            continue
        if key in seed.macros:
            if mod:
                seed.errors.append('%s: macro %r used with a modifier (%s)' % (where, key, tok))
                ok = False
        elif key not in seed.key2q:
            seed.errors.append('%s: unknown tag %r' % (where, key))
            ok = False
    return ok


def read_vocab(seed, path):
    """Parse the ?, = and > lines of the vocabulary file into seed (DESIGN 5.1). Errors go
    to seed.errors with file:line. Checks: duplicate key, bad scope letter, macro name
    clashing with a key, implication tokens that are neither keys nor macros (macros
    may be used inside implications and are expanded)."""
    later = []
    with open(path, encoding='utf-8') as f:
        for ln, raw in enumerate(f, 1):
            line = raw.rstrip('\r\n')
            s = line.strip()
            if not s or s.startswith('#'):
                continue
            where = _pos(path, ln)
            if s.startswith('?'):
                parts = s[1:].split(None, 3)
                if len(parts) < 4:
                    seed.errors.append('%s: question needs key, scope, defaults and text' % where)
                    continue
                key, scope, defs, text = parts
                if key in seed.key2q:
                    seed.errors.append('%s: duplicate question key %r' % (where, key))
                    continue
                if scope != '*' and (not scope or [c for c in scope if c not in E.KINDS]):
                    seed.errors.append('%s: bad scope %r' % (where, scope))
                    continue
                try:
                    d = parse_defaults(defs)
                except ValueError as e:
                    seed.errors.append('%s: bad defaults %r: %s' % (where, defs, e))
                    continue
                seed.key2q[key] = len(seed.questions)
                seed.questions.append({'key': key, 'scope': scope, 'defaults': d,
                                       'text': text, 'pos': where})
            elif s.startswith('='):
                parts = s[1:].split()
                if len(parts) < 2:
                    seed.errors.append('%s: macro needs a name and tags' % where)
                    continue
                later.append(('=', parts[0], parts[1:], where))
            elif s.startswith('>'):
                parts = s[1:].split()
                if len(parts) < 2:
                    seed.errors.append('%s: implication needs a source and tags' % where)
                    continue
                later.append(('>', parts[0], parts[1:], where))
            else:
                seed.errors.append('%s: not a ?, = or > line' % where)
    for typ, name, toks, where in later:
        if typ == '=':
            if name in seed.key2q:
                seed.errors.append('%s: macro %r clashes with a question key' % (where, name))
            elif name in seed.macros:
                seed.errors.append('%s: duplicate macro %r' % (where, name))
            else:
                seed.macros[name] = toks
    for name, toks in seed.macros.items():
        for tok in toks:
            try:
                key, p, mod = parse_tag(tok)
            except ValueError as e:
                seed.errors.append('%s: macro %s: %s' % (path, name, e))
                continue
            if key not in seed.key2q:
                seed.errors.append('%s: macro %s: unknown key %r' % (os.path.basename(path),
                                                                     name, key))
    for typ, name, toks, where in later:
        if typ != '>':
            continue
        if name.startswith('@'):
            if len(name) != 2 or name[1] not in E.KINDS:
                seed.errors.append('%s: bad kind implication %r' % (where, name))
                continue
        elif name not in seed.key2q:
            seed.errors.append('%s: implication source %r is not a question key' % (where, name))
            continue
        if not _check_tokens(seed, toks, where):
            continue
        if name in seed.implies:
            seed.implies[name] = seed.implies[name] + toks
        else:
            seed.implies[name] = list(toks)
            seed.imply_pos[name] = where


def read_items(seed, path):
    """Parse == headers and item lines of one thing file into seed (DESIGN 5.2).
    Strips the trailing newline, skips blank and '#' lines. Every unknown tag, macro with
    a modifier, item before a header and bad header is an error with file:line."""
    cur = None
    with open(path, encoding='utf-8') as f:
        for ln, raw in enumerate(f, 1):
            line = raw.rstrip('\r\n')
            s = line.strip()
            if not s or s.startswith('#'):
                continue
            where = _pos(path, ln)
            if s.startswith('=='):
                body = s[2:].strip()
                tags = []
                if ' : ' in body:
                    body, t = body.split(' : ', 1)
                    tags = t.split()
                elif body.endswith(' :'):
                    body = body[:-2]
                parts = body.split(None, 1)
                if len(parts) != 2 or len(parts[0]) != 1 or parts[0] not in E.KINDS:
                    seed.errors.append('%s: bad header (want "== <K> <Class name> [: tags]")'
                                       % where)
                    cur = None
                    continue
                kind, name = parts[0], parts[1].strip()
                if name in seed.class_names:
                    seed.errors.append('%s: duplicate class name %r (first at %s)'
                                       % (where, name, seed.class_names[name]))
                    cur = None
                    continue
                _check_tokens(seed, tags, where)
                seed.class_names[name] = where
                cur = len(seed.classes)
                seed.classes.append({'name': name, 'kind': E.KINDS.index(kind), 'tags': tags,
                                     'file': os.path.basename(path), 'line': ln})
                continue
            if cur is None:
                seed.errors.append('%s: item before any (valid) == header' % where)
                continue
            desc = ''
            body = s
            if ' ; ' in body:
                body, desc = body.split(' ; ', 1)
                desc = desc.strip()
            tags = []
            if ' : ' in body:
                body, t = body.split(' : ', 1)
                tags = t.split()
            pop = ''
            if body.startswith('**'):
                pop, body = '**', body[2:]
            elif body.startswith('*'):
                pop, body = '*', body[1:]
            names = [n.strip() for n in body.split(' | ')]
            if not names or not names[0] or [n for n in names if not n]:
                seed.errors.append('%s: empty name' % where)
                continue
            if not S.normalize(names[0]):
                seed.errors.append('%s: name %r has no letters or digits' % (where, names[0]))
                continue
            _check_tokens(seed, tags, where)
            seed.items.append({'names': names, 'pop': POP[pop], 'cls': cur, 'tags': tags,
                               'desc': desc, 'file': os.path.basename(path), 'line': ln})


def read_seed(seed_dir=SEED_DIR):
    """Read every *.q20 in sorted order: the 00_ file with read_vocab, the rest with
    read_items. Then checks duplicate display names (normalized, across all files) and
    descriptions over DESC_MAX (warning). Returns the Seed."""
    seed = Seed()
    files = sorted([f for f in os.listdir(seed_dir) if f.endswith('.q20')])
    h = hashlib.sha1()
    h.update(('format %s\0' % BUILD_FORMAT).encode('utf-8'))
    vocab = [f for f in files if f.startswith('00_')]
    if len(vocab) != 1:
        seed.errors.append('%s: need exactly one 00_*.q20 vocabulary file, found %d'
                           % (seed_dir, len(vocab)))
    for f in files:
        p = os.path.join(seed_dir, f)
        with open(p, 'rb') as fh:
            data = fh.read()
        h.update(f.encode('utf-8') + b'\0' + data + b'\0')
        try:
            data.decode('utf-8')
        except UnicodeDecodeError as e:
            seed.errors.append('%s:0: not UTF-8 (%s)' % (f, e))
            continue
        if f.startswith('00_'):
            read_vocab(seed, p)
    for f in files:
        if not f.startswith('00_'):
            try:
                read_items(seed, os.path.join(seed_dir, f))
            except UnicodeDecodeError:
                pass
    seed.text_hash = h.hexdigest()
    seen = {}
    for it in seed.items:
        k = S.normalize(it['names'][0])
        where = '%s:%d' % (it['file'], it['line'])
        if k in seen:
            seed.errors.append('%s: duplicate display name %r (first at %s)'
                               % (where, it['names'][0], seen[k]))
        else:
            seen[k] = where
        if len(it['desc']) > DESC_MAX:
            seed.warnings.append('%s: description is %d characters (max %d): %s'
                                 % (where, len(it['desc']), DESC_MAX, it['names'][0]))
    _check_cycles(seed)
    return seed


def expand(seed, tokens):
    """[(key, p, explicit_rank)] for a token list, macros expanded in place, later tokens
    overriding earlier ones for the same key."""
    vals = collections.OrderedDict()
    rank = 0

    def put(tok, depth):
        nonlocal rank
        try:
            key, p, mod = parse_tag(tok)
        except ValueError:
            return
        if key in seed.macros and not mod and depth < 4:
            for t in seed.macros[key]:
                put(t, depth + 1)
            return
        if key not in seed.key2q:
            return
        if key in vals:
            del vals[key]
        vals[key] = (p, rank)
        rank += 1

    for tok in tokens:
        put(tok, 0)
    return [(k, v[0], v[1]) for k, v in vals.items()]


def _implied(seed, sources, skip):
    """BFS over the implications (DESIGN 5.1): sources [(tag, p)] in order. Returns
    an ordered {key: p} of implied values for keys not in skip (first value wins)."""
    out = collections.OrderedDict()
    queue = collections.deque()
    for s, p in sources:
        if p >= IMPLY_MIN and s in seed.implies:
            queue.append((s, p))
    exp = {}
    while queue:
        s, ps = queue.popleft()
        f = min(1.0, (ps - 0.5) / 0.45)
        lst = exp.get(s)
        if lst is None:
            lst = exp[s] = expand(seed, seed.implies[s])
        for key, pspec, _ in lst:
            if key in skip or key in out:
                continue
            pi = 0.5 + (pspec - 0.5) * f
            out[key] = pi
            if pi >= IMPLY_MIN and key in seed.implies:
                queue.append((key, pi))
    return out


def _check_cycles(seed):
    """An implication chain that leads back to its source: error if it would change the
    source's value (it can't, first value wins, but the seed is then contradictory),
    warning if harmless."""
    for s in sorted(seed.implies):
        if s.startswith('@'):
            continue
        got = _implied(seed, [(s, 0.95)], skip=set())
        if s in got:
            v = got[s]
            where = seed.imply_pos.get(s, '00_questions.q20:0')
            if abs(v - 0.95) > 0.25:
                seed.errors.append('%s: implication cycle: %s leads back to %s=%.2f'
                                   % (where, s, s, v))
            else:
                seed.warnings.append('%s: harmless implication cycle through %s' % (where, s))


def resolve_item(seed, item):
    """Row of probabilities (list of floats, one per question) for one item, by the
    precedence in DESIGN 5.2: item tags > class tags > implications (BFS from item tags,
    then class tags, then '@<kind>'; first value wins; implied strength formula 5.1;
    only sources with p >= IMPLY_MIN fire) > kdef. Also returns the number of cells set
    by tags or implications (the 'facts' count for the weak-entry warning)."""
    cls = seed.classes[item['cls']]
    kind = cls['kind']
    vals = collections.OrderedDict()
    for key, p, _ in expand(seed, item['tags']):
        vals[key] = p
    item_keys = list(vals)
    for key, p, _ in expand(seed, cls['tags']):
        if key not in item_keys:
            vals[key] = p
    sources = list(vals.items()) + [('@' + E.KINDS[kind], 0.95)]
    implied = _implied(seed, sources, skip=vals)
    row = []
    for qid, q in enumerate(seed.questions):
        k = q['key']
        if k in vals:
            row.append(vals[k])
        elif k in implied:
            row.append(implied[k])
        else:
            row.append(seed._kdef[qid][kind] / E.LEVELS)
    return row, len(vals) + len(implied)


def resolve_all(seed):
    """(rows, facts): rows[o] = bytearray of quantized p for every item, facts[o] = count."""
    seed._kdef = [kdef_for(q) for q in seed.questions]
    rows, facts = [], []
    for it in seed.items:
        r, n = resolve_item(seed, it)
        rows.append(bytearray([E.quantize(p) for p in r]))
        facts.append(n)
    return rows, facts


def _signs(row):
    return bytes([2 if b >= SIGN_HI else 0 if b <= SIGN_LO else 1 for b in row])


def find_twins(seed, rows):
    """(twins, near): twins = groups (lists of oids, same kind) with identical sign vectors
    (p >= .7 -> +1, p <= .3 -> -1, else 0); near = pairs that differ in exactly one
    position (found by hashing each vector with one position masked out). Returns lists
    of name tuples for the report."""
    kinds = [seed.classes[it['cls']]['kind'] for it in seed.items]
    vecs = [_signs(r) for r in rows]
    groups = collections.OrderedDict()
    for o, v in enumerate(vecs):
        groups.setdefault((kinds[o], v), []).append(o)
    twins = []
    for (k, v), oids in groups.items():
        if len(oids) > 1:
            twins.append(tuple(seed.items[o]['names'][0] for o in oids))
    reps = [(k, v) for (k, v) in groups]
    near = []
    nq = len(seed.questions)
    for i in range(nq):
        b = collections.defaultdict(list)
        for k, v in reps:
            b[(k, v[:i] + v[i + 1:])].append(v)
        for key, vs in b.items():
            if len(vs) < 2:
                continue
            for x in range(len(vs)):
                for y in range(x + 1, len(vs)):
                    a = groups[(key[0], vs[x])][0]
                    c = groups[(key[0], vs[y])][0]
                    near.append((seed.items[a]['names'][0], seed.items[c]['names'][0],
                                 seed.questions[i]['key']))
    return twins, near


def report(seed, rows, facts, twins, near, full=False):
    """Print the validation report (DESIGN 5.3): counts per kind and per class, errors,
    weak entries, unused questions, twins and near-twins (all of them with full=True,
    else the counts and the first 10)."""
    lim = None if full else 10

    def show(title, lst):
        print('%s: %d' % (title, len(lst)))
        for x in lst[:lim]:
            print('  ' + x)
        if lim is not None and len(lst) > lim:
            print('  ... %d more (--report shows all)' % (len(lst) - lim))

    show('errors', seed.errors)
    weak = []
    for o, it in enumerate(seed.items):
        if o < len(facts) and facts[o] < WEAK_FACTS:
            weak.append('%s:%d: %s has only %d facts' % (it['file'], it['line'],
                                                         it['names'][0], facts[o]))
    unused = []
    if rows:
        hi = SIGN_HI
        for q, qq in enumerate(seed.questions):
            if not [r for r in rows if r[q] >= hi]:
                unused.append('%s: no thing answers ?%s with yes' % (qq['pos'], qq['key']))
    show('warnings', seed.warnings)
    show('weak entries (< %d facts)' % WEAK_FACTS, weak)
    show('questions nobody answers yes', unused)
    show('twins (same kind, same answers)', [' = '.join(t) for t in twins])
    show('near-twins (one answer apart)', ['%s ~ %s (only %s)' % n for n in near])
    per_kind = collections.Counter(seed.classes[it['cls']]['kind'] for it in seed.items)
    print('things: %d, questions: %d, classes: %d' % (len(seed.items), len(seed.questions),
                                                      len(seed.classes)))
    print('per kind: ' + ', '.join('%s %d' % (E.KINDS[k], per_kind.get(k, 0))
                                   for k in range(len(E.KINDS))))
    per_cls = collections.Counter(it['cls'] for it in seed.items)
    if full:
        for c, cl in enumerate(seed.classes):
            print('  %s %-40s %4d  (%s:%d)' % (E.KINDS[cl['kind']], cl['name'],
                                              per_cls.get(c, 0), cl['file'], cl['line']))
    return {'errors': len(seed.errors), 'warnings': len(seed.warnings), 'weak': len(weak),
            'unused': len(unused), 'twins': len(twins), 'near': len(near)}


def write_db(path, seed, rows):
    """Write the base database (DESIGN 6) to path + '.tmp' and rename it. meta:
    schema_version 2, build_id = text_hash[:12], built_at (UTC ISO), n_seed,
    n_questions, origin 'base', stats zero. Names: the display name and every alias, each
    with its normalized key (q20_search.normalize). Questions' kdef = kdef_for(question).
    VACUUM at the end. Returns the file size in bytes."""
    d = os.path.dirname(os.path.abspath(path))
    if not os.path.isdir(d):
        os.makedirs(d)
    tmp = path + '.tmp'
    if os.path.exists(tmp):
        os.remove(tmp)
    con = sqlite3.connect(tmp)
    try:
        con.isolation_level = None
        con.execute('PRAGMA journal_mode=DELETE')
        con.execute('PRAGMA page_size=1024')      # SQLite 3.7.13 default: cache_size=1000 ~ 1 MB
        con.execute('BEGIN')
        for stmt in ST.SCHEMA.split(';'):
            if stmt.strip():
                con.execute(stmt)
        nq, n = len(seed.questions), len(seed.items)
        meta = {'schema_version': str(ST.SCHEMA_VERSION), 'build_id': seed.text_hash[:12],
                'built_at': datetime.datetime.now(datetime.timezone.utc).strftime(
                    '%Y-%m-%dT%H:%M:%SZ'),
                'n_seed': str(n), 'n_questions': str(nq), 'origin': 'base'}
        for k in ST.STAT_KEYS:
            meta[k] = '0'
        con.executemany('INSERT INTO meta(key, value) VALUES (?, ?)', sorted(meta.items()))
        con.executemany(
            'INSERT INTO questions(qid, key, text, scope, kdef) VALUES (?, ?, ?, ?, ?)',
            [(i, q['key'], q['text'], q['scope'], sqlite3.Binary(bytes(kdef_for(q))))
             for i, q in enumerate(seed.questions)])
        con.executemany('INSERT INTO classes(cid, kind, name) VALUES (?, ?, ?)',
                        [(i, c['kind'], c['name']) for i, c in enumerate(seed.classes)])
        objs, names, descs = [], [], []
        for o, it in enumerate(seed.items):
            kind = seed.classes[it['cls']]['kind']
            objs.append((o, it['names'][0], kind, it['cls'], it['pop']))
            seen = set()
            for a in it['names']:
                if a in seen:
                    continue
                seen.add(a)
                names.append((S.normalize(a), o, a))
            if it['desc']:
                descs.append((o, it['desc']))
        con.executemany('INSERT INTO objects(oid, name, kind, cid, pop) VALUES (?, ?, ?, ?, ?)',
                        objs)
        con.executemany('INSERT INTO names(norm, oid, alias) VALUES (?, ?, ?)', names)
        for norm, o, a in names:            # SQL name index (q20_store.NameSearch)
            ST.insert_name_keys(con, o, a)
        con.executemany('INSERT INTO descs(oid, text) VALUES (?, ?)', descs)
        con.executemany('INSERT INTO orow(oid, p) VALUES (?, ?)',
                        [(o, sqlite3.Binary(bytes(r))) for o, r in enumerate(rows)])
        con.executemany('INSERT INTO qcol(qid, p) VALUES (?, ?)',
                        [(q, sqlite3.Binary(bytes(bytearray([r[q] for r in rows]))))
                         for q in range(nq)])
        con.execute('COMMIT')
        con.execute('VACUUM')
    finally:
        con.close()
    os.rename(tmp, path)
    return os.path.getsize(path)


def compute_book(path):
    """Fill table book (DESIGN 4.5) using the engine on the just-written DB: for each kind
    and Not sure, the top 3 of Game.question_scores() with recent=() and the stored
    played counts, then for each YES and NO answer to that state's best question, the top
    3 again. 24 rows: 'k<idx>', 'k-', '<prefix>|<qid>:1', '<prefix>|<qid>:-1'."""
    st = ST.Store(path)
    st.open()
    try:
        model = st.load_model()
        rows = []

        def enc(top):
            return ','.join('%d:%.6f' % (q, s) for s, q in top)

        for k in list(range(len(E.KINDS))) + [None]:
            g = E.Game(model, random.Random(0), recent=(), book=None)
            g.answer_kind(k)
            pk = g.prefix_key()
            top = g.question_scores(3)
            if not top:
                continue
            rows.append((pk, enc(top)))
            q = top[0][1]
            for v in (E.YES, E.NO):
                g.answer(q, v)
                t2 = g.question_scores(3)
                if t2:
                    rows.append((g.prefix_key(), enc(t2)))
                g.undo()
        con = st.con
        con.execute('BEGIN')
        con.execute('DELETE FROM book')
        con.executemany('INSERT INTO book(prefix, choices) VALUES (?, ?)', rows)
        con.execute('COMMIT')
        return len(rows)
    finally:
        st.close()


def build(seed_dir=SEED_DIR, out=OUT, full_report=False, strict=False, book=True,
          quiet=False):
    """Read, check, report and write. Returns (status, info dict)."""
    t0 = time.time()
    seed = read_seed(seed_dir)
    rows, facts = ([], [])
    if seed.questions:
        rows, facts = resolve_all(seed)
    twins, near = find_twins(seed, rows) if rows else ([], [])
    if quiet:
        import io
        import contextlib
        with contextlib.redirect_stdout(io.StringIO()):
            counts = report(seed, rows, facts, twins, near, full_report)
    else:
        counts = report(seed, rows, facts, twins, near, full_report)
    info = dict(counts)
    info['seed'] = seed
    if seed.errors:
        if not quiet:
            print('BUILD FAILED: %d errors; %s not written' % (len(seed.errors), out))
        return 1, info
    if strict and twins:
        if not quiet:
            print('BUILD FAILED (--strict): %d twin groups' % len(twins))
        return 1, info
    tmp = out + '.build'
    size = write_db(tmp, seed, rows)
    nbook = compute_book(tmp) if book else 0
    os.rename(tmp, out)
    size = os.path.getsize(out)
    info['size'] = size
    info['book'] = nbook
    if not quiet:
        print('wrote %s: %d things, %d questions, %d book rows, %.0f KB, build_id %s, %.1f s'
              % (out, len(seed.items), len(seed.questions), nbook, size / 1024.0,
                 seed.text_hash[:12], time.time() - t0))
    return 0, info


def main(argv):
    """CLI (module docstring). Returns the exit status."""
    ap = argparse.ArgumentParser(description='Compile the 20 Questions v2 seed.')
    ap.add_argument('--seed', default=SEED_DIR)
    ap.add_argument('--out', default=OUT)
    ap.add_argument('--report', action='store_true', help='print every warning')
    ap.add_argument('--strict', action='store_true', help='twins are errors too')
    ap.add_argument('--no-book', action='store_true', help='skip the opening book')
    a = ap.parse_args(argv)
    status, info = build(a.seed, a.out, a.report, a.strict, not a.no_book)
    return status


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
