/* q20game.c — Game (DESIGN 4): events, replay, posterior, candidates, two-stage MI question
 * choice with book and variety pick, guessing rules, contradictions, learning maths.
 * A line-by-line port of q20_engine.Game; comments name the Python method each function mirrors. */
#include "q20core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "g80_rng.h"

static void invalidate(q20_game *g)
{
    g->w_ok = 0;
    g->cand_ok = 0;
    g->act_ok = 0;
}

/* Model.prior_logs(recent) into g->lp0. */
static void prior_logs(q20_game *g)
{
    const q20_model *m = g->m;
    double boost = log(Q20_RECENT_BOOST);
    int o, i, j;
    for (o = 0; o < g->n; o++) {
        double x = m->pop[o] + Q20_PLAY_W * m->played[o];
        g->lp0[o] = log(x > 1e-6 ? x : 1e-6);      /* max(1e-6, x): 1e-6 when equal (same value) */
    }
    for (i = 0; i < g->nrecent && i < Q20_RECENT_N; i++) {
        int r = g->recent[i], seen = 0;
        if (r < 0 || r >= g->n)
            continue;
        for (j = 0; j < i; j++)
            if (g->recent[j] == r)
                seen = 1;
        if (!seen)
            g->lp0[r] += boost;
    }
}

static void replay(q20_game *g);

q20_game *q20_game_new(q20_model *m, int64_t seed, const int *recent, int nrecent, int use_kind,
                       int use_book)
{
    q20_game *g = calloc(1, sizeof *g);
    int n = m->n, nq = m->nq, q, i;
    if (!g)
        return NULL;
    g->m = m;
    g->seed = seed;
    g->use_kind = use_kind;
    g->use_book = use_book;
    for (i = 0; recent && i < nrecent && g->nrecent < Q20_RECENT_N; i++)
        g->recent[g->nrecent++] = recent[i];
    g->n = n;
    g->lp0 = malloc(((size_t)n + 1) * sizeof(double));
    g->lp = malloc(((size_t)n + 1) * sizeof(double));
    g->w = malloc(((size_t)n + 1) * sizeof(double));
    g->pen = malloc(((size_t)nq + 1) * sizeof(double));
    g->askv = malloc((size_t)nq + 1);
    g->order = malloc(((size_t)nq + 1) * sizeof(int));
    g->excluded = calloc((size_t)n + 1, 1);
    g->cand_o = malloc(((size_t)Q20_K_MAX + Q20_K_SAMPLE + 1) * sizeof(int));
    g->cand_w = malloc(((size_t)Q20_K_MAX + Q20_K_SAMPLE + 1) * sizeof(double));
    g->tmp_i = malloc(((size_t)n + 1) * sizeof(int));
    g->tmp_i2 = malloc(((size_t)n + 1) * sizeof(int));
    g->tmp_d = malloc(((size_t)n + nq + 1) * sizeof(double));
    g->tmp_mark = calloc((size_t)n + 1, 1);
    g->scores = malloc(((size_t)nq + 1) * sizeof *g->scores);
    if (!g->scores || !g->lp0 || !g->lp || !g->w || !g->pen || !g->askv || !g->order || !g->excluded ||
        !g->cand_o || !g->cand_w || !g->tmp_i || !g->tmp_i2 || !g->tmp_d || !g->tmp_mark) {
        q20_game_free(g);
        return NULL;
    }
    prior_logs(g);
    for (q = 0; q < nq; q++)
        g->pen[q] = pow(1.0 - q20_unsure_rate(m, q), Q20_UNSURE_POW);
    replay(g);
    return g;
}

void q20_game_free(q20_game *g)
{
    if (!g)
        return;
    free(g->lp0); free(g->lp); free(g->w); free(g->pen); free(g->askv); free(g->order);
    free(g->excluded); free(g->cand_o); free(g->cand_w); free(g->tmp_i); free(g->tmp_i2);
    free(g->tmp_d); free(g->tmp_mark); free(g->scores); free(g->ev); free(g->guess_at);
    free(g);
}

/* ---------------------------------------------------------------- applying events */

/* _apply_kind: kind evidence (DESIGN 4.3). */
static void apply_kind(q20_game *g, int kind)
{
    const q20_model *m = g->m;
    double hit, lhit, soft[Q20_LEVELS + 1], softh[Q20_LEVELS + 1];
    int o, b, nr;
    g->kind_answer = kind;
    if (kind < 0)
        return;
    nr = m->nroots[kind];
    g->nimplied = nr;
    g->implied[0] = nr > 0 ? m->roots[kind][0] : -1;
    g->implied[1] = nr > 1 ? m->roots[kind][1] : -1;
    g->count++;
    hit = Q20_KIND_HIT > Q20_KIND_FLOOR ? Q20_KIND_HIT : Q20_KIND_FLOOR;   /* max(FLOOR, HIT) */
    lhit = log(hit);
    if (nr == 0) {
        double lmiss = log(Q20_KIND_FLOOR);
        for (o = 0; o < g->n; o++)
            g->lp[o] = g->lp[o] + (m->kind[o] == kind ? lhit : lmiss);
        return;
    }
    for (b = 0; b <= Q20_LEVELS; b++) {
        double s = Q20_KIND_SOFT * b / Q20_LEVELS;
        soft[b] = log(s > Q20_KIND_FLOOR ? s : Q20_KIND_FLOOR);
        softh[b] = log(s > hit ? s : hit);
    }
    {
        const uint8_t *c0 = q20_col(m, m->roots[kind][0]);
        const uint8_t *c1 = nr > 1 ? q20_col(m, m->roots[kind][1]) : NULL;
        for (o = 0; o < g->n; o++) {
            int rb = c0[o];
            if (c1 && c1[o] > rb)
                rb = c1[o];
            g->lp[o] = g->lp[o] + (m->kind[o] == kind ? softh[rb] : soft[rb]);
        }
    }
}

/* _apply_answer: lp[o] += LT[value][cols[qid][o]]; asked / order / count. */
static void apply_answer(q20_game *g, int q, int v2)
{
    if (v2 != Q20_UNSURE) {
        const double *tab = Q20_LT[v2 + 2];
        const uint8_t *col = q20_col(g->m, q);
        int o;
        for (o = 0; o < g->n; o++)
            g->lp[o] = g->lp[o] + tab[col[o]];
        g->count++;
    }
    if (g->askv[q] == Q20_NOT_ASKED)
        g->order[g->norder++] = q;
    g->askv[q] = (signed char)v2;
}

static int ga_push(q20_game *g, int v)
{
    if (g->nguess_at >= g->gacap) {
        int cap = g->gacap ? g->gacap * 2 : 16;
        int *p = realloc(g->guess_at, (size_t)cap * sizeof *p);
        if (!p)
            return -1;
        g->guess_at = p;
        g->gacap = cap;
    }
    g->guess_at[g->nguess_at++] = v;
    return 0;
}

/* _apply_guess */
static void apply_guess(q20_game *g, int oid, int correct)
{
    g->guesses++;
    ga_push(g, g->count);
    if (correct) {
        g->won = oid;
    } else {
        if (!g->excluded[oid]) {
            g->excluded[oid] = 1;
            g->nexcluded++;
        }
        g->wrong++;
        g->lp[oid] = Q20_DEAD;
    }
}

static void apply(q20_game *g, const q20_event *e)
{
    if (e->t == 'k')
        apply_kind(g, e->a);
    else if (e->t == 'a')
        apply_answer(g, e->a, e->b);
    else
        apply_guess(g, e->a, e->b);
    invalidate(g);
}

/* _replay: reset to lp0 and apply every event. */
static void replay(q20_game *g)
{
    int i;
    memcpy(g->lp, g->lp0, (size_t)g->n * sizeof(double));
    memset(g->askv, Q20_NOT_ASKED, (size_t)g->m->nq);
    g->norder = 0;
    g->kind_answer = Q20_KIND_UNSET;
    g->nimplied = 0;
    g->count = 0;
    memset(g->excluded, 0, (size_t)g->n);
    g->nexcluded = 0;
    g->guesses = 0;
    g->wrong = 0;
    g->nguess_at = 0;
    g->won = -1;
    invalidate(g);
    for (i = 0; i < g->nev; i++)
        apply(g, &g->ev[i]);
}

static int ev_push(q20_game *g, q20_event e)
{
    if (g->nev >= g->evcap) {
        int cap = g->evcap ? g->evcap * 2 : 64;
        q20_event *p = realloc(g->ev, (size_t)cap * sizeof *p);
        if (!p)
            return -1;
        g->ev = p;
        g->evcap = cap;
    }
    g->ev[g->nev++] = e;
    apply(g, &g->ev[g->nev - 1]);
    return 0;
}

/* answer_kind: kind 0..6 or Q20_KIND_NOTSURE; error if a kind event exists. */
int q20_answer_kind(q20_game *g, int kind)
{
    q20_event e;
    int i;
    if (g->kind_answer != Q20_KIND_UNSET)
        return -1;
    for (i = 0; i < g->nev; i++)
        if (g->ev[i].t == 'k')
            return -1;
    if (kind != Q20_KIND_NOTSURE && (kind < 0 || kind >= Q20_NKINDS))
        return -1;
    e.t = 'k'; e.a = kind; e.b = 0;
    return ev_push(g, e);
}

/* answer: v2 in -2..2, qid in range. */
int q20_answer(q20_game *g, int qid, int v2)
{
    q20_event e;
    if (v2 < -2 || v2 > 2 || qid < 0 || qid >= g->m->nq)
        return -1;
    e.t = 'a'; e.a = qid; e.b = v2;
    return ev_push(g, e);
}

/* guess_result */
int q20_guess_result(q20_game *g, int oid, int correct)
{
    q20_event e;
    if (oid < 0 || oid >= g->n)
        return -1;
    e.t = 'g'; e.a = oid; e.b = correct ? 1 : 0;
    return ev_push(g, e);
}

int q20_push(q20_game *g, q20_event e)
{
    if (e.t == 'k') return q20_answer_kind(g, e.a);
    if (e.t == 'a') return q20_answer(g, e.a, e.b);
    if (e.t == 'g') return q20_guess_result(g, e.a, e.b);
    return -1;
}

/* undo: drop the last event and replay. */
int q20_undo(q20_game *g)
{
    if (!g->nev)
        return 0;
    g->nev--;
    replay(g);
    return 1;
}

/* ---------------------------------------------------------------- posterior queries */

/* weights(): w[o] = exp(lp[o] - m) (0 below m - 700), W = sum(w), m = max(lp). */
void q20_weights(q20_game *g, const double **w, double *W, double *mm)
{
    if (!g->w_ok) {
        int o, n = g->n;
        double m = Q20_DEAD;
        if (n > 0) {
            m = g->lp[0];
            for (o = 1; o < n; o++)
                if (g->lp[o] > m)
                    m = g->lp[o];
        }
        if (m <= Q20_DEAD / 2) {
            for (o = 0; o < n; o++)
                g->w[o] = 0.0;
            g->W = 0.0;
            g->wmax = 0.0;
        } else {
            double cut = m - 700.0;
            q20_acc a;
            q20_acc_init(&a);
            for (o = 0; o < n; o++) {
                double x = g->lp[o];
                g->w[o] = x > cut ? exp(x - m) : 0.0;
                q20_acc_add(&a, g->w[o]);
            }
            g->W = q20_acc_get(&a);
            g->wmax = m;
        }
        g->w_ok = 1;
    }
    if (w) *w = g->w;
    if (W) *W = g->W;
    if (mm) *mm = g->wmax;
}

/* best(): w.index(max(w)) — the first index of the largest weight; -1 when W <= 0. */
int q20_best(q20_game *g)
{
    const double *w;
    double W;
    int o, b = 0;
    q20_weights(g, &w, &W, NULL);
    if (W <= 0)
        return -1;
    for (o = 1; o < g->n; o++)
        if (w[o] > w[b])
            b = o;
    return b;
}

double q20_top_probability(q20_game *g)
{
    const double *w;
    double W;
    int b;
    q20_weights(g, &w, &W, NULL);
    if (W <= 0)
        return 0.0;
    b = q20_best(g);
    return w[b] / W;
}

/* heapq.nlargest(k, idx, key=w) == stable sort by w descending, first k. idx is in increasing
 * order everywhere this is called, so ties order by index. Result into out; returns count. */
static const double *g_sort_w;
static int cmp_w_desc(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    double wx = g_sort_w[x], wy = g_sort_w[y];
    if (wx > wy) return -1;
    if (wx < wy) return 1;
    return (x > y) - (x < y);
}
static int nlargest(const int *idx, int n, const double *w, int k, int *out)
{
    /* selection: keep a sorted buffer of the best k (insertion), cheap for k << n */
    int cnt = 0, i, j;
    if (k <= 0)
        return 0;
    if (n <= 4 * k) {
        memcpy(out, idx, (size_t)n * sizeof *out);
        g_sort_w = w;
        qsort(out, (size_t)n, sizeof *out, cmp_w_desc);
        return n < k ? n : k;
    }
    for (i = 0; i < n; i++) {
        int o = idx[i];
        double x = w[o];
        if (cnt == k) {
            /* strictly greater than the current smallest (later ties lose, like heapq) */
            if (!(x > w[out[k - 1]]))
                continue;
            cnt--;
        }
        j = cnt;
        while (j > 0 && w[out[j - 1]] < x) {      /* equal keys: the earlier stays first */
            out[j] = out[j - 1];
            j--;
        }
        out[j] = o;
        cnt++;
    }
    return cnt;
}

/* ranking(n): [(w/W, oid)] best first, excluded left out (nlargest(n + len(ex)) then filter). */
int q20_ranking(q20_game *g, int n, int *oids, double *probs)
{
    const double *w;
    double W;
    int i, k, cnt = 0, *top = g->tmp_i2;
    q20_weights(g, &w, &W, NULL);
    if (W <= 0 || n <= 0)
        return 0;
    for (i = 0; i < g->n; i++)
        g->tmp_i[i] = i;
    k = nlargest(g->tmp_i, g->n, w, n + g->nexcluded, top);
    for (i = 0; i < k && cnt < n; i++) {
        if (g->excluded[top[i]])
            continue;
        oids[cnt] = top[i];
        probs[cnt] = w[top[i]] / W;
        cnt++;
    }
    return cnt;
}

static int cmp_double_desc(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) - (x > y);
}

/* _sample_rest: K_SAMPLE draws in proportion to w among things not in top (marked in
 * tmp_mark), rejection sampling with the turn rng, then cumulative sums + bisect.
 * Fills so (sorted oids) and sc (counts); returns the number of distinct oids. */
static int sample_rest(q20_game *g, const double *w, double wmax, int *so, int *sc)
{
    g80_rng r;
    int n = g->n, got = 0, tries = 0, limit = 20 * Q20_K_SAMPLE, nd = 0, i, j;
    int draws[Q20_K_SAMPLE];
    g80_rng_seed(&r, g->seed * 1000003 + g->nev);
    while (got < Q20_K_SAMPLE && tries < limit) {
        int o;
        tries++;
        o = (int)(g80_rng_random(&r) * n);
        if (g->tmp_mark[o] || g80_rng_random(&r) * wmax >= w[o])
            continue;
        draws[got++] = o;
    }
    if (got < Q20_K_SAMPLE) {
        int *rest = g->tmp_i, nr = 0;
        double *acc = g->tmp_d, tot = 0.0;
        for (i = 0; i < n; i++)
            if (!g->tmp_mark[i] && w[i] > 0.0) {
                tot += w[i];
                acc[nr] = tot;
                rest[nr++] = i;
            }
        while (got < Q20_K_SAMPLE && nr) {
            double x = g80_rng_random(&r) * tot;
            int lo = 0, hi = nr;                /* bisect_right(acc, x) */
            while (lo < hi) {
                int mid = (lo + hi) / 2;
                if (x < acc[mid]) hi = mid;
                else lo = mid + 1;
            }
            draws[got++] = rest[lo < nr - 1 ? lo : nr - 1];
        }
    }
    /* {oid: count}, then sorted(counts) */
    for (i = 0; i < got; i++) {
        for (j = 0; j < nd && so[j] != draws[i]; j++)
            ;
        if (j == nd) {
            so[nd] = draws[i];
            sc[nd++] = 0;
        }
        sc[j]++;
    }
    for (i = 1; i < nd; i++) {              /* insertion sort by oid */
        int o = so[i], c = sc[i];
        for (j = i; j > 0 && so[j - 1] > o; j--) {
            so[j] = so[j - 1];
            sc[j] = sc[j - 1];
        }
        so[j] = o;
        sc[j] = c;
    }
    return nd;
}

/* candidates(): top set until MASS of W (K_MIN..K_MAX) plus K_SAMPLE weighted draws. */
int q20_candidates(q20_game *g, const int **oids, const double **ws)
{
    const double *w;
    double W;
    int n = g->n, i, ntop = -1, *top = g->tmp_i2, nc = 0;
    if (g->cand_ok)
        goto out;
    q20_weights(g, &w, &W, NULL);
    g->ncand = 0;
    g->cand_ok = 1;
    if (W <= 0)
        goto out;
    if (n > 4 * Q20_K_MAX) {
        int stride = 8, ns = 0, k = (2 * Q20_K_MAX) / stride, npre = 0;
        double *smp = g->tmp_d, thr;
        for (i = 0; i < n; i += stride)
            smp[ns++] = w[i];
        qsort(smp, (size_t)ns, sizeof *smp, cmp_double_desc);
        thr = k < ns ? smp[k] : 0.0;
        if (!(thr > Q20_TINY))                     /* max(TINY, x) */
            thr = Q20_TINY;
        for (i = 0; i < n; i++)
            if (w[i] >= thr)
                g->tmp_i[npre++] = i;
        if (npre >= Q20_K_MAX)
            ntop = nlargest(g->tmp_i, npre, w, Q20_K_MAX, top);
    }
    if (ntop < 0) {
        int nlive = 0;
        for (i = 0; i < n; i++)
            if (w[i] > Q20_TINY)
                g->tmp_i[nlive++] = i;
        ntop = nlargest(g->tmp_i, nlive, w, Q20_K_MAX, top);   /* nlive <= K_MAX: sorted() */
    }
    {
        double goal = Q20_MASS * W, cum = 0.0, resid, s;
        q20_acc a;
        for (i = 0; i < ntop; i++) {
            int o = top[i];
            g->cand_o[nc++] = o;
            cum += w[o];
            if (cum >= goal && nc >= Q20_K_MIN)
                break;
        }
        for (i = 0; i < nc; i++)
            g->cand_w[i] = w[g->cand_o[i]] / W;
        resid = W - cum;
        if (nc == ntop && ntop == Q20_K_MAX && cum < goal && resid > Q20_TINY * W) {
            int so[Q20_K_SAMPLE], sc[Q20_K_SAMPLE], nd;
            double each;
            for (i = 0; i < ntop; i++)
                g->tmp_mark[top[i]] = 1;
            nd = sample_rest(g, w, w[top[ntop - 1]], so, sc);
            for (i = 0; i < ntop; i++)
                g->tmp_mark[top[i]] = 0;
            each = resid / W / Q20_K_SAMPLE;
            for (i = 0; i < nd; i++) {
                g->cand_o[nc] = so[i];
                g->cand_w[nc] = each * sc[i];
                nc++;
            }
        }
        q20_acc_init(&a);
        for (i = 0; i < nc; i++)
            q20_acc_add(&a, g->cand_w[i]);
        s = q20_acc_get(&a);
        if (s > 0)
            for (i = 0; i < nc; i++)
                g->cand_w[i] = g->cand_w[i] / s;
    }
    g->ncand = nc;
out:
    if (oids) *oids = g->cand_o;
    if (ws) *ws = g->cand_w;
    return g->ncand;
}

/* ---------------------------------------------------------------- question choice */

/* _mi(ws, col): H2(sum ws*PT) - sum ws*HB, bits. col given as bytes. */
static double mi_bytes(const double *ws, const uint8_t *col, int n)
{
    q20_acc a, h;
    double py, hc;
    int i;
    q20_acc_init(&a);
    for (i = 0; i < n; i++)
        q20_acc_add(&a, ws[i] * Q20_PT[col[i]]);
    py = q20_acc_get(&a);
    if (py <= 0.0 || py >= 1.0)
        return 0.0;
    q20_acc_init(&h);
    for (i = 0; i < n; i++)
        q20_acc_add(&h, ws[i] * Q20_HB[col[i]]);
    hc = q20_acc_get(&h);
    return -(py * log(py) + (1.0 - py) * log(1.0 - py)) / log(2.0) - hc;
}

static int cmp_score(const void *a, const void *b)   /* key (-score, qid) */
{
    const q20_score *x = a, *y = b;
    if (x->s > y->s) return -1;
    if (x->s < y->s) return 1;
    return (x->q > y->q) - (x->q < y->q);
}

static int is_skipped(const q20_game *g, int q)
{
    return g->askv[q] != Q20_NOT_ASKED || (g->nimplied > 0 && g->implied[0] == q) ||
           (g->nimplied > 1 && g->implied[1] == q);
}

/* question_scores(limit): two-stage MI (DESIGN 4.5). */
int q20_question_scores(q20_game *g, int limit, q20_score *out)
{
    const int *oids;
    const double *ws;
    const q20_model *m = g->m;
    int n = q20_candidates(g, &oids, &ws), nq = m->nq, ns, q, i, nout = 0;
    int sub[Q20_STAGE1_N];
    double sws[Q20_STAGE1_N];
    const uint8_t *subrow[Q20_STAGE1_N];
    uint8_t col[Q20_K_MAX + Q20_K_SAMPLE + 1];
    q20_score *st1 = out;
    if (n < 2)
        return 0;
    if (n <= Q20_STAGE1_N) {
        ns = n;
        for (i = 0; i < n; i++) {
            sub[i] = oids[i];
            sws[i] = ws[i];
        }
    } else {
        ns = Q20_STAGE1_N;
        for (i = 0; i < Q20_STAGE1_N; i++) {
            int lo = (i * n) / Q20_STAGE1_N, hi = ((i + 1) * n) / Q20_STAGE1_N, j;
            q20_acc a;
            sub[i] = oids[lo];
            q20_acc_init(&a);
            for (j = lo; j < hi; j++)
                q20_acc_add(&a, ws[j]);
            sws[i] = q20_acc_get(&a);
        }
    }
    for (i = 0; i < ns; i++)
        subrow[i] = q20_row(m, sub[i]);
    /* stage 1: _mi_rows over the subsample */
    for (q = 0; q < nq; q++) {
        int same = 1;
        double mi;
        if (is_skipped(g, q))
            continue;
        for (i = 0; i < ns; i++) {
            col[i] = subrow[i][q];
            if (col[i] != col[0])
                same = 0;
        }
        if (same)
            continue;
        mi = mi_bytes(sws, col, ns);
        if (mi > 1e-9) {
            st1[nout].s = mi * g->pen[q];
            st1[nout].q = q;
            nout++;
        }
    }
    if (n > Q20_STAGE1_N) {
        int k = nout < Q20_STAGE2_N ? nout : Q20_STAGE2_N, j, n2 = 0;
        int qs[Q20_STAGE2_N];
        qsort(st1, (size_t)nout, sizeof *st1, cmp_score);
        for (i = 0; i < k; i++)
            qs[i] = st1[i].q;
        for (i = 0; i < k; i++) {
            const uint8_t *c = q20_col(m, qs[i]);
            double mi;
            for (j = 0; j < n; j++)
                col[j] = c[oids[j]];
            mi = mi_bytes(ws, col, n);
            if (mi > 1e-9) {
                out[n2].s = mi * g->pen[qs[i]];
                out[n2].q = qs[i];
                n2++;
            }
        }
        nout = n2;
    }
    qsort(out, (size_t)nout, sizeof *out, cmp_score);
    if (limit > 0 && nout > limit)
        nout = limit;
    return nout;
}

/* prefix_key(): 'k<idx>' / 'k-' [+ '|<qid>:1' / '|<qid>:-1'] for book states. */
int q20_prefix_key(const q20_game *g, char *buf, size_t len)
{
    const q20_event *e;
    char key[16];
    if (!g->nev || g->ev[0].t != 'k' || g->nev > 2)
        return -1;
    if (g->ev[0].a < 0)
        snprintf(key, sizeof key, "k-");
    else
        snprintf(key, sizeof key, "k%d", g->ev[0].a);
    if (g->nev == 1) {
        snprintf(buf, len, "%s", key);
        return 0;
    }
    e = &g->ev[1];
    if (e->t != 'a' || (e->b != Q20_YES && e->b != Q20_NO))
        return -1;
    snprintf(buf, len, "%s|%d:%d", key, e->a, e->b == Q20_YES ? 1 : -1);
    return 0;
}

/* choose_question(): book or question_scores(8), then the variety pick with the turn rng. */
int q20_choose_question(q20_game *g)
{
    const q20_model *m = g->m;
    q20_score *ch = NULL, bk[8];
    int nch = 0, i, pick, nnear;
    double best, v;
    char pk[48];
    if (g->use_book && q20_prefix_key(g, pk, sizeof pk) == 0) {
        const q20_bookent *be = q20_book_get(m, pk);
        if (be) {
            for (i = 0; i < be->n; i++) {
                int q = be->qid[i];
                if (q < 0 || q >= m->nq || is_skipped(g, q))
                    continue;
                bk[nch].s = be->score[i];
                bk[nch].q = q;
                nch++;
            }
            if (nch) {
                /* Python's sort is stable; qsort is not, but (score, qid) ties would need a
                 * duplicated qid in one book row, which build_db never writes */
                qsort(bk, (size_t)nch, sizeof *bk, cmp_score);
                ch = bk;
            }
        }
    }
    if (!ch) {
        ch = g->scores;
        nch = q20_question_scores(g, 8, ch);
    }
    if (!nch) {
        g->last_score = 0.0;
        g->best_score = 0.0;
        return -1;
    }
    best = ch[0].s;
    v = g->norder < 2 ? Q20_VARIETY_EARLY : Q20_VARIETY;
    {   /* near = [c for c in choices if c[0] >= best * (1 - v)][:3] */
        q20_score near[3];
        int k = 0;
        for (i = 0; i < nch && k < 3; i++)
            if (ch[i].s >= best * (1.0 - v))
                near[k++] = ch[i];
        nnear = k;
        if (nnear > 1) {
            g80_rng r;
            g80_rng_seed(&r, g->seed * 1000003 + g->nev);
            pick = (int)g80_rng_below(&r, (uint64_t)nnear);
        } else {
            pick = 0;
        }
        g->last_score = near[pick].s;
        g->best_score = best;
        return near[pick].q;
    }
}

/* ---------------------------------------------------------------- next action (DESIGN 4.6) */
static int tail_guesses(const q20_game *g)
{
    int n = 0, i;
    for (i = g->nev - 1; i >= 0 && g->ev[i].t == 'g'; i--)
        n++;
    return n;
}

static q20_action mk(q20_act a, int arg)
{
    q20_action r;
    r.act = a;
    r.arg = arg;
    return r;
}

static q20_action decide(q20_game *g)
{
    const double *w;
    double W, p1, need;
    int best, c, i, due = -1, strong, q;
    if (g->use_kind && g->kind_answer == Q20_KIND_UNSET)
        return mk(Q20_ACT_KIND, -1);
    if (g->won >= 0)
        return mk(Q20_ACT_WON, g->won);
    q20_weights(g, &w, &W, NULL);
    if (W <= 0)
        return mk(Q20_ACT_GIVEUP, -1);
    best = q20_best(g);
    c = g->count;
    for (i = 0; i < Q20_GUESS_AT_N; i++)
        if (Q20_GUESS_AT[i] <= c)
            due = Q20_GUESS_AT[i];
    if (due >= 0 && (!g->nguess_at || g->guess_at[g->nguess_at - 1] < due))
        return mk(Q20_ACT_GUESS, best);
    p1 = w[best] / W;
    strong = p1 >= Q20_END_P;
    {
        const int last_ms = Q20_GUESS_AT[Q20_GUESS_AT_N - 1];
        if (c >= last_ms && g->guesses && g->won < 0 && g->guess_at[g->nguess_at - 1] >= last_ms) {
            int extra = -1;
            for (i = 0; i < g->nguess_at; i++)
                if (g->guess_at[i] >= last_ms)
                    extra++;
            if (strong && extra < Q20_END_GUESSES)
                return mk(Q20_ACT_GUESS, best);
            return mk(Q20_ACT_GIVEUP, -1);
        }
    }
    if (g->norder >= Q20_MAX_ASKED) {
        int tail = tail_guesses(g);
        if (tail == 0 || (strong && tail - 1 < Q20_END_GUESSES))
            return mk(Q20_ACT_GUESS, best);
        return mk(Q20_ACT_GIVEUP, -1);
    }
    if (c >= Q20_MIN_GUESS_Q) {
        need = Q20_GUESS_P + Q20_GUESS_STEP * g->wrong;
        if (Q20_GUESS_CAP < need)                    /* min(GUESS_CAP, x) */
            need = Q20_GUESS_CAP;
        if (p1 >= need)
            return mk(Q20_ACT_GUESS, best);
    }
    q = q20_choose_question(g);
    if (q < 0 || (g->best_score < Q20_MIN_MI && c >= 8)) {
        int tail = tail_guesses(g);
        if (tail == 0 || (strong && tail < Q20_END_GUESSES))
            return mk(Q20_ACT_GUESS, best);
        return mk(Q20_ACT_GIVEUP, -1);
    }
    return mk(Q20_ACT_ASK, q);
}

/* next_action(): cached per state (the Python memo; the state only changes with events). */
q20_action q20_next_action(q20_game *g)
{
    if (!g->act_ok) {
        g->act = decide(g);
        g->act_ok = 1;
    }
    return g->act;
}

/* ---------------------------------------------------------------- after the game */

typedef struct { double key; int i, q, v2; double p; } contra_t;
static int cmp_contra(const void *a, const void *b)
{
    const contra_t *x = a, *y = b;
    if (x->key < y->key) return -1;
    if (x->key > y->key) return 1;
    return (x->i > y->i) - (x->i < y->i);
}

/* contradictions(oid, limit): answers that disagree strongly with p[oid][q] (DESIGN 4.7). */
int q20_contradictions(q20_game *g, int oid, int limit, int *out_q, int *out_v2, double *out_p)
{
    contra_t *c;
    int i, nc = 0;
    if (oid < 0 || oid >= g->m->n || limit <= 0)
        return 0;
    c = malloc(((size_t)g->norder + 1) * sizeof *c);
    if (!c)
        return 0;
    for (i = 0; i < g->norder; i++) {
        int q = g->order[i], v2 = g->askv[q];
        double t = (v2 / 2.0 + 1.0) / 2.0;
        double p = (double)q20_cell(g->m, oid, q) / Q20_LEVELS;
        if ((t >= 0.75 && p <= 0.25) || (t <= 0.25 && p >= 0.75)) {
            c[nc].key = -fabs(t - p);
            c[nc].i = i;
            c[nc].q = q;
            c[nc].v2 = v2;
            c[nc].p = p;
            nc++;
        }
    }
    qsort(c, (size_t)nc, sizeof *c, cmp_contra);
    if (nc > limit)
        nc = limit;
    for (i = 0; i < nc; i++) {
        if (out_q) out_q[i] = c[i].q;
        if (out_v2) out_v2[i] = c[i].v2;
        if (out_p) out_p[i] = c[i].p;
    }
    free(c);
    return nc;
}

/* learn_deltas(scale): (qid, dyes, dno) per answered question in asking order, Don't know out. */
int q20_learn_deltas(const q20_game *g, int scale, int *out)
{
    int i, n = 0;
    for (i = 0; i < g->norder; i++) {
        int q = g->order[i], v2 = g->askv[q], y;
        if (v2 == Q20_UNSURE)
            continue;
        y = (int)rint(4 * ((v2 / 2.0 + 1.0) / 2.0));
        out[3 * n] = q;
        out[3 * n + 1] = y * scale;
        out[3 * n + 2] = (4 - y) * scale;
        n++;
    }
    return n;
}

/* apply_learning(oid, scale): learn_cell for each delta, played += 1, won += 1 if won. */
int q20_apply_learning(q20_game *g, int oid, int scale, int *out)
{
    q20_model *m = g->m;
    int *d = out, n, i;
    if (oid < 0 || oid >= m->n)
        return -1;
    if (!d && !(d = malloc(((size_t)g->norder + 1) * 3 * sizeof *d)))
        return -1;
    n = q20_learn_deltas(g, scale, d);
    for (i = 0; i < n; i++)
        if (q20_learn_cell(m, oid, d[3 * i], d[3 * i + 1], d[3 * i + 2]) < 0) {
            n = -1;
            break;
        }
    if (n >= 0) {
        m->played[oid]++;
        if (g->won == oid)
            m->won[oid]++;
    }
    if (d != out)
        free(d);
    return n;
}

/* new_object_row(kind): KNN_BLEND * weighted mean of the top live candidates (at most KNN_MAX)
 * + (1 - KNN_BLEND) * kdef[q][kind], quantized (DESIGN 4.8). */
int q20_new_object_row(q20_game *g, int kind, uint8_t *row)
{
    const q20_model *m = g->m;
    const int *oids;
    const double *ws;
    const double *w;
    double W, tw, *mean;
    int nc = q20_candidates(g, &oids, &ws), nq = m->nq, *uniq, nu = 0, i, j, q;
    q20_acc a;
    q20_weights(g, &w, &W, NULL);
    uniq = malloc(((size_t)nc + 1) * sizeof *uniq);
    mean = calloc((size_t)nq + 1, sizeof *mean);
    if (!uniq || !mean) {
        free(uniq);
        free(mean);
        return -1;
    }
    for (i = 0; i < nc; i++) {
        int o = oids[i], dup = 0;
        if (g->excluded[o] || !(w[o] > 0))
            continue;
        for (j = 0; j < nu; j++)
            if (uniq[j] == o)
                dup = 1;
        if (!dup)
            uniq[nu++] = o;
    }
    /* uniq.sort(key=lambda o: -w[o]) — stable */
    for (i = 1; i < nu; i++) {
        int o = uniq[i];
        for (j = i; j > 0 && -w[uniq[j - 1]] > -w[o]; j--)
            uniq[j] = uniq[j - 1];
        uniq[j] = o;
    }
    if (nu > Q20_KNN_MAX)
        nu = Q20_KNN_MAX;
    if (!nu) {
        for (q = 0; q < nq; q++)
            row[q] = (uint8_t)q20_quantize((double)m->kdef[q][kind] / Q20_LEVELS);
        free(uniq);
        free(mean);
        return 0;
    }
    q20_acc_init(&a);
    for (i = 0; i < nu; i++)
        q20_acc_add(&a, w[uniq[i]]);
    tw = q20_acc_get(&a);
    for (i = 0; i < nu; i++) {
        double f = w[uniq[i]] / tw;
        const uint8_t *r = q20_row(m, uniq[i]);
        for (q = 0; q < nq; q++)
            mean[q] = mean[q] + f * r[q];
    }
    for (q = 0; q < nq; q++) {
        double kd = (double)m->kdef[q][kind] / Q20_LEVELS;
        row[q] = (uint8_t)q20_quantize(Q20_KNN_BLEND * mean[q] / Q20_LEVELS + (1.0 - Q20_KNN_BLEND) * kd);
    }
    free(uniq);
    free(mean);
    return 0;
}

/* infer_kind(): the kind answer if it is an index; else the kind whose root got the strongest
 * yes (ties: KINDS order); else 6. */
int q20_infer_kind(const q20_game *g)
{
    const q20_model *m = g->m;
    int k, i, bk = 6;
    double best = 0.0;
    if (g->kind_answer >= 0)
        return g->kind_answer;
    for (k = 0; k < Q20_NKINDS; k++)
        for (i = 0; i < m->nroots[k]; i++) {
            int v2 = g->askv[m->roots[k][i]];
            if (v2 != Q20_NOT_ASKED && v2 / 2.0 > best) {
                best = v2 / 2.0;
                bk = k;
            }
        }
    return bk;
}

/* answers_compact(): 'k:<idx>'|'k:-' first when present, then 'qid:v2' in asking order. */
char *q20_answers_compact(const q20_game *g, char *buf, size_t len)
{
    size_t off = 0;
    int i;
    if (!len)
        return buf;
    buf[0] = 0;
#define PUT(...) do { int r_ = snprintf(buf + off, len - off, __VA_ARGS__); \
        if (r_ < 0 || (size_t)r_ >= len - off) { off = len - 1; } else off += (size_t)r_; } while (0)
    if (g->kind_answer != Q20_KIND_UNSET) {
        if (g->kind_answer < 0) PUT("k:-");
        else PUT("k:%d", g->kind_answer);
    }
    for (i = 0; i < g->norder; i++) {
        int q = g->order[i];
        PUT("%s%d:%d", off ? "," : "", q, (int)g->askv[q]);
    }
#undef PUT
    return buf;
}
