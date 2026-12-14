/* q20cli.c — command-line driver for the C 20 Questions engine (spec 40 §1.2).
 *
 * Line protocol on stdin/stdout:
 *   open <db>              load model from <db> (read-only)
 *   summode <0|1>          0 = CPython <= 3.11 plain sum, 1 = CPython >= 3.12 Neumaier sum
 *   new <seed>             start a new game (use_kind=1, use_book=1)
 *   ev k <kind|-1>         kind answer (0..6 or -1 = Not sure)
 *   ev a <qid> <v2>        answer (-2..2)
 *   ev g <oid> <0|1>       guess result
 *   undo                   undo last event
 *   next                   prints: kind | ask <qid> | guess <oid> | won <oid> | giveup
 *   top <n>                prints n lines "<oid> <prob>" (%.17g), ended by "."
 *   contra <oid>           prints up to 4 lines "<qid> <v2> <p>" (%.17g), ended by "."
 *   bench <db> <games>     timing benchmark (next_action median / p95 / max in ms)
 *   quit                   exit 0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "q20core.h"
#include "q20store.h"

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static int cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int run_bench(const char *db_path, int games)
{
    char err[200];
    double t0 = now_ms(), t_open;
    q20_store *s = q20_store_open(db_path, 0, err, sizeof err);
    q20_model *m;
    double *times;
    int nt = 0, cap = games * 60 + 64, g_i;
    if (!s) {
        fprintf(stderr, "open %s: %s\n", db_path, err);
        return 1;
    }
    m = q20_store_load(s);
    t_open = now_ms() - t0;
    if (!m) {
        fprintf(stderr, "load %s: %s\n", db_path, s->err);
        q20_store_close(s);
        return 1;
    }
    times = malloc((size_t)cap * sizeof *times);
    if (!times) {
        q20_store_close(s);
        return 1;
    }
    for (g_i = 0; g_i < games; g_i++) {
        int target = (g_i * 97) % m->n;
        q20_game *g = q20_game_new(m, 1000 + g_i, s->recent, s->nrecent, 1, 1);
        int step;
        if (!g) break;
        for (step = 0; step < 100; step++) {
            double a = now_ms(), dt;
            q20_action act = q20_next_action(g);
            dt = now_ms() - a;
            if (nt < cap) times[nt++] = dt;
            if (act.act == Q20_ACT_KIND) {
                q20_answer_kind(g, m->kind[target]);
            } else if (act.act == Q20_ACT_ASK) {
                uint8_t b = q20_cell(m, target, act.arg);
                int v2 = b >= 175 ? Q20_YES : b >= 138 ? Q20_PROBABLY : b > 112 ? Q20_UNSURE
                       : b > 75 ? Q20_PROBABLY_NOT : Q20_NO;
                q20_answer(g, act.arg, v2);
            } else if (act.act == Q20_ACT_GUESS) {
                q20_guess_result(g, act.arg, act.arg == target);
            } else {
                break;
            }
        }
        q20_game_free(g);
    }
    qsort(times, (size_t)nt, sizeof *times, cmp_dbl);
    printf("open+load=%.1f ms games=%d calls=%d med=%.3f ms p95=%.3f ms max=%.3f ms\n",
           t_open, games, nt,
           nt ? times[nt / 2] : 0.0,
           nt ? times[(int)((nt - 1) * 0.95)] : 0.0,
           nt ? times[nt - 1] : 0.0);
    free(times);
    q20_store_close(s);
    return 0;
}

int main(int argc, char **argv)
{
    char line[4096];
    q20_store *s = NULL;
    q20_model *m = NULL;
    q20_game *g = NULL;

    if (argc >= 3 && strcmp(argv[1], "bench") == 0)
        return run_bench(argv[2], argc >= 4 ? atoi(argv[3]) : 50);

    while (fgets(line, sizeof line, stdin)) {
        size_t n = strlen(line);
        char *save = NULL, *cmd;
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = 0;
        cmd = strtok_r(line, " \t", &save);
        if (!cmd)
            continue;
        if (strcmp(cmd, "quit") == 0) {
            break;
        } else if (strcmp(cmd, "summode") == 0) {
            char *v = strtok_r(NULL, " \t", &save);
            q20_sum_mode = v && atoi(v) ? 1 : 0;
            printf("ok\n");
        } else if (strcmp(cmd, "open") == 0) {
            char *path = strtok_r(NULL, "", &save);
            char err[200];
            while (path && (*path == ' ' || *path == '\t')) path++;
            q20_game_free(g); g = NULL;
            q20_store_close(s); s = NULL; m = NULL;
            s = q20_store_open(path ? path : "", 0, err, sizeof err);
            if (!s || !(m = q20_store_load(s))) {
                printf("err %s\n", s ? s->err : err);
                q20_store_close(s); s = NULL; m = NULL;
            } else {
                printf("ok %d %d\n", m->n, m->nq);
            }
        } else if (strcmp(cmd, "new") == 0) {
            char *sv = strtok_r(NULL, " \t", &save);
            if (!m || !sv) {
                printf("err no model\n");
            } else {
                q20_game_free(g);
                g = q20_game_new(m, atoll(sv), NULL, 0, 1, 1);
                printf("%s\n", g ? "ok" : "err oom");
            }
        } else if (strcmp(cmd, "ev") == 0) {
            char *kind = strtok_r(NULL, " \t", &save);
            char *a = strtok_r(NULL, " \t", &save);
            char *b = strtok_r(NULL, " \t", &save);
            int rc = -1;
            if (g && kind && a) {
                if (kind[0] == 'k') rc = q20_answer_kind(g, atoi(a));
                else if (kind[0] == 'a' && b) rc = q20_answer(g, atoi(a), atoi(b));
                else if (kind[0] == 'g' && b) rc = q20_guess_result(g, atoi(a), atoi(b));
            }
            printf("%s\n", rc == 0 ? "ok" : "err bad ev");
        } else if (strcmp(cmd, "undo") == 0) {
            printf("ok %d\n", g ? q20_undo(g) : 0);
        } else if (strcmp(cmd, "next") == 0) {
            if (!g) {
                printf("err no game\n");
            } else {
                q20_action act = q20_next_action(g);
                if (act.act == Q20_ACT_KIND) printf("kind\n");
                else if (act.act == Q20_ACT_ASK) printf("ask %d\n", act.arg);
                else if (act.act == Q20_ACT_GUESS) printf("guess %d\n", act.arg);
                else if (act.act == Q20_ACT_WON) printf("won %d\n", act.arg);
                else printf("giveup\n");
            }
        } else if (strcmp(cmd, "top") == 0) {
            char *sn = strtok_r(NULL, " \t", &save);
            int k = sn ? atoi(sn) : 5;
            if (g && k > 0 && k <= 256) {
                int oids[256], got, i;
                double probs[256];
                got = q20_ranking(g, k, oids, probs);
                for (i = 0; i < got; i++)
                    printf("%d %.17g\n", oids[i], probs[i]);
            }
            printf(".\n");
        } else if (strcmp(cmd, "contra") == 0) {
            char *so = strtok_r(NULL, " \t", &save);
            if (g && so) {
                int cq[8], cv[8], got, i;
                double cp[8];
                got = q20_contradictions(g, atoi(so), 8, cq, cv, cp);
                for (i = 0; i < got; i++)
                    printf("%d %d %.17g\n", cq[i], cv[i], cp[i]);
            }
            printf(".\n");
        } else {
            printf("err unknown\n");
        }
        fflush(stdout);
    }

    q20_game_free(g);
    q20_store_close(s);
    return 0;
}
