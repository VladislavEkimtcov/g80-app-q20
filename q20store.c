/* q20store.c — SQLite storage for the C 20 Questions (see q20store.h). Mirrors q20_store.py:
 * Store.open (PRAGMAs, stats, recent), load_model, book, describe, last_game, record_game, teach. */
#include "q20store.h"
#include "q20search.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <sqlite3.h>

int (*q20_store_before_commit)(void);

static const char *const STAT_KEYS[Q20_NSTATS] = {"games", "me", "you", "qsum"};

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static int exec(sqlite3 *db, const char *sql)
{
    return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

/* One integer from a query (or -1 on error / NULL). */
static long long one_int(sqlite3 *db, const char *sql, long long dflt)
{
    sqlite3_stmt *st;
    long long v = dflt;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return dflt;
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL)
        v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

/* connect(): the card PRAGMAs (journal_mode=DELETE, synchronous=FULL, temp_store=MEMORY,
 * cache_size=1000). Never creates a file. */
static sqlite3 *connect_db(const char *path, int rw)
{
    sqlite3 *db = NULL;
    struct stat sb;
    if (stat(path, &sb) != 0 || !S_ISREG(sb.st_mode))
        return NULL;
    if (sqlite3_open_v2(path, &db, rw ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 2000);
    if (rw)
        exec(db, "PRAGMA journal_mode=DELETE");
    exec(db, "PRAGMA synchronous=FULL");
    exec(db, "PRAGMA temp_store=MEMORY");
    exec(db, "PRAGMA cache_size=1000");
    return db;
}

static int meta_get(sqlite3 *db, const char *key, char *buf, size_t len)
{
    sqlite3_stmt *st;
    int rc = -1;
    if (sqlite3_prepare_v2(db, "SELECT value FROM meta WHERE key = ?", -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(st, 0);
        snprintf(buf, len, "%s", t ? (const char *)t : "");
        rc = 0;
    }
    sqlite3_finalize(st);
    return rc;
}

int q20_db_ok(const char *path)
{
    sqlite3 *db = connect_db(path, 0);
    sqlite3_stmt *st;
    char v[32];
    int ok = 0, rows = 0;
    if (!db)
        return 0;
    if (meta_get(db, "schema_version", v, sizeof v) == 0 && strcmp(v, "2") == 0 &&
        sqlite3_prepare_v2(db, "PRAGMA quick_check", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char *t = sqlite3_column_text(st, 0);
            rows++;
            ok = t && strcmp((const char *)t, "ok") == 0;
        }
        sqlite3_finalize(st);
        if (rows != 1)
            ok = 0;
    }
    sqlite3_close(db);
    return ok;
}

int q20_store_meta(q20_store *s, const char *key, char *buf, size_t len)
{
    return meta_get(s->db, key, buf, len);
}

/* Python int(float(x)) of a meta value, 0 on a parse error. */
static long long meta_int(sqlite3 *db, const char *key)
{
    char v[64], *end;
    double d;
    if (meta_get(db, key, v, sizeof v) < 0 || !v[0])
        return 0;
    d = strtod(v, &end);
    if (end == v)
        return 0;
    return (long long)d;
}

static void read_recent(q20_store *s)
{
    sqlite3_stmt *st;
    s->nrecent = 0;
    if (sqlite3_prepare_v2(s->db, "SELECT oid FROM games WHERE oid IS NOT NULL ORDER BY gid DESC LIMIT ?",
                           -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int(st, 1, Q20_RECENT_N);
    while (sqlite3_step(st) == SQLITE_ROW && s->nrecent < Q20_RECENT_N)
        s->recent[s->nrecent++] = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
}

q20_store *q20_store_open(const char *path, int rw, char *errbuf, size_t errlen)
{
    double t0 = now_ms();
    q20_store *s = calloc(1, sizeof *s);
    int i;
    if (!s) {
        snprintf(errbuf, errlen, "out of memory");
        return NULL;
    }
    s->rw = rw;
    s->db = connect_db(path, rw);
    if (!s->db) {
        snprintf(errbuf, errlen, "cannot open %s", path);
        free(s);
        return NULL;
    }
    for (i = 0; i < Q20_NSTATS; i++)
        s->stats[i] = meta_int(s->db, STAT_KEYS[i]);
    read_recent(s);
    s->load_ms = now_ms() - t0;
    return s;
}

void q20_store_close(q20_store *s)
{
    if (!s)
        return;
    if (s->db)
        sqlite3_close(s->db);
    q20_model_free(s->m);
    free(s);
}

/* _dense(table, col): row count, checking col runs 0..count-1 (-1 otherwise). */
static int dense(sqlite3 *db, const char *table, const char *col)
{
    char sql[160];
    sqlite3_stmt *st;
    int rc = -1;
    snprintf(sql, sizeof sql, "SELECT COUNT(*), MIN(%s), MAX(%s) FROM %s", col, col, table);
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        long long c = sqlite3_column_int64(st, 0);
        if (c == 0)
            rc = 0;
        else if (sqlite3_column_int64(st, 1) == 0 && sqlite3_column_int64(st, 2) == c - 1 && c < 10000000)
            rc = (int)c;
    }
    sqlite3_finalize(st);
    return rc;
}

static char *dup_text(sqlite3_stmt *st, int i)
{
    const unsigned char *t = sqlite3_column_text(st, i);
    return strdup(t ? (const char *)t : "");
}

/* book(): {prefix: [(qid, score)]} from "qid:score,qid:score". Bad rows are skipped. */
static void load_book(q20_store *s, q20_model *m)
{
    sqlite3_stmt *st;
    int cap = 0;
    if (sqlite3_prepare_v2(s->db, "SELECT prefix, choices FROM book", -1, &st, NULL) != SQLITE_OK)
        return;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *p = (const char *)sqlite3_column_text(st, 0);
        const char *c = (const char *)sqlite3_column_text(st, 1);
        q20_bookent e;
        if (!p || !c || strlen(p) >= sizeof e.prefix)
            continue;
        memset(&e, 0, sizeof e);
        snprintf(e.prefix, sizeof e.prefix, "%s", p);
        while (*c && e.n < 8) {
            char *end;
            long q = strtol(c, &end, 10);
            double sc;
            if (end == c || *end != ':')
                break;
            c = end + 1;
            sc = strtod(c, &end);
            if (end == c)
                break;
            e.qid[e.n] = (int)q;
            e.score[e.n] = sc;
            e.n++;
            c = end;
            if (*c == ',')
                c++;
            else
                break;
        }
        if (m->nbook >= cap) {
            int nc = cap ? cap * 2 : 32;
            q20_bookent *nb = realloc(m->book, (size_t)nc * sizeof *nb);
            if (!nb)
                break;
            m->book = nb;
            cap = nc;
        }
        m->book[m->nbook++] = e;
    }
    sqlite3_finalize(st);
}

#define FAIL(...) do { snprintf(s->err, sizeof s->err, __VA_ARGS__); goto fail; } while (0)

q20_model *q20_store_load(q20_store *s)
{
    double t0 = now_ms();
    sqlite3 *db = s->db;
    sqlite3_stmt *st = NULL;
    q20_model *m = NULL;
    int nq, n, n_seed, i, q, o;
    char v[64];
    nq = dense(db, "questions", "qid");
    n = dense(db, "objects", "oid");
    if (nq < 0 || n < 0)
        FAIL("questions/objects ids are not dense");
    if (dense(db, "orow", "oid") != n || dense(db, "qcol", "qid") != nq)
        FAIL("orow/qcol do not match objects/questions");
    n_seed = n;
    if (meta_get(db, "n_seed", v, sizeof v) == 0) {
        char *end;
        long x = strtol(v, &end, 10);
        if (end != v && *end == 0 && x >= 0 && x <= n)
            n_seed = (int)x;
    }
    m = q20_model_alloc(nq, n);
    if (!m)
        FAIL("out of memory");
    m->n_seed = n_seed;
    /* questions */
    if (sqlite3_prepare_v2(db, "SELECT key, text, scope, kdef, asked, unsure FROM questions ORDER BY qid",
                           -1, &st, NULL) != SQLITE_OK)
        FAIL("questions: %s", sqlite3_errmsg(db));
    for (q = 0; sqlite3_step(st) == SQLITE_ROW && q < nq; q++) {
        const void *kd = sqlite3_column_blob(st, 3);
        int kl = sqlite3_column_bytes(st, 3);
        m->qkey[q] = dup_text(st, 0);
        m->qtext[q] = dup_text(st, 1);
        m->qscope[q] = dup_text(st, 2);
        if (!m->qkey[q] || !m->qtext[q] || !m->qscope[q])
            FAIL("out of memory");
        if (kd && kl > 0)
            memcpy(m->kdef[q], kd, kl < Q20_NKINDS ? (size_t)kl : Q20_NKINDS);
        m->asked[q] = sqlite3_column_int(st, 4);
        m->unsure[q] = sqlite3_column_int(st, 5);
    }
    sqlite3_finalize(st);
    st = NULL;
    /* objects */
    if (sqlite3_prepare_v2(db, "SELECT name, kind, cid, pop, played, won, taught FROM objects ORDER BY oid",
                           -1, &st, NULL) != SQLITE_OK)
        FAIL("objects: %s", sqlite3_errmsg(db));
    for (o = 0; sqlite3_step(st) == SQLITE_ROW && o < n; o++) {
        int k = sqlite3_column_int(st, 1);
        if (k < 0 || k >= Q20_NKINDS)
            FAIL("object %d: bad kind %d", o, k);
        m->names[o] = dup_text(st, 0);
        if (!m->names[o])
            FAIL("out of memory");
        m->kind[o] = k;
        m->cls[o] = sqlite3_column_type(st, 2) == SQLITE_NULL ? -1 : sqlite3_column_int(st, 2);
        m->pop[o] = sqlite3_column_double(st, 3);
        m->played[o] = sqlite3_column_int(st, 4);
        m->won[o] = sqlite3_column_int(st, 5);
        m->taught[o] = sqlite3_column_int(st, 6) != 0;
    }
    sqlite3_finalize(st);
    st = NULL;
    /* rows (orow) */
    if (sqlite3_prepare_v2(db, "SELECT p FROM orow ORDER BY oid", -1, &st, NULL) != SQLITE_OK)
        FAIL("orow: %s", sqlite3_errmsg(db));
    for (o = 0; sqlite3_step(st) == SQLITE_ROW && o < n; o++) {
        const void *b = sqlite3_column_blob(st, 0);
        if (sqlite3_column_bytes(st, 0) != nq || (!b && nq))
            FAIL("a row length is not %d (questions)", nq);
        memcpy(m->rows + (size_t)o * nq, b, (size_t)nq);
    }
    sqlite3_finalize(st);
    st = NULL;
    /* cols (qcol: seed objects), then the taught objects' orow values */
    if (sqlite3_prepare_v2(db, "SELECT p FROM qcol ORDER BY qid", -1, &st, NULL) != SQLITE_OK)
        FAIL("qcol: %s", sqlite3_errmsg(db));
    for (q = 0; sqlite3_step(st) == SQLITE_ROW && q < nq; q++) {
        const void *b = sqlite3_column_blob(st, 0);
        if (sqlite3_column_bytes(st, 0) != n_seed || (!b && n_seed))
            FAIL("qcol blobs are not %d bytes (n_seed)", n_seed);
        memcpy(m->cols + (size_t)q * m->ncap, b, (size_t)n_seed);
        for (o = n_seed; o < n; o++)
            m->cols[(size_t)q * m->ncap + o] = m->rows[(size_t)o * nq + q];
    }
    sqlite3_finalize(st);
    st = NULL;
    if (q20_model_finish(m) < 0)
        FAIL("bad model");
    /* learn rows: learned[(o, q)] = [y, no, b0 = base byte]; cell recomputed */
    if (sqlite3_prepare_v2(db, "SELECT oid, qid, yes, no FROM learn", -1, &st, NULL) != SQLITE_OK)
        FAIL("learn: %s", sqlite3_errmsg(db));
    while (sqlite3_step(st) == SQLITE_ROW) {
        int lo = sqlite3_column_int(st, 0), lq = sqlite3_column_int(st, 1);
        int y = sqlite3_column_int(st, 2), no = sqlite3_column_int(st, 3), b0;
        if (lo < 0 || lo >= n || lq < 0 || lq >= nq)
            continue;
        b0 = m->rows[(size_t)lo * nq + lq];
        if (!q20_learned_put(m, lo, lq, y, no, b0))
            FAIL("out of memory");
        q20_set_cell(m, lo, lq, q20_cell_from_counts(m, lo, y, no, b0));
    }
    sqlite3_finalize(st);
    st = NULL;
    load_book(s, m);
    (void)i;
    q20_model_free(s->m);
    s->m = m;
    s->load_ms += now_ms() - t0;
    return m;
fail:
    if (st)
        sqlite3_finalize(st);
    q20_model_free(m);
    return NULL;
}

char *q20_store_describe(q20_store *s, int oid)
{
    sqlite3_stmt *st;
    char *r = NULL;
    if (sqlite3_prepare_v2(s->db, "SELECT text FROM descs WHERE oid = ?", -1, &st, NULL) != SQLITE_OK)
        return NULL;
    sqlite3_bind_int(st, 1, oid);
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL)
        r = dup_text(st, 0);
    sqlite3_finalize(st);
    return r;
}

int q20_store_last_game(q20_store *s, int *oid, int *nq)
{
    if (!s->last_loaded) {
        sqlite3_stmt *st;
        s->has_last = 0;
        if (sqlite3_prepare_v2(s->db, "SELECT oid, nq FROM games WHERE oid IS NOT NULL AND "
                               "outcome IN ('won', 'picked', 'taught') ORDER BY gid DESC LIMIT 1",
                               -1, &st, NULL) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) {
                int o = sqlite3_column_int(st, 0);
                if (!s->m || (o >= 0 && o < s->m->n)) {
                    s->has_last = 1;
                    s->last_oid = o;
                    s->last_nq = sqlite3_column_int(st, 1);
                }
            }
            sqlite3_finalize(st);
        }
        s->last_loaded = 1;
    }
    if (s->has_last) {
        if (oid) *oid = s->last_oid;
        if (nq) *nq = s->last_nq;
    }
    return s->has_last;
}

/* ---------------------------------------------------------------- record_game */

typedef struct snap {
    long long stats[Q20_NSTATS];
    int recent[Q20_RECENT_N], nrecent, last_loaded, has_last, last_oid, last_nq;
    int nq_ord, *qs, *asked, *unsure;      /* per game.order */
    int oid, played, won;
    int *cell;                              /* per order: old byte */
    q20_learned *rec;                       /* per order: old record (key 0 = none) */
} snap;

static void snap_free(snap *sn)
{
    free(sn->qs); free(sn->asked); free(sn->unsure); free(sn->cell); free(sn->rec);
}

static int snap_take(q20_store *s, q20_game *g, int oid, snap *sn)
{
    q20_model *m = g->m;
    int i, k = g->norder;
    memset(sn, 0, sizeof *sn);
    memcpy(sn->stats, s->stats, sizeof sn->stats);
    memcpy(sn->recent, s->recent, sizeof sn->recent);
    sn->nrecent = s->nrecent;
    sn->last_loaded = s->last_loaded; sn->has_last = s->has_last;
    sn->last_oid = s->last_oid; sn->last_nq = s->last_nq;
    sn->nq_ord = k;
    sn->qs = malloc(((size_t)k + 1) * sizeof(int));
    sn->asked = malloc(((size_t)k + 1) * sizeof(int));
    sn->unsure = malloc(((size_t)k + 1) * sizeof(int));
    sn->cell = malloc(((size_t)k + 1) * sizeof(int));
    sn->rec = calloc((size_t)k + 1, sizeof(q20_learned));
    if (!sn->qs || !sn->asked || !sn->unsure || !sn->cell || !sn->rec) {
        snap_free(sn);
        return -1;
    }
    sn->oid = oid;
    for (i = 0; i < k; i++) {
        int q = g->order[i];
        sn->qs[i] = q;
        sn->asked[i] = m->asked[q];
        sn->unsure[i] = m->unsure[q];
        if (oid >= 0) {
            q20_learned *r = q20_learned_get(m, oid, q);
            sn->cell[i] = q20_cell(m, oid, q);
            if (r) sn->rec[i] = *r;
        }
    }
    if (oid >= 0) {
        sn->played = m->played[oid];
        sn->won = m->won[oid];
    }
    return 0;
}

static void snap_restore(q20_store *s, q20_game *g, snap *sn)
{
    q20_model *m = g->m;
    int i;
    memcpy(s->stats, sn->stats, sizeof s->stats);
    memcpy(s->recent, sn->recent, sizeof s->recent);
    s->nrecent = sn->nrecent;
    s->last_loaded = sn->last_loaded; s->has_last = sn->has_last;
    s->last_oid = sn->last_oid; s->last_nq = sn->last_nq;
    for (i = 0; i < sn->nq_ord; i++) {
        m->asked[sn->qs[i]] = sn->asked[i];
        m->unsure[sn->qs[i]] = sn->unsure[i];
    }
    if (sn->oid >= 0 && sn->oid < m->n) {
        m->played[sn->oid] = sn->played;
        m->won[sn->oid] = sn->won;
        for (i = 0; i < sn->nq_ord; i++) {
            int q = sn->qs[i];
            q20_set_cell(m, sn->oid, q, sn->cell[i]);
            if (sn->rec[i].key)
                q20_learned_put(m, sn->oid, q, sn->rec[i].yes, sn->rec[i].no, sn->rec[i].b0);
            else
                q20_learned_del(m, sn->oid, q);
        }
    }
}

static int step_done(sqlite3_stmt *st)
{
    int rc = sqlite3_step(st);
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    return rc == SQLITE_DONE ? 0 : -1;
}

/* _record(): the writes of record_game inside the caller's transaction. */
static int record(q20_store *s, q20_game *g, int oid, const char *outcome)
{
    q20_model *m = g->m;
    sqlite3 *db = s->db;
    sqlite3_stmt *a = NULL, *b = NULL;
    int rc = -1, i, nd = 0, *d = NULL, won;
    char *answers = NULL;
    size_t alen;
    if (strcmp(outcome, "won") && strcmp(outcome, "picked") && strcmp(outcome, "taught") &&
        strcmp(outcome, "skipped"))
        return -1;
    if (oid >= 0) {
        int scale = strcmp(outcome, "taught") == 0 ? Q20_NEW_SCALE : 1;
        d = malloc(((size_t)g->norder + 1) * 3 * sizeof *d);
        if (!d || (nd = q20_apply_learning(g, oid, scale, d)) < 0)
            goto out;
        if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO learn(oid, qid, yes, no) VALUES (?, ?, 0, 0)",
                               -1, &a, NULL) != SQLITE_OK)
            goto out;
        for (i = 0; i < nd; i++) {
            sqlite3_bind_int(a, 1, oid);
            sqlite3_bind_int(a, 2, d[3 * i]);
            if (step_done(a) < 0)
                goto out;
        }
        if (sqlite3_prepare_v2(db, "UPDATE learn SET yes = yes + ?, no = no + ? WHERE oid = ? AND qid = ?",
                               -1, &b, NULL) != SQLITE_OK)
            goto out;
        for (i = 0; i < nd; i++) {
            sqlite3_bind_int(b, 1, d[3 * i + 1]);
            sqlite3_bind_int(b, 2, d[3 * i + 2]);
            sqlite3_bind_int(b, 3, oid);
            sqlite3_bind_int(b, 4, d[3 * i]);
            if (step_done(b) < 0)
                goto out;
        }
        sqlite3_finalize(a);
        sqlite3_finalize(b);
        a = b = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE objects SET played = ?, won = ? WHERE oid = ?", -1, &a, NULL) != SQLITE_OK)
            goto out;
        sqlite3_bind_int(a, 1, m->played[oid]);
        sqlite3_bind_int(a, 2, m->won[oid]);
        sqlite3_bind_int(a, 3, oid);
        if (step_done(a) < 0)
            goto out;
        sqlite3_finalize(a);
        a = NULL;
    }
    if (sqlite3_prepare_v2(db, "UPDATE questions SET asked = asked + 1, unsure = unsure + ? WHERE qid = ?",
                           -1, &a, NULL) != SQLITE_OK)
        goto out;
    for (i = 0; i < g->norder; i++) {
        int q = g->order[i], u = g->askv[q] == Q20_UNSURE ? 1 : 0;
        m->asked[q] += 1;
        m->unsure[q] += u;
        sqlite3_bind_int(a, 1, u);
        sqlite3_bind_int(a, 2, q);
        if (step_done(a) < 0)
            goto out;
    }
    sqlite3_finalize(a);
    a = NULL;
    alen = (size_t)g->norder * 12 + 16;
    answers = malloc(alen);
    if (!answers)
        goto out;
    q20_answers_compact(g, answers, alen);
    if (sqlite3_prepare_v2(db, "INSERT INTO games(t, oid, outcome, nq, kind, answers) VALUES (?, ?, ?, ?, ?, ?)",
                           -1, &a, NULL) != SQLITE_OK)
        goto out;
    sqlite3_bind_int64(a, 1, s->fixed_time > 0 ? s->fixed_time : (long long)time(NULL));
    if (oid >= 0) sqlite3_bind_int(a, 2, oid);
    else sqlite3_bind_null(a, 2);
    sqlite3_bind_text(a, 3, outcome, -1, SQLITE_STATIC);
    sqlite3_bind_int(a, 4, g->count);
    if (g->kind_answer >= 0) sqlite3_bind_int(a, 5, g->kind_answer);
    else sqlite3_bind_null(a, 5);
    sqlite3_bind_text(a, 6, answers, -1, SQLITE_STATIC);
    if (step_done(a) < 0)
        goto out;
    sqlite3_finalize(a);
    a = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM games WHERE gid <= (SELECT MAX(gid) FROM games) - ?", -1, &a,
                           NULL) != SQLITE_OK)
        goto out;
    sqlite3_bind_int(a, 1, Q20_GAMES_KEEP);
    if (step_done(a) < 0)
        goto out;
    sqlite3_finalize(a);
    a = NULL;
    won = strcmp(outcome, "won") == 0;
    s->stats[Q20_ST_GAMES] += 1;
    if (won) {
        s->stats[Q20_ST_ME] += 1;
        s->stats[Q20_ST_QSUM] += g->count;
    } else {
        s->stats[Q20_ST_YOU] += 1;
    }
    if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(key, value) VALUES (?, ?)", -1, &a, NULL) != SQLITE_OK)
        goto out;
    for (i = 0; i < Q20_NSTATS; i++) {
        char v[32];
        snprintf(v, sizeof v, "%lld", s->stats[i]);
        sqlite3_bind_text(a, 1, STAT_KEYS[i], -1, SQLITE_STATIC);
        sqlite3_bind_text(a, 2, v, -1, SQLITE_TRANSIENT);
        if (step_done(a) < 0)
            goto out;
    }
    if (oid >= 0) {
        int nr = 1, r[Q20_RECENT_N];
        r[0] = oid;
        for (i = 0; i < s->nrecent && nr < Q20_RECENT_N; i++)
            if (s->recent[i] != oid)
                r[nr++] = s->recent[i];
        memcpy(s->recent, r, sizeof r);
        s->nrecent = nr;
        if (strcmp(outcome, "skipped") != 0) {
            s->has_last = 1;
            s->last_oid = oid;
            s->last_nq = g->count;
            s->last_loaded = 1;
        }
    }
    rc = 0;
out:
    if (a) sqlite3_finalize(a);
    if (b) sqlite3_finalize(b);
    free(d);
    free(answers);
    return rc;
}

static int commit_or_rollback(q20_store *s, int ok)
{
    if (ok == 0 && q20_store_before_commit && q20_store_before_commit())
        ok = -1;
    if (ok == 0 && exec(s->db, "COMMIT") == 0)
        return 0;
    exec(s->db, "ROLLBACK");
    return -1;
}

int q20_store_record_game(q20_store *s, q20_game *g, int oid, const char *outcome)
{
    snap sn;
    int rc;
    if (!s->rw || (oid >= g->m->n) || snap_take(s, g, oid, &sn) < 0)
        return -1;
    if (exec(s->db, "BEGIN") < 0) {
        snap_free(&sn);
        return -1;
    }
    rc = commit_or_rollback(s, record(s, g, oid, outcome));
    if (rc < 0)
        snap_restore(s, g, &sn);
    snap_free(&sn);
    return rc;
}

/* ---------------------------------------------------------------- teach */

static int has_name_tables(sqlite3 *db)
{
    return one_int(db, "SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND "
                       "name IN ('nkey', 'nfz', 'nbig')", 0) == 3;
}

/* insert_name_keys(con, oid, alias) inside the caller's transaction. 0 ok (or nothing to
 * index), -1 on a SQL error. */
static int insert_name_keys(sqlite3 *db, int oid, const char *alias)
{
    q20_index_rows r;
    sqlite3_stmt *a = NULL, *b = NULL, *c = NULL;
    int rc = -1, i, j;
    if (q20_index_rows_make(alias, &r) <= 0)
        return 0;
    if (sqlite3_prepare_v2(db, "INSERT INTO nkey(key, tier, alen, oid) VALUES (?, ?, ?, ?)", -1, &a, NULL) ||
        sqlite3_prepare_v2(db, "INSERT INTO nfz(oid, ckey, alen) VALUES (?, ?, ?)", -1, &b, NULL) ||
        sqlite3_prepare_v2(db, "INSERT INTO nbig(bg, fid) VALUES (?, ?)", -1, &c, NULL))
        goto out;
    for (i = 0; i < r.nk; i++) {
        sqlite3_bind_text(a, 1, r.nkey[i], -1, SQLITE_STATIC);
        sqlite3_bind_int(a, 2, r.ntier[i]);
        sqlite3_bind_int(a, 3, r.alen);
        sqlite3_bind_int(a, 4, oid);
        if (step_done(a) < 0)
            goto out;
    }
    for (i = 0; i < r.nf; i++) {
        long long fid;
        sqlite3_bind_int(b, 1, oid);
        sqlite3_bind_text(b, 2, r.fkey[i], -1, SQLITE_STATIC);
        sqlite3_bind_int(b, 3, r.alen);
        if (step_done(b) < 0)
            goto out;
        fid = sqlite3_last_insert_rowid(db);
        for (j = 0; j < r.nbg[i]; j++) {
            sqlite3_bind_text(c, 1, r.bg[i][j], -1, SQLITE_STATIC);
            sqlite3_bind_int64(c, 2, fid);
            if (step_done(c) < 0)
                goto out;
        }
    }
    rc = 0;
out:
    sqlite3_finalize(a);
    sqlite3_finalize(b);
    sqlite3_finalize(c);
    q20_index_rows_free(&r);
    return rc;
}

int q20_store_teach(q20_store *s, q20_game *g, const char *name_in, int kind)
{
    q20_model *m = g->m;
    sqlite3 *db = s->db;
    sqlite3_stmt *st = NULL;
    snap sn;
    uint8_t *row = NULL;
    char *name = NULL, *norm = NULL;
    int oid = -1, ok = -1;
    if (!s->rw)
        return -1;
    name = q20_collapse_ws(name_in);
    norm = name ? q20_normalize(name) : NULL;
    if (!name || !norm || !norm[0])
        goto out;
    if (kind < 0)
        kind = q20_infer_kind(g);
    row = malloc((size_t)m->nq + 1);
    if (!row || q20_new_object_row(g, kind, row) < 0)
        goto out;
    if (snap_take(s, g, -1, &sn) < 0)
        goto out;
    if (exec(db, "BEGIN") < 0) {
        snap_free(&sn);
        goto out;
    }
    oid = q20_add_object(m, name, kind, row, Q20_TAUGHT_POP);
    if (oid < 0)
        goto done;
    if (sqlite3_prepare_v2(db, "INSERT INTO objects(oid, name, kind, cid, pop, taught) VALUES (?, ?, ?, NULL, ?, 1)",
                           -1, &st, NULL) != SQLITE_OK)
        goto done;
    sqlite3_bind_int(st, 1, oid);
    sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
    sqlite3_bind_int(st, 3, kind);
    sqlite3_bind_double(st, 4, Q20_TAUGHT_POP);
    if (step_done(st) < 0)
        goto done;
    sqlite3_finalize(st);
    st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT INTO names(norm, oid, alias) VALUES (?, ?, ?)", -1, &st, NULL) != SQLITE_OK)
        goto done;
    sqlite3_bind_text(st, 1, norm, -1, SQLITE_STATIC);
    sqlite3_bind_int(st, 2, oid);
    sqlite3_bind_text(st, 3, name, -1, SQLITE_STATIC);
    if (step_done(st) < 0)
        goto done;
    sqlite3_finalize(st);
    st = NULL;
    if (has_name_tables(db) && insert_name_keys(db, oid, name) < 0)
        goto done;
    if (sqlite3_prepare_v2(db, "INSERT INTO orow(oid, p) VALUES (?, ?)", -1, &st, NULL) != SQLITE_OK)
        goto done;
    sqlite3_bind_int(st, 1, oid);
    sqlite3_bind_blob(st, 2, row, m->nq, SQLITE_STATIC);
    if (step_done(st) < 0)
        goto done;
    sqlite3_finalize(st);
    st = NULL;
    ok = record(s, g, oid, "taught");
done:
    if (st)
        sqlite3_finalize(st);
    if (commit_or_rollback(s, ok) < 0) {
        snap_restore(s, g, &sn);
        if (oid >= 0 && oid == m->n - 1)
            q20_drop_last_object(m, oid);
        oid = -1;
    }
    snap_free(&sn);
out:
    free(row);
    free(name);
    free(norm);
    return oid;
}

/* ---------------------------------------------------------------- files */

static void fsync_dir(const char *path)
{
    char dir[1024];
    char *sl;
    int fd;
    snprintf(dir, sizeof dir, "%s", path);
    sl = strrchr(dir, '/');
    if (sl)
        *(sl == dir ? sl + 1 : sl) = 0;
    else
        snprintf(dir, sizeof dir, ".");
    fd = open(dir, O_RDONLY);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

int q20_copy_atomic(const char *src, const char *dst)
{
    char tmp[1100], buf[65536];
    int in, out, rc = -1;
    ssize_t r;
    snprintf(tmp, sizeof tmp, "%s.tmp", dst);
    in = open(src, O_RDONLY);
    if (in < 0)
        return -1;
    out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        close(in);
        return -1;
    }
    for (;;) {
        r = read(in, buf, sizeof buf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        {
            ssize_t off = 0;
            while (off < r) {
                ssize_t w = write(out, buf + off, (size_t)(r - off));
                if (w < 0 && errno == EINTR)
                    continue;
                if (w <= 0)
                    goto fail;
                off += w;
            }
        }
    }
    if (r < 0 || fsync(out) != 0)
        goto fail;
    if (close(out) != 0) {
        out = -1;
        goto fail;
    }
    out = -1;
    if (rename(tmp, dst) != 0)
        goto fail;
    fsync_dir(dst);
    rc = 0;
fail:
    close(in);
    if (out >= 0)
        close(out);
    if (rc < 0)
        unlink(tmp);
    return rc;
}

static int str_eq_or_diff(const char *a, const char *b)
{
    return strcmp(a, b) != 0;
}

static int read_build_id(const char *path, char *buf, size_t len)
{
    sqlite3 *db = connect_db(path, 0);
    int rc = -1;
    buf[0] = 0;
    if (!db)
        return -1;
    if (meta_get(db, "build_id", buf, len) == 0 && buf[0])
        rc = 0;
    sqlite3_close(db);
    return rc;
}

/* Remap "k:0,12:2,..." answers string using qmap (unknown old qids dropped). */
static char *remap_answers(const char *answers, const int *qmap, int nq_old)
{
    size_t cap = answers ? strlen(answers) + 32 : 32, off = 0;
    char *out = malloc(cap);
    const char *p = answers ? answers : "";
    if (!out)
        return NULL;
    out[0] = 0;
    while (*p) {
        const char *comma = strchr(p, ','), *colon;
        size_t plen = comma ? (size_t)(comma - p) : strlen(p);
        if (plen > 0) {
            colon = memchr(p, ':', plen);
            if (colon && colon - p == 1 && p[0] == 'k') {
                if (off + plen + 2 >= cap) {
                    char *nb = realloc(out, (cap *= 2));
                    if (!nb) { free(out); return NULL; }
                    out = nb;
                }
                if (off) out[off++] = ',';
                memcpy(out + off, p, plen);
                off += plen;
                out[off] = 0;
            } else if (colon) {
                char *end;
                long oq = strtol(p, &end, 10);
                if (end == colon && oq >= 0 && oq < nq_old && qmap[oq] >= 0) {
                    int nq = qmap[oq];
                    size_t vlen = plen - (size_t)(colon - p);
                    if (off + 24 + vlen >= cap) {
                        char *nb = realloc(out, (cap = cap * 2 + 32));
                        if (!nb) { free(out); return NULL; }
                        out = nb;
                    }
                    off += (size_t)snprintf(out + off, cap - off, "%s%d%.*s", off ? "," : "",
                                            nq, (int)vlen, colon);
                }
            }
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    return out;
}

typedef struct upg_name {
    int oid;
    char *norm;
    char *alias;
} upg_name;

typedef struct upg_alias_ent {
    char *norm;
    int oid;
    int count;
} upg_alias_ent;

static int cmp_upg_alias(const void *a, const void *b)
{
    return strcmp(((const upg_alias_ent *)a)->norm, ((const upg_alias_ent *)b)->norm);
}

static int find_unique_alias(const upg_alias_ent *ents, int n, const char *norm)
{
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        int c = strcmp(ents[mid].norm, norm);
        if (c == 0)
            return ents[mid].count == 1 ? ents[mid].oid : -1;
        if (c < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

/* Migrate learning from save_path onto a fresh copy of data_path (DESIGN 6.1 Upgrade).
 * Leaves save_path untouched on any error. Returns 0 ok, -1 error. */
static int upgrade_db(const char *data_path, const char *save_path)
{
    char new_path[1100], old_path[1100], old_bid[128];
    sqlite3 *old = NULL, *nc = NULL;
    sqlite3_stmt *st = NULL, *st2 = NULL, *st3 = NULL;
    int rc = -1, i;
    int nq_new = 0, nq_old = 0, n_new = 0, n_old = 0;
    char **new_qkey = NULL, **new_onorm = NULL;
    uint8_t *nkdef = NULL;
    int *qmap = NULL, *omap = NULL, *played = NULL, *won = NULL;
    upg_alias_ent *aliases = NULL;
    int naliases = 0, cap_aliases = 0;
    upg_name *onames = NULL;
    int nonames = 0, cap_onames = 0;

    if (snprintf(new_path, sizeof new_path, "%s.new", save_path) >= (int)sizeof new_path ||
        snprintf(old_path, sizeof old_path, "%s.old", save_path) >= (int)sizeof old_path)
        return -1;
    unlink(new_path);
    if (q20_copy_atomic(data_path, new_path) < 0)
        return -1;
    old = connect_db(save_path, 0);
    nc = connect_db(new_path, 1);
    if (!old || !nc)
        goto fail;

    nq_new = (int)one_int(nc, "SELECT COUNT(*) FROM questions", 0);
    nq_old = (int)one_int(old, "SELECT COALESCE(MAX(qid), -1) + 1 FROM questions", 0);
    n_new = (int)one_int(nc, "SELECT COUNT(*) FROM objects", 0);
    n_old = (int)one_int(old, "SELECT COALESCE(MAX(oid), -1) + 1 FROM objects", 0);
    if (nq_new <= 0 || n_new < 0 || nq_old < 0 || n_old < 0)
        goto fail;

    new_qkey = calloc((size_t)nq_new, sizeof *new_qkey);
    nkdef = calloc((size_t)nq_new * Q20_NKINDS, 1);
    new_onorm = calloc((size_t)n_new + 1, sizeof *new_onorm);
    qmap = malloc(((size_t)nq_old + 1) * sizeof *qmap);
    omap = malloc(((size_t)n_old + 1) * sizeof *omap);
    played = calloc((size_t)(n_new + n_old + 1), sizeof *played);
    won = calloc((size_t)(n_new + n_old + 1), sizeof *won);
    if (!new_qkey || !nkdef || !new_onorm || !qmap || !omap || !played || !won)
        goto fail;
    for (i = 0; i <= nq_old; i++) qmap[i] = -1;
    for (i = 0; i <= n_old; i++) omap[i] = -1;

    if (sqlite3_prepare_v2(nc, "SELECT qid, key, kdef FROM questions ORDER BY qid", -1, &st, NULL) != SQLITE_OK)
        goto fail;
    while (sqlite3_step(st) == SQLITE_ROW) {
        int q = sqlite3_column_int(st, 0);
        const void *kd = sqlite3_column_blob(st, 2);
        int kl = sqlite3_column_bytes(st, 2);
        if (q >= 0 && q < nq_new) {
            new_qkey[q] = dup_text(st, 1);
            if (!new_qkey[q]) goto fail;
            if (kd && kl > 0)
                memcpy(nkdef + (size_t)q * Q20_NKINDS, kd, kl < Q20_NKINDS ? (size_t)kl : Q20_NKINDS);
        }
    }
    sqlite3_finalize(st);
    st = NULL;

    if (sqlite3_prepare_v2(nc, "SELECT oid, name FROM objects ORDER BY oid", -1, &st, NULL) != SQLITE_OK)
        goto fail;
    while (sqlite3_step(st) == SQLITE_ROW) {
        int o = sqlite3_column_int(st, 0);
        const char *nm = (const char *)sqlite3_column_text(st, 1);
        if (o >= 0 && o < n_new && nm) {
            new_onorm[o] = q20_normalize(nm);
            if (!new_onorm[o]) goto fail;
        }
    }
    sqlite3_finalize(st);
    st = NULL;

    if (sqlite3_prepare_v2(nc, "SELECT norm, oid FROM names", -1, &st, NULL) != SQLITE_OK)
        goto fail;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *nm = (const char *)sqlite3_column_text(st, 0);
        int o = sqlite3_column_int(st, 1);
        if (!nm) continue;
        if (naliases >= cap_aliases) {
            int nc2 = cap_aliases ? cap_aliases * 2 : 256;
            upg_alias_ent *nb = realloc(aliases, (size_t)nc2 * sizeof *nb);
            if (!nb) goto fail;
            aliases = nb;
            cap_aliases = nc2;
        }
        aliases[naliases].norm = strdup(nm);
        if (!aliases[naliases].norm) goto fail;
        aliases[naliases].oid = o;
        aliases[naliases].count = 1;
        naliases++;
    }
    sqlite3_finalize(st);
    st = NULL;
    if (naliases > 1) {
        int w = 0;
        qsort(aliases, (size_t)naliases, sizeof *aliases, cmp_upg_alias);
        for (i = 0; i < naliases; i++) {
            if (w > 0 && strcmp(aliases[w - 1].norm, aliases[i].norm) == 0) {
                if (aliases[w - 1].oid != aliases[i].oid)
                    aliases[w - 1].count = 2;
                free(aliases[i].norm);
            } else {
                aliases[w++] = aliases[i];
            }
        }
        naliases = w;
    }

    if (sqlite3_prepare_v2(old, "SELECT oid, norm, alias FROM names ORDER BY rowid", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            if (nonames >= cap_onames) {
                int nc2 = cap_onames ? cap_onames * 2 : 256;
                upg_name *nb = realloc(onames, (size_t)nc2 * sizeof *nb);
                if (!nb) goto fail;
                onames = nb;
                cap_onames = nc2;
            }
            onames[nonames].oid = sqlite3_column_int(st, 0);
            onames[nonames].norm = dup_text(st, 1);
            onames[nonames].alias = dup_text(st, 2);
            if (!onames[nonames].norm || !onames[nonames].alias) goto fail;
            nonames++;
        }
        sqlite3_finalize(st);
        st = NULL;
    }

    if (exec(nc, "BEGIN") < 0)
        goto fail;

    /* Map questions and carry over asked/unsure stats. */
    if (sqlite3_prepare_v2(old, "SELECT qid, key, asked, unsure FROM questions", -1, &st, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(nc, "UPDATE questions SET asked = ?, unsure = ? WHERE qid = ?", -1, &st2, NULL) != SQLITE_OK)
        goto rollback;
    while (sqlite3_step(st) == SQLITE_ROW) {
        int oq = sqlite3_column_int(st, 0);
        const char *key = (const char *)sqlite3_column_text(st, 1);
        int asked = sqlite3_column_int(st, 2);
        int unsure = sqlite3_column_int(st, 3);
        int nq = -1;
        if (key) {
            for (i = 0; i < nq_new; i++)
                if (new_qkey[i] && strcmp(new_qkey[i], key) == 0) { nq = i; break; }
        }
        if (oq >= 0 && oq < nq_old && nq >= 0) {
            qmap[oq] = nq;
            sqlite3_bind_int(st2, 1, asked);
            sqlite3_bind_int(st2, 2, unsure);
            sqlite3_bind_int(st2, 3, nq);
            if (step_done(st2) < 0) goto rollback;
        }
    }
    sqlite3_finalize(st);
    sqlite3_finalize(st2);
    st = st2 = NULL;

    /* Map objects and migrate taught objects. */
    {
        int new_tables = has_name_tables(nc);
        int next_oid = n_new;
        if (sqlite3_prepare_v2(old, "SELECT oid, name, kind, pop, played, won, taught FROM objects ORDER BY oid",
                               -1, &st, NULL) != SQLITE_OK)
            goto rollback;
        while (sqlite3_step(st) == SQLITE_ROW) {
            int oid = sqlite3_column_int(st, 0);
            const char *name = (const char *)sqlite3_column_text(st, 1);
            int kind = sqlite3_column_int(st, 2);
            double pop = sqlite3_column_double(st, 3);
            int pl = sqlite3_column_int(st, 4);
            int wn = sqlite3_column_int(st, 5);
            int taught = sqlite3_column_int(st, 6) != 0;
            char *key = name ? q20_normalize(name) : NULL;
            int tgt = -1;
            if (!key) goto rollback;
            for (i = 0; i < n_new; i++)
                if (new_onorm[i] && strcmp(new_onorm[i], key) == 0) { tgt = i; break; }
            if (tgt < 0)
                tgt = find_unique_alias(aliases, naliases, key);
            if (tgt < 0 && taught && kind >= 0 && kind < Q20_NKINDS) {
                uint8_t *row = malloc((size_t)nq_new + 1);
                sqlite3_stmt *qs = NULL;
                int wrote_name = 0;
                if (!row) { free(key); goto rollback; }
                for (i = 0; i < nq_new; i++)
                    row[i] = nkdef[(size_t)i * Q20_NKINDS + kind];
                if (sqlite3_prepare_v2(old, "SELECT p FROM orow WHERE oid = ?", -1, &qs, NULL) == SQLITE_OK) {
                    sqlite3_bind_int(qs, 1, oid);
                    if (sqlite3_step(qs) == SQLITE_ROW) {
                        const uint8_t *ob = sqlite3_column_blob(qs, 0);
                        int ol = sqlite3_column_bytes(qs, 0);
                        int oq;
                        for (oq = 0; ob && oq < ol && oq < nq_old; oq++)
                            if (qmap[oq] >= 0)
                                row[qmap[oq]] = ob[oq];
                    }
                    sqlite3_finalize(qs);
                }
                tgt = next_oid++;
                if (sqlite3_prepare_v2(nc, "INSERT INTO objects(oid, name, kind, cid, pop, taught) VALUES (?, ?, ?, NULL, ?, 1)",
                                       -1, &st2, NULL) != SQLITE_OK) {
                    free(row); free(key); goto rollback;
                }
                sqlite3_bind_int(st2, 1, tgt);
                sqlite3_bind_text(st2, 2, name, -1, SQLITE_STATIC);
                sqlite3_bind_int(st2, 3, kind);
                sqlite3_bind_double(st2, 4, pop);
                if (step_done(st2) < 0) { free(row); free(key); goto rollback; }
                sqlite3_finalize(st2); st2 = NULL;

                if (sqlite3_prepare_v2(nc, "INSERT INTO orow(oid, p) VALUES (?, ?)", -1, &st2, NULL) != SQLITE_OK) {
                    free(row); free(key); goto rollback;
                }
                sqlite3_bind_int(st2, 1, tgt);
                sqlite3_bind_blob(st2, 2, row, nq_new, SQLITE_STATIC);
                if (step_done(st2) < 0) { free(row); free(key); goto rollback; }
                sqlite3_finalize(st2); st2 = NULL;
                free(row);

                if (sqlite3_prepare_v2(nc, "INSERT INTO names(norm, oid, alias) VALUES (?, ?, ?)", -1, &st2, NULL) != SQLITE_OK) {
                    free(key); goto rollback;
                }
                for (i = 0; i < nonames; i++) {
                    if (onames[i].oid != oid) continue;
                    sqlite3_bind_text(st2, 1, onames[i].norm, -1, SQLITE_STATIC);
                    sqlite3_bind_int(st2, 2, tgt);
                    sqlite3_bind_text(st2, 3, onames[i].alias, -1, SQLITE_STATIC);
                    if (step_done(st2) < 0) { free(key); goto rollback; }
                    if (new_tables && insert_name_keys(nc, tgt, onames[i].alias) < 0) { free(key); goto rollback; }
                    wrote_name = 1;
                }
                if (!wrote_name) {
                    sqlite3_bind_text(st2, 1, key, -1, SQLITE_STATIC);
                    sqlite3_bind_int(st2, 2, tgt);
                    sqlite3_bind_text(st2, 3, name, -1, SQLITE_STATIC);
                    if (step_done(st2) < 0) { free(key); goto rollback; }
                    if (new_tables && insert_name_keys(nc, tgt, name) < 0) { free(key); goto rollback; }
                }
                sqlite3_finalize(st2); st2 = NULL;

                if (sqlite3_prepare_v2(old, "SELECT text FROM descs WHERE oid = ?", -1, &qs, NULL) == SQLITE_OK) {
                    sqlite3_bind_int(qs, 1, oid);
                    if (sqlite3_step(qs) == SQLITE_ROW) {
                        const char *dt = (const char *)sqlite3_column_text(qs, 0);
                        if (dt && sqlite3_prepare_v2(nc, "INSERT INTO descs(oid, text) VALUES (?, ?)", -1, &st2, NULL) == SQLITE_OK) {
                            sqlite3_bind_int(st2, 1, tgt);
                            sqlite3_bind_text(st2, 2, dt, -1, SQLITE_STATIC);
                            if (step_done(st2) < 0) { sqlite3_finalize(qs); free(key); goto rollback; }
                            sqlite3_finalize(st2); st2 = NULL;
                        }
                    }
                    sqlite3_finalize(qs);
                }
            }
            free(key);
            if (oid >= 0 && oid < n_old && tgt >= 0 && tgt < n_new + n_old) {
                omap[oid] = tgt;
                played[tgt] += pl;
                won[tgt] += wn;
            }
        }
        sqlite3_finalize(st);
        st = NULL;

        if (sqlite3_prepare_v2(nc, "UPDATE objects SET played = ?, won = ? WHERE oid = ?", -1, &st, NULL) != SQLITE_OK)
            goto rollback;
        for (i = 0; i < next_oid; i++) {
            if (!played[i] && !won[i]) continue;
            sqlite3_bind_int(st, 1, played[i]);
            sqlite3_bind_int(st, 2, won[i]);
            sqlite3_bind_int(st, 3, i);
            if (step_done(st) < 0) goto rollback;
        }
        sqlite3_finalize(st);
        st = NULL;
    }

    /* Remap learn rows. */
    if (sqlite3_prepare_v2(old, "SELECT oid, qid, yes, no FROM learn", -1, &st, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(nc, "INSERT OR IGNORE INTO learn(oid, qid, yes, no) VALUES (?, ?, 0, 0)", -1, &st2, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(nc, "UPDATE learn SET yes = yes + ?, no = no + ? WHERE oid = ? AND qid = ?", -1, &st3, NULL) != SQLITE_OK)
        goto rollback;
    while (sqlite3_step(st) == SQLITE_ROW) {
        int oo = sqlite3_column_int(st, 0), oq = sqlite3_column_int(st, 1);
        int y = sqlite3_column_int(st, 2), n = sqlite3_column_int(st, 3);
        int no = (oo >= 0 && oo < n_old) ? omap[oo] : -1;
        int nq = (oq >= 0 && oq < nq_old) ? qmap[oq] : -1;
        if (no < 0 || nq < 0) continue;
        sqlite3_bind_int(st2, 1, no);
        sqlite3_bind_int(st2, 2, nq);
        if (step_done(st2) < 0) goto rollback;
        sqlite3_bind_int(st3, 1, y);
        sqlite3_bind_int(st3, 2, n);
        sqlite3_bind_int(st3, 3, no);
        sqlite3_bind_int(st3, 4, nq);
        if (step_done(st3) < 0) goto rollback;
    }
    sqlite3_finalize(st); sqlite3_finalize(st2); sqlite3_finalize(st3);
    st = st2 = st3 = NULL;

    /* Remap games table. */
    if (sqlite3_prepare_v2(old, "SELECT gid, t, oid, outcome, nq, kind, answers FROM games ORDER BY gid",
                           -1, &st, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(nc, "INSERT INTO games(gid, t, oid, outcome, nq, kind, answers) VALUES (?, ?, ?, ?, ?, ?, ?)",
                           -1, &st2, NULL) != SQLITE_OK)
        goto rollback;
    while (sqlite3_step(st) == SQLITE_ROW) {
        long long gid = sqlite3_column_int64(st, 0), t = sqlite3_column_int64(st, 1);
        int oo = sqlite3_column_type(st, 2) == SQLITE_NULL ? -1 : sqlite3_column_int(st, 2);
        const char *outc = (const char *)sqlite3_column_text(st, 3);
        int nq = sqlite3_column_int(st, 4);
        int k_null = sqlite3_column_type(st, 5) == SQLITE_NULL;
        int kd = sqlite3_column_int(st, 5);
        const char *ans = (const char *)sqlite3_column_text(st, 6);
        char *rans = remap_answers(ans, qmap, nq_old);
        int no = (oo >= 0 && oo < n_old) ? omap[oo] : -1;
        if (!rans) goto rollback;
        sqlite3_bind_int64(st2, 1, gid);
        sqlite3_bind_int64(st2, 2, t);
        if (no >= 0) sqlite3_bind_int(st2, 3, no);
        else sqlite3_bind_null(st2, 3);
        sqlite3_bind_text(st2, 4, outc ? outc : "skipped", -1, SQLITE_STATIC);
        sqlite3_bind_int(st2, 5, nq);
        if (k_null) sqlite3_bind_null(st2, 6);
        else sqlite3_bind_int(st2, 6, kd);
        sqlite3_bind_text(st2, 7, rans, -1, SQLITE_STATIC);
        if (step_done(st2) < 0) { free(rans); goto rollback; }
        free(rans);
    }
    sqlite3_finalize(st); sqlite3_finalize(st2);
    st = st2 = NULL;

    /* Copy stats meta and mark origin. */
    if (sqlite3_prepare_v2(nc, "INSERT OR REPLACE INTO meta(key, value) VALUES (?, ?)", -1, &st, NULL) != SQLITE_OK)
        goto rollback;
    for (i = 0; i < Q20_NSTATS; i++) {
        char val[64];
        if (meta_get(old, STAT_KEYS[i], val, sizeof val) < 0 || !val[0])
            snprintf(val, sizeof val, "0");
        sqlite3_bind_text(st, 1, STAT_KEYS[i], -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, val, -1, SQLITE_TRANSIENT);
        if (step_done(st) < 0) goto rollback;
    }
    sqlite3_bind_text(st, 1, "origin", -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, "learned", -1, SQLITE_STATIC);
    if (step_done(st) < 0) goto rollback;
    old_bid[0] = 0;
    meta_get(old, "build_id", old_bid, sizeof old_bid);
    sqlite3_bind_text(st, 1, "upgraded_from", -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, old_bid, -1, SQLITE_TRANSIENT);
    if (step_done(st) < 0) goto rollback;
    sqlite3_finalize(st);
    st = NULL;

    if (exec(nc, "COMMIT") < 0)
        goto rollback;
    sqlite3_close(nc); nc = NULL;
    sqlite3_close(old); old = NULL;
    if (q20_copy_atomic(save_path, old_path) == 0 && rename(new_path, save_path) == 0) {
        fsync_dir(save_path);
        rc = 0;
    } else {
        unlink(new_path);
    }
    goto cleanup;

rollback:
    exec(nc, "ROLLBACK");
fail:
    if (st) sqlite3_finalize(st);
    if (st2) sqlite3_finalize(st2);
    if (st3) sqlite3_finalize(st3);
    if (nc) sqlite3_close(nc);
    if (old) sqlite3_close(old);
    unlink(new_path);
cleanup:
    if (new_qkey) { for (i = 0; i < nq_new; i++) free(new_qkey[i]); free(new_qkey); }
    if (new_onorm) { for (i = 0; i < n_new; i++) free(new_onorm[i]); free(new_onorm); }
    if (aliases) { for (i = 0; i < naliases; i++) free(aliases[i].norm); free(aliases); }
    if (onames) { for (i = 0; i < nonames; i++) { free(onames[i].norm); free(onames[i].alias); } free(onames); }
    free(nkdef); free(qmap); free(omap); free(played); free(won);
    return rc;
}

int q20_prepare_db(const char *data_path, const char *save_path, char *errbuf, size_t errlen)
{
    struct stat sb;
    char bad[1100], new_path[1100];
    if (snprintf(new_path, sizeof new_path, "%s.new", save_path) < (int)sizeof new_path &&
        stat(save_path, &sb) != 0 && stat(new_path, &sb) == 0 && q20_db_ok(new_path)) {
        sqlite3 *c = connect_db(new_path, 0);
        char orig[32] = "";
        if (c) {
            meta_get(c, "origin", orig, sizeof orig);
            sqlite3_close(c);
        }
        if (strcmp(orig, "learned") == 0 && rename(new_path, save_path) == 0)
            fsync_dir(save_path);
    }
    if (stat(save_path, &sb) == 0 && !q20_db_ok(save_path)) {
        snprintf(bad, sizeof bad, "%s.bad", save_path);
        unlink(bad);
        if (rename(save_path, bad) != 0) {
            snprintf(errbuf, errlen, "cannot move the bad %s aside", save_path);
            return -1;
        }
    }
    if (stat(save_path, &sb) != 0) {
        sqlite3 *db;
        if (!q20_db_ok(data_path)) {
            snprintf(errbuf, errlen, "no usable database: %s", data_path);
            return -1;
        }
        if (q20_copy_atomic(data_path, save_path) < 0) {
            snprintf(errbuf, errlen, "cannot copy %s to %s", data_path, save_path);
            return -1;
        }
        db = connect_db(save_path, 1);
        if (db) {
            exec(db, "BEGIN");
            exec(db, "INSERT OR REPLACE INTO meta(key, value) VALUES ('origin', 'learned')");
            exec(db, "COMMIT");
            sqlite3_close(db);
        }
    } else if (q20_db_ok(data_path)) {
        char base_bid[128], save_bid[128];
        if (read_build_id(data_path, base_bid, sizeof base_bid) == 0 &&
            (read_build_id(save_path, save_bid, sizeof save_bid) < 0 ||
             str_eq_or_diff(base_bid, save_bid))) {
            (void)upgrade_db(data_path, save_path);
        }
    }
    return 0;
}
