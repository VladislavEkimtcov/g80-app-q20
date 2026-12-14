# 20 Questions v2: the mind-reader (design and implementation spec)

> **Status: 2026-11-24, spec.** Replaces the v1 engine (rouge8/20questions port:
> 189 characters, 121 questions, text KB). v1 lost on *Aladdin*: it only knew
> characters, and had never heard of him.
>
> Goal: the player thinks of **anything** (a person, a character, an animal, a food, a
> thing, a place, or something else), and the head unit finds it in about 15–20 taps,
> knowing **several thousand** things. All of this has to run on a 2011-era Atom with
> ~100 MB of free RAM and Python 2.6.

Every function in the code has a docstring contract. This file holds what the
docstrings share: data formats, the maths, constants, budgets and tests.

---

## 1. Platform limits (measured)

| | Head unit | Source |
|---|---|---|
| CPU | Intel Atom (N270/E6xx class, i686, 1.6 GHz, 1 core + HT) | `docs/probe_runs/*/01_system.txt`, docs/19 |
| RAM | 1 GB total, **~25–130 MB free** with the HMI running | same probe runs |
| Python | **2.6.4** + PyGTK + pycairo | rootfs `usr/lib/python2.6` |
| SQLite | **3.7.13** (`_sqlite3.so`, FTS3/FTS4, RTREE compiled in) | rootfs `usr/lib/libsqlite3.so.0.8.6` |
| Card | FAT32 SD at `/navi` (cp949), mounted read-only; the launcher remounts it rw | AppUpgrade, probe |

Expect pure Python to run **15–20× slower than on the M1 Pro dev Mac**. Every
host-side time budget below is a twentieth of what a passenger will put up with.
**Correction (2026-11-25, measured):** the emulated head unit (QEMU TCG, real Python
2.6.4 + SQLite 3.7.13) runs this code about **75× slower** than the M1 host, not 15–20×.
The car's Atom is probably faster than TCG, but until it is measured, §8 budgets the
emulator column and keeps Python-level loops out of every per-move path.

### 1.1 Python 2.6 rules (all of `games/q20/*.py`)

The code must run unchanged on **2.6, 2.7 and 3.x**. Forbidden (2.7+ only):
dict/set comprehensions, set literals `{1, 2}`, `'{}'.format` (auto-numbered
fields: write `'{0}'`), `with a, b:`, `collections.Counter/OrderedDict`, `argparse`,
`memoryview`, `str.format` thousands separators (`'{0:,}'`), `int.bit_length`,
`unittest` assertion helpers newer than 2.6. Allowed: `bytearray`, `with`,
`except E as e`, `from __future__ import division, print_function`, `json`, `heapq`,
`bisect`, `itertools` (no `accumulate`/`compress`), `math.fsum`, `sqlite3`.
`tests/test_q20_py26.py` checks this with the AST.

Bytes: a `bytearray` indexes to `int` on both 2 and 3. Read a BLOB with
`bytearray(row[0])` (py2 returns `buffer`, py3 `bytes`) and write it with
`sqlite3.Binary(bytes(ba))`. **On 2.6 go through `str` first** (`q20_store._ba`):
`bytearray(buffer)` copies byte by byte there (measured 1.3 s for the 3,879 `orow` blobs
on the emulator, 50 ms via `bytearray(str(buffer))`). Python 2.6's `sqlite3` also
commits an open transaction before any DDL statement (even with
`isolation_level=None`), so never put `CREATE` inside `BEGIN … COMMIT`; and on py2 a bare
`raise` after an inline `try/except` in the handler re-raises the inner exception, so
rollbacks go through a helper function (`q20_store._rollback`). All text is unicode inside the program (`_u()`).

### 1.2 SQLite 3.7.13 rules

None of these exist in 3.7.13: `WITHOUT ROWID`, CTEs (`WITH`), UPSERT
(`ON CONFLICT DO`), window functions, `instr()`, `printf()`, JSON1, partial indexes.
Use `INSERT OR IGNORE` + `UPDATE`, `INSERT OR REPLACE`. Use `journal_mode=DELETE`:
WAL needs shared memory, which FAT can't give it. `synchronous=FULL`,
`temp_store=MEMORY`.

---

## 2. Architecture

```
games/q20/seed/*.q20  ──build_db.py──►  q20_base.db  (pristine, replaced by each install)
      (text, human-written)                  │ first run / upgrade: copy + migrate learning
                                             ▼
                                         q20.db  (on the card: base + everything learned)
                                             │ Store.load_model()  (blobs → bytearrays)
                                             ▼
   q20.py (GTK UI) ◄──► Game (q20_engine) ◄──► Model (in RAM: p-matrix both ways,
                         │                          priors, question stats)
                         ├─► NameIndex (q20_search): autocomplete + typo tolerant
                         └─► Store: descriptions (LRU), stats/recent (cached),
                                    record_game() = one transaction per game
```

| File | Role |
|---|---|
| `games/q20/q20_engine.py` | `Model` (in-RAM knowledge) and `Game` (one round: posterior, question choice, guessing, undo, learning maths). No I/O. |
| `games/q20/q20_store.py` | `Store`: SQLite on the card. Open/repair/upgrade, load the model, descriptions, stats, recent games, record a game, teach a new thing, import the v1 KB. |
| `games/q20/q20_search.py` | `normalize()`, `NameIndex`: prefix + word-prefix + typo-tolerant name search. |
| `games/q20/q20.py` | GTK/Cairo UI (v1 controls kept, plus the kind screen, descriptions, keyboard suggestions). |
| `tools/q20card/build_db.py` | Seed compiler: `seed/*.q20` → `q20_base.db`, plus a validation report (errors, twins, weak entries). |
| `tools/q20card/q20_sim.py` | Simulated players: win rate, question count, per-move timing. Used by the tests and for tuning. |
| `tests/test_q20_engine.py` | Engine, store, search and build tests (py2.7 + py3). |
| `tests/test_q20_py26.py` | AST check against the Python 2.6 rules (§1.1). |

**Memory budget** (3,500 things × 340 questions): p-matrix in columns 1.2 MB + in rows
1.2 MB + names/kinds/priors ~0.5 MB + name index ~1 MB (built lazily) + one game
~0.1 MB. **Target: under 12 MB RSS for the whole process above the GTK baseline.**
Descriptions stay on the card (LRU of 64 in RAM).

---

## 3. Knowledge model

### 3.1 Kinds

Every thing has exactly one **kind**. It is the first answer the player gives (the
classic "animal, vegetable, mineral or other", widened):

| idx | letter | Button | Root question (soft kind evidence, §4.3) |
|---|---|---|---|
| 0 | `P` | Person (a real one) | `person` |
| 1 | `C` | Character | `fictional` |
| 2 | `A` | Animal | `animal` |
| 3 | `F` | Food or plant | max(`edible`, `plant`) |
| 4 | `T` | Thing | `manmade` |
| 5 | `L` | Place | `place` |
| 6 | `O` | Something else | none |

### 3.2 The p-matrix

For thing `o` and question `q`, `p[o][q]` is the probability that a typical player
answers **yes**. It is stored as one byte `b = round(250 * p)` (0..250) and read back
as `p = b / 250.0`. `p` is kept twice in RAM:

- `cols[q]`: `bytearray(n_objects)`, used by the posterior update (one column for each answer);
- `rows[o]`: `bytearray(n_questions)`, used by question choice (`zip(*rows_of_candidates)`
  transposes the candidates in C).

`Model.set_cell(o, q, b)` keeps both copies in step. Nothing else writes them.

### 3.3 Priors over things

`prior_w[o] = pop[o] + PLAY_W * played[o]`, multiplied by `RECENT_BOOST` when `o` is
one of the last `RECENT_N` things played. `pop` comes from the seed (`1`, `*` = 3,
`**` = 9). A taught thing gets `pop = TAUGHT_POP`. Players think of famous things far more
often: the prior is what makes "Michael Jackson" beat "Ron Dellums" with the same answers.

### 3.4 Learning (Beta counts)

Each answer is a "yes share" `t`: Yes 1, Probably 0.75, Don't know 0.5, Probably not 0.25,
No 0. When a game ends with a known thing `o`, each answered `(q, t)` with `t != 0.5` adds
**quarter-votes** `dy = round(4t)`, `dn = 4 - dy` (×`NEW_SCALE` for a just-taught thing)
to `learn[o][q] = (yes, no)`. The cell then becomes

```
p = (S * p0 + yes/4) / (S + (yes + no)/4)        S = S_SEED (seed thing) or S_TAUGHT
```

Here `p0` is the cell's base value (base DB blob, or the taught thing's prior row).
`Model.learned[(o, q)] = [yes, no, b0]` keeps the counts and the base byte, so a cell can
be recomputed without the base DB. Three contradicting players move a seeded 0.95 fact to
about 0.5; ten move it to about 0.2. A single bad answer never flips a fact.

Every game end (won, picked, taught, or skipped) also adds to the question stats
`asked[q] += 1` and `unsure[q] += 1` for each Don't know. These feed the obscurity
penalty (§4.5).

---

## 4. Engine maths (`q20_engine.Game`)

### 4.1 Events and replay

A game is a list of events. Undo pops the last one and replays from the start (same
as v1, already proven):

- `('k', kind_idx_or_None)`: kind screen (None = Not sure);
- `('a', qid, value)`: value in `ANSWERS = (1.0, 0.5, 0.0, -0.5, -1.0)` (t = (v+1)/2);
- `('g', oid, correct)`: guess result.

All randomness comes from `random.Random(self.seed * 1000003 + len(self.events))`, so a
replayed state always picks the same next question (undo test).

### 4.2 Posterior

`lp[o]` = log prior + Σ log-likelihoods (a plain Python list of floats). An answer with
yes share `t` on question `q`:

```
L(t | p) = t * p + (1 - t) * (1 - p)        p clipped to [EPS, 1 - EPS]
lp[o] += LT[t][cols[q][o]]                   LT = 5 tables of 251 precomputed logs
```

Don't know has `t = 0.5`, so `L = 0.5` everywhere and nothing changes. A wrongly guessed
thing gets `lp = -1e9`. One update is
`lp = [a + b for a, b in zip(lp, map(tab.__getitem__, col))]` (a list on py2 and py3).

### 4.3 Kind evidence

`('k', k)` multiplies the likelihood of thing `o` by

```
max(KIND_FLOOR, KIND_HIT if kind[o] == k else 0, KIND_SOFT * p[o][root(k)])
```

So Mickey Mouse (kind C, `animal` ≈ 0.9) survives a player who says "Animal". The
root for F is the larger of `edible` and `plant`. O has no root (its soft term is 0).

### 4.4 Candidates

Each turn: `w[o] = exp(lp[o] - max)`, `W = Σw`.
- The **top set** is the best objects (`heapq.nlargest`) up to `K_MAX`, cut as soon as
  they hold `MASS` of `W`, but never fewer than `K_MIN` (or all objects alive).
- If the top `K_MAX` hold less than `MASS`, add `K_SAMPLE` objects drawn from the rest
  in proportion to `w` (game rng; cumulative sums + `bisect`). Each one stands for
  `(W - W_top) / K_SAMPLE` of mass. Early in the game, when 800 people are about
  equally likely, this keeps the question choice honest without scanning 800 rows.

### 4.5 Question choice: mutual information

For the candidate rows `R` (normalised weights `ws`) and each question `q` not yet asked:

```
py  = Σ ws * PT[b]             PT[b] = clip(b/250)
hc  = Σ ws * HB[b]             HB[b] = binary entropy of PT[b], in bits
MI  = H2(py) - hc              = I(answer; thing): the exact expected information gain
score = MI * (1 - unsure_rate[q]) ** UNSURE_POW
unsure_rate[q] = (unsure[q] + 1) / (asked[q] + 10)
```

Loop over `enumerate(zip(*R))` (one tuple per question, built in C). Inside the loop
use `sum(map(mul, ws, map(PT.__getitem__, col)))`, not a Python inner loop. Skip
questions in `self.asked`.

**Two stages (2026-11-25, for the 75× emulator).** Stage 1 scores every unasked question
on a systematic subsample of `STAGE1_N = 16` candidates: the candidate list (best first,
samples last) is cut into 16 equal blocks, and each block's first thing stands for the
summed weight of its block, so a flat early posterior stays represented. A column that
is the same for all 16 rows (`col.count(col[0]) == len(col)`, one C call) is skipped.
Stage 2 computes the exact MI over all candidates for the `STAGE2_N = 32` best stage-1
questions only (`map(cols[q].__getitem__, oids)`); the penalty and the variety pick
apply as before. With 16 candidates or fewer stage 1 is already exact. Paired 3×300 sim
runs: no loss of win rate (§4.9). §4.4 got cheaper too: a threshold from a strided
sample (`w[::8]`, sorted in C) pre-filters what `heapq.nlargest` sees, and the
`K_SAMPLE` draws use rejection sampling (falling back to cumulative sums after
`20 × K_SAMPLE` tries), so no per-move Python loop runs over all things.
**Variety:** gather the questions within `VARIETY` (relative) of the best score, keep at
most 3, and pick one with the turn rng (wider, `VARIETY_EARLY`, for the first 2 questions).
That makes Aladdin games differ from each other without making them worse.

**Opening book.** `build_db.py` runs the engine (no played counts, no recency) and
stores the top-3 `(qid, score)` for these event prefixes: `(k)` for every kind and Not
sure, and `(k, first answer yes|no)`. That makes 24 rows in table `book`. At runtime,
`choose_question()` uses the book entry when the event prefix matches (after the kind
event and at most one answer), applying the same variety pick. Otherwise it computes.
An in-RAM memo `{events tuple: qid}` makes repeated `next_action()` calls in the same
state (redraws, undo) free.

### 4.6 Guessing

After every event, with `P1` = posterior of the best thing (normalised over all live things):

1. Already won → `('won', oid)`.
2. Nothing alive → `('giveup', None)`.
3. A forced guess is due: the counted questions just passed a milestone in `GUESS_AT`
   (20, 25, 30) with no guess since → guess.
4. `count >= GUESS_AT[-1]` and the last guess was wrong → guess again while the best
   live thing has `P1 >= END_P` and fewer than `END_GUESSES` extra guesses were made at
   or after the last milestone; then `('giveup', None)`.
5. `len(asked) >= MAX_ASKED` → guess if no guess since the last answer; after that, up
   to `END_GUESSES` extra guesses while `P1 >= END_P`; then give up.
6. Confident: `count >= MIN_GUESS_Q` and `P1 >= GUESS_P + GUESS_STEP * wrong_guesses`
   (capped at 0.97) → guess.
7. `choose_question()` returns None, or the best score is below `MIN_MI` with
   `count >= 8` → guess if none since the last answer; up to `END_GUESSES` consecutive
   guesses in all while `P1 >= END_P`; else give up.
8. Otherwise `('ask', qid)`.

`count` = answers other than Don't know, plus 1 for a kind answer other than Not sure. The
kind screen is question 1, like the 20Q toy.

### 4.7 Contradictions ("you said… most people say…")

`Game.contradictions(oid, limit=2)`: answered `(q, v)` where the yes share `t` and the
current `p[oid][q]` disagree strongly (`t >= .75 and p <= .25` or `t <= .25 and p >= .75`),
sorted by `|t - p|`, biggest first. The won screen shows them. Compute them **before**
learning.

### 4.8 New things (smart prior)

When the player teaches a thing that isn't in the database, its prior row comes from the
posterior: `row[q] = KNN_BLEND * Σ w_o p[o][q] / Σ w_o` over the candidate set
(§4.4, top only, at most 32) `+ (1 - KNN_BLEND) * kdef[q][kind]`. `kdef` holds the
question's seed default for that kind (§5.1). Then the game's answers are learned with
`NEW_SCALE`. A brand-new "Zorblax" therefore inherits what its nearest neighbours are
like, and is found again with **different** questions next time.

### 4.9 Constants (starting values; tune with `q20_sim.py`, record final values here)

| Name | Start | Meaning |
|---|---|---|
| `EPS` | 0.03 | likelihood floor (one wrong answer costs ~3.5 nats, not infinity) |
| `KIND_HIT`, `KIND_SOFT`, `KIND_FLOOR` | 0.90, 0.45, 0.02 → **0.004** | §4.3 (final: see below) |
| `K_MIN`, `K_MAX`, `K_SAMPLE`, `MASS` | 12, 96, 32, 0.995 | §4.4 |
| `UNSURE_POW` | 1.0 | §4.5 |
| `VARIETY`, `VARIETY_EARLY` | 0.06, 0.15 | §4.5 |
| `GUESS_P`, `GUESS_STEP`, `MIN_GUESS_Q` | 0.80, 0.06, 6 | §4.6 |
| `GUESS_AT`, `MAX_ASKED`, `MIN_MI` | (20, 25, 30), 45, 0.02 | §4.6 |
| `STAGE1_N`, `STAGE2_N` | 16, 32 | §4.5 two-stage scoring (added 2026-11-25) |
| `END_P`, `END_GUESSES` | 0.15, 2 | §4.6 rules 4, 5, 7: guesses on a strong runner-up before giving up (added 2026-11-25) |
| `PLAY_W`, `RECENT_N`, `RECENT_BOOST`, `TAUGHT_POP` | 1.0, 10, 1.5, 2.0 | §3.3 |
| `S_SEED`, `S_TAUGHT`, `NEW_SCALE` | 3.0, 1.0, 2 | §3.4 |
| `KNN_BLEND` | 0.6 | §4.8 |

---

**Tuning record (2026-11-25, seed 3,879 things × 489 questions, `q20_sim.py`, py3,
600 games × 2 seeds per setting).** Every row above keeps its start value except
`KIND_FLOOR = 0.004`. Sweeps of `GUESS_P` (0.6–0.8), `GUESS_STEP` (0.06–0.1), `EPS`
(0.02–0.05), `MIN_GUESS_Q` 8, `K_MAX`/`K_SAMPLE` (128/48) and `MASS` 0.999 all landed
within the sampling noise (±1.5 points) of the start values, so none were changed (the
seed will still grow). `KIND_FLOOR` 0.02 / 0.01 / 0.004 / 0.002 were also neutral on the
win rate (noise 0: 94–98 %, 5 %: 84–87 %, 10 %: 69–74 %); 0.004 keeps less posterior
mass on the wrong kinds (395 places vs 3,484 non-places at 0.02 left ~16 % on the wrong
kinds). The losses are not twins: at noise 0 about 40 % are kind `O` things (sparse
facts in `o_other.q20`), then `T` and `P`.

**Kind roots are implied (added 2026-11-25).** After a kind answer `k` (not Not sure),
the root questions of `k` (§3.1, `KIND_ROOTS`) count as asked: `question_scores()`
and the book never offer them (`Game.implied`). The answer is already known: no
"Is it a fictional character?" right after "Character".

### 4.10 Implementation notes (where the code goes beyond the text above)

- §4.4: things whose weight is below `1e-12` of the best are never candidates (`TINY`);
  `weights()` uses `math.fsum`. `choose_question()` computes `question_scores(limit=8)`.
  The `MIN_MI` rule (§4.6 rule 7) uses the best score of the state, not the varied pick.
- §4.2 on py2: `itertools.izip/imap` keep the hot loops from building throwaway lists.
- `Model` also takes objects as tuples `(name, kind, cls, pop, played, won, taught)`
  (what `load_model` passes: about 4 MB less peak RAM on py2 than dicts). New helpers:
  `Model.cell_from_counts`, `Model.drop_last_object` (undo a failed teach), `Game.best`.
- §6.1 upgrade: names map by display name, then by a unique alias (a renamed thing that
  keeps its old name as an alias keeps its learning); the games' answer qids are mapped
  by key; the old file is **copied** to `q20.db.old` and `.new` is renamed over `q20.db`,
  so `q20.db` exists at every moment. A finished `.new` (meta origin `learned`) left by a
  crash with `q20.db` missing is renamed into place by `open()`. A failed upgrade is
  logged and the old learned DB is used.
- `record_game` / `teach` restore the RAM model (cells, learned counts, played/won,
  question stats, the taught object) as well as the stats on a rollback. `teach`
  collapses whitespace in the name and refuses an empty one.
- `import_legacy`: two v1 questions that map to the same key add up before the cap of
  12; v1 played counts are not carried over (the prior stays `TAUGHT_POP`).
- §7 search: the fuzzy tier compares compact keys (no spaces), takes the best distance
  over alias prefixes within `k` of the query length (`prefix_distance`), indexes word
  suffixes too (`poter` → Harry Potter), ranks by boost, then distance, then alias
  length, and checks at most 300 candidates.
- §7 UI: the kind screen header reads "Question 1"; the ask header is
  `len(asked) + 1 (+1 after a kind answer other than Not sure)`. A `q20.db` page size of
  1024 bytes (the 3.7.13 default) keeps `cache_size=1000` at ~1 MB.
- `q20_sim.py --no-book` ignores the stored book (for sweeps of constants the book was
  built with).

## 5. Seed language (`games/q20/seed/*.q20`)

UTF-8 text. Files are read in sorted filename order. A line starting with `#` is a
comment. Blank lines don't count. Every error is reported as `file:line: message`,
and the build fails if there is one.

### 5.1 Vocabulary (`00_questions.q20`)

```
?<key> <scope> <defaults> <Question text?>
=<macro> <tag> <tag> ...
><source-tag> <tag> <tag> ...
```

- **Question.** `scope` is kind letters (`PC`, `ACFT`) or `*` (all kinds). `defaults` is
  `<in-scope p>[,<K>=<p>...][,out=<p>]` with no spaces, e.g. `.05,C=.85,out=.2`. A thing
  with no fact for the question gets the per-kind override if there is one, else the
  in-scope default when its kind is in scope, else `out` (default `.03`).
  `kdef[q][k]` (7 bytes, stored in `questions.kdef`) is that value for each kind.
  Question ids are given in file order, from 0.
- **Macro.** `=m male -female`: the tag `m` on an item expands to those tags. A macro
  name can't be a question key. Macros take no strength modifier.
- **Implication.** `>rapper music singer? musician`: a thing whose `rapper` is ≥ 0.70 also
  gets these tags, unless they are set explicitly. Transitive (breadth-first, first
  value wins). The implied strength is `0.5 + (p_spec - 0.5) * min(1, (p_src - 0.5) / 0.45)`,
  so a "probably" source gives weaker implications. `>@P ...` … `>@O ...` are the
  implications every thing of that kind gets (`@P` is an implicit tag at p = 0.95).

### 5.2 Things (all other files)

```
== <K> <Class name> [: <tags>]
[*|**]<Name> [| <alias>]... [: <tags>] [; <description>]
```

- A section header starts a **class**: its kind letter, its name (unique across all
  files), and tags that every item in it gets (below the item's own tags).
- Item line: split at the first `' ; '` (description), then at the first `' : '` (tags),
  then names at `' | '`. The first name is the display name (unique after `normalize()`,
  across the whole seed). Aliases help the search only and may repeat across things.
  `*` / `**` before the name sets popularity 3 / 9.
- **Tag tokens:** `key` = 0.95 · `key?` = 0.75 · `~key` = 0.5 · `-key?` = 0.25 ·
  `-key` = 0.05 · `key=.6` = an exact value. `key` is a question key or a macro.
- **Cell value, in order of precedence:** item tag > class tag > implication (from item
  tags first, then class tags, then `@K`) > `kdef[q][kind]`.
- The description is one line (≤ 110 characters) shown under a guess: what a pocket
  encyclopedia would say first.

### 5.3 Build checks (`build_db.py` report)

Errors (build fails): unknown tag, a macro used with a modifier, duplicate display name,
a header with a bad kind, an item before any header, a bad defaults string, an
implication cycle that changes a value (warn only if harmless).
Warnings (printed, counted): **twins** (same kind, identical sign vector: p ≥ .7 → +,
p ≤ .3 → −, else 0), **near-twins** (vectors that differ in one position only), things
with fewer than 8 explicit + implied facts, questions that no thing answers ≥ .7, a
description over 110 characters. The report ends with counts per kind and per class.

---

## 6. Database schema (`q20_base.db` / `q20.db`, schema_version 2)

```sql
CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);
  -- schema_version=2, build_id (sha1 of the seed text, 12 hex), built_at, n_seed,
  -- n_questions, origin='base'|'learned'; stats: games, me, you, qsum (counted questions in won games)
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
CREATE TABLE qcol(qid INTEGER PRIMARY KEY, p BLOB NOT NULL);    -- n_seed bytes, base values
CREATE TABLE orow(oid INTEGER PRIMARY KEY, p BLOB NOT NULL);    -- n_questions bytes, base values
                                                                -- (taught things: their prior row)
CREATE TABLE learn(oid INTEGER NOT NULL, qid INTEGER NOT NULL, yes INTEGER NOT NULL,
  no INTEGER NOT NULL, PRIMARY KEY(oid, qid));
CREATE TABLE games(gid INTEGER PRIMARY KEY, t INTEGER NOT NULL, oid INTEGER, outcome TEXT NOT NULL,
  nq INTEGER NOT NULL, kind INTEGER, answers TEXT NOT NULL);
  -- outcome: 'won' | 'picked' | 'taught' | 'skipped'; answers: "qid:v,qid:v" (v as -2..2)
CREATE TABLE book(prefix TEXT PRIMARY KEY, choices TEXT NOT NULL); -- "qid:score,qid:score,qid:score"
-- name search in SQL (§7.7; added 2026-11-25), written by build_db.py and Store.teach/upgrade:
CREATE TABLE nkey(key TEXT NOT NULL, tier INTEGER NOT NULL, alen INTEGER NOT NULL,
  oid INTEGER NOT NULL);   -- tier 1: normalized / no-article / compact key; 2: word suffix
CREATE INDEX nkey_key ON nkey(key, tier, alen, oid);
CREATE INDEX nkey_oid ON nkey(oid);
CREATE TABLE nfz(fid INTEGER PRIMARY KEY, oid INTEGER NOT NULL, ckey TEXT NOT NULL,
  alen INTEGER NOT NULL);  -- fuzzy keys: compact alias, alias without article, suffixes
CREATE TABLE nbig(bg TEXT NOT NULL, fid INTEGER NOT NULL);   -- bigrams of each nfz key
CREATE INDEX nbig_bg ON nbig(bg, fid);
```

- Seed things have oids `0 .. n_seed-1` in build order. Taught things get
  `n_objects, n_objects+1, …`. Oids are dense, so they are the indexes into the RAM
  arrays. `qcol` blobs cover seed things only: a taught thing's column values come
  from its `orow` (its prior row).
- `book.prefix`: `"k<idx>"` or `"k-"` (Not sure), then `"|<qid>:1"` / `"|<qid>:-1"`.
- `games` keeps the last 500 rows (older ones are deleted in `record_game`).

### 6.1 Card files

| On the card (`g80q20/`) | Owner |
|---|---|
| `q20_base.db` | install (replaced every install) |
| `q20.db` | the game (learned). Created from base on first run, **migrated** when the base `build_id` changes |
| `q20_kb.txt`, `save.txt` | v1 leftovers: imported once (`Store.import_legacy`), then renamed `*.imported` |
| `logs/` | launcher: the last 10 runs |

**Upgrade (base build_id ≠ learned build_id):** copy base → `q20.db.new`. Then, from
the old `q20.db`: taught things (by name; skipped if the new seed now has that name),
`learn` rows (oid by object name, qid by question key; unknown ones dropped),
`played`/`won`, question `asked`/`unsure` (by key), `games` (mapped oids), and the stats
meta. Commit, then rename the old file to `q20.db.old` and `.new` to `q20.db`. A crash
anywhere leaves either the old learned DB or the new one, never a half-made one.
A `q20.db` that fails to open or fails `PRAGMA quick_check` is renamed `q20.db.bad`
and rebuilt from base.

---

## 7. UI changes (`q20.py`)

The controls are unchanged (the owner calls them "superb"): text at the top, buttons
at the bottom, the most-used button bottom-right, rare ones bottom-left, act on press,
350 ms debounce, Menu at the top right. Changes:

1. **Title:** "Think of anything: a person, a character, an animal, a food, a thing, a place…"
   Info line: `I know 3,214 things  ·  Games 12  ·  Me 9  ·  You 3`. Write the thousands
   separator by hand (py2.6). If there was a last game: `Last time: Aladdin in 12 questions`.
2. **Kind screen** (new, right after Start, screen `'kind'`): big text "What are you
   thinking of?". Row A: `Thing · Place · Food or plant · Animal`; row B:
   `Not sure · Something else · Person · Character` (4 equal buttons per row, same
   heights as now). Person shows the subtitle "a real one". Undo is not needed (no events yet).
3. **Ask screen:** unchanged. The header shows "Question N", where N counts the kind
   answer.
4. **Guess screen:** under the name, the description (grey, ≤ 2 lines, 30→20 px) if
   there is one.
5. **Won screen:** "Got it!", name, description, `In N questions · Score: me X, you Y`,
   then up to 2 contradiction lines: `You said Yes to "Can it fly?" Most people say No.`
6. **Pick screen:** candidates = live posterior ranking (wrong guesses left out), 9 per
   page, as now.
7. **Keyboard:** a suggestion row of up to 4 chips (`Store.name_search().search`: SQL
   on the card, `q20_store.NameSearch`; nothing is built in RAM. Prefix tiers are
   `key >= q AND key < q || U+FFFF` on `nkey`; fuzzy candidates come from
   `nbig ... GROUP BY fid HAVING COUNT(*) >= need` (at most 150) and get
   `prefix_distance` in Python; the 48 posterior leaders' keys are checked directly so
   short queries still rank them first. Ranked by
   the current game's posterior) between the text field and the keys. Tapping a chip
   picks that existing thing. Geometry: field y=60 h=84; chips y=156 h=84, 4×300 px;
   key rows y=252/356/460 h=92; row B as now. If the typed text names an existing
   thing exactly (`NameIndex.exact`), Save reads `Save: <Name>` and picks it, so nothing
   is created twice.
8. **Teaching a new thing:** its kind is the kind answer. If that was Not sure, use the
   root question with the strongest yes among the answers, else `O`.
9. **Menu:** `Games G · Me X · You Y · I know N things · Avg Q questions`.
10. **Logging** (car diagnosis): each answer logs `key=value  top3: name p, name p, name p`
    and the time `next_action` took, in ms. Startup logs the load time, object and question
    counts, and RSS (from `/proc/self/status` VmRSS, if it exists).
11. **Demo** (`Q20_MODE=demo`): game 1 thinks of `Q20_DEMO_TARGET` (default `Aladdin`).
    It answers the kind screen with the target's kind and every question from the model
    (`p ≥ .7` Yes, `≥ .55` Probably, `> .45` Don't know, `> .3` Probably not, else No), and
    must win. Game 2 gives contradictory answers, gives up, and types `ZORBLAX` on the
    keyboard (screenshots: empty and typed, suggestions visible) and saves. `PASS` needs
    game 1 won and `Zorblax` known after a reload (`Store` reopen).
12. **Environment** (AppUpgrade): `Q20_DB` (learned DB path), `Q20_DB_BASE` (pristine),
    `Q20_LEGACY_KB`, `Q20_SAVE` (v1 files to import), plus the v1 `Q20_LOG`,
    `Q20_SECONDS`, `Q20_MODE`, `Q20_SHOTDIR`, `Q20_RESULT`.

---

## 8. Budgets and tests

Host = M1 Pro, CPython 2.7.18 (pyenv) **and** 3.11, full seed. Emulator = instance 1 of
`emulator/g80emu` (QEMU TCG, real Python 2.6.4 + SQLite 3.7.13 from the head unit),
which measured **~75× the host**, not the 15–20× assumed in §1. The tests check the host
column; the emulator column is what the code is now designed for.

| Measure | Budget (host) | Budget (emulator) |
|---|---|---|
| `Store.open` + `load_model` | ≤ 250 ms | ≤ 2 s |
| `Game.next_action()` median / p95 / max | ≤ 8 / 20 / 40 ms (py2.7 median ≤ 2 ms) | ≤ 150 / 250 / 400 ms |
| `Game.answer()` | ≤ 3 ms | ≤ 30 ms |
| name search (`Store.name_search().search`, SQL) | ≤ 5 ms | ≤ 300 ms, no index build |
| RAM index (`q20_search.NameIndex`, fallback only) build | ≤ 150 ms | (~5 s: why search moved to SQL) |
| `Store.record_game()` | ≤ 60 ms | SD-bound |

**Measured 2026-11-25** (seed 3,879 things × 489 questions; emulator: the card's DB with
the SQL name tables added in the guest by `q20_store.fill_name_tables`, 40 games at
noise 0.05, seed 7):

| | emulator before | emulator after | host py2.7 before → after |
|---|---|---|---|
| `Store.open` + `load_model` | 6.1 s (load_model 3.3 s) | **1.44 s** (open 0.85 s = `PRAGMA quick_check` over the 6.9 MB file; load_model 0.55–0.60 s) | 23 → 29–33 ms (the host is SQLite-bound; the Python loops it lost cost little here) |
| `next_action` med / p95 / max | 523 / 1,200 / 1,500 ms | **122 / 170 / 229 ms** | 6.6 / 9.2 / 12.5 → 1.9 / 2.6 / 4.2 ms (py3: 4.6 → 1.3 ms median) |
| `answer` med / p95 / max | — | 12.7 / 16.0 / 34.6 ms | p95 0.4 ms, unchanged |
| name search | index build 2.0 s + first fuzzy 2.1 s | **no build**; 2–90 ms per query (`a` 82, `alladin` 90, `harry p` 74, `ala` 5 ms) | 38 ms build + 44 ms first fuzzy → no build, ≤ 1.3 ms per query |
| RSS | 12 MB (15.4 MB with the index) | **10.7 MB** after load (model +5.6 MB); search +0.1 MB | |

What made the difference: two-stage question scoring (§4.5), the strided-sample
pre-filter and rejection sampling in `candidates()` (§4.4), `load_model` with one
`fetchall` per table, SQL aggregates for the density checks and `bytearray(str(blob))`
(§1.1: 2.6's `bytearray(buffer)` alone was 1.3 s), and the SQL name search (§7.7).
`PRAGMA quick_check` is now the largest part of the start-up (0.85 s on the emulator)
and is kept on purpose (§6.1 repair). `q20_store.fill_name_tables` (adds the tables to a
database made before the SQL index; 13.9 s on the emulator) is a tool for such
measurements and is never run by the game: build_db.py writes the tables, a learned DB
gets them through the upgrade (§6.1; `BUILD_FORMAT` is part of `build_id`, so every
card migrates once), and a DB without them falls back to the RAM index.

Win rates (`q20_sim.py`, simulated player, §8.1), with targets weighted by `pop`:

| Player | Target |
|---|---|
| no noise | ≥ 95 % won, avg ≤ 17 counted questions |
| 5 % flipped answers | ≥ 85 % |
| 10 % flipped answers | ≥ 70 % |

### 8.1 Simulated player

For target `o` and question `q`, with `p = p[o][q]`: draw yes with probability `p`.
If `0.4 < p < 0.6`, say Don't know half the time; otherwise say Probably / Probably not
with probability 0.15. Then flip the answer with probability `noise`. The kind screen:
the target's kind with probability 0.95, else Not sure. A guess is right only when
it names the target.

### 8.2 Test list (`tests/test_q20_engine.py`, all on py2.7 and py3)

1. build: the full seed compiles with 0 errors, and the counts in `meta` match the tables.
2. load + memory: `load_model` time; `rows[o][q] == cols[q][o]` for a sample of 2,000 cells.
3. sim win rates and question count (§8, 300 games per level by default, `--games N`).
4. timing budgets (§8 table, measured inside the sim).
5. undo: 12 answers, then undo each one; the state and `next_action()` match the snapshot exactly.
6. guess schedule: guesses at 20/25/30 (or `MAX_ASKED`) when every guess is wrong, then give up.
7. learning persists: `record_game` → reopen → the cells changed as §3.4 says, and so did `played`/stats.
8. teach: a new thing (random secret answers) taught 3 times is won on the 4th game.
9. smart prior: a new thing's prior row lies between its neighbours' values (§4.8).
10. upgrade: base A + learning → base B (one question removed, one thing renamed, one
    thing added) → the learning that still applies survives; a taught thing survives.
11. repair: a corrupt `q20.db` (random bytes) → renamed `.bad`, rebuilt from base, the game still runs.
12. legacy import: `tests/fixtures/q20_kb_v1.txt` → names not in the seed become taught
    things, and v1 `save.txt` stats are added.
13. search: prefix ("ala" → Aladdin), word prefix ("potter" → Harry Potter), typo
    ("aladin", "alladin" → Aladdin), alias, accents ("pokemon" → "Pokémon"), unicode
    names, ranking by `boost`.
14. contradictions: they come out in the order and with the rule §4.7 gives.
15. kind evidence: picking "Animal" for Mickey Mouse still lets the game win.
16. atomicity: a crash between the begin and commit of `record_game` (simulated with an
    exception) leaves the DB as it was.
