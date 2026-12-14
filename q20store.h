/* q20store.h — SQLite side of the C 20 Questions (port of the parts of games/q20/q20_store.py the
 * game uses): open with the card PRAGMAs (DESIGN 1.2), load_model, book, stats / recent / last
 * game, descriptions, record_game (one transaction per game) and teach. SQLite 3.7.13 rules: no
 * UPSERT, no CTE; journal_mode=DELETE, synchronous=FULL. */
#ifndef Q20STORE_H
#define Q20STORE_H

#include "q20core.h"

typedef struct sqlite3 sqlite3;

enum { Q20_ST_GAMES, Q20_ST_ME, Q20_ST_YOU, Q20_ST_QSUM, Q20_NSTATS };
#define Q20_GAMES_KEEP 500

typedef struct q20_store {
    sqlite3 *db;
    int rw;
    q20_model *m;               /* after q20_store_load */
    long long stats[Q20_NSTATS];
    int recent[Q20_RECENT_N], nrecent;   /* newest first */
    int last_loaded, has_last, last_oid, last_nq;
    double load_ms;
    long long fixed_time;       /* > 0: games.t uses this instead of time() (tests) */
    char err[200];
} q20_store;

/* Open path (must exist; never created). rw 0 = read only. Sets the PRAGMAs, reads stats and
 * recent. NULL on error (message in errbuf). */
q20_store *q20_store_open(const char *path, int rw, char *errbuf, size_t errlen);
void q20_store_close(q20_store *s);
/* load_model(): the Model with learn rows applied and the book attached. NULL on error
 * (s->err). The store owns the model (freed by q20_store_close). */
q20_model *q20_store_load(q20_store *s);
/* PRAGMA quick_check == ok and schema_version == 2 (opens its own connection). */
int q20_db_ok(const char *path);
/* meta value into buf; -1 if missing. */
int q20_store_meta(q20_store *s, const char *key, char *buf, size_t len);
/* Description of oid (malloc'd, caller frees) or NULL. */
char *q20_store_describe(q20_store *s, int oid);
/* last_game(): 1 and (oid, nq) of the latest won/picked/taught game, 0 if none. */
int q20_store_last_game(q20_store *s, int *oid, int *nq);
/* record_game(game, oid (-1 = None), outcome "won"|"picked"|"taught"|"skipped"): ONE
 * transaction; on any error rollback and restore the RAM model / stats. 0 ok, -1 error. */
int q20_store_record_game(q20_store *s, q20_game *g, int oid, const char *outcome);
/* teach(game, name, kind (-1: infer)): add the thing and record the game as 'taught' in one
 * transaction. Returns the new oid, -1 on error (model unchanged). Name keys for the SQL name
 * search are written when the tables exist. */
int q20_store_teach(q20_store *s, q20_game *g, const char *name, int kind);
/* copy src to dst atomically (dst.tmp, fsync, rename, fsync dir). 0 ok. */
int q20_copy_atomic(const char *src, const char *dst);
/* App start (spec 40 §2): make save_path usable from data_path (copy on first start, a bad
 * file renamed .bad and recopied). 0 ok, -1 error. */
int q20_prepare_db(const char *data_path, const char *save_path, char *errbuf, size_t errlen);

/* Test hook: called between the writes and COMMIT; nonzero = simulate a crash. */
extern int (*q20_store_before_commit)(void);

#endif
