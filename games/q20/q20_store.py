# -*- coding: utf-8 -*-
"""SQLite storage for 20 Questions v2 (Python 2.6+ and 3.x; SQLite 3.7.13 on the car).

The card holds two databases (DESIGN.md 6.1):
  q20_base.db  pristine, written by tools/q20card/build_db.py, replaced on every install
  q20.db       the learned one: a copy of base plus everything the games taught it

The only things read at startup are question rows, object rows, the p blobs and the
learn rows. Descriptions are read when needed (LRU cache). Stats and recent games are
kept in RAM and written in the same transaction that records the game.

Rules: DESIGN.md 1.1 (Python 2.6) and 1.2 (SQLite 3.7.13: no UPSERT, no CTE, no
WITHOUT ROWID; journal_mode=DELETE, synchronous=FULL).
"""
from __future__ import division

import os
import shutil
import sqlite3
import time
from operator import itemgetter as _itemgetter

import q20_engine as E

SCHEMA_VERSION = 2
GAMES_KEEP = 500
DESC_CACHE = 64
STAT_KEYS = ('games', 'me', 'you', 'qsum')

SCHEMA = """
CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);
CREATE TABLE questions(qid INTEGER PRIMARY KEY, key TEXT UNIQUE NOT NULL, text TEXT NOT NULL,
  scope TEXT NOT NULL, kdef BLOB NOT NULL, asked INTEGER NOT NULL DEFAULT 0,
  unsure INTEGER NOT NULL DEFAULT 0);
CREATE TABLE classes(cid INTEGER PRIMARY KEY, kind INTEGER NOT NULL, name TEXT NOT NULL);
CREATE TABLE objects(oid INTEGER PRIMARY KEY, name TEXT NOT NULL, kind INTEGER NOT NULL,
  cid INTEGER, pop REAL NOT NULL, played INTEGER NOT NULL DEFAULT 0,
  won INTEGER NOT NULL DEFAULT 0, taught INTEGER NOT NULL DEFAULT 0);
CREATE TABLE names(norm TEXT NOT NULL, oid INTEGER NOT NULL, alias TEXT NOT NULL);
CREATE INDEX names_norm ON names(norm);
CREATE TABLE descs(oid INTEGER PRIMARY KEY, text TEXT NOT NULL);
CREATE TABLE qcol(qid INTEGER PRIMARY KEY, p BLOB NOT NULL);
CREATE TABLE orow(oid INTEGER PRIMARY KEY, p BLOB NOT NULL);
CREATE TABLE learn(oid INTEGER NOT NULL, qid INTEGER NOT NULL, yes INTEGER NOT NULL,
  no INTEGER NOT NULL, PRIMARY KEY(oid, qid));
CREATE TABLE games(gid INTEGER PRIMARY KEY, t INTEGER NOT NULL, oid INTEGER,
  outcome TEXT NOT NULL, nq INTEGER NOT NULL, kind INTEGER, answers TEXT NOT NULL);
CREATE TABLE book(prefix TEXT PRIMARY KEY, choices TEXT NOT NULL);
CREATE TABLE nkey(key TEXT NOT NULL, tier INTEGER NOT NULL, alen INTEGER NOT NULL,
  oid INTEGER NOT NULL);
CREATE INDEX nkey_key ON nkey(key, tier, alen, oid);
CREATE INDEX nkey_oid ON nkey(oid);
CREATE TABLE nfz(fid INTEGER PRIMARY KEY, oid INTEGER NOT NULL, ckey TEXT NOT NULL,
  alen INTEGER NOT NULL);
CREATE TABLE nbig(bg TEXT NOT NULL, fid INTEGER NOT NULL);
CREATE INDEX nbig_bg ON nbig(bg, fid);
"""
NAME_TABLES = ('nkey', 'nfz', 'nbig')
PREFIX_MAX = 300                # prefix rows fetched per query form
BOOST_TOP = 48                  # posterior leaders whose keys are checked directly
FUZZY_SQL_MAX = 150             # fuzzy candidates that get the distance check
HI = u'\uffff'                  # key < q + HI: the prefix range (no LIKE)


import sys as _sys

PY2 = _sys.version_info[0] == 2
try:
    _unicode = unicode          # noqa: F821  (py2)
except NameError:               # py3
    _unicode = str


class StoreError(Exception):
    """Raised when neither the learned DB nor the base DB can be used."""


def _decode(b):
    try:
        return b.decode('utf-8')
    except UnicodeDecodeError:
        return b.decode('utf-8', 'replace')


try:
    from itertools import imap as _imap0     # py2: lazy map
except ImportError:
    _imap0 = map

if PY2:
    def _ba(b):
        """BLOB -> bytearray. Python 2.6 builds bytearray(buffer) byte by byte (1.3 s
        for the 3,879 orow blobs on the emulator); via str it is a memcpy (50 ms)."""
        return bytearray(str(b))

    from itertools import imap as _imap

    def _blobs(seq):
        """List of bytearrays from an iterable of BLOBs (see _ba), streamed: no list of
        the intermediate buffers / strs is ever held."""
        return list(_imap(bytearray, _imap(str, seq)))
else:
    _ba = bytearray

    def _blobs(seq):
        """List of bytearrays from a sequence of BLOBs."""
        return list(map(bytearray, seq))


def _blob(b):
    return sqlite3.Binary(bytes(b))


def connect(path):
    """sqlite3 connection with the card PRAGMAs (journal_mode=DELETE, synchronous=FULL,
    temp_store=MEMORY, cache_size=1000 pages) and text_factory = unicode text on py2.
    Never creates a missing file: raise StoreError when path does not exist."""
    if not os.path.isfile(path):
        raise StoreError('no such database: %s' % path)
    con = sqlite3.connect(path)
    con.isolation_level = None          # explicit BEGIN / COMMIT below
    # text_factory: the default is unicode on py2 and str on py3 (decoded in C)
    con.execute('PRAGMA journal_mode=DELETE').fetchall()
    con.execute('PRAGMA synchronous=FULL')
    con.execute('PRAGMA temp_store=MEMORY')
    con.execute('PRAGMA cache_size=1000')
    return con


def create_schema(con):
    """Run SCHEMA on an empty connection and set meta schema_version. (No BEGIN around
    the DDL: Python 2.6's sqlite3 commits an open transaction before every DDL statement,
    even with isolation_level None.)"""
    for stmt in SCHEMA.split(';'):
        if stmt.strip():
            con.execute(stmt)
    con.execute('INSERT OR REPLACE INTO meta(key, value) VALUES (?, ?)',
                ('schema_version', str(SCHEMA_VERSION)))


def read_meta(con):
    """{key: value} from table meta (values as unicode strings)."""
    out = {}
    for k, v in con.execute('SELECT key, value FROM meta'):
        out[E._u(k)] = E._u(v) if v is not None else u''
    return out


def db_ok(path):
    """True if path opens, has schema_version 2, and PRAGMA quick_check says 'ok'."""
    con = None
    try:
        con = connect(path)
        meta = read_meta(con)
        if meta.get('schema_version') != str(SCHEMA_VERSION):
            return False
        r = con.execute('PRAGMA quick_check').fetchall()
        return len(r) == 1 and r[0][0] == 'ok'
    except Exception:
        return False
    finally:
        if con is not None:
            try:
                con.close()
            except Exception:
                pass


def _fsync_dir(path):
    try:
        fd = os.open(os.path.dirname(os.path.abspath(path)) or '.', os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    except Exception:
        pass


def copy_atomic(src, dst):
    """Copy src to dst via dst + '.tmp', fsync, rename. Leaves dst untouched on failure."""
    tmp = dst + '.tmp'
    try:
        shutil.copyfile(src, tmp)
        f = open(tmp, 'rb+')
        try:
            f.flush()
            os.fsync(f.fileno())
        finally:
            f.close()
        os.rename(tmp, dst)
    except Exception:
        _remove_quietly(tmp)
        raise
    _fsync_dir(dst)


def insert_name_keys(con, oid, alias):
    """Write the SQL name index rows of one alias (q20_search.index_rows) inside the
    caller's transaction. Returns the normalized key or None (nothing to index)."""
    import q20_search as S
    r = S.index_rows(oid, alias)
    if r is None:
        return None
    key, nk, fz = r
    con.executemany('INSERT INTO nkey(key, tier, alen, oid) VALUES (?, ?, ?, ?)', nk)
    for ckey, alen, bgs in fz:
        cur = con.execute('INSERT INTO nfz(oid, ckey, alen) VALUES (?, ?, ?)',
                          (oid, ckey, alen))
        fid = cur.lastrowid
        con.executemany('INSERT INTO nbig(bg, fid) VALUES (?, ?)', [(bg, fid) for bg in bgs])
    return key


def has_name_tables(con):
    """True if the nkey/nfz/nbig tables exist (a v2 base built 2026-11-25 or later)."""
    got = [r[0] for r in con.execute("SELECT name FROM sqlite_master WHERE type = 'table' "
                                     "AND name IN ('nkey', 'nfz', 'nbig')")]
    return len(got) == 3


def fill_name_tables(con):
    """Create (if needed) and fill nkey/nfz/nbig from table names, in one transaction.
    For databases made before the SQL index; build_db.py writes them directly.
    Returns the number of aliases indexed. The tables are created first, outside the
    transaction (Python 2.6's sqlite3 commits before DDL); half-filled tables after a
    crash are emptied and refilled by the next call."""
    for stmt in SCHEMA.split(';'):
        st = stmt.strip()
        if st and [t for t in NAME_TABLES if (' %s(' % t) in st or (' %s ' % t) in st]:
            st = st.replace('CREATE TABLE ', 'CREATE TABLE IF NOT EXISTS ')
            st = st.replace('CREATE INDEX ', 'CREATE INDEX IF NOT EXISTS ')
            con.execute(st)
    con.execute('BEGIN')
    try:
        for t in NAME_TABLES:
            con.execute('DELETE FROM %s' % t)
        rows = con.execute('SELECT oid, alias FROM names ORDER BY rowid').fetchall()
        for oid, alias in rows:
            insert_name_keys(con, oid, alias)
        con.execute('COMMIT')
    except Exception:
        _rollback(con)
        raise
    return len(rows)


class NameSearch(object):
    """Name search in SQL (tables nkey, nfz, nbig): the same API and ranking as
    q20_search.NameIndex (exact / search / add), nothing built in RAM. Keys are stored
    normalized, so only the query is normalized at run time. Prefix tiers use
    key >= q AND key < q + U+FFFF on the nkey index; the fuzzy tier asks nbig for the
    keys sharing enough bigrams (GROUP BY ... HAVING) and runs prefix_distance on at
    most FUZZY_SQL_MAX of them. The posterior leaders (boost) are checked directly, so
    a 1-letter query still ranks them first."""

    def __init__(self, con, display):
        """con: sqlite3 connection with the tables; display: display names by oid."""
        self.con = con
        self.display = display
        self._cache = {}
        self._boost_id = None
        self._boost_rows = []

    def _name(self, oid):
        if 0 <= oid < len(self.display):
            return self.display[oid].lower()
        return u''

    def exact(self, query):
        """oid whose alias equals query after normalize() (or without the article, or
        without spaces), else None. Lowest oid on ties."""
        import q20_search as S
        k = S.normalize(query)
        if not k:
            return None
        r = self.con.execute('SELECT MIN(oid) FROM nkey WHERE tier = 1 AND key IN (?, ?, ?)',
                             (k, S.strip_article(k), S.compact(k))).fetchone()
        return r[0] if r else None

    def _boost_keys(self, boost):
        """nkey rows of the BOOST_TOP leaders of boost (cached per boost object)."""
        if boost is None:
            return []
        if self._boost_id is not None and self._boost_id[0] is boost:
            return self._boost_rows
        import heapq
        if isinstance(boost, dict):
            top = heapq.nlargest(BOOST_TOP, boost, key=boost.get)
        else:
            top = heapq.nlargest(BOOST_TOP, range(len(boost)), key=boost.__getitem__)
        rows = []
        if top:
            rows = self.con.execute('SELECT key, tier, alen, oid FROM nkey WHERE oid IN (%s)'
                                    % ','.join(['?'] * len(top)), top).fetchall()
        self._boost_id = (boost,)
        self._boost_rows = rows
        return rows

    def search(self, query, limit=4, boost=None):
        """Up to limit distinct oids, tiers and ranking as NameIndex.search()."""
        import q20_search as S
        q = S.normalize(query)
        if not q or limit <= 0:
            return []
        ck = (q, limit, id(boost) if boost is not None else None)
        hit = self._cache.get(ck)
        if hit is not None:
            return list(hit)
        con = self.con
        bget = S.boost_getter(boost)
        best = {}
        cq = S.compact(q)
        for (o,) in con.execute('SELECT DISTINCT oid FROM nkey WHERE tier = 1 AND '
                                'key IN (?, ?, ?)', (q, S.strip_article(q), cq)):
            best[o] = (0, 0, len(q))
        forms = (q, cq) if cq != q else (q,)
        rows = []
        for qq in forms:
            rows.extend(con.execute('SELECT key, tier, alen, oid FROM nkey WHERE key >= ? '
                                    'AND key < ? ORDER BY tier, alen LIMIT ?',
                                    (qq, qq + HI, PREFIX_MAX)).fetchall())
        for r in self._boost_keys(boost):
            for qq in forms:
                if r[0].startswith(qq):
                    rows.append(r)
                    break
        for key, tier, alen, o in rows:
            t = (tier, 0, alen)
            cur = best.get(o)
            if cur is None or t < cur:
                best[o] = t
        if len(q) >= 3 and len(best) < limit:
            self._fuzzy_into(cq, best)
        order = sorted(best, key=S.rank_key(best, bget, self._name))
        res = order[:limit]
        if len(self._cache) > 256:
            self._cache = {}
        self._cache[ck] = tuple(res)
        return res

    def _fuzzy_into(self, cq, best):
        import q20_search as S
        k = 1 if len(cq) <= 5 else 2
        bq = sorted(S.bigrams(cq))
        need = max(1, len(bq) - 2 * k)
        fids = [r[0] for r in self.con.execute(
            'SELECT fid FROM nbig WHERE bg IN (%s) GROUP BY fid HAVING COUNT(*) >= ? '
            'ORDER BY COUNT(*) DESC LIMIT ?' % ','.join(['?'] * len(bq)),
            bq + [need, FUZZY_SQL_MAX])]
        if not fids:
            return
        for oid, key, alen in self.con.execute(
                'SELECT oid, ckey, alen FROM nfz WHERE fid IN (%s)'
                % ','.join(['?'] * len(fids)), fids).fetchall():
            if oid in best and best[oid][0] < 3:
                continue
            d = S.prefix_distance(cq, key, k)
            if d <= k:
                t = (3, d, alen)
                cur = best.get(oid)
                if cur is None or t < cur:
                    best[oid] = t

    def add(self, oid, alias):
        """Index an alias unless it is there already (Store.teach indexes taught things
        in its own transaction, so the UI's add() after teach() is a no-op). Clears the
        result cache."""
        import q20_search as S
        self._cache = {}
        self._boost_id = None
        key = S.normalize(alias)
        if not key:
            return
        if self.con.execute('SELECT COUNT(*) FROM nkey WHERE oid = ? AND key = ? AND tier = 1',
                            (oid, key)).fetchone()[0]:
            return
        self.con.execute('BEGIN')
        try:
            insert_name_keys(self.con, oid, alias)
            self.con.execute('COMMIT')
        except Exception:
            _rollback(self.con)
            raise


def _rollback(con):
    """ROLLBACK, ignoring errors. A function on purpose: on py2 an exception caught
    inline in an except block replaces the one a bare `raise` re-raises after it."""
    try:
        con.execute('ROLLBACK')
    except Exception:
        pass


def _remove_quietly(path):
    """os.remove, ignoring errors (a function for the same py2 reason as _rollback)."""
    try:
        os.remove(path)
    except Exception:
        pass


def _remap_answers(answers, qmap):
    """games.answers with old qids mapped through qmap (unknown ones dropped)."""
    out = []
    for part in (answers or u'').split(u','):
        if not part:
            continue
        a, _, v = part.partition(u':')
        if a == u'k':
            out.append(part)
            continue
        try:
            q = qmap.get(int(a))
        except ValueError:
            continue
        if q is not None:
            out.append(u'%d:%s' % (q, v))
    return u','.join(out)


class Store(object):
    """The learned database plus RAM caches. One Store per program run.

    Attributes after open():
      path, base_path, con     learned DB path, pristine DB path, sqlite3 connection
      meta                     dict (cached)
      stats                    {'games', 'me', 'you', 'qsum'} ints (cached, written by record_game)
      recent                   oids of the last RECENT_N games with a known thing, newest first
      model                    the Model after load_model() (None before)
      load_ms                  time open() + load_model() took
    """

    def __init__(self, path, base_path=None, log=None):
        """path: learned DB (may not exist yet). base_path: pristine DB. log: callable(str)
        or None. Does not touch the disk: call open()."""
        self.path = path
        self.base_path = base_path
        self.log = log
        self.con = None
        self.meta = {}
        self.stats = dict((k, 0) for k in STAT_KEYS)
        self.recent = []
        self.model = None
        self.load_ms = 0.0
        self.repaired = False
        self.upgraded = None
        self._desc = {}
        self._desc_order = []
        self._last = None
        self._last_loaded = False

    def _log(self, msg):
        """Send msg to the log callable, ignoring every error."""
        if self.log is None:
            return
        try:
            self.log(msg)
        except Exception:
            pass

    # ---------------------------------------------------------- open, repair, upgrade
    def _base_ok(self):
        return bool(self.base_path) and os.path.isfile(self.base_path)

    def _fresh(self):
        """path = a copy of the base, marked origin 'learned'."""
        if not self._base_ok() or not db_ok(self.base_path):
            raise StoreError('no usable database: %s missing/bad and base %s unusable'
                             % (self.path, self.base_path))
        copy_atomic(self.base_path, self.path)
        con = connect(self.path)
        try:
            con.execute('BEGIN')
            con.execute("INSERT OR REPLACE INTO meta(key, value) VALUES ('origin', 'learned')")
            con.execute('COMMIT')
        finally:
            con.close()
        self._log('q20 db: created %s from base' % self.path)

    def open(self):
        """Make self.path usable and connect (DESIGN 6.1).

        1. path missing -> copy_atomic(base, path), set meta origin='learned'.
        2. path not db_ok -> rename it to path + '.bad' (replacing an older .bad), then step 1.
        3. base exists and its build_id differs from path's -> self.upgrade().
        4. connect, read meta, stats, recent.
        No base and no usable path -> StoreError. Returns self.
        (Also: a finished upgrade left as path + '.new' with path missing is renamed
        into place; a failed upgrade is logged and the old learned DB is used.)"""
        t0 = time.time()
        path = self.path
        new = path + '.new'
        if not os.path.exists(path) and os.path.exists(new) and db_ok(new):
            c = connect(new)
            try:
                done = read_meta(c).get('origin') == 'learned'
            finally:
                c.close()
            if done:
                os.rename(new, path)
                self._log('q20 db: finished an interrupted upgrade')
        if os.path.exists(path) and not db_ok(path):
            bad = path + '.bad'
            try:
                if os.path.exists(bad):
                    os.remove(bad)
            except Exception:
                pass
            os.rename(path, bad)
            self.repaired = True
            self._log('q20 db: %s unusable, renamed to .bad' % path)
        if not os.path.exists(path):
            self._fresh()
        elif self._base_ok():
            try:
                bid = self._build_id(self.base_path)
                if bid and bid != self._build_id(path):
                    self.upgraded = self.upgrade()
            except Exception as e:
                self._log('q20 db: upgrade failed, keeping the old one: %r' % (e,))
                try:
                    if os.path.exists(new):
                        os.remove(new)
                except Exception:
                    pass
        self.con = connect(path)
        self.meta = read_meta(self.con)
        for k in STAT_KEYS:
            try:
                self.stats[k] = int(float(self.meta.get(k, 0) or 0))
            except ValueError:
                self.stats[k] = 0
        self.recent = [r[0] for r in self.con.execute(
            'SELECT oid FROM games WHERE oid IS NOT NULL ORDER BY gid DESC LIMIT ?',
            (E.RECENT_N,))]
        self.load_ms = (time.time() - t0) * 1000.0
        return self

    def _build_id(self, path):
        con = connect(path)
        try:
            return read_meta(con).get('build_id')
        finally:
            con.close()

    def upgrade(self):
        """Move the learning in self.path onto a fresh copy of the base (DESIGN 6.1
        Upgrade). Builds path + '.new', carries over taught objects (by normalized name,
        skipped when the new base has the name: their learn rows then go to that object),
        learn rows (oid by name, qid by key), played/won, question asked/unsure, games
        (oids mapped, unknown -> NULL) and the stats meta. Commits, renames path to
        path + '.old' and .new to path. Logs a one-line summary. Returns a dict of counts.
        Names match the new display names first, then (if unique) a new alias, so a
        renamed thing that kept its old name as an alias keeps its learning. The old file
        is copied to .old (not renamed) so path exists at every moment; the games'
        answers get their qids mapped too."""
        import q20_search as S
        path, new = self.path, self.path + '.new'
        if os.path.exists(new):
            os.remove(new)
        copy_atomic(self.base_path, new)
        old = connect(path)
        nc = connect(new)
        counts = {'taught': 0, 'merged': 0, 'learn': 0, 'dropped_learn': 0, 'games': 0,
                  'objects': 0}
        try:
            ometa = read_meta(old)
            # questions
            nkey = {}
            nkdef = []
            for qid, key, kdef in nc.execute('SELECT qid, key, kdef FROM questions '
                                             'ORDER BY qid'):
                nkey[E._u(key)] = qid
                nkdef.append(_ba(kdef))
            qmap = {}
            qstats = []
            for qid, key, asked, unsure in old.execute(
                    'SELECT qid, key, asked, unsure FROM questions'):
                nq = nkey.get(E._u(key))
                if nq is not None:
                    qmap[qid] = nq
                    qstats.append((asked, unsure, nq))
            # objects
            by_name = {}
            for oid, name in nc.execute('SELECT oid, name FROM objects'):
                by_name.setdefault(S.normalize(name), oid)
            alias = {}
            for norm, oid in nc.execute('SELECT norm, oid FROM names'):
                alias.setdefault(E._u(norm), set()).add(oid)
            n_new = nc.execute('SELECT COUNT(*) FROM objects').fetchone()[0]
            onames = {}
            for oid, norm, a in old.execute('SELECT oid, norm, alias FROM names '
                                            'ORDER BY rowid'):
                onames.setdefault(oid, []).append((E._u(norm), E._u(a)))
            omap = {}
            played = {}
            new_tables = has_name_tables(nc)
            nc.execute('BEGIN')
            for oid, name, kind, pop, pl, won, taught in old.execute(
                    'SELECT oid, name, kind, pop, played, won, taught FROM objects '
                    'ORDER BY oid'):
                key = S.normalize(name)
                tgt = by_name.get(key)
                if tgt is None:
                    a = alias.get(key)
                    if a and len(a) == 1:
                        tgt = list(a)[0]
                if tgt is None and taught:
                    tgt = n_new
                    n_new += 1
                    orow = old.execute('SELECT p FROM orow WHERE oid = ?', (oid,)).fetchone()
                    orow = _ba(orow[0]) if orow else bytearray()
                    okeys = old.execute('SELECT qid, key FROM questions').fetchall()
                    row = bytearray([nkdef[q][kind] for q in range(len(nkdef))])
                    for oq, k in okeys:
                        nq = nkey.get(E._u(k))
                        if nq is not None and oq < len(orow):
                            row[nq] = orow[oq]
                    nc.execute('INSERT INTO objects(oid, name, kind, cid, pop, taught) '
                               'VALUES (?, ?, ?, NULL, ?, 1)', (tgt, name, kind, pop))
                    nc.execute('INSERT INTO orow(oid, p) VALUES (?, ?)', (tgt, _blob(row)))
                    rows = onames.get(oid) or [(key, E._u(name))]
                    nc.executemany('INSERT INTO names(norm, oid, alias) VALUES (?, ?, ?)',
                                   [(nm, tgt, a) for nm, a in rows])
                    if new_tables:
                        for nm, a in rows:
                            insert_name_keys(nc, tgt, a)
                    d = old.execute('SELECT text FROM descs WHERE oid = ?', (oid,)).fetchone()
                    if d:
                        nc.execute('INSERT INTO descs(oid, text) VALUES (?, ?)', (tgt, d[0]))
                    counts['taught'] += 1
                elif tgt is not None and taught:
                    counts['merged'] += 1
                if tgt is not None:
                    omap[oid] = tgt
                    p = played.setdefault(tgt, [0, 0])
                    p[0] += pl
                    p[1] += won
            counts['objects'] = len(omap)
            nc.executemany('UPDATE objects SET played = ?, won = ? WHERE oid = ?',
                           [(p[0], p[1], o) for o, p in played.items()])
            nc.executemany('UPDATE questions SET asked = ?, unsure = ? WHERE qid = ?', qstats)
            learn = {}
            for oid, qid, y, n in old.execute('SELECT oid, qid, yes, no FROM learn'):
                o, q = omap.get(oid), qmap.get(qid)
                if o is None or q is None:
                    counts['dropped_learn'] += 1
                    continue
                c = learn.setdefault((o, q), [0, 0])
                c[0] += y
                c[1] += n
            nc.executemany('INSERT INTO learn(oid, qid, yes, no) VALUES (?, ?, ?, ?)',
                           [(k[0], k[1], v[0], v[1]) for k, v in learn.items()])
            counts['learn'] = len(learn)
            games = []
            for gid, t, oid, outcome, nq, kind, answers in old.execute(
                    'SELECT gid, t, oid, outcome, nq, kind, answers FROM games ORDER BY gid'):
                games.append((gid, t, omap.get(oid) if oid is not None else None, outcome,
                              nq, kind, _remap_answers(answers, qmap)))
            nc.executemany('INSERT INTO games(gid, t, oid, outcome, nq, kind, answers) '
                           'VALUES (?, ?, ?, ?, ?, ?, ?)', games)
            counts['games'] = len(games)
            meta = [(k, ometa.get(k, '0')) for k in STAT_KEYS]
            meta.append(('origin', 'learned'))
            meta.append(('upgraded_from', ometa.get('build_id', '')))
            nc.executemany('INSERT OR REPLACE INTO meta(key, value) VALUES (?, ?)', meta)
            nc.execute('COMMIT')
        except Exception:
            _rollback(nc)
            nc.close()
            old.close()
            _remove_quietly(new)
            raise
        nc.close()
        old.close()
        copy_atomic(path, path + '.old')
        os.rename(new, path)
        _fsync_dir(path)
        self._log('q20 db: upgraded to the new base: %d objects mapped, %d taught kept, '
                  '%d merged, %d learn rows (%d dropped), %d games'
                  % (counts['objects'], counts['taught'], counts['merged'], counts['learn'],
                     counts['dropped_learn'], counts['games']))
        return counts

    def close(self):
        """Close the connection (safe to call twice)."""
        if self.con is not None:
            try:
                self.con.close()
            except Exception:
                pass
            self.con = None

    # ---------------------------------------------------------- loading
    def load_model(self):
        """Build the in-RAM Model (DESIGN 3.2) and keep it as self.model.

        Questions by qid; objects by oid; cols from qcol blobs (seed objects), extended
        with each taught object's orow value; rows from orow blobs. Then every learn row
        is applied by setting learned[(o, q)] = [yes, no, b0] and recomputing the cell
        (same formula as Model.learn_cell, without adding). Checks oids and qids are dense
        (StoreError otherwise). Returns the Model."""
        t0 = time.time()
        con = self.con
        nq = self._dense('questions', 'qid')
        n = self._dense('objects', 'oid')
        if self._dense('orow', 'oid') != n or self._dense('qcol', 'qid') != nq:
            raise StoreError('orow/qcol do not match objects/questions')
        questions = [{'key': str(r[0]), 'text': r[1], 'scope': str(r[2]),
                      'kdef': _ba(r[3]), 'asked': r[4], 'unsure': r[5]}
                     for r in con.execute('SELECT key, text, scope, kdef, asked, unsure '
                                          'FROM questions ORDER BY qid').fetchall()]
        # tuple form of Model objects (less RAM and no per-row Python work)
        objects = con.execute('SELECT name, kind, cid, pop, played, won, taught '
                              'FROM objects ORDER BY oid').fetchall()
        meta = read_meta(con)
        try:
            n_seed = int(meta.get('n_seed', n))
        except ValueError:
            n_seed = n
        first = _itemgetter(0)
        rows = _blobs(_imap0(first, con.execute('SELECT p FROM orow ORDER BY oid')))
        cols = _blobs(_imap0(first, con.execute('SELECT p FROM qcol ORDER BY qid')))
        if set(map(len, cols)) - set([n_seed]):
            raise StoreError('qcol blobs are not %d bytes (n_seed)' % n_seed)
        if n > n_seed:
            taught = rows[n_seed:]
            for q, c in enumerate(cols):
                c.extend(bytearray([r[q] for r in taught]))
        try:
            m = E.Model(questions, objects, cols, rows, learned={}, n_seed=n_seed)
        except ValueError as e:
            raise StoreError('bad matrix: %s' % e)
        learned = m.learned
        for o, q, y, no in con.execute('SELECT oid, qid, yes, no FROM learn'):
            if not (0 <= o < n and 0 <= q < nq):
                continue
            b0 = rows[o][q]
            learned[(o, q)] = [y, no, b0]
            m.set_cell(o, q, m.cell_from_counts(o, y, no, b0))
        self.model = m
        self.load_ms += (time.time() - t0) * 1000.0
        return m

    def _dense(self, table, col):
        """Row count of table, checking col runs 0..count-1 (StoreError otherwise)."""
        c, lo, hi = self.con.execute('SELECT COUNT(*), MIN(%s), MAX(%s) FROM %s'
                                     % (col, col, table)).fetchone()
        if c and (lo != 0 or hi != c - 1):
            raise StoreError('%s.%s is not dense (%d rows, %r..%r)' % (table, col, c, lo, hi))
        return c

    def book(self):
        """{prefix: [(qid, score), ...]} from table book (empty dict if none)."""
        out = {}
        try:
            for prefix, choices in self.con.execute('SELECT prefix, choices FROM book'):
                lst = []
                for part in choices.split(','):
                    if ':' in part:
                        q, s = part.split(':', 1)
                        lst.append((int(q), float(s)))
                out[str(prefix)] = lst
        except Exception as e:
            self._log('q20 db: book unreadable: %r' % (e,))
        return out

    def name_rows(self):
        """[(oid, alias)] from table names (every alias, display names included)."""
        return [(r[0], r[1]) for r in
                self.con.execute('SELECT oid, alias FROM names ORDER BY rowid')]

    def name_search(self):
        """The keyboard's name search: NameSearch (SQL) when the tables exist, else the
        in-RAM q20_search.NameIndex built from the names table. Needs load_model()."""
        if has_name_tables(self.con):
            return NameSearch(self.con, self.model.names)
        import q20_search as S
        self._log('q20 db: no SQL name index, building one in RAM')
        return S.NameIndex(self.name_rows(), self.model.names)

    def describe(self, oid):
        """Description text for oid or None. LRU cache of DESC_CACHE entries."""
        if oid is None:
            return None
        if oid in self._desc:
            try:
                self._desc_order.remove(oid)
            except ValueError:
                pass
            self._desc_order.append(oid)
            return self._desc[oid]
        r = self.con.execute('SELECT text FROM descs WHERE oid = ?', (oid,)).fetchone()
        text = r[0] if r else None
        self._desc[oid] = text
        self._desc_order.append(oid)
        while len(self._desc_order) > DESC_CACHE:
            old = self._desc_order.pop(0)
            self._desc.pop(old, None)
        return text

    def _name_of(self, oid):
        if self.model is not None and 0 <= oid < self.model.n:
            return self.model.names[oid]
        r = self.con.execute('SELECT name FROM objects WHERE oid = ?', (oid,)).fetchone()
        return r[0] if r else None

    def last_game(self):
        """(name, nq) of the latest won/picked/taught game, or None (from RAM after the
        first call)."""
        if not self._last_loaded:
            r = self.con.execute("SELECT oid, nq FROM games WHERE oid IS NOT NULL AND "
                                 "outcome IN ('won', 'picked', 'taught') "
                                 "ORDER BY gid DESC LIMIT 1").fetchone()
            self._last = None
            if r:
                name = self._name_of(r[0])
                if name is not None:
                    self._last = (name, r[1])
            self._last_loaded = True
        return self._last

    # ---------------------------------------------------------- saving
    def _snapshot(self, game, oid):
        m = game.model
        snap = {'stats': dict(self.stats), 'recent': list(self.recent),
                'last': (self._last, self._last_loaded), 'q': {}, 'cells': {}}
        for q in game.order:
            snap['q'][q] = (m.asked[q], m.unsure[q])
        if oid is not None:
            snap['obj'] = (oid, m.played[oid], m.won[oid])
            for q in game.order:
                rec = m.learned.get((oid, q))
                snap['cells'][q] = (m.rows[oid][q], list(rec) if rec is not None else None)
        return snap

    def _restore(self, game, snap):
        m = game.model
        self.stats = snap['stats']
        self.recent = snap['recent']
        self._last, self._last_loaded = snap['last']
        for q, (a, u) in snap['q'].items():
            m.asked[q], m.unsure[q] = a, u
        if 'obj' in snap:
            oid, pl, won = snap['obj']
            if oid < m.n:
                m.played[oid], m.won[oid] = pl, won
                for q, (b, rec) in snap['cells'].items():
                    m.set_cell(oid, q, b)
                    if rec is None:
                        m.learned.pop((oid, q), None)
                    else:
                        m.learned[(oid, q)] = rec

    def _before_commit(self):
        """Hook between the writes and COMMIT (tests make it raise to simulate a crash)."""

    def _record(self, game, oid, outcome):
        """The writes of record_game (inside the caller's transaction)."""
        if outcome not in ('won', 'picked', 'taught', 'skipped'):
            raise ValueError('bad outcome %r' % (outcome,))
        m = game.model
        con = self.con
        deltas = []
        if oid is not None:
            scale = E.NEW_SCALE if outcome == 'taught' else 1
            deltas = game.apply_learning(oid, scale)
            con.executemany('INSERT OR IGNORE INTO learn(oid, qid, yes, no) '
                            'VALUES (?, ?, 0, 0)', [(oid, q) for q, dy, dn in deltas])
            con.executemany('UPDATE learn SET yes = yes + ?, no = no + ? '
                            'WHERE oid = ? AND qid = ?',
                            [(dy, dn, oid, q) for q, dy, dn in deltas])
            con.execute('UPDATE objects SET played = ?, won = ? WHERE oid = ?',
                        (m.played[oid], m.won[oid], oid))
        qrows = []
        for q in game.order:
            u = 1 if game.asked[q] == E.UNSURE else 0
            m.asked[q] += 1
            m.unsure[q] += u
            qrows.append((u, q))
        con.executemany('UPDATE questions SET asked = asked + 1, unsure = unsure + ? '
                        'WHERE qid = ?', qrows)
        kind = game.kind_answer if isinstance(game.kind_answer, int) else None
        con.execute('INSERT INTO games(t, oid, outcome, nq, kind, answers) '
                    'VALUES (?, ?, ?, ?, ?, ?)',
                    (int(time.time()), oid, outcome, game.count, kind, game.answers_compact()))
        con.execute('DELETE FROM games WHERE gid <= (SELECT MAX(gid) FROM games) - ?',
                    (GAMES_KEEP,))
        won = outcome == 'won'
        self.stats['games'] += 1
        if won:
            self.stats['me'] += 1
            self.stats['qsum'] += game.count
        else:
            self.stats['you'] += 1
        con.executemany('INSERT OR REPLACE INTO meta(key, value) VALUES (?, ?)',
                        [(k, str(self.stats[k])) for k in STAT_KEYS])
        if oid is not None:
            self.recent = ([oid] + [o for o in self.recent if o != oid])[:E.RECENT_N]
            if outcome in ('won', 'picked', 'taught'):
                self._last = (m.names[oid], game.count)
                self._last_loaded = True
        return deltas

    def record_game(self, game, oid, outcome):
        """Persist one finished game in ONE transaction (DESIGN 3.4, 6).

        outcome: 'won' (game.won == oid), 'picked' (player picked an existing oid),
        'taught' (oid was just added by teach()), 'skipped' (oid None, nothing learned).
        Applies game.apply_learning(oid, NEW_SCALE if outcome == 'taught' else 1) when oid
        is not None and writes the changed learn rows (INSERT OR IGNORE + UPDATE),
        objects.played/won, questions.asked/unsure for every asked question, a games row,
        trims games to GAMES_KEEP and updates the stats meta (games += 1; me += 1 if won
        else you += 1; qsum += game.count if won). On any exception: rollback, restore the
        RAM stats, re-raise. Returns the deltas written. (The RAM model's cells, played/won
        and question stats are restored too.)"""
        snap = self._snapshot(game, oid)
        self.con.execute('BEGIN')
        try:
            deltas = self._record(game, oid, outcome)
            self._before_commit()
            self.con.execute('COMMIT')
        except Exception:
            _rollback(self.con)
            self._restore(game, snap)
            raise
        return deltas

    def teach(self, game, name, kind=None):
        """Add a new thing the player typed (DESIGN 4.8) and record the game as 'taught'.
        kind None -> game.infer_kind(). Row = game.new_object_row(kind). Inserts objects,
        names (display name normalized), orow; adds it to the model (Model.add_object);
        then record_game(game, oid, 'taught'). All in one transaction. Returns oid."""
        import q20_search as S
        m = game.model
        name = u' '.join(E._u(name).split())
        if not S.normalize(name):
            raise ValueError('empty name')
        if kind is None:
            kind = game.infer_kind()
        row = game.new_object_row(kind)
        snap = self._snapshot(game, None)
        con = self.con
        con.execute('BEGIN')
        oid = None
        try:
            oid = m.add_object(name, kind, row)
            con.execute('INSERT INTO objects(oid, name, kind, cid, pop, taught) '
                        'VALUES (?, ?, ?, NULL, ?, 1)', (oid, name, kind, E.TAUGHT_POP))
            con.execute('INSERT INTO names(norm, oid, alias) VALUES (?, ?, ?)',
                        (S.normalize(name), oid, name))
            if has_name_tables(con):
                insert_name_keys(con, oid, name)
            con.execute('INSERT INTO orow(oid, p) VALUES (?, ?)', (oid, _blob(row)))
            self._record(game, oid, 'taught')
            self._before_commit()
            con.execute('COMMIT')
        except Exception:
            _rollback(con)
            self._restore(game, snap)
            if oid is not None and oid == m.n - 1:
                m.drop_last_object(oid)
            raise
        return oid

    def import_legacy(self, kb_path=None, save_path=None):
        """One-time import of the v1 card files (DESIGN 6.1), each only if it exists.

        q20_kb.txt (v1 format: Q/O/D lines): every O name that does not match an existing
        name (normalized) becomes a taught object of kind P if its v1 weight for question 1
        ('real') is > 0 else C, with prior row = kdef for that kind. Its v1 weights on
        questions mapped through LEGACY_QMAP are learned as quarter-votes (weight w ->
        dyes = 4 * w if w > 0, dno = -4 * w if w < 0, capped at 12). save.txt
        (games=/me=/you=) is added to the stats. Each imported file is renamed to
        <file>.imported. Returns {'objects': n, 'stats': bool}.
        (Works on the DB; a loaded model is reloaded afterwards. Two v1 questions that map
        to the same key add up before the cap. v1 played counts are not carried over.)"""
        import q20_search as S
        res = {'objects': 0, 'stats': False}
        has_kb = bool(kb_path) and os.path.isfile(kb_path)
        has_save = bool(save_path) and os.path.isfile(save_path)
        if not (has_kb or has_save):
            return res
        con = self.con
        new_objs = []
        if has_kb:
            names, weights = {}, {}
            f = open(kb_path, 'rb')
            try:
                for raw in f:
                    line = E._u(raw).rstrip(u'\r\n')
                    parts = line.split(u'\t')
                    try:
                        if parts[0] == u'O' and len(parts) >= 4:
                            names[int(parts[1])] = parts[3].strip()
                        elif parts[0] == u'D' and len(parts) >= 4:
                            weights.setdefault(int(parts[1]), {})[int(parts[2])] = int(parts[3])
                    except ValueError:
                        continue
            finally:
                f.close()
            known = set([E._u(r[0]) for r in con.execute('SELECT norm FROM names')])
            qrows = con.execute('SELECT qid, key, kdef FROM questions ORDER BY qid').fetchall()
            key2q = dict((str(k), q) for q, k, kd in qrows)
            kdefs = [_ba(kd) for q, k, kd in qrows]
            n = con.execute('SELECT COUNT(*) FROM objects').fetchone()[0]
            for v1id in sorted(names):
                name = u' '.join(names[v1id].split())
                norm = S.normalize(name)
                if not norm or norm in known:
                    continue
                known.add(norm)
                w = weights.get(v1id, {})
                kind = 0 if w.get(1, 0) > 0 else 1
                votes = {}
                for v1q, wt in w.items():
                    key = LEGACY_QMAP.get(v1q)
                    q = key2q.get(key) if key else None
                    if q is None or not wt:
                        continue
                    c = votes.setdefault(q, [0, 0])
                    if wt > 0:
                        c[0] += 4 * wt
                    else:
                        c[1] += -4 * wt
                learn = [(q, min(12, c[0]), min(12, c[1])) for q, c in sorted(votes.items())]
                new_objs.append((n, name, norm, kind, learn))
                n += 1
        add = {}
        if has_save:
            f = open(save_path, 'rb')
            try:
                for raw in f:
                    k, _, v = E._u(raw).strip().partition(u'=')
                    if k in ('games', 'me', 'you'):
                        try:
                            add[str(k)] = int(v or 0)
                        except ValueError:
                            pass
            finally:
                f.close()
        old_stats = dict(self.stats)
        tables = has_name_tables(con)
        con.execute('BEGIN')
        try:
            for oid, name, norm, kind, learn in new_objs:
                row = bytearray([kd[kind] for kd in kdefs])
                con.execute('INSERT INTO objects(oid, name, kind, cid, pop, taught) '
                            'VALUES (?, ?, ?, NULL, ?, 1)', (oid, name, kind, E.TAUGHT_POP))
                con.execute('INSERT INTO names(norm, oid, alias) VALUES (?, ?, ?)',
                            (norm, oid, name))
                if tables:
                    insert_name_keys(con, oid, name)
                con.execute('INSERT INTO orow(oid, p) VALUES (?, ?)', (oid, _blob(row)))
                con.executemany('INSERT INTO learn(oid, qid, yes, no) VALUES (?, ?, ?, ?)',
                                [(oid, q, y, no) for q, y, no in learn if y or no])
            for k, v in add.items():
                self.stats[k] += v
            if add:
                con.executemany('INSERT OR REPLACE INTO meta(key, value) VALUES (?, ?)',
                                [(k, str(self.stats[k])) for k in STAT_KEYS])
            con.execute('COMMIT')
        except Exception:
            _rollback(con)
            self.stats = old_stats
            raise
        res['objects'] = len(new_objs)
        res['stats'] = bool(add)
        for p, ok in ((kb_path, has_kb), (save_path, has_save)):
            if ok:
                try:
                    if os.path.exists(p + '.imported'):
                        os.remove(p + '.imported')
                    os.rename(p, p + '.imported')
                except Exception as e:
                    self._log('q20 db: could not rename %s: %r' % (p, e))
        self.meta = read_meta(con)
        self._log('q20 db: imported v1 files: %d things, stats %s'
                  % (res['objects'], 'yes' if res['stats'] else 'no'))
        if self.model is not None:
            self.load_model()
        return res


# v1 question id -> v2 question key (only the ones that mean the same thing)
LEGACY_QMAP = {
    1: 'real', 3: 'dead', 4: 'scifi', 6: 'male', 7: 'tvshow', 8: 'movie', 9: 'singer',
    10: 'us', 12: 'old', 13: 'politician', 15: 'starwars', 16: 'president', 17: 'disney',
    18: 'muppet', 19: 'computer', 20: 'toon', 21: 'military', 23: 'shakespeare',
    27: 'funny', 28: 'athlete', 31: 'blond', 32: 'scary', 35: 'human', 36: 'musician',
    37: 'superhero', 38: 'undead', 39: 'magic', 42: 'book', 44: 'doctor', 47: 'rock',
    48: 'actionstar', 50: 'fantasy', 53: 'writer', 57: 'leader', 60: 'horror',
    62: 'religious', 65: 'before1900', 71: 'actor', 72: 'uk', 73: 'evil', 75: 'director',
    76: 'inventor', 77: 'painter', 80: 'europe', 82: 'painter', 83: 'business', 84: 'space',
    87: 'soccer', 90: 'bald', 93: 'philosopher', 94: 'vgame', 95: 'sidekick', 98: 'rapper',
    99: 'leader', 100: 'glasses', 103: 'comic', 105: 'tattoos', 107: 'scientist',
    110: 'criminal', 111: 'anime', 113: 'france', 117: 'timetravel', 120: 'beard',
    121: 'robot', 126: 'powers', 127: 'pirate', 128: 'mascot', 131: 'redhair', 135: 'sitcom',
    136: 'spy', 141: 'animal', 143: 'cop', 150: 'cute', 152: 'japan', 156: 'magic',
}
