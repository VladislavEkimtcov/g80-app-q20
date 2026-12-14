/* q20core.h — 20 Questions v2 engine in C, a move-for-move port of games/q20/q20_engine.py
 * (Model, Game) and the parts of q20_store.py the game needs (load, book, record, teach).
 * Spec: apps/specs/40_q20.md; maths: games/q20/DESIGN.md (section numbers below refer to it).
 *
 * Exactness rules (spec 40 §3): every floating point expression keeps the operation order of the
 * Python code; Python's sum() is ported as q20_acc (plain left to right on CPython <= 3.11,
 * Neumaier-compensated on 3.12+, selected by q20_sum_mode); heapq.nlargest / sorted ties keep the
 * earlier element first; round() is half-even (rint); exp/log come from libm. Build with
 * -ffp-contract=off (toolchain.sh does).
 *
 * No threads, no global state except the tables built by q20_tables_init() and q20_sum_mode.
 */
#ifndef Q20CORE_H
#define Q20CORE_H

#include <stddef.h>
#include <stdint.h>

/* ---------------------------------------------------------------- constants (DESIGN 4.9) */
#define Q20_NKINDS 7
#define Q20_LEVELS 250
#define Q20_EPS 0.03
#define Q20_KIND_HIT 0.90
#define Q20_KIND_SOFT 0.45
#define Q20_KIND_FLOOR 0.004
#define Q20_K_MIN 12
#define Q20_K_MAX 96
#define Q20_K_SAMPLE 32
#define Q20_MASS 0.995
#define Q20_UNSURE_POW 1.0
#define Q20_VARIETY 0.06
#define Q20_VARIETY_EARLY 0.15
#define Q20_GUESS_P 0.80
#define Q20_GUESS_STEP 0.06
#define Q20_GUESS_CAP 0.97
#define Q20_MIN_GUESS_Q 6
#define Q20_MAX_ASKED 45
#define Q20_MIN_MI 0.02
#define Q20_STAGE1_N 16
#define Q20_STAGE2_N 32
#define Q20_END_P 0.15
#define Q20_END_GUESSES 2
#define Q20_PLAY_W 1.0
#define Q20_RECENT_N 10
#define Q20_RECENT_BOOST 1.5
#define Q20_TAUGHT_POP 2.0
#define Q20_S_SEED 3.0
#define Q20_S_TAUGHT 1.0
#define Q20_NEW_SCALE 2
#define Q20_KNN_BLEND 0.6
#define Q20_KNN_MAX 32
#define Q20_DEAD (-1e9)
#define Q20_TINY 1e-12
#define Q20_GUESS_AT_N 3
extern const int Q20_GUESS_AT[Q20_GUESS_AT_N];    /* 20, 25, 30 */

extern const char Q20_KINDS[];                     /* "PCAFTLO" */
extern const char *const Q20_KIND_NAMES[Q20_NKINDS];

/* Answer values are kept as v2 = value * 2 (YES 2, PROBABLY 1, UNSURE 0, PROBABLY_NOT -1, NO -2);
 * the float value is v2 / 2.0 exactly. */
#define Q20_YES 2
#define Q20_PROBABLY 1
#define Q20_UNSURE 0
#define Q20_PROBABLY_NOT (-1)
#define Q20_NO (-2)
#define Q20_NOT_ASKED 127

/* kind_answer special values */
#define Q20_KIND_UNSET (-2)
#define Q20_KIND_NOTSURE (-1)

/* ---------------------------------------------------------------- Python sum() */
/* 0 = CPython <= 3.11 (plain double accumulation), 1 = CPython >= 3.12 (Neumaier). Default 0.
 * Only the differential test changes it (to match the host Python it runs under). */
extern int q20_sum_mode;
typedef struct q20_acc { double f, c; } q20_acc;
static inline void q20_acc_init(q20_acc *a) { a->f = 0.0; a->c = 0.0; }
void   q20_acc_add(q20_acc *a, double x);
double q20_acc_get(const q20_acc *a);
double q20_pysum(const double *x, size_t n);       /* sum(x) for a list of floats */
/* math.fsum (CPython msum, exactly rounded). Returns 0 on success, -1 on overflow/NaN input. */
int    q20_fsum(const double *x, size_t n, double *out);
int    q20_quantize(double p);                     /* int(round(p * 250)) clamped to 0..250 */

/* ---------------------------------------------------------------- tables (DESIGN 4.2, 4.5) */
extern double Q20_PT[Q20_LEVELS + 1];              /* clip(b / 250, EPS, 1 - EPS) */
extern double Q20_HB[Q20_LEVELS + 1];              /* binary entropy of PT, bits */
extern double Q20_LT[5][Q20_LEVELS + 1];           /* LT[v2 + 2][b] = log(t*PT + (1-t)*(1-PT)) */
void q20_tables_init(void);                        /* idempotent; called by q20_model_new */

/* ---------------------------------------------------------------- Model (DESIGN 3) */
typedef struct q20_learned { uint64_t key; int yes, no, b0; } q20_learned;   /* key 0 = empty */

typedef struct q20_bookent {
    char prefix[48];
    int n;
    int qid[8];
    double score[8];
} q20_bookent;

typedef struct q20_model {
    int nq, n, n_seed;          /* questions, objects (seed + taught), seed objects */
    int ncap;                   /* allocated objects (column stride) */
    /* per question */
    char **qkey, **qtext, **qscope;
    uint8_t (*kdef)[Q20_NKINDS];
    int *asked, *unsure;
    /* per object */
    char **names;
    int *kind, *cls;            /* cls -1 = none */
    double *pop;
    int *played, *won;
    uint8_t *taught;
    /* p bytes, both ways: cols[q * ncap + o], rows[o * nq + q] */
    uint8_t *cols, *rows;
    /* learned cells {(oid, qid): (yes, no, b0)} — open addressing, power-of-two capacity */
    q20_learned *lrn;
    size_t nlrn, lrncap;
    /* kind roots (DESIGN 4.3): up to 2 per kind */
    int roots[Q20_NKINDS][2];
    int nroots[Q20_NKINDS];
    /* opening book (DESIGN 4.5), read from table book */
    q20_bookent *book;
    int nbook;
} q20_model;

static inline uint8_t q20_cell(const q20_model *m, int o, int q) { return m->rows[(size_t)o * m->nq + q]; }
static inline const uint8_t *q20_col(const q20_model *m, int q) { return m->cols + (size_t)q * m->ncap; }
static inline const uint8_t *q20_row(const q20_model *m, int o) { return m->rows + (size_t)o * m->nq; }

/* An empty model shell for nq questions and n objects (all arrays zeroed, strings NULL).
 * NULL on allocation failure. q20_model_finish() must be called after filling it. */
q20_model *q20_model_alloc(int nq, int n);
/* Build roots from qkey (KIND_ROOTS, missing keys skipped). 0 ok, -1 bad shape. */
int  q20_model_finish(q20_model *m);
void q20_model_free(q20_model *m);
int  q20_qid(const q20_model *m, const char *key);         /* -1 if unknown */
/* Model.set_cell: clamp b to 0..250 and write both copies. */
void q20_set_cell(q20_model *m, int o, int q, int b);
/* Model.cell_from_counts */
int  q20_cell_from_counts(const q20_model *m, int o, int yes, int no, int b0);
/* learned lookup / insert (NULL if absent; insert returns the record, NULL on OOM) */
q20_learned *q20_learned_get(const q20_model *m, int o, int q);
q20_learned *q20_learned_put(q20_model *m, int o, int q, int yes, int no, int b0);
void q20_learned_del(q20_model *m, int o, int q);
/* Model.learn_cell: returns the new byte (or -1 on OOM). */
int  q20_learn_cell(q20_model *m, int o, int q, int dyes, int dno);
/* Model.add_object (taught thing, pop TAUGHT_POP): returns the new oid or -1. */
int  q20_add_object(q20_model *m, const char *name, int kind, const uint8_t *row, double pop);
/* Model.drop_last_object(oid): 0 ok, -1 if oid is not the newest. */
int  q20_drop_last_object(q20_model *m, int oid);
double q20_unsure_rate(const q20_model *m, int q);
/* Book entry for a prefix or NULL. */
const q20_bookent *q20_book_get(const q20_model *m, const char *prefix);

/* ---------------------------------------------------------------- Game (DESIGN 4) */
typedef struct q20_event { char t; int a, b; } q20_event;   /* 'k' a=kind|-1; 'a' a=qid b=v2; 'g' a=oid b=0|1 */

typedef enum { Q20_ACT_KIND, Q20_ACT_ASK, Q20_ACT_GUESS, Q20_ACT_WON, Q20_ACT_GIVEUP } q20_act;
typedef struct q20_action { q20_act act; int arg; } q20_action;   /* arg -1 for kind/giveup */

typedef struct q20_score { double s; int q; } q20_score;

typedef struct q20_game {
    q20_model *m;
    int64_t seed;               /* self.seed (0 .. 2^30-1) */
    int use_kind, use_book;
    int recent[Q20_RECENT_N], nrecent;
    int n;                      /* objects when the game started (len(lp); the model may grow) */
    double *lp0, *lp, *pen;     /* n, n, nq */
    q20_event *ev;
    int nev, evcap;
    /* state rebuilt by replay */
    signed char *askv;          /* nq: answer v2 or Q20_NOT_ASKED */
    int *order, norder;         /* qids in asking order (len(asked) == norder) */
    int kind_answer;            /* Q20_KIND_UNSET, Q20_KIND_NOTSURE or 0..6 */
    int implied[2], nimplied;
    int count, guesses, wrong, won;   /* won -1 = None */
    uint8_t *excluded;          /* n flags */
    int nexcluded;
    int *guess_at, nguess_at, gacap;
    /* caches (valid until the next event) */
    int w_ok;
    double *w, W, wmax;         /* weights(): w, W, m */
    int cand_ok;
    int *cand_o; double *cand_w; int ncand;
    int act_ok; q20_action act;
    double last_score, best_score;
    /* scratch */
    int *tmp_i, *tmp_i2; double *tmp_d; uint8_t *tmp_mark; q20_score *scores;
} q20_game;

/* Game(model, seed): seed is the game's own seed (Python draws it with
 * rng.randrange(1 << 30)); recent: oids of recent games (prior boost); use_book: consult the
 * model's book. NULL on OOM. */
q20_game *q20_game_new(q20_model *m, int64_t seed, const int *recent, int nrecent, int use_kind,
                       int use_book);
void q20_game_free(q20_game *g);
/* Events. Return 0 ok, -1 on a bad argument (as Python's ValueError) or OOM. */
int  q20_answer_kind(q20_game *g, int kind);          /* 0..6 or Q20_KIND_NOTSURE */
int  q20_answer(q20_game *g, int qid, int v2);
int  q20_guess_result(q20_game *g, int oid, int correct);
int  q20_undo(q20_game *g);                           /* 1 if an event was dropped */
/* Raw event push (the CLI and replays): same checks as the three calls above. */
int  q20_push(q20_game *g, q20_event ev);
q20_action q20_next_action(q20_game *g);
/* Queries (pure). */
void q20_weights(q20_game *g, const double **w, double *W, double *m);
int  q20_best(q20_game *g);                            /* -1 = None */
double q20_top_probability(q20_game *g);
/* ranking(n): fills oids/probs (size n), returns the count (excluded left out). */
int  q20_ranking(q20_game *g, int n, int *oids, double *probs);
/* candidates(): pointers into the game (valid until the next event). */
int  q20_candidates(q20_game *g, const int **oids, const double **ws);
/* question_scores(limit): out must hold nq entries; limit <= 0 = all. Returns the count. */
int  q20_question_scores(q20_game *g, int limit, q20_score *out);
int  q20_choose_question(q20_game *g);                 /* -1 = None; sets last/best_score */
/* contradictions(oid, limit): out_q / out_v2 / out_p hold limit entries. Returns the count. */
int  q20_contradictions(q20_game *g, int oid, int limit, int *out_q, int *out_v2, double *out_p);
/* learn_deltas(scale): out holds 3 * norder ints (qid, dyes, dno). Returns the count. */
int  q20_learn_deltas(const q20_game *g, int scale, int *out);
/* apply_learning(oid, scale): deltas as above into out (may be NULL). Returns count or -1. */
int  q20_apply_learning(q20_game *g, int oid, int scale, int *out);
/* new_object_row(kind) into row (nq bytes). 0 ok, -1 OOM. */
int  q20_new_object_row(q20_game *g, int kind, uint8_t *row);
int  q20_infer_kind(const q20_game *g);
/* answers_compact() into buf; returns buf (truncated safely). */
char *q20_answers_compact(const q20_game *g, char *buf, size_t len);
/* prefix_key() into buf; 0 if this is a book state, -1 otherwise. */
int  q20_prefix_key(const q20_game *g, char *buf, size_t len);

#endif
