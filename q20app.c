/* q20app.c — 20 Questions v2 for the "Apps" launcher (libg80app, spec 40).
 *
 * Port of games/q20/q20.py to the 1280x627 content area with touch + jog + push + BACK:
 *   - First start copies data/q20.db -> save/q20.db (Documents/q20/q20.db) and upgrades on build_id change.
 *   - Screens: title, kind, ask, guess, won (with contradictions), pick (3x3 candidates), keyboard
 *     (SQL name search suggestions + teaching new things), thanks, and the side menu.
 *   - Controls: touch (350 ms bumpy-road debounce in X mode), jog spin moves focus among buttons,
 *     tilts move spatially, push selects, BACK undoes the last answer (or leaves from the title screen),
 *     MENU opens/closes the side menu (BACK, LEFT and a tap beside it close it, too).
 *   - Launcher tile status: "Question n" / "Won n" via g80_set_title().
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "g80app.h"
#include "g80_safety.h"
#include "q20core.h"
#include "q20search.h"
#include "q20store.h"

/* ---------------------------------------------------------------- layout (1280x627) */
#define W 1280
#define H 627
#define M 16
#define ROW_A_Y 387
#define ROW_B_Y 507
#define ROW_H 104
#define WIDE 508
#define SMALL 200
#define CHIP_W ((W - 5 * M) / 4) /* 300 */
#define KB_FIELD_Y 52
#define KB_FIELD_H 72
#define KB_CHIPS_Y 136
#define KB_CHIPS_H 72
#define KB_KEY_H 84

/* ---------------------------------------------------------------- colours (0xRRGGBBAA) */
#define COL_CYAN   0x00e6ffffu
#define COL_WHITE  0xffffffffu
#define COL_GREY   0x9eb0c2ffu
#define COL_YES    0x299954ffu
#define COL_PROB   0x3d734fffu
#define COL_UNSURE 0x455266ffu
#define COL_PNOT   0x854538ffu
#define COL_NO     0xbd382effu
#define COL_DIM    0x29384dffu
#define COL_GO     0x0d80b3ffu
#define COL_NAME   0x2b405cffu
#define COL_CHIP   0x1a5c75ffu

#define DOT "  \xc2\xb7  "
#define ELLIPSIS "\xe2\x80\xa6"
#define TITLE_TEXT "Think of anything: a person, a character, an animal, a food, a thing, a place" ELLIPSIS

enum {
    SCR_TITLE = 0,
    SCR_KIND,
    SCR_ASK,
    SCR_GUESS,
    SCR_WON,
    SCR_PICK,
    SCR_KEYBOARD,
    SCR_THANKS,
    SCR_ERROR
};

typedef enum {
    ACT_NONE = 0,
    ACT_MENU,
    ACT_QUIT,
    ACT_START,
    ACT_AGAIN,
    ACT_KIND,
    ACT_ANSWER,
    ACT_UNDO,
    ACT_GUESS_RIGHT,
    ACT_GUESS_WRONG,
    ACT_MORE,
    ACT_PICK,
    ACT_CHIP,
    ACT_TYPE,
    ACT_SKIP,
    ACT_KEY,
    ACT_KEY_BS,
    ACT_KEY_SPACE,
    ACT_SAVE,
    ACT_CANCEL
} btn_act;

typedef struct ui_btn {
    double x, y, w, h;
    btn_act act;
    int arg;
    char label[96];
    char sub[48];
    uint32_t col;
    double font_px;
    int disabled;
    int focusable;
} ui_btn;

#define MAX_BTNS 64

typedef struct q20_app_st {
    g80_app *a;
    g80_rng rng;
    q20_store *store;
    q20_model *model;
    q20_game *game;
    int rw_db;

    int screen;
    int menu;               /* the side menu is open; side: its rows MR_* */
    g80_side side;
    int quit_armed;
    int qid;
    int guess_oid;
    char *guess_desc;
    char toast[192];
    char err_msg[256];

    char name[96];          /* keyboard ASCII entry (max 28 chars) */
    int suggest[4];
    int nsuggest;
    int exact_oid;          /* -1 = none */
    double *boost;          /* posterior snapshot for suggestions */
    int nboost;

    int contra_q[2];
    int contra_v2[2];
    double contra_p[2];
    int ncontra;

    int recorded;
    char thanks_name[128];
    int pick_page;

    ui_btn btns[MAX_BTNS];
    int nbtns;
    int focus;              /* index into btns[], or -1 */
    int pressed;            /* index into btns[], or -1 */
    uint64_t last_tap_ms;
    unsigned debounce_ms;
    int have_seed;
    int64_t fixed_seed;
    g80_safety safety;
    char title[64];
} q20_app_st;

enum { MR_RESUME, MR_NEWGAME, MR_QUIT, MR_N };
/* the SDK's side menu in 20 Questions' deep navy and cyan */
static const g80_side_style SIDE_STYLE = { 0x0d1f33ffu, 0x23384fffu, COL_CYAN, 0x0d80b3ffu, 0x095c80ffu };

static g80_safety_style q20_safety_style(void)
{
    g80_safety_style st = g80_safety_style_dark();
    /* Match 20 Questions' cyan / deep-navy palette */
    st.scrim       = 0x040d18e4u;
    st.card_bg     = 0x0d1f33ffu;
    st.card_border = 0x00e6ffccu;
    st.badge_bg    = 0x3b2a0effu;
    st.badge_text  = 0xffc857ffu;
    st.accent      = 0xf5a623ffu;
    st.title_col   = COL_WHITE;
    st.body_col    = 0xcad9e8ffu;
    st.hint_col    = COL_GREY;
    st.btn_fill    = COL_GO;
    st.btn_pressed = 0x095c80ffu;
    st.btn_text    = COL_WHITE;
    st.btn_focus   = COL_CYAN;
    st.body        = "Please do not play 20 Questions while driving. "
                     "Shift into Park (P) or confirm you are a passenger to continue.";
    return st;
}

/* ---------------------------------------------------------------- helpers */

static const char *answer_word(int v2)
{
    switch (v2) {
    case Q20_YES: return "Yes";
    case Q20_PROBABLY: return "Probably";
    case Q20_UNSURE: return "Don't know";
    case Q20_PROBABLY_NOT: return "Probably not";
    case Q20_NO: return "No";
    default: return "?";
    }
}

static void fmt_thousands(long long n, char *out, size_t len)
{
    char raw[32], rev[48];
    size_t i, ri = 0, rlen;
    int neg = n < 0;
    unsigned long long v = neg ? (unsigned long long)(-n) : (unsigned long long)n;
    snprintf(raw, sizeof raw, "%llu", v);
    rlen = strlen(raw);
    for (i = 0; i < rlen; i++) {
        if (i > 0 && (i % 3) == 0 && ri + 1 < sizeof rev)
            rev[ri++] = ',';
        if (ri + 1 < sizeof rev)
            rev[ri++] = raw[rlen - 1 - i];
    }
    if (neg && ri + 1 < sizeof rev)
        rev[ri++] = '-';
    if (ri >= len) ri = len - 1;
    for (i = 0; i < ri; i++)
        out[i] = rev[ri - 1 - i];
    out[ri] = 0;
}

static void set_title(q20_app_st *st, const char *t)
{
    if (strcmp(st->title, t) != 0) {
        snprintf(st->title, sizeof st->title, "%s", t);
        g80_set_title(st->a, t);
    }
}

static int question_number(const q20_app_st *st)
{
    const q20_game *g = st->game;
    int k = (g && g->kind_answer >= 0) ? 1 : 0;
    return (g ? g->norder : 0) + 1 + k;
}

static void update_title(q20_app_st *st)
{
    char buf[64];
    if (st->screen == SCR_KIND) {
        set_title(st, "Question 1");
    } else if (st->screen == SCR_ASK || st->screen == SCR_GUESS) {
        snprintf(buf, sizeof buf, "Question %d", question_number(st));
        set_title(st, buf);
    } else if (st->screen == SCR_WON && st->game) {
        snprintf(buf, sizeof buf, "Won %d", st->game->count);
        set_title(st, buf);
    } else if (st->screen == SCR_PICK || st->screen == SCR_KEYBOARD) {
        set_title(st, "Stumped");
    } else {
        set_title(st, "20 Questions");
    }
}

static void refresh_desc(q20_app_st *st, int oid)
{
    free(st->guess_desc);
    st->guess_desc = NULL;
    if (st->store && oid >= 0)
        st->guess_desc = q20_store_describe(st->store, oid);
}

static void log_top3(const q20_app_st *st, const char *prefix)
{
    int oids[3];
    double probs[3];
    int k = q20_ranking(st->game, 3, oids, probs), i;
    char buf[256];
    size_t off = 0;
    off += (size_t)snprintf(buf + off, sizeof buf - off, "%s", prefix);
    for (i = 0; i < k && off + 16 < sizeof buf; i++)
        off += (size_t)snprintf(buf + off, sizeof buf - off, "%s%s %.2f", i ? ", " : " ",
                                st->model->names[oids[i]], probs[i]);
    g80_log("%s", buf);
}

/* ---------------------------------------------------------------- game actions */

static void rebuild_layout(q20_app_st *st);

static void set_default_focus(q20_app_st *st)
{
    int i, best = -1;
    rebuild_layout(st);
    for (i = 0; i < st->nbtns; i++) {
        const ui_btn *b = &st->btns[i];
        if (!b->focusable || b->disabled) continue;
        if (st->screen == SCR_TITLE) {
            if (b->act == ACT_START) { best = i; break; }
        } else if (st->screen == SCR_ASK) {
            if (b->act == ACT_ANSWER && b->arg == Q20_YES) { best = i; break; }
        } else if (st->screen == SCR_GUESS) {
            if (b->act == ACT_GUESS_RIGHT) { best = i; break; }
        } else if (st->screen == SCR_WON || st->screen == SCR_THANKS) {
            if (b->act == ACT_AGAIN) { best = i; break; }
        } else if (st->screen == SCR_KEYBOARD) {
            if (b->act == ACT_KEY && b->arg == 'Q') { best = i; break; }
        }
        if (best < 0) best = i;
    }
    st->focus = best;
}

static void advance_game(q20_app_st *st)
{
    q20_action act = q20_next_action(st->game);
    if (act.act == Q20_ACT_KIND) {
        st->screen = SCR_KIND;
    } else if (act.act == Q20_ACT_ASK) {
        st->screen = SCR_ASK;
        st->qid = act.arg;
    } else if (act.act == Q20_ACT_GUESS) {
        st->screen = SCR_GUESS;
        st->guess_oid = act.arg;
        refresh_desc(st, act.arg);
        g80_log("guess %s (p %.2f) after %d questions", st->model->names[act.arg],
                q20_top_probability(st->game), st->game->count);
    } else if (act.act == Q20_ACT_WON) {
        st->screen = SCR_WON;
        st->guess_oid = act.arg;
        refresh_desc(st, act.arg);
    } else {
        st->screen = SCR_PICK;
        st->pick_page = 0;
        log_top3(st, "give up; top3:");
    }
    update_title(st);
    set_default_focus(st);
    g80_redraw(st->a);
}

static void record_game(q20_app_st *st, int oid, const char *outcome)
{
    if (st->recorded || !st->game || !st->store)
        return;
    st->recorded = 1;
    if (st->rw_db && q20_store_record_game(st->store, st->game, oid, outcome) < 0)
        g80_log("record_game failed (%s)", outcome);
}

static void start_new_game(q20_app_st *st)
{
    int64_t seed;
    if (!st->model)
        return;
    q20_game_free(st->game);
    seed = st->have_seed ? st->fixed_seed : (int64_t)g80_rng_below(&st->rng, 1ULL << 30);
    st->game = q20_game_new(st->model, seed, st->store->recent, st->store->nrecent, 1, 1);
    st->menu = 0;
    st->quit_armed = 0;
    st->toast[0] = 0;
    st->ncontra = 0;
    st->recorded = 0;
    free(st->boost);
    st->boost = NULL;
    st->nboost = 0;
    st->name[0] = 0;
    st->nsuggest = 0;
    st->exact_oid = -1;
    refresh_desc(st, -1);
    g80_log("new game (seed %lld)", (long long)seed);
    advance_game(st);
}

static void do_kind(q20_app_st *st, int kind)
{
    q20_answer_kind(st->game, kind);
    g80_log("kind=%s", kind < 0 ? "not sure" : Q20_KIND_NAMES[kind]);
    advance_game(st);
}

static void do_answer(q20_app_st *st, int v2)
{
    int q = st->qid;
    char msg[96];
    q20_answer(st->game, q, v2);
    st->toast[0] = 0;
    advance_game(st);
    snprintf(msg, sizeof msg, "%s=%s  top3:", st->model->qkey[q], answer_word(v2));
    log_top3(st, msg);
}

static void do_guess(q20_app_st *st, int correct)
{
    int oid = st->guess_oid;
    g80_log("guess %s: %s", st->model->names[oid], correct ? "right" : "wrong");
    q20_guess_result(st->game, oid, correct);
    if (correct) {
        st->ncontra = q20_contradictions(st->game, oid, 2, st->contra_q, st->contra_v2, st->contra_p);
        record_game(st, oid, "won");
    } else {
        snprintf(st->toast, sizeof st->toast, "Not %s? OK, keep going.", st->model->names[oid]);
    }
    advance_game(st);
}

static void do_undo(q20_app_st *st)
{
    if (st->game && q20_undo(st->game)) {
        st->toast[0] = 0;
        g80_log("undo");
        advance_game(st);
    }
}

static void finish_pick(q20_app_st *st, int oid, const char *outcome)
{
    record_game(st, oid, outcome);
    snprintf(st->thanks_name, sizeof st->thanks_name, "%s", st->model->names[oid]);
    g80_log("%s %s", outcome, st->thanks_name);
    st->screen = SCR_THANKS;
    update_title(st);
    set_default_focus(st);
    g80_redraw(st->a);
}

static void teach_new(q20_app_st *st, const char *raw_name)
{
    int kind = st->game->kind_answer >= 0 ? st->game->kind_answer : -1;
    int oid = -1;
    if (st->rw_db)
        oid = q20_store_teach(st->store, st->game, raw_name, kind);
    if (oid >= 0) {
        st->recorded = 1;
        snprintf(st->thanks_name, sizeof st->thanks_name, "%s", st->model->names[oid]);
        g80_log("taught %s (%s)", st->thanks_name, Q20_KIND_NAMES[st->model->kind[oid]]);
    } else {
        char *c = q20_collapse_ws(raw_name);
        snprintf(st->thanks_name, sizeof st->thanks_name, "%s", c && *c ? c : raw_name);
        free(c);
        g80_log("teach skipped/failed for %s", st->thanks_name);
    }
    st->screen = SCR_THANKS;
    update_title(st);
    set_default_focus(st);
    g80_redraw(st->a);
}

static void skip_learning(q20_app_st *st)
{
    record_game(st, -1, "skipped");
    st->screen = SCR_TITLE;
    update_title(st);
    set_default_focus(st);
    g80_redraw(st->a);
}

static void open_keyboard(q20_app_st *st)
{
    st->name[0] = 0;
    st->nsuggest = 0;
    st->exact_oid = -1;
    if (!st->boost && st->game && st->game->n > 0) {
        const double *w;
        q20_weights(st->game, &w, NULL, NULL);
        st->boost = malloc((size_t)st->game->n * sizeof(double));
        if (st->boost) {
            memcpy(st->boost, w, (size_t)st->game->n * sizeof(double));
            st->nboost = st->game->n;
        }
    }
    st->screen = SCR_KEYBOARD;
    update_title(st);
    set_default_focus(st);
    g80_redraw(st->a);
}

static void update_suggestions(q20_app_st *st)
{
    const char *p = st->name;
    while (*p == ' ') p++;
    if (*p && st->store && st->store->db) {
        st->nsuggest = q20_name_search(st->store->db, st->name, 4, st->model->names,
                                       st->nboost > 0 ? st->nboost : st->model->n,
                                       st->boost, st->suggest);
        st->exact_oid = q20_name_exact(st->store->db, st->name);
    } else {
        st->nsuggest = 0;
        st->exact_oid = -1;
    }
}

static void type_char(q20_app_st *st, int ch)
{
    size_t n = strlen(st->name);
    if (ch == ' ') {
        if (n > 0 && n < 28 && st->name[n - 1] != ' ') {
            st->name[n] = ' ';
            st->name[n + 1] = 0;
        }
    } else if (n < 28) {
        int start = (n == 0 || st->name[n - 1] == ' ' || st->name[n - 1] == '-');
        if (ch >= 'A' && ch <= 'Z' && !start)
            ch = ch - 'A' + 'a';
        st->name[n] = (char)ch;
        st->name[n + 1] = 0;
    }
    update_suggestions(st);
}

static void type_bs(q20_app_st *st)
{
    size_t n = strlen(st->name);
    if (n > 0)
        st->name[n - 1] = 0;
    update_suggestions(st);
}

/* ---------------------------------------------------------------- buttons & layout */

static void add_btn(q20_app_st *st, double x, double y, double w, double h,
                    btn_act act, int arg, const char *label, const char *sub,
                    uint32_t col, double font_px, int disabled, int focusable)
{
    ui_btn *b;
    if (st->nbtns >= MAX_BTNS)
        return;
    b = &st->btns[st->nbtns++];
    memset(b, 0, sizeof *b);
    b->x = x; b->y = y; b->w = w; b->h = h;
    b->act = act; b->arg = arg;
    snprintf(b->label, sizeof b->label, "%s", label ? label : "");
    snprintf(b->sub, sizeof b->sub, "%s", sub ? sub : "");
    b->col = col;
    b->font_px = font_px;
    b->disabled = disabled;
    b->focusable = focusable;
}

typedef struct row_item {
    double w;          /* 0 = flex */
    const char *label;
    const char *sub;
    uint32_t col;      /* 0 = invisible spacer */
    btn_act act;
    int arg;
    int disabled;
} row_item;

static void layout_row(q20_app_st *st, double y, double h, const row_item *items, int n)
{
    double fixed = 0, fw = 0, x = M;
    int nflex = 0, i;
    for (i = 0; i < n; i++) {
        if (items[i].w > 0) fixed += items[i].w;
        else nflex++;
    }
    if (nflex > 0)
        fw = (W - M * (n + 1) - fixed) / (double)nflex;
    for (i = 0; i < n; i++) {
        double w = items[i].w > 0 ? items[i].w : fw;
        if (items[i].col != 0) {
            double fsz = items[i].sub ? 36 : 38;
            add_btn(st, (int)x, y, (int)w, h, items[i].act, items[i].arg,
                    items[i].label, items[i].sub, items[i].col, fsz,
                    items[i].disabled, !items[i].disabled);
        }
        x += w + M;
    }
}

static void add_menu_btn(q20_app_st *st)
{
    add_btn(st, 1064, 12, 200, 72, ACT_MENU, 0, "Menu", NULL, COL_DIM, 30, 0, 1);
}

static void rebuild_layout(q20_app_st *st)
{
    st->nbtns = 0;
    switch (st->screen) {
    case SCR_ERROR: {
        row_item rowb[2] = {
            { 0, "", NULL, 0, ACT_NONE, 0, 0 },
            { WIDE, "Exit", NULL, COL_DIM, ACT_QUIT, 0, 0 },
        };
        st->quit_armed = 1;
        layout_row(st, ROW_B_Y, ROW_H, rowb, 2);
        break;
    }
    case SCR_TITLE: {
        row_item rowb[3] = {
            { SMALL, st->quit_armed ? "Tap again to quit" : "Quit", NULL,
              st->quit_armed ? COL_NO : COL_DIM, ACT_QUIT, 0, 0 },
            { 0, "", NULL, 0, ACT_NONE, 0, 0 },
            { WIDE, "Start", NULL, COL_GO, ACT_START, 0, 0 },
        };
        layout_row(st, ROW_B_Y, ROW_H, rowb, 3);
        break;
    }
    case SCR_KIND: {
        row_item rowa[4] = {
            { 0, "Thing", NULL, COL_NAME, ACT_KIND, 4, 0 },
            { 0, "Place", NULL, COL_NAME, ACT_KIND, 5, 0 },
            { 0, "Food or plant", NULL, COL_NAME, ACT_KIND, 3, 0 },
            { 0, "Animal", NULL, COL_NAME, ACT_KIND, 2, 0 },
        };
        row_item rowb[4] = {
            { 0, "Not sure", NULL, COL_DIM, ACT_KIND, Q20_KIND_NOTSURE, 0 },
            { 0, "Something else", NULL, COL_NAME, ACT_KIND, 6, 0 },
            { 0, "Person", "a real one", COL_NAME, ACT_KIND, 0, 0 },
            { 0, "Character", NULL, COL_NAME, ACT_KIND, 1, 0 },
        };
        layout_row(st, ROW_A_Y, ROW_H, rowa, 4);
        layout_row(st, ROW_B_Y, ROW_H, rowb, 4);
        add_menu_btn(st);
        break;
    }
    case SCR_ASK: {
        int can_undo = st->game && st->game->nev > 0;
        row_item rowa[3] = {
            { 0, "Probably not", NULL, COL_PNOT, ACT_ANSWER, Q20_PROBABLY_NOT, 0 },
            { 0, "Don't know", NULL, COL_UNSURE, ACT_ANSWER, Q20_UNSURE, 0 },
            { 0, "Probably", NULL, COL_PROB, ACT_ANSWER, Q20_PROBABLY, 0 },
        };
        row_item rowb[3] = {
            { SMALL, "Undo", NULL, can_undo ? COL_DIM : 0, ACT_UNDO, 0, !can_undo },
            { WIDE, "No", NULL, COL_NO, ACT_ANSWER, Q20_NO, 0 },
            { WIDE, "Yes", NULL, COL_YES, ACT_ANSWER, Q20_YES, 0 },
        };
        layout_row(st, ROW_A_Y, ROW_H, rowa, 3);
        layout_row(st, ROW_B_Y, ROW_H, rowb, 3);
        add_menu_btn(st);
        break;
    }
    case SCR_GUESS: {
        row_item rowb[3] = {
            { SMALL, "Undo", NULL, COL_DIM, ACT_UNDO, 0, 0 },
            { WIDE, "No", NULL, COL_NO, ACT_GUESS_WRONG, 0, 0 },
            { WIDE, "Yes!", NULL, COL_YES, ACT_GUESS_RIGHT, 0, 0 },
        };
        layout_row(st, ROW_B_Y, ROW_H, rowb, 3);
        add_menu_btn(st);
        break;
    }
    case SCR_WON: {
        row_item rowb[2] = {
            { 0, "", NULL, 0, ACT_NONE, 0, 0 },
            { WIDE, "Play again", NULL, COL_GO, ACT_AGAIN, 0, 0 },
        };
        layout_row(st, ROW_B_Y, ROW_H, rowb, 2);
        add_menu_btn(st);
        break;
    }
    case SCR_PICK: {
        int *oids = malloc(((size_t)st->game->n + 1) * sizeof(int));
        double *probs = malloc(((size_t)st->game->n + 1) * sizeof(double));
        int total = (oids && probs) ? q20_ranking(st->game, st->game->n, oids, probs) : 0;
        int per = 9;
        int pages = total > 0 ? (total + per - 1) / per : 1;
        int page = st->pick_page % pages;
        int start = page * per, i;
        double cw = (W - 4.0 * M) / 3.0;
        char more_lbl[48];
        for (i = 0; i < per && start + i < total; i++) {
            int oid = oids[start + i];
            double x = M + (i % 3) * (cw + M);
            double y = 104 + (i / 3) * 126;
            add_btn(st, (int)x, y, (int)cw, 114, ACT_PICK, oid, st->model->names[oid],
                    NULL, COL_NAME, 32, 0, 1);
        }
        free(oids);
        free(probs);
        snprintf(more_lbl, sizeof more_lbl, "More names (%d/%d)", page + 1, pages);
        {
            row_item rowb[3] = {
                { SMALL, "Skip", NULL, COL_DIM, ACT_SKIP, 0, 0 },
                { WIDE, more_lbl, NULL, COL_UNSURE, ACT_MORE, 0, 0 },
                { WIDE, "Something else...", NULL, COL_GO, ACT_TYPE, 0, 0 },
            };
            layout_row(st, ROW_B_Y, ROW_H, rowb, 3);
        }
        add_menu_btn(st);
        break;
    }
    case SCR_KEYBOARD: {
        static const char *const ROWS[3] = { "QWERTYUIOP", "ASDFGHJKL'", "ZXCVBNM-." };
        static const int KB_YS[3] = { 220, 314, 408 };
        double kw = (W - 11.0 * M) / 10.0;
        int i, r, has_text = 0;
        char save_lbl[128];
        const char *p = st->name;
        while (*p == ' ') p++;
        has_text = (*p != 0);
        for (i = 0; i < st->nsuggest && i < 4; i++) {
            int oid = st->suggest[i];
            add_btn(st, M + i * (CHIP_W + M), KB_CHIPS_Y, CHIP_W, KB_CHIPS_H,
                    ACT_CHIP, oid, st->model->names[oid], NULL, COL_CHIP, 28, 0, 1);
        }
        for (r = 0; r < 3; r++) {
            for (i = 0; ROWS[r][i]; i++) {
                char kl[2] = { ROWS[r][i], 0 };
                double x = M + i * (kw + M);
                add_btn(st, (int)x, KB_YS[r], (int)kw, KB_KEY_H, ACT_KEY, (unsigned char)ROWS[r][i],
                        kl, NULL, COL_NAME, 40, 0, 1);
            }
        }
        add_btn(st, (int)(M + 9 * (kw + M)), KB_YS[2], (int)kw, KB_KEY_H,
                ACT_KEY_BS, 0, "Del", NULL, COL_DIM, 30, 0, 1);
        if (st->exact_oid >= 0 && has_text)
            snprintf(save_lbl, sizeof save_lbl, "Save: %s", st->model->names[st->exact_oid]);
        else
            snprintf(save_lbl, sizeof save_lbl, "Save");
        {
            row_item rowb[3] = {
                { SMALL, "Cancel", NULL, COL_DIM, ACT_CANCEL, 0, 0 },
                { WIDE, "Space", NULL, COL_NAME, ACT_KEY_SPACE, 0, 0 },
                { WIDE, save_lbl, NULL, has_text ? COL_YES : COL_DIM, ACT_SAVE, 0, !has_text },
            };
            layout_row(st, ROW_B_Y, ROW_H, rowb, 3);
        }
        add_menu_btn(st);
        break;
    }
    case SCR_THANKS: {
        row_item rowb[2] = {
            { 0, "", NULL, 0, ACT_NONE, 0, 0 },
            { WIDE, "Play again", NULL, COL_GO, ACT_AGAIN, 0, 0 },
        };
        layout_row(st, ROW_B_Y, ROW_H, rowb, 2);
        add_menu_btn(st);
        break;
    }
    default:
        break;
    }
}

/* ---------------------------------------------------------------- drawing */

static void draw_btn(cairo_t *cr, const ui_btn *b, int focused, int pressed)
{
    g80_round_rect(cr, b->x, b->y, b->w, b->h, 16);
    if (pressed && !b->disabled)
        g80_set_color(cr, G80_COL_PRESSED);
    else
        g80_set_color(cr, b->col);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.18);
    cairo_set_line_width(cr, 2.0);
    cairo_stroke(cr);

    if (b->sub[0]) {
        g80_text_box(cr, G80_FONT_BOLD, b->font_px, 18, b->x + 10, b->y + 6, b->w - 20, b->h * 0.58,
                     G80_ALIGN_CENTER, COL_WHITE, b->label);
        g80_text_box(cr, G80_FONT_REGULAR, 22, 14, b->x + 10, b->y + b->h * 0.56, b->w - 20, b->h * 0.36,
                     G80_ALIGN_CENTER, COL_GREY, b->sub);
    } else {
        g80_text_box(cr, G80_FONT_BOLD, b->font_px, 16, b->x + 10, b->y + 4, b->w - 20, b->h - 8,
                     G80_ALIGN_CENTER, COL_WHITE, b->label);
    }
    if (focused && !b->disabled)
        g80_focus_ring(cr, b->x, b->y, b->w, b->h, 16);
}

static void draw_header(q20_app_st *st, cairo_t *cr, const char *label, int pips)
{
    g80_text(cr, G80_FONT_BOLD, 34, M + 8, 56, COL_CYAN, "20Q");
    if (label && *label)
        g80_text(cr, G80_FONT_REGULAR, 26, M + 96, 54, COL_GREY, label);
    if (pips && st->game) {
        int n = st->game->count, total = n > 20 ? 30 : 20, i;
        double step = n <= 20 ? 30.0 : 20.0;
        double rad = n <= 20 ? 9.0 : 7.0;
        for (i = 0; i < total; i++) {
            double cx = 330.0 + i * step;
            cairo_new_path(cr);
            cairo_arc(cr, cx, 46.0, rad, 0, 2.0 * M_PI);
            if (i < n) {
                g80_set_color(cr, COL_CYAN);
                cairo_fill(cr);
            } else {
                cairo_set_source_rgba(cr, 1, 1, 1, 0.25);
                cairo_set_line_width(cr, 2.0);
                cairo_stroke(cr);
            }
        }
    }
}

static void draw_title(q20_app_st *st, cairo_t *cr)
{
    char nbuf[32], info[192], last[192];
    int oid = -1, nq = 0;
    g80_text_box(cr, G80_FONT_BOLD, 100, 56, 40, 24, 1200, 110, G80_ALIGN_CENTER, COL_CYAN, "20 Questions");
    g80_text_box(cr, G80_FONT_REGULAR, 42, 26, 90, 148, 1100, 116, G80_ALIGN_CENTER, COL_WHITE, TITLE_TEXT);
    fmt_thousands(st->model->n, nbuf, sizeof nbuf);
    if (st->store->stats[Q20_ST_GAMES] > 0) {
        snprintf(info, sizeof info, "I know %s things" DOT "Games %lld" DOT "Me %lld" DOT "You %lld",
                 nbuf, st->store->stats[Q20_ST_GAMES], st->store->stats[Q20_ST_ME],
                 st->store->stats[Q20_ST_YOU]);
    } else {
        snprintf(info, sizeof info, "I know %s things", nbuf);
    }
    g80_text_box(cr, G80_FONT_REGULAR, 28, 18, 90, 282, 1100, 44, G80_ALIGN_CENTER, COL_GREY, info);
    if (q20_store_last_game(st->store, &oid, &nq) && oid >= 0 && oid < st->model->n) {
        snprintf(last, sizeof last, "Last time: %s in %d questions", st->model->names[oid], nq);
        g80_text_box(cr, G80_FONT_REGULAR, 26, 18, 90, 332, 1100, 40, G80_ALIGN_CENTER, COL_GREY, last);
    }
}

static void draw_kind(q20_app_st *st, cairo_t *cr)
{
    (void)st;
    draw_header(st, cr, "Question 1", 0);
    g80_text_box(cr, G80_FONT_BOLD, 80, 40, 40, 108, 1200, 250, G80_ALIGN_CENTER, COL_WHITE,
                 "What are you thinking of?");
}

static void draw_ask(q20_app_st *st, cairo_t *cr)
{
    char lbl[48];
    snprintf(lbl, sizeof lbl, "Question %d", question_number(st));
    draw_header(st, cr, lbl, 1);
    if (st->toast[0])
        g80_text_box(cr, G80_FONT_REGULAR, 28, 18, 40, 92, 1200, 38, G80_ALIGN_CENTER, COL_GREY, st->toast);
    g80_text_box(cr, G80_FONT_BOLD, 72, 36, 40, 134, 1200, 236, G80_ALIGN_CENTER, COL_WHITE,
                 st->model->qtext[st->qid]);
}

static void draw_guess(q20_app_st *st, cairo_t *cr)
{
    char sub[96];
    draw_header(st, cr, "My guess", 1);
    snprintf(sub, sizeof sub, "After %d questions, I think it is...", st->game->count);
    g80_text_box(cr, G80_FONT_REGULAR, 36, 22, 40, 96, 1200, 46, G80_ALIGN_CENTER, COL_GREY, sub);
    g80_text_box(cr, G80_FONT_BOLD, 104, 44, 40, 146, 1200, st->guess_desc ? 156 : 230,
                 G80_ALIGN_CENTER, COL_CYAN, st->model->names[st->guess_oid]);
    if (st->guess_desc)
        g80_text_box(cr, G80_FONT_REGULAR, 28, 18, 60, 308, 1160, 68, G80_ALIGN_CENTER, COL_GREY,
                     st->guess_desc);
}

static void draw_won(q20_app_st *st, cairo_t *cr)
{
    char score[160];
    double y = 242;
    int i;
    draw_header(st, cr, "I win!", 0);
    g80_text_box(cr, G80_FONT_BOLD, 72, 42, 40, 86, 1200, 66, G80_ALIGN_CENTER, COL_CYAN, "Got it!");
    g80_text_box(cr, G80_FONT_BOLD, 68, 36, 40, 154, 1200, 84, G80_ALIGN_CENTER, COL_WHITE,
                 st->model->names[st->game->won]);
    if (st->guess_desc) {
        g80_text_box(cr, G80_FONT_REGULAR, 26, 16, 60, y, 1160, 56, G80_ALIGN_CENTER, COL_GREY,
                     st->guess_desc);
        y += 60;
    }
    snprintf(score, sizeof score, "In %d questions" DOT "Score: me %lld, you %lld",
             st->game->count, st->store->stats[Q20_ST_ME], st->store->stats[Q20_ST_YOU]);
    g80_text_box(cr, G80_FONT_REGULAR, 28, 18, 40, y, 1200, 42, G80_ALIGN_CENTER, COL_WHITE, score);
    y += 46;
    for (i = 0; i < st->ncontra; i++) {
        char line[320];
        snprintf(line, sizeof line, "You said %s to \"%s\" Most people say %s.",
                 answer_word(st->contra_v2[i]), st->model->qtext[st->contra_q[i]],
                 st->contra_p[i] >= 0.5 ? "Yes" : "No");
        g80_text_box(cr, G80_FONT_REGULAR, 24, 15, 40, y, 1200, 36, G80_ALIGN_CENTER, COL_GREY, line);
        y += 38;
    }
}

static void draw_pick(q20_app_st *st, cairo_t *cr)
{
    (void)st;
    g80_text_box(cr, G80_FONT_BOLD, 54, 32, 40, 16, 1000, 76, G80_ALIGN_CENTER, COL_CYAN,
                 "You stumped me! What was it?");
}

static void draw_keyboard(q20_app_st *st, cairo_t *cr)
{
    char field[104];
    g80_text_box(cr, G80_FONT_REGULAR, 30, 18, 40, 8, 1000, 40, G80_ALIGN_CENTER, COL_GREY,
                 "What were you thinking of?");
    g80_round_rect(cr, 40, KB_FIELD_Y, 1000, KB_FIELD_H, 14);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.08);
    cairo_fill(cr);
    snprintf(field, sizeof field, "%s_", st->name);
    g80_text_box(cr, G80_FONT_BOLD, 48, 24, 60, KB_FIELD_Y, 960, KB_FIELD_H, G80_ALIGN_CENTER,
                 COL_WHITE, field);
}

static void draw_thanks(q20_app_st *st, cairo_t *cr)
{
    char nbuf[32], line[96];
    g80_text_box(cr, G80_FONT_BOLD, 56, 32, 40, 100, 1200, 80, G80_ALIGN_CENTER, COL_GREY,
                 "Thanks! I will remember");
    g80_text_box(cr, G80_FONT_BOLD, 84, 38, 40, 190, 1200, 130, G80_ALIGN_CENTER, COL_CYAN,
                 st->thanks_name);
    fmt_thousands(st->model->n, nbuf, sizeof nbuf);
    snprintf(line, sizeof line, "Now I know %s things.", nbuf);
    g80_text_box(cr, G80_FONT_REGULAR, 30, 18, 40, 330, 1200, 44, G80_ALIGN_CENTER, COL_GREY, line);
}

static void draw_menu(q20_app_st *st, cairo_t *cr)
{
    const g80_side_row rows[MR_N] = {
        { "Resume", NULL, G80_SIDE_PLAIN, 0 }, { "New game", NULL, G80_SIDE_PLAIN, 0 },
        { st->quit_armed ? "Tap again to quit" : "Quit", NULL, G80_SIDE_PLAIN, 0 },
    };
    const char *const name[4] = { "Games", "Me / you", "Things I know", "Average questions" };
    char val[4][64];
    long long me = st->store->stats[Q20_ST_ME];
    double y = MR_N * G80_SIDE_ROW + 100;
    int i;
    snprintf(val[0], sizeof val[0], "%lld", (long long)st->store->stats[Q20_ST_GAMES]);
    snprintf(val[1], sizeof val[1], "%lld / %lld", me, (long long)st->store->stats[Q20_ST_YOU]);
    fmt_thousands(st->model->n, val[2], sizeof val[2]);
    snprintf(val[3], sizeof val[3], "%.1f", me > 0 ? (double)st->store->stats[Q20_ST_QSUM] / (double)me : 0.0);
    g80_side_draw(cr, &st->side, rows, 0, H);
    for (i = 0; i < 4; i++) {
        g80_text(cr, G80_FONT_REGULAR, 30, G80_SIDE_X + 36, y + i * 56, COL_GREY, name[i]);
        g80_text(cr, G80_FONT_BOLD, 30, W - 36 - g80_text_width(cr, G80_FONT_BOLD, 30, val[i]), y + i * 56, COL_WHITE, val[i]);
    }
}

static void on_draw(g80_app *a, cairo_t *cr, void *ud)
{
    q20_app_st *st = ud;
    int i;
    (void)a;
    g80_fill_background(cr, W, H);
    rebuild_layout(st);
    switch (st->screen) {
    case SCR_TITLE: draw_title(st, cr); break;
    case SCR_KIND: draw_kind(st, cr); break;
    case SCR_ASK: draw_ask(st, cr); break;
    case SCR_GUESS: draw_guess(st, cr); break;
    case SCR_WON: draw_won(st, cr); break;
    case SCR_PICK: draw_pick(st, cr); break;
    case SCR_KEYBOARD: draw_keyboard(st, cr); break;
    case SCR_THANKS: draw_thanks(st, cr); break;
    case SCR_ERROR:
        g80_text_box(cr, G80_FONT_BOLD, 56, 32, 60, 80, 1160, 80, G80_ALIGN_CENTER, COL_CYAN,
                     "20 Questions");
        g80_text_box(cr, G80_FONT_REGULAR, 32, 20, 60, 190, 1160, 180, G80_ALIGN_CENTER, COL_WHITE,
                     st->err_msg);
        break;
    default: break;
    }
    for (i = 0; i < st->nbtns; i++)
        draw_btn(cr, &st->btns[i], i == st->focus && !st->menu, i == st->pressed);
    if (st->menu) draw_menu(st, cr);
    g80_safety_draw(&st->safety, cr);
}

/* ---------------------------------------------------------------- button execution */

static void menu_set(q20_app_st *st, int on)
{
    st->menu = on;
    st->quit_armed = 0;
    st->pressed = -1;
    st->side.style = &SIDE_STYLE;
    g80_side_open(&st->side, MR_N);
    g80_redraw(st->a);
}

static void new_game_asked(q20_app_st *st)
{
    if (st->game && !st->recorded && st->game->nev > 0)
        g80_log("game abandoned");
    start_new_game(st);
}

static void menu_pick(q20_app_st *st, int row)
{
    st->side.sel = row;
    if (row == MR_QUIT && st->quit_armed) {
        g80_quit(st->a);
        return;
    }
    st->quit_armed = row == MR_QUIT;
    if (row == MR_RESUME) menu_set(st, 0);
    else if (row == MR_NEWGAME) new_game_asked(st);
    g80_redraw(st->a);
}

static void activate_btn(q20_app_st *st, const ui_btn *b)
{
    if (!b || b->disabled)
        return;
    if (b->act != ACT_QUIT)
        st->quit_armed = 0;
    switch (b->act) {
    case ACT_MENU:
        menu_set(st, 1);
        break;
    case ACT_QUIT:
        if (st->quit_armed) {
            g80_quit(st->a);
            return;
        }
        st->quit_armed = 1;
        set_default_focus(st);
        g80_redraw(st->a);
        break;
    case ACT_START:
    case ACT_AGAIN:
        start_new_game(st);
        break;
    case ACT_KIND:
        do_kind(st, b->arg);
        break;
    case ACT_ANSWER:
        do_answer(st, b->arg);
        break;
    case ACT_UNDO:
        do_undo(st);
        break;
    case ACT_GUESS_RIGHT:
        do_guess(st, 1);
        break;
    case ACT_GUESS_WRONG:
        do_guess(st, 0);
        break;
    case ACT_MORE:
        st->pick_page++;
        rebuild_layout(st);
        g80_redraw(st->a);
        break;
    case ACT_PICK:
    case ACT_CHIP:
        finish_pick(st, b->arg, "picked");
        break;
    case ACT_TYPE:
        open_keyboard(st);
        break;
    case ACT_SKIP:
        skip_learning(st);
        break;
    case ACT_KEY:
        type_char(st, b->arg);
        rebuild_layout(st);
        g80_redraw(st->a);
        break;
    case ACT_KEY_BS:
        type_bs(st);
        rebuild_layout(st);
        g80_redraw(st->a);
        break;
    case ACT_KEY_SPACE:
        type_char(st, ' ');
        rebuild_layout(st);
        g80_redraw(st->a);
        break;
    case ACT_SAVE: {
        const char *p = st->name;
        while (*p == ' ') p++;
        if (*p) {
            if (st->exact_oid >= 0)
                finish_pick(st, st->exact_oid, "picked");
            else
                teach_new(st, st->name);
        }
        break;
    }
    case ACT_CANCEL:
        st->screen = SCR_PICK;
        update_title(st);
        set_default_focus(st);
        g80_redraw(st->a);
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- focus & input */

static void move_focus_linear(q20_app_st *st, int delta)
{
    int list[MAX_BTNS], n = 0, i, pos = 0;
    rebuild_layout(st);
    for (i = 0; i < st->nbtns; i++) {
        if (st->btns[i].focusable && !st->btns[i].disabled) {
            if (i == st->focus) pos = n;
            list[n++] = i;
        }
    }
    if (n == 0) { st->focus = -1; return; }
    if (st->focus < 0) pos = delta >= 0 ? 0 : n - 1;
    else {
        pos = (pos + delta) % n;
        if (pos < 0) pos += n;
    }
    st->focus = list[pos];
    g80_redraw(st->a);
}

static void move_focus_dir(q20_app_st *st, int dx, int dy)
{
    double cx, cy, best_score = 1e18;
    int i, best = -1;
    rebuild_layout(st);
    if (st->focus < 0 || st->focus >= st->nbtns || !st->btns[st->focus].focusable) {
        move_focus_linear(st, (dx + dy) >= 0 ? 1 : -1);
        return;
    }
    cx = st->btns[st->focus].x + st->btns[st->focus].w * 0.5;
    cy = st->btns[st->focus].y + st->btns[st->focus].h * 0.5;
    for (i = 0; i < st->nbtns; i++) {
        double nx, ny, ddx, ddy, score;
        if (i == st->focus || !st->btns[i].focusable || st->btns[i].disabled) continue;
        nx = st->btns[i].x + st->btns[i].w * 0.5;
        ny = st->btns[i].y + st->btns[i].h * 0.5;
        ddx = nx - cx;
        ddy = ny - cy;
        if (dx > 0 && !(ddx > 10.0 && fabs(ddy) <= 60.0)) continue;
        if (dx < 0 && !(ddx < -10.0 && fabs(ddy) <= 60.0)) continue;
        if (dy > 0 && !(ddy > 10.0)) continue;
        if (dy < 0 && !(ddy < -10.0)) continue;
        score = dx ? (fabs(ddx) + 4.0 * fabs(ddy)) : (fabs(ddy) + 2.0 * fabs(ddx));
        if (score < best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best >= 0) {
        st->focus = best;
        g80_redraw(st->a);
    } else {
        move_focus_linear(st, (dx + dy) >= 0 ? 1 : -1);
    }
}

static void handle_back(q20_app_st *st)
{
    if (st->screen == SCR_TITLE || st->screen == SCR_ERROR) {
        g80_back_unhandled(st->a);
        return;
    }
    if (st->screen == SCR_KEYBOARD) {
        st->screen = SCR_PICK;
        update_title(st);
        set_default_focus(st);
        g80_redraw(st->a);
        return;
    }
    if (st->screen == SCR_KIND || st->screen == SCR_WON || st->screen == SCR_THANKS) {
        st->screen = SCR_TITLE;
        update_title(st);
        set_default_focus(st);
        g80_redraw(st->a);
        return;
    }
    if (st->game && st->game->nev > 0) {
        do_undo(st);
        return;
    }
    st->screen = SCR_TITLE;
    update_title(st);
    set_default_focus(st);
    g80_redraw(st->a);
}

static void on_parked(g80_app *a, int parked, void *ud)
{
    q20_app_st *st = ud;
    (void)a;
    g80_safety_on_parked(&st->safety, parked);
}

static void on_key(g80_app *a, g80_key key, g80_keystate state, int n, void *ud)
{
    q20_app_st *st = ud;
    (void)a;
    if (g80_safety_on_key(&st->safety, key, state, n))
        return;
    if (state != G80_PRESS)
        return;
    if (st->menu) {
        int d = key == G80_KEY_JOG || key == G80_KEY_TUNE ? n : key == G80_KEY_UP ? -1 : key == G80_KEY_DOWN ? 1 : 0;
        if (key == G80_KEY_BACK || key == G80_KEY_MENU || key == G80_KEY_LEFT) menu_set(st, 0);
        else if (key == G80_KEY_PUSH || key == G80_KEY_TUNE_PUSH) menu_pick(st, st->side.sel);
        else if (d) { g80_side_move(&st->side, H, d); st->quit_armed = 0; g80_redraw(st->a); }
        return;
    }
    switch (key) {
    case G80_KEY_BACK:
        handle_back(st);
        break;
    case G80_KEY_MENU:
        if (st->screen != SCR_ERROR && st->screen != SCR_TITLE) {
            menu_set(st, 1);
        }
        break;
    case G80_KEY_JOG:
    case G80_KEY_TUNE:
        move_focus_linear(st, n);
        break;
    case G80_KEY_LEFT:  move_focus_dir(st, -1, 0); break;
    case G80_KEY_RIGHT: move_focus_dir(st, 1, 0); break;
    case G80_KEY_UP:    move_focus_dir(st, 0, -1); break;
    case G80_KEY_DOWN:  move_focus_dir(st, 0, 1); break;
    case G80_KEY_PUSH:
    case G80_KEY_TUNE_PUSH:
        rebuild_layout(st);
        if (st->focus >= 0 && st->focus < st->nbtns) {
            ui_btn b = st->btns[st->focus];
            activate_btn(st, &b);
        }
        break;
    default:
        break;
    }
}

static int hit_btn(const q20_app_st *st, int x, int y)
{
    int i;
    for (i = st->nbtns - 1; i >= 0; i--) {
        const ui_btn *b = &st->btns[i];
        if (!b->disabled && x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h)
            return i;
    }
    return -1;
}

static void on_pointer(g80_app *a, g80_ptr kind, int x, int y, void *ud)
{
    q20_app_st *st = ud;
    int was = st->pressed;
    (void)a;
    if (g80_safety_on_pointer(&st->safety, kind, x, y))
        return;
    if (st->menu) {
        if (g80_side_drag(&st->side, 0, H, kind, x, y)) g80_redraw(st->a);
        return;
    }
    rebuild_layout(st);
    if (kind == G80_PTR_UP)
        st->pressed = -1;
    else
        st->pressed = hit_btn(st, x, y);
    if (st->pressed != was)
        g80_redraw(st->a);
}

static void on_tap(g80_app *a, int x, int y, void *ud)
{
    q20_app_st *st = ud;
    uint64_t now = g80_now_ms(a);
    int i;
    if (g80_safety_on_tap(&st->safety, x, y))
        return;
    if (st->debounce_ms > 0 && st->last_tap_ms > 0 && now - st->last_tap_ms < st->debounce_ms)
        return;
    if (st->menu) {
        i = g80_side_hit(&st->side, 0, H, x, y);
        st->last_tap_ms = now;
        if (i >= 0) menu_pick(st, i);
        else if (i == G80_SIDE_BESIDE) menu_set(st, 0);
        return;
    }
    rebuild_layout(st);
    i = hit_btn(st, x, y);
    if (i >= 0) {
        ui_btn b = st->btns[i];
        st->last_tap_ms = now;
        if (b.act != ACT_MENU) st->focus = i;       /* the dial goes on where it was when the menu closes */
        activate_btn(st, &b);
    }
}

static void on_fg(g80_app *a, void *ud)
{
    (void)ud;
    g80_redraw(a);
}

static void on_quit(g80_app *a, void *ud)
{
    q20_app_st *st = ud;
    (void)a;
    free(st->guess_desc);
    free(st->boost);
    q20_game_free(st->game);
    q20_store_close(st->store);
    st->guess_desc = NULL;
    st->boost = NULL;
    st->game = NULL;
    st->store = NULL;
    st->model = NULL;
}

int main(int argc, char **argv)
{
    static q20_app_st st;
    g80_callbacks cb;
    char data_path[512], save_path[512], err[256];
    const char *env;
    struct timespec ts;

    st.a = g80_init(&argc, argv, "q20");
    if (!st.a)
        return 1;
    {
        g80_safety_style sst = q20_safety_style();
        g80_safety_init(&st.safety, st.a, "q20", &sst);
    }
    st.focus = -1;
    st.pressed = -1;
    st.exact_oid = -1;
    st.guess_oid = -1;

    env = getenv("G80_Q20_DEBOUNCE_MS");
    if (env && *env)
        st.debounce_ms = (unsigned)atoi(env);
    else
        st.debounce_ms = g80_headless(st.a) ? 0u : 350u;

    env = getenv("G80_Q20_SEED");
    if (env && *env) {
        st.have_seed = 1;
        st.fixed_seed = atoll(env);
    } else {
        clock_gettime(CLOCK_REALTIME, &ts);
        g80_rng_seed(&st.rng, (int64_t)ts.tv_sec * 1000003 + ts.tv_nsec / 1000 + getpid());
    }

    if (!g80_data_path(st.a, "q20.db", data_path, sizeof data_path) ||
        !g80_save_path(st.a, "q20.db", save_path, sizeof save_path)) {
        snprintf(st.err_msg, sizeof st.err_msg, "Database path too long.");
        st.screen = SCR_ERROR;
    } else {
        err[0] = 0;
        if (q20_prepare_db(data_path, save_path, err, sizeof err) == 0) {
            st.store = q20_store_open(save_path, 1, err, sizeof err);
            if (st.store) {
                st.rw_db = 1;
            } else {
                st.store = q20_store_open(save_path, 0, err, sizeof err);
                st.rw_db = 0;
            }
        } else {
            st.store = q20_store_open(data_path, 0, err, sizeof err);
            st.rw_db = 0;
        }
        if (st.store)
            st.model = q20_store_load(st.store);
        if (!st.model) {
            snprintf(st.err_msg, sizeof st.err_msg, "Cannot load database: %s",
                     st.store && st.store->err[0] ? st.store->err : err);
            st.screen = SCR_ERROR;
        } else {
            st.screen = SCR_TITLE;
            g80_log("db %s: %d things (%d taught), %d questions, %d book rows, loaded in %.0f ms",
                    st.rw_db ? save_path : data_path, st.model->n, st.model->n - st.model->n_seed,
                    st.model->nq, st.model->nbook, st.store->load_ms);
        }
    }

    update_title(&st);
    set_default_focus(&st);

    memset(&cb, 0, sizeof cb);
    cb.on_draw = on_draw;
    cb.on_key = on_key;
    cb.on_pointer = on_pointer;
    cb.on_tap = on_tap;
    cb.on_fg = on_fg;
    cb.on_quit = on_quit;
    cb.on_parked = on_parked;
    return g80_run(st.a, &cb, &st);
}
