/* q20search.h — name keys and the SQL name search (port of games/q20/q20_search.py normalize /
 * keys_of / fuzzy_keys / bigrams / index_rows / prefix_distance and q20_store.NameSearch).
 *
 * normalize() in C: UTF-8 in, UTF-8 out. Exact for ASCII (all the on-screen keyboard can type);
 * Latin-1 / Latin Extended-A accents are stripped and Latin, Greek and Cyrillic letters are
 * lowercased like Python's NFKD + combining + lower(); other scripts pass through unchanged
 * as letters. test.sh checks it against the names.norm column of the real database. */
#ifndef Q20SEARCH_H
#define Q20SEARCH_H

#include <stddef.h>

typedef struct sqlite3 sqlite3;

char *q20_normalize(const char *utf8);          /* malloc'd; NULL on OOM */
char *q20_collapse_ws(const char *utf8);        /* ' '.join(s.split()), malloc'd */
size_t q20_utf8_len(const char *s);             /* code points */

typedef struct q20_index_rows {
    int alen;                   /* len(key) in code points */
    int nk;                     /* nkey rows */
    char *nkey[64];
    int ntier[64];
    int nf;                     /* nfz rows */
    char *fkey[64];
    int nbg[64];
    char **bg[64];              /* sorted bigrams of each fuzzy key */
} q20_index_rows;
/* index_rows(alias): 1 filled, 0 nothing to index (no letters/digits), -1 OOM. */
int  q20_index_rows_make(const char *alias, q20_index_rows *r);
void q20_index_rows_free(q20_index_rows *r);

/* prefix_distance(q, s, k) on code points (OSA distance, bounded). */
int q20_prefix_distance(const char *q, const char *s, int k);

/* NameSearch.search(query, limit, boost): up to limit oids into out (returns the count).
 * display: display names by oid (n entries); boost: weights by oid (n entries) or NULL. */
int q20_name_search(sqlite3 *db, const char *query, int limit, char *const *display, int n,
                    const double *boost, int *out);
/* NameSearch.exact(query): oid or -1. */
int q20_name_exact(sqlite3 *db, const char *query);

#endif
