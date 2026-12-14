/* q20search.c — name keys and SQL name search, a port of games/q20/q20_search.py (normalize,
 * keys_of, fuzzy_keys, bigrams, index_rows, prefix_distance) and q20_store.NameSearch. */
#include "q20search.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sqlite3.h>

/* ---------------------------------------------------------------- UTF-8 */

/* Decode UTF-8 into code points (invalid bytes -> U+FFFD). Returns a malloc'd array, *n set. */
static uint32_t *u8_decode(const char *s, size_t *n)
{
    size_t len = strlen(s), i = 0, k = 0;
    uint32_t *out = malloc((len + 1) * sizeof *out);
    const unsigned char *p = (const unsigned char *)s;
    if (!out)
        return NULL;
    while (i < len) {
        uint32_t c = p[i];
        int extra = 0, j;
        uint32_t min = 0;
        if (c < 0x80) { out[k++] = c; i++; continue; }
        if ((c & 0xE0) == 0xC0) { extra = 1; c &= 0x1F; min = 0x80; }
        else if ((c & 0xF0) == 0xE0) { extra = 2; c &= 0x0F; min = 0x800; }
        else if ((c & 0xF8) == 0xF0) { extra = 3; c &= 0x07; min = 0x10000; }
        else { out[k++] = 0xFFFD; i++; continue; }
        for (j = 1; j <= extra; j++) {
            if (i + j >= len || (p[i + j] & 0xC0) != 0x80)
                break;
            c = (c << 6) | (p[i + j] & 0x3F);
        }
        if (j <= extra || c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) {
            out[k++] = 0xFFFD;
            i++;
            continue;
        }
        out[k++] = c;
        i += (size_t)extra + 1;
    }
    *n = k;
    return out;
}

static size_t u8_put(char *o, uint32_t c)
{
    if (c < 0x80) { o[0] = (char)c; return 1; }
    if (c < 0x800) { o[0] = (char)(0xC0 | (c >> 6)); o[1] = (char)(0x80 | (c & 0x3F)); return 2; }
    if (c < 0x10000) {
        o[0] = (char)(0xE0 | (c >> 12)); o[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        o[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (c >> 18)); o[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((c >> 6) & 0x3F)); o[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

static char *u8_encode(const uint32_t *c, size_t n)
{
    char *o = malloc(n * 4 + 1), *p = o;
    size_t i;
    if (!o)
        return NULL;
    for (i = 0; i < n; i++)
        p += u8_put(p, c[i]);
    *p = 0;
    return o;
}

size_t q20_utf8_len(const char *s)
{
    size_t n = 0;
    for (; *s; s++)
        if (((unsigned char)*s & 0xC0) != 0x80)
            n++;
    return n;
}

/* ---------------------------------------------------------------- normalize */

/* NFKD base letters for U+00C0..U+017F ('.' = no decomposition: keep the char). */
static const char LAT1[] =               /* C0..FF */
    "AAAAAA.CEEEEIIII.NOOOOO..UUUUY.."
    "aaaaaa.ceeeeiiii.nooooo..uuuuy.y";
static const char LATA[] =               /* 100..17F */
    "AaAaAaCcCcCcCcDd..EeEeEeEeEeGgGg"
    "GgGgHh..IiIiIiIiI..JjKk.LlLlLl.."
    "..NnNnNn...OoOoOo..RrRrRrSsSsSsSs"
    "TtTt..UuUuUuUuUuUuWwYyYZzZzZzs";

/* One code point -> its NFKD base without combining marks (0 = drop it entirely,
 * otherwise the replacement code point). Ligatures are handled by the caller. */
static uint32_t base_of(uint32_t c)
{
    if (c >= 0x300 && c <= 0x36F)
        return 0;                                    /* combining marks */
    if (c >= 0xC0 && c <= 0xFF && LAT1[c - 0xC0] != '.')
        return (unsigned char)LAT1[c - 0xC0];
    if (c >= 0x100 && c <= 0x17F && c - 0x100 < sizeof LATA - 1 && LATA[c - 0x100] != '.')
        return (unsigned char)LATA[c - 0x100];
    switch (c) {                                     /* Cyrillic with a decomposition */
    case 0x400: case 0x401: return 0x415;            /* Ѐ Ё -> Е */
    case 0x403: return 0x413;
    case 0x407: return 0x406;
    case 0x40C: return 0x41A;
    case 0x40D: case 0x419: return 0x418;            /* Ѝ Й -> И */
    case 0x40E: return 0x423;
    case 0x450: case 0x451: return 0x435;
    case 0x453: return 0x433;
    case 0x457: return 0x456;
    case 0x45C: return 0x43A;
    case 0x45D: case 0x439: return 0x438;
    case 0x45E: return 0x443;
    default: return c;
    }
}

static int is_alnum(uint32_t c)
{
    if (c < 0x80)
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    if (c < 0xC0)
        return c == 0xAA || c == 0xB5 || c == 0xBA || c == 0xB2 || c == 0xB3 || c == 0xB9 ||
               (c >= 0xBC && c <= 0xBE);
    if (c == 0xD7 || c == 0xF7)
        return 0;
    if (c <= 0x24F)
        return 1;                                    /* Latin-1 letters, Latin Extended A/B */
    if (c >= 0x370 && c <= 0x3FF)
        return c != 0x375 && c != 0x37E && c != 0x384 && c != 0x385 && c != 0x387;
    if (c >= 0x400 && c <= 0x52F)
        return !(c >= 0x482 && c <= 0x489);          /* Cyrillic letters (not signs) */
    if (c >= 0x2000 && c <= 0x2BFF)
        return 0;                                    /* punctuation, symbols, arrows */
    if (c >= 0x3000 && c <= 0x303F)
        return 0;                                    /* CJK punctuation */
    if (c == 0xFFFD || (c >= 0xFE10 && c <= 0xFE6F) || (c >= 0xFF00 && c <= 0xFF0F))
        return 0;
    return 1;                                        /* other scripts: letters */
}

static uint32_t to_lower(uint32_t c)
{
    if (c < 0x80)
        return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7)
        return c + 32;
    if (c >= 0x100 && c <= 0x137)
        return (c & 1) ? c : (c == 0x130 ? 0x69 : c + 1);
    if (c >= 0x139 && c <= 0x148)
        return (c & 1) ? c + 1 : c;
    if (c >= 0x14A && c <= 0x177)
        return (c & 1) ? c : c + 1;
    if (c == 0x178)
        return 0xFF;
    if (c >= 0x179 && c <= 0x17E)
        return (c & 1) ? c + 1 : c;
    if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2)
        return c + 32;
    if (c >= 0x400 && c <= 0x40F)
        return c + 80;
    if (c >= 0x410 && c <= 0x42F)
        return c + 32;
    if (c >= 0x460 && c <= 0x4FF && !(c >= 0x482 && c <= 0x489) && c != 0x4C0)
        return (c >= 0x4C1 && c <= 0x4CE) ? ((c & 1) ? c + 1 : c) : ((c & 1) ? c : c + 1);
    return c;
}

/* normalize(s): NFKD, combining marks dropped, lower, '&' -> ' and ', non-alnum -> space,
 * spaces collapsed, stripped. */
char *q20_normalize(const char *s)
{
    size_t n, i, k = 0;
    uint32_t *c = u8_decode(s ? s : "", &n), *o;
    char *r;
    int space = 1;                    /* at the start: drop leading spaces */
    if (!c)
        return NULL;
    o = malloc((n * 5 + 2) * sizeof *o);
    if (!o) {
        free(c);
        return NULL;
    }
#define EMIT_SPACE() do { if (!space) { o[k++] = ' '; space = 1; } } while (0)
    for (i = 0; i < n; i++) {
        uint32_t ch = c[i], b;
        const char *lig = NULL;
        if (ch == 0x132) lig = "ij";              /* NFKD ligatures */
        else if (ch == 0x133) lig = "ij";
        else if (ch == 0xFB00) lig = "ff";
        else if (ch == 0xFB01) lig = "fi";
        else if (ch == 0xFB02) lig = "fl";
        if (lig) {
            for (; *lig; lig++) { o[k++] = (uint32_t)*lig; }
            space = 0;
            continue;
        }
        b = base_of(ch);
        if (b == 0)
            continue;
        if (b == '&') {
            EMIT_SPACE();
            o[k++] = 'a'; o[k++] = 'n'; o[k++] = 'd';
            space = 0;
            EMIT_SPACE();
        } else if (is_alnum(b)) {
            o[k++] = to_lower(b);
            space = 0;
        } else {
            EMIT_SPACE();
        }
    }
#undef EMIT_SPACE
    while (k > 0 && o[k - 1] == ' ')
        k--;
    r = u8_encode(o, k);
    free(o);
    free(c);
    return r;
}

static int is_ws(uint32_t c)
{
    return c == ' ' || (c >= 9 && c <= 13) || (c >= 0x1C && c <= 0x1F) || c == 0x85 || c == 0xA0 ||
           c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}

/* u' '.join(s.split()) */
char *q20_collapse_ws(const char *s)
{
    size_t n, i, k = 0;
    uint32_t *c = u8_decode(s ? s : "", &n);
    char *r;
    int space = 1;
    if (!c)
        return NULL;
    for (i = 0; i < n; i++) {
        if (is_ws(c[i])) {
            if (!space) {
                c[k++] = ' ';
                space = 1;
            }
        } else {
            c[k++] = c[i];
            space = 0;
        }
    }
    while (k > 0 && c[k - 1] == ' ')
        k--;
    r = u8_encode(c, k);
    free(c);
    return r;
}

/* ---------------------------------------------------------------- keys */

static const char *const ARTICLES[] = {"the ", "a ", "an "};

/* strip_article(key) — returns a pointer into key. */
static const char *strip_article(const char *key)
{
    size_t i, kl = strlen(key);
    for (i = 0; i < 3; i++) {
        size_t al = strlen(ARTICLES[i]);
        if (strncmp(key, ARTICLES[i], al) == 0 && kl > al)
            return key + al;
    }
    return key;
}

static char *compact(const char *key)
{
    char *r = malloc(strlen(key) + 1), *p = r;
    if (!r)
        return NULL;
    for (; *key; key++)
        if (*key != ' ')
            *p++ = *key;
    *p = 0;
    return r;
}

static int in_list(char *const *l, int n, const char *s)
{
    int i;
    for (i = 0; i < n; i++)
        if (strcmp(l[i], s) == 0)
            return 1;
    return 0;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* bigrams(key): sorted distinct 2-code-point substrings of '^' + compact(key) + '$'. */
static int bigrams(const char *key, char ***out)
{
    char *ck = compact(key), *s, **bg;
    uint32_t *c;
    size_t n, i;
    int nb = 0;
    if (!ck)
        return -1;
    s = malloc(strlen(ck) + 3);
    if (!s) { free(ck); return -1; }
    sprintf(s, "^%s$", ck);
    free(ck);
    c = u8_decode(s, &n);
    free(s);
    if (!c)
        return -1;
    bg = calloc(n + 1, sizeof *bg);
    if (!bg) { free(c); return -1; }
    for (i = 0; i + 1 < n; i++) {
        char *b = u8_encode(c + i, 2);
        if (!b)
            break;
        if (in_list(bg, nb, b))
            free(b);
        else
            bg[nb++] = b;
    }
    free(c);
    qsort(bg, (size_t)nb, sizeof *bg, cmp_str);   /* code point order == UTF-8 byte order */
    *out = bg;
    return nb;
}

void q20_index_rows_free(q20_index_rows *r)
{
    int i, j;
    for (i = 0; i < r->nk; i++)
        free(r->nkey[i]);
    for (i = 0; i < r->nf; i++) {
        free(r->fkey[i]);
        for (j = 0; j < r->nbg[i]; j++)
            free(r->bg[i][j]);
        free(r->bg[i]);
    }
    memset(r, 0, sizeof *r);
}

/* index_rows(oid, alias) without the oid: keys_of() -> nkey rows (tier 1 full, 2 word
 * suffixes), fuzzy_keys() -> nfz rows with their bigrams. */
int q20_index_rows_make(const char *alias, q20_index_rows *r)
{
    char *key = q20_normalize(alias), *full[3], *suf[60], *fz[64], *words[64];
    int nfull = 0, nsuf = 0, nfz = 0, nw = 0, i, j;
    char *c;
    memset(r, 0, sizeof *r);
    if (!key)
        return -1;
    if (!key[0]) {
        free(key);
        return 0;
    }
    r->alen = (int)q20_utf8_len(key);
    /* keys_of */
    full[nfull++] = strdup(key);
    if (strcmp(strip_article(key), key) != 0)
        full[nfull++] = strdup(strip_article(key));
    c = compact(key);
    if (in_list(full, nfull, c)) free(c);
    else full[nfull++] = c;
    {
        char *p = key;
        words[nw++] = p;
        for (; *p && nw < 64; p++)
            if (*p == ' ')
                words[nw++] = p + 1;
    }
    for (i = 1; i < nw && nsuf < 60; i++) {
        const char *s = words[i];
        if (!in_list(full, nfull, s) && !in_list(suf, nsuf, s))
            suf[nsuf++] = strdup(s);
    }
    /* fuzzy_keys: compact of [key, strip_article(key)] + suf, deduped */
    {
        const char *src[64];
        int ns = 0;
        src[ns++] = key;
        src[ns++] = strip_article(key);
        for (i = 0; i < nsuf && ns < 64; i++)
            src[ns++] = suf[i];
        for (i = 0; i < ns && nfz < 64; i++) {
            char *cc = compact(src[i]);
            if (!cc) break;
            if (in_list(fz, nfz, cc)) free(cc);
            else fz[nfz++] = cc;
        }
    }
    for (i = 0; i < nfull; i++) { r->nkey[r->nk] = full[i]; r->ntier[r->nk++] = 1; }
    for (i = 0; i < nsuf && r->nk < 64; i++) { r->nkey[r->nk] = suf[i]; r->ntier[r->nk++] = 2; }
    for (j = i; j < nsuf; j++) free(suf[j]);
    for (i = 0; i < nfz; i++) {
        r->fkey[i] = fz[i];
        r->nbg[i] = bigrams(fz[i], &r->bg[i]);
        if (r->nbg[i] < 0) r->nbg[i] = 0;
        r->nf++;
    }
    free(key);
    return 1;
}

/* ---------------------------------------------------------------- distance */

/* _osa_rows(a, b, k): last DP row or NULL when a whole row exceeds k. row has lb+1 entries. */
static int *osa_rows(const uint32_t *a, size_t la, const uint32_t *b, size_t lb, int k)
{
    int *prev2 = NULL, *prev = malloc((lb + 1) * sizeof(int)), *cur, *t, *spare;
    size_t i, j;
    for (j = 0; j <= lb; j++)
        prev[j] = (int)j;
    cur = malloc((lb + 1) * sizeof(int));
    spare = malloc((lb + 1) * sizeof(int));
    if (!prev || !cur || !spare) { free(prev); free(cur); free(spare); return NULL; }
    for (i = 1; i <= la; i++) {
        uint32_t ca = a[i - 1];
        int mn;
        cur[0] = (int)i;
        for (j = 1; j <= lb; j++) {
            uint32_t cb = b[j - 1];
            int cost = ca == cb ? 0 : 1, v = prev[j - 1] + cost, x = prev[j] + 1;
            if (x < v) v = x;
            x = cur[j - 1] + 1;
            if (x < v) v = x;
            if (prev2 && j > 1 && ca == b[j - 2] && a[i - 2] == cb && prev2[j - 2] + 1 < v)
                v = prev2[j - 2] + 1;
            cur[j] = v;
        }
        mn = cur[0];
        for (j = 1; j <= lb; j++)
            if (cur[j] < mn) mn = cur[j];
        if (mn > k) {
            free(prev); free(cur); free(spare);
            return NULL;
        }
        /* prev2, prev = prev, cur */
        t = prev2 ? prev2 : spare;
        prev2 = prev;
        prev = cur;
        cur = t;
    }
    free(cur);
    if (prev2 != prev) free(prev2);
    return prev;
}

int q20_prefix_distance(const char *qs, const char *ss, int k)
{
    size_t lq, ls, lo, j;
    uint32_t *q = u8_decode(qs, &lq), *s = u8_decode(ss, &ls);
    int *row, d = k + 1;
    if (!q || !s) goto out;
    if (ls > lq + (size_t)k) ls = lq + (size_t)k;
    if ((long)ls < (long)lq - k) goto out;
    row = osa_rows(q, lq, s, ls, k);
    if (!row) goto out;
    lo = lq > (size_t)k ? lq - (size_t)k : 0;
    d = row[lo];
    for (j = lo; j <= ls; j++)
        if (row[j] < d) d = row[j];
    free(row);
    if (d > k) d = k + 1;
out:
    free(q);
    free(s);
    return d;
}

/* ---------------------------------------------------------------- NameSearch (SQL) */
#define PREFIX_MAX 300
#define BOOST_TOP 48
#define FUZZY_SQL_MAX 150

typedef struct hit { int oid, tier, dist, alen; } hit;
typedef struct hits { hit *h; int n, cap; } hits;

static hit *hits_find(hits *b, int oid)
{
    int i;
    for (i = 0; i < b->n; i++)
        if (b->h[i].oid == oid)
            return &b->h[i];
    return NULL;
}

static int tlt(int t1, int d1, int a1, int t2, int d2, int a2)   /* tuple < */
{
    if (t1 != t2) return t1 < t2;
    if (d1 != d2) return d1 < d2;
    return a1 < a2;
}

/* best[oid] = t if absent or t < current (exact = 1: always set, like best[o] = (0, 0, ...)) */
static void hits_put(hits *b, int oid, int tier, int dist, int alen, int force)
{
    hit *h = hits_find(b, oid);
    if (h) {
        if (force || tlt(tier, dist, alen, h->tier, h->dist, h->alen)) {
            h->tier = tier; h->dist = dist; h->alen = alen;
        }
        return;
    }
    if (b->n >= b->cap) {
        int nc = b->cap ? b->cap * 2 : 64;
        hit *nh = realloc(b->h, (size_t)nc * sizeof *nh);
        if (!nh) return;
        b->h = nh;
        b->cap = nc;
    }
    b->h[b->n].oid = oid; b->h[b->n].tier = tier; b->h[b->n].dist = dist; b->h[b->n].alen = alen;
    b->n++;
}

static char *const *g_disp;
static int g_ndisp;
static const double *g_boost;
static char *lower_name(int oid)
{
    /* NameSearch._name: display[oid].lower() — ASCII / Latin lower via normalize's table */
    const char *s = (oid >= 0 && oid < g_ndisp && g_disp[oid]) ? g_disp[oid] : "";
    size_t n, i;
    uint32_t *c = u8_decode(s, &n);
    char *r;
    if (!c) return NULL;
    for (i = 0; i < n; i++)
        c[i] = to_lower(c[i]);
    r = u8_encode(c, n);
    free(c);
    return r;
}

typedef struct rk { hit h; double boost; char *name; } rk;
static int cmp_rank(const void *a, const void *b)
{
    const rk *x = a, *y = b;
    int c;
    if (x->h.tier != y->h.tier) return x->h.tier < y->h.tier ? -1 : 1;
    if (-x->boost != -y->boost) return -x->boost < -y->boost ? -1 : 1;
    if (x->h.dist != y->h.dist) return x->h.dist < y->h.dist ? -1 : 1;
    if (x->h.alen != y->h.alen) return x->h.alen < y->h.alen ? -1 : 1;
    c = strcmp(x->name ? x->name : "", y->name ? y->name : "");
    if (c) return c;
    return (x->h.oid > y->h.oid) - (x->h.oid < y->h.oid);
}

static int starts_with(const char *s, const char *p)
{
    return strncmp(s, p, strlen(p)) == 0;
}

static void fuzzy_into(sqlite3 *db, const char *cq, hits *best)
{
    char **bq = NULL, sql[4096];
    int nb, k = q20_utf8_len(cq) <= 5 ? 1 : 2, need, i, nf = 0, fids[FUZZY_SQL_MAX];
    sqlite3_stmt *st;
    size_t off;
    nb = bigrams(cq, &bq);
    if (nb <= 0) { free(bq); return; }
    need = nb - 2 * k;
    if (need < 1) need = 1;
    off = (size_t)snprintf(sql, sizeof sql, "SELECT fid FROM nbig WHERE bg IN (");
    for (i = 0; i < nb && off < sizeof sql - 64; i++)
        off += (size_t)snprintf(sql + off, sizeof sql - off, i ? ",?" : "?");
    snprintf(sql + off, sizeof sql - off, ") GROUP BY fid HAVING COUNT(*) >= ? ORDER BY COUNT(*) DESC LIMIT ?");
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        for (i = 0; i < nb; i++)
            sqlite3_bind_text(st, i + 1, bq[i], -1, SQLITE_STATIC);
        sqlite3_bind_int(st, nb + 1, need);
        sqlite3_bind_int(st, nb + 2, FUZZY_SQL_MAX);
        while (sqlite3_step(st) == SQLITE_ROW && nf < FUZZY_SQL_MAX)
            fids[nf++] = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    for (i = 0; i < nb; i++) free(bq[i]);
    free(bq);
    if (!nf) return;
    off = (size_t)snprintf(sql, sizeof sql, "SELECT oid, ckey, alen FROM nfz WHERE fid IN (");
    for (i = 0; i < nf; i++)
        off += (size_t)snprintf(sql + off, sizeof sql - off, i ? ",?" : "?");
    snprintf(sql + off, sizeof sql - off, ")");
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return;
    for (i = 0; i < nf; i++)
        sqlite3_bind_int(st, i + 1, fids[i]);
    while (sqlite3_step(st) == SQLITE_ROW) {
        int oid = sqlite3_column_int(st, 0), alen = sqlite3_column_int(st, 2), d;
        const char *key = (const char *)sqlite3_column_text(st, 1);
        hit *h = hits_find(best, oid);
        if (!key || (h && h->tier < 3))
            continue;
        d = q20_prefix_distance(cq, key, k);
        if (d <= k)
            hits_put(best, oid, 3, d, alen, 0);
    }
    sqlite3_finalize(st);
}

int q20_name_search(sqlite3 *db, const char *query, int limit, char *const *display, int n,
                    const double *boost, int *out)
{
    char *q = q20_normalize(query), *cq = NULL, hi[512];
    const char *forms[2];
    int nforms, i, f, res = 0;
    hits best = {0};
    sqlite3_stmt *st;
    rk *r = NULL;
    if (!q || !q[0] || limit <= 0)
        goto out;
    cq = compact(q);
    if (!cq)
        goto out;
    if (sqlite3_prepare_v2(db, "SELECT DISTINCT oid FROM nkey WHERE tier = 1 AND key IN (?, ?, ?)", -1, &st,
                           NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, q, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, strip_article(q), -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, cq, -1, SQLITE_STATIC);
        while (sqlite3_step(st) == SQLITE_ROW)
            hits_put(&best, sqlite3_column_int(st, 0), 0, 0, (int)q20_utf8_len(q), 1);
        sqlite3_finalize(st);
    }
    forms[0] = q;
    forms[1] = cq;
    nforms = strcmp(cq, q) != 0 ? 2 : 1;
    for (f = 0; f < nforms; f++) {
        if (snprintf(hi, sizeof hi, "%s\xef\xbf\xbf", forms[f]) >= (int)sizeof hi)
            continue;
        if (sqlite3_prepare_v2(db, "SELECT key, tier, alen, oid FROM nkey WHERE key >= ? AND key < ? "
                               "ORDER BY tier, alen LIMIT ?", -1, &st, NULL) != SQLITE_OK)
            continue;
        sqlite3_bind_text(st, 1, forms[f], -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, hi, -1, SQLITE_STATIC);
        sqlite3_bind_int(st, 3, PREFIX_MAX);
        while (sqlite3_step(st) == SQLITE_ROW)
            hits_put(&best, sqlite3_column_int(st, 3), sqlite3_column_int(st, 1), 0, sqlite3_column_int(st, 2), 0);
        sqlite3_finalize(st);
    }
    if (boost && n > 0) {
        /* the BOOST_TOP leaders' keys are checked directly (nlargest: ties keep the lower oid) */
        int top[BOOST_TOP], nt = 0, j;
        char sql[1024];
        size_t off;
        for (i = 0; i < n; i++) {
            if (nt == BOOST_TOP && !(boost[i] > boost[top[nt - 1]]))
                continue;
            if (nt == BOOST_TOP) nt--;
            for (j = nt; j > 0 && boost[top[j - 1]] < boost[i]; j--)
                top[j] = top[j - 1];
            top[j] = i;
            nt++;
        }
        off = (size_t)snprintf(sql, sizeof sql, "SELECT key, tier, alen, oid FROM nkey WHERE oid IN (");
        for (i = 0; i < nt; i++)
            off += (size_t)snprintf(sql + off, sizeof sql - off, i ? ",%d" : "%d", top[i]);
        snprintf(sql + off, sizeof sql - off, ")");
        if (nt && sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                const char *key = (const char *)sqlite3_column_text(st, 0);
                for (f = 0; key && f < nforms; f++)
                    if (starts_with(key, forms[f])) {
                        hits_put(&best, sqlite3_column_int(st, 3), sqlite3_column_int(st, 1), 0,
                                 sqlite3_column_int(st, 2), 0);
                        break;
                    }
            }
            sqlite3_finalize(st);
        }
    }
    if (q20_utf8_len(q) >= 3 && best.n < limit)
        fuzzy_into(db, cq, &best);
    r = calloc((size_t)best.n + 1, sizeof *r);
    if (!r)
        goto out;
    g_disp = display;
    g_ndisp = n;
    g_boost = boost;
    for (i = 0; i < best.n; i++) {
        int o = best.h[i].oid;
        r[i].h = best.h[i];
        r[i].boost = (boost && o >= 0 && o < n) ? boost[o] : 0.0;
        r[i].name = lower_name(o);
    }
    qsort(r, (size_t)best.n, sizeof *r, cmp_rank);
    for (i = 0; i < best.n && res < limit; i++)
        out[res++] = r[i].h.oid;
    for (i = 0; i < best.n; i++)
        free(r[i].name);
out:
    free(r);
    free(best.h);
    free(q);
    free(cq);
    return res;
}

int q20_name_exact(sqlite3 *db, const char *query)
{
    char *k = q20_normalize(query), *c;
    sqlite3_stmt *st;
    int r = -1;
    if (!k || !k[0]) { free(k); return -1; }
    c = compact(k);
    if (c && sqlite3_prepare_v2(db, "SELECT MIN(oid) FROM nkey WHERE tier = 1 AND key IN (?, ?, ?)", -1, &st,
                                NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, k, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, strip_article(k), -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, c, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL)
            r = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    free(k);
    free(c);
    return r;
}
