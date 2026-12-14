/* q20model.c — tables, Python sum()/fsum()/round() ports and the in-RAM Model (DESIGN 3) of the
 * C port of games/q20/q20_engine.py. See q20core.h for the exactness rules. */
#include "q20core.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

const int Q20_GUESS_AT[Q20_GUESS_AT_N] = {20, 25, 30};
const char Q20_KINDS[] = "PCAFTLO";
const char *const Q20_KIND_NAMES[Q20_NKINDS] = {"Person", "Character", "Animal", "Food or plant",
                                                "Thing", "Place", "Something else"};
/* KIND_ROOTS: root question keys per kind (F: the larger of the two) */
static const char *const KIND_ROOTS[Q20_NKINDS][2] = {
    {"person", NULL}, {"fictional", NULL}, {"animal", NULL}, {"edible", "plant"},
    {"manmade", NULL}, {"place", NULL}, {NULL, NULL}};

int q20_sum_mode = 0;

/* ---------------------------------------------------------------- sums */

/* Add x to a Python sum() accumulator (mode 0: f += x; mode 1: CPython 3.12 Neumaier step). */
void q20_acc_add(q20_acc *a, double x)
{
    double t;
    if (!q20_sum_mode) {
        a->f += x;
        return;
    }
    t = a->f + x;
    if (fabs(a->f) >= fabs(x))
        a->c += (a->f - t) + x;
    else
        a->c += (x - t) + a->f;
    a->f = t;
}

/* The value sum() returns (3.12: compensation added only when non-zero and finite). */
double q20_acc_get(const q20_acc *a)
{
    if (q20_sum_mode && a->c != 0.0 && isfinite(a->c))
        return a->f + a->c;
    return a->f;
}

/* sum(x) over a list of floats. */
double q20_pysum(const double *x, size_t n)
{
    q20_acc a;
    size_t i;
    q20_acc_init(&a);
    for (i = 0; i < n; i++)
        q20_acc_add(&a, x[i]);
    return q20_acc_get(&a);
}

/* math.fsum: CPython's msum (Shewchuk partials + half-even fix-up). Infinite inputs are summed
 * like CPython (inf + -inf or NaN -> error). Returns 0 ok, -1 on error (overflow, NaN, OOM). */
int q20_fsum(const double *xs, size_t nx, double *out)
{
    double ps[32], *p = ps, x, y, t, hi, yr, lo = 0.0, xsave, special = 0.0, inf_sum = 0.0;
    size_t i, j, n = 0, m = 32, k;
    int rc = 0;
    for (k = 0; k < nx; k++) {
        x = xs[k];
        xsave = x;
        for (i = j = 0; j < n; j++) {
            y = p[j];
            if (fabs(x) < fabs(y)) { t = x; x = y; y = t; }
            hi = x + y;
            yr = hi - x;
            lo = y - yr;
            if (lo != 0.0)
                p[i++] = lo;
            x = hi;
        }
        n = i;
        if (x != 0.0) {
            if (!isfinite(x)) {
                if (isfinite(xsave)) { rc = -1; goto done; }   /* intermediate overflow */
                if (isinf(xsave))
                    inf_sum += xsave;
                special += xsave;
                n = 0;
            } else {
                if (n >= m) {
                    double *np = malloc(2 * m * sizeof *np);
                    if (!np) { rc = -1; goto done; }
                    memcpy(np, p, n * sizeof *np);
                    if (p != ps)
                        free(p);
                    p = np;
                    m *= 2;
                }
                p[n++] = x;
            }
        }
    }
    if (special != 0.0) {
        if (isnan(inf_sum)) rc = -1;
        else *out = special;
        goto done;
    }
    hi = 0.0;
    if (n > 0) {
        hi = p[--n];
        while (n > 0) {
            x = hi;
            y = p[--n];
            hi = x + y;
            yr = hi - x;
            lo = y - yr;
            if (lo != 0.0)
                break;
        }
        if (n > 0 && ((lo < 0.0 && p[n - 1] < 0.0) || (lo > 0.0 && p[n - 1] > 0.0))) {
            y = lo * 2.0;
            x = hi + y;
            yr = x - hi;
            if (y == yr)
                hi = x;
        }
    }
    *out = hi;
done:
    if (p != ps)
        free(p);
    return rc;
}

/* quantize(p): int(round(p * LEVELS)) clamped; Python 3 round() is half-even = rint(). */
int q20_quantize(double p)
{
    double r = rint(p * Q20_LEVELS);
    if (r < 0.0)
        return 0;
    if (r > Q20_LEVELS)
        return Q20_LEVELS;
    return (int)r;
}

/* ---------------------------------------------------------------- tables */
double Q20_PT[Q20_LEVELS + 1];
double Q20_HB[Q20_LEVELS + 1];
double Q20_LT[5][Q20_LEVELS + 1];
static int tables_done;

/* binary_entropy(p) in bits (Python: -(p*log(p) + (1-p)*log(1-p)) / log(2)). */
static double binary_entropy(double p)
{
    if (p <= 0.0 || p >= 1.0)
        return 0.0;
    return -(p * log(p) + (1.0 - p) * log(1.0 - p)) / log(2.0);
}

/* make_tables(EPS): PT, HB and the five LT rows (index v2 + 2). */
void q20_tables_init(void)
{
    int b, v;
    if (tables_done)
        return;
    for (b = 0; b <= Q20_LEVELS; b++) {
        double p = (double)b / Q20_LEVELS;
        if (p < Q20_EPS)
            p = Q20_EPS;
        else if (p > 1.0 - Q20_EPS)
            p = 1.0 - Q20_EPS;
        Q20_PT[b] = p;
        Q20_HB[b] = binary_entropy(p);
    }
    for (v = -2; v <= 2; v++) {
        double t = (v / 2.0 + 1.0) / 2.0;        /* share(value) */
        for (b = 0; b <= Q20_LEVELS; b++) {
            double p = Q20_PT[b];
            Q20_LT[v + 2][b] = log(t * p + (1.0 - t) * (1.0 - p));
        }
    }
    tables_done = 1;
}

/* ---------------------------------------------------------------- model */

/* Allocate a zeroed model for nq questions and n objects (capacity n + 16). */
q20_model *q20_model_alloc(int nq, int n)
{
    q20_model *m;
    int cap = n + 16;
    if (nq < 0 || n < 0 || nq > 65535 || n > 10000000)
        return NULL;
    q20_tables_init();
    m = calloc(1, sizeof *m);
    if (!m)
        return NULL;
    m->nq = nq;
    m->n = n;
    m->n_seed = n;
    m->ncap = cap;
    m->qkey = calloc((size_t)nq + 1, sizeof *m->qkey);
    m->qtext = calloc((size_t)nq + 1, sizeof *m->qtext);
    m->qscope = calloc((size_t)nq + 1, sizeof *m->qscope);
    m->kdef = calloc((size_t)nq + 1, sizeof *m->kdef);
    m->asked = calloc((size_t)nq + 1, sizeof *m->asked);
    m->unsure = calloc((size_t)nq + 1, sizeof *m->unsure);
    m->names = calloc((size_t)cap, sizeof *m->names);
    m->kind = calloc((size_t)cap, sizeof *m->kind);
    m->cls = calloc((size_t)cap, sizeof *m->cls);
    m->pop = calloc((size_t)cap, sizeof *m->pop);
    m->played = calloc((size_t)cap, sizeof *m->played);
    m->won = calloc((size_t)cap, sizeof *m->won);
    m->taught = calloc((size_t)cap, 1);
    m->cols = calloc((size_t)nq * cap + 1, 1);
    m->rows = calloc((size_t)nq * cap + 1, 1);
    if (!m->qkey || !m->qtext || !m->qscope || !m->kdef || !m->asked || !m->unsure ||
        !m->names || !m->kind || !m->cls || !m->pop || !m->played || !m->won || !m->taught ||
        !m->cols || !m->rows) {
        q20_model_free(m);
        return NULL;
    }
    return m;
}

/* Build roots from the question keys (missing root keys are skipped, as in Python). */
int q20_model_finish(q20_model *m)
{
    int k, i;
    for (k = 0; k < Q20_NKINDS; k++) {
        m->nroots[k] = 0;
        for (i = 0; i < 2 && KIND_ROOTS[k][i]; i++) {
            int q = q20_qid(m, KIND_ROOTS[k][i]);
            if (q >= 0)
                m->roots[k][m->nroots[k]++] = q;
        }
    }
    return 0;
}

/* Free everything (NULL is fine). */
void q20_model_free(q20_model *m)
{
    int i;
    if (!m)
        return;
    for (i = 0; i < m->nq; i++) {
        if (m->qkey) free(m->qkey[i]);
        if (m->qtext) free(m->qtext[i]);
        if (m->qscope) free(m->qscope[i]);
    }
    if (m->names)
        for (i = 0; i < m->n; i++)
            free(m->names[i]);
    free(m->qkey); free(m->qtext); free(m->qscope); free(m->kdef); free(m->asked); free(m->unsure);
    free(m->names); free(m->kind); free(m->cls); free(m->pop); free(m->played); free(m->won);
    free(m->taught); free(m->cols); free(m->rows); free(m->lrn); free(m->book);
    free(m);
}

/* qid of a question key, -1 if unknown (linear: only used at load / for roots). */
int q20_qid(const q20_model *m, const char *key)
{
    int q;
    for (q = 0; q < m->nq; q++)
        if (m->qkey[q] && strcmp(m->qkey[q], key) == 0)
            return q;
    return -1;
}

/* Model.set_cell: clamp to 0..LEVELS, write cols and rows. */
void q20_set_cell(q20_model *m, int o, int q, int b)
{
    if (b < 0)
        b = 0;
    else if (b > Q20_LEVELS)
        b = Q20_LEVELS;
    m->cols[(size_t)q * m->ncap + o] = (uint8_t)b;
    m->rows[(size_t)o * m->nq + q] = (uint8_t)b;
}

/* Model.cell_from_counts: quantize((s * b0 / LEVELS + yes / 4.0) / (s + (yes + no) / 4.0)). */
int q20_cell_from_counts(const q20_model *m, int o, int yes, int no, int b0)
{
    double s = m->taught[o] ? Q20_S_TAUGHT : Q20_S_SEED;
    return q20_quantize((s * b0 / Q20_LEVELS + yes / 4.0) / (s + (yes + no) / 4.0));
}

/* ---- learned hash: linear probing, backward-shift deletion */
static uint64_t lkey(int o, int q) { return ((uint64_t)(uint32_t)o + 1) << 32 | (uint32_t)q; }
static size_t lslot(uint64_t k, size_t cap) { return (size_t)((k * 0x9E3779B97F4A7C15ull) >> 20) & (cap - 1); }

/* Find the record of (o, q) or NULL. */
q20_learned *q20_learned_get(const q20_model *m, int o, int q)
{
    uint64_t k = lkey(o, q);
    size_t i;
    if (!m->lrncap)
        return NULL;
    for (i = lslot(k, m->lrncap);; i = (i + 1) & (m->lrncap - 1)) {
        if (m->lrn[i].key == k)
            return &m->lrn[i];
        if (m->lrn[i].key == 0)
            return NULL;
    }
}

static int lgrow(q20_model *m)
{
    size_t cap = m->lrncap ? m->lrncap * 2 : 1024, i;
    q20_learned *t = calloc(cap, sizeof *t), *old = m->lrn;
    if (!t)
        return -1;
    for (i = 0; i < m->lrncap; i++)
        if (old[i].key) {
            size_t j = lslot(old[i].key, cap);
            while (t[j].key)
                j = (j + 1) & (cap - 1);
            t[j] = old[i];
        }
    free(old);
    m->lrn = t;
    m->lrncap = cap;
    return 0;
}

/* Set (o, q) to (yes, no, b0), inserting if needed. NULL on OOM. */
q20_learned *q20_learned_put(q20_model *m, int o, int q, int yes, int no, int b0)
{
    q20_learned *r = q20_learned_get(m, o, q);
    uint64_t k = lkey(o, q);
    size_t i;
    if (!r) {
        if ((m->nlrn + 1) * 2 > m->lrncap && lgrow(m) < 0)
            return NULL;
        for (i = lslot(k, m->lrncap); m->lrn[i].key; i = (i + 1) & (m->lrncap - 1))
            ;
        r = &m->lrn[i];
        r->key = k;
        m->nlrn++;
    }
    r->yes = yes;
    r->no = no;
    r->b0 = b0;
    return r;
}

/* Remove (o, q) if present. */
void q20_learned_del(q20_model *m, int o, int q)
{
    q20_learned *r = q20_learned_get(m, o, q);
    size_t i, j, mask = m->lrncap - 1;
    if (!r)
        return;
    i = (size_t)(r - m->lrn);
    m->lrn[i].key = 0;
    m->nlrn--;
    for (j = (i + 1) & mask; m->lrn[j].key; j = (j + 1) & mask) {
        size_t h = lslot(m->lrn[j].key, m->lrncap);
        /* move j back to i if its home slot is not in (i, j] cyclically */
        if ((j > i && (h <= i || h > j)) || (j < i && (h <= i && h > j))) {
            m->lrn[i] = m->lrn[j];
            m->lrn[j].key = 0;
            i = j;
        }
    }
}

/* Model.learn_cell: first learning records b0 = current byte; recompute and write the cell. */
int q20_learn_cell(q20_model *m, int o, int q, int dyes, int dno)
{
    q20_learned *r = q20_learned_get(m, o, q);
    int b;
    if (!r && !(r = q20_learned_put(m, o, q, 0, 0, q20_cell(m, o, q))))
        return -1;
    r->yes += dyes;
    r->no += dno;
    b = q20_cell_from_counts(m, o, r->yes, r->no, r->b0);
    q20_set_cell(m, o, q, b);
    return b;
}

static int grow_objects(q20_model *m)
{
    int cap = m->ncap + m->ncap / 4 + 16, q;
    size_t nq = (size_t)m->nq;
    uint8_t *cols = calloc(nq * cap + 1, 1), *rows;
    void *p;
    if (!cols)
        return -1;
    for (q = 0; q < m->nq; q++)
        memcpy(cols + (size_t)q * cap, m->cols + (size_t)q * m->ncap, (size_t)m->n);
#define GROW(f) do { p = realloc(m->f, (size_t)cap * sizeof *m->f); if (!p) goto oom; m->f = p; } while (0)
    GROW(names); GROW(kind); GROW(cls); GROW(pop); GROW(played); GROW(won); GROW(taught);
#undef GROW
    rows = realloc(m->rows, nq * cap + 1);
    if (!rows)
        goto oom;
    m->rows = rows;
    free(m->cols);
    m->cols = cols;
    m->ncap = cap;
    return 0;
oom:
    free(cols);
    return -1;
}

/* Model.add_object: append a taught thing with prior row `row` (nq bytes). Returns oid or -1. */
int q20_add_object(q20_model *m, const char *name, int kind, const uint8_t *row, double pop)
{
    int o = m->n, q;
    char *nm;
    if (kind < 0 || kind >= Q20_NKINDS)
        return -1;
    if (m->n >= m->ncap && grow_objects(m) < 0)
        return -1;
    nm = strdup(name ? name : "");
    if (!nm)
        return -1;
    m->names[o] = nm;
    m->kind[o] = kind;
    m->cls[o] = -1;
    m->pop[o] = pop;
    m->played[o] = 0;
    m->won[o] = 0;
    m->taught[o] = 1;
    memcpy(m->rows + (size_t)o * m->nq, row, (size_t)m->nq);
    for (q = 0; q < m->nq; q++)
        m->cols[(size_t)q * m->ncap + o] = row[q];
    m->n++;
    return o;
}

/* Model.drop_last_object: undo add_object for the newest oid (and its learned cells). */
int q20_drop_last_object(q20_model *m, int oid)
{
    int q;
    if (oid != m->n - 1 || oid < 0)
        return -1;
    for (q = 0; q < m->nq; q++)
        q20_learned_del(m, oid, q);
    free(m->names[oid]);
    m->names[oid] = NULL;
    m->n--;
    return 0;
}

/* (unsure + 1) / (asked + 10) */
double q20_unsure_rate(const q20_model *m, int q)
{
    return (m->unsure[q] + 1.0) / (m->asked[q] + 10.0);
}

/* The book entry for prefix, or NULL. */
const q20_bookent *q20_book_get(const q20_model *m, const char *prefix)
{
    int i;
    for (i = 0; i < m->nbook; i++)
        if (strcmp(m->book[i].prefix, prefix) == 0)
            return &m->book[i];
    return NULL;
}
