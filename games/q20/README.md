# 20 Questions (head-unit game)

> **Status: 2026-11-25. v2 is built, emulator-validated, and written to the
> `NIAMOR'S SD` card; it has not been played on the car yet** (human_excursion.md,
> Excursion 12). v1 ran on the car on 2026-11-24 and missed Aladdin. Replayed against
> v2, the same answers find Aladdin in 40 of 40 games (median 11 questions).

Think of **anything**: a real person, a character, an animal, a food or plant, a thing,
a place, or something else (a sport, a feeling, a car make, a song...). The head unit
asks yes/no questions and guesses, usually in 12–18 questions. When it loses, you tap
what it was or type it, and it learns. Learning is saved on the SD card, so it gets
better from drive to drive.

| | |
|---|---|
| ![kind screen](screenshots/01_kind.png) | ![guess](screenshots/02_guess.png) |
| ![won](screenshots/03_won.png) | ![keyboard](screenshots/04_keyboard.png) |

*Emulator screenshots, 2026-11-25 (real Python 2.6.4, PyGTK and Cairo from the
firmware). The keyboard shows no suggestions because the demo types a made-up
name ("Zorblax"); a name the game knows, even misspelled, would show up to 4.*

## What it knows

3,879 things, written by hand in `seed/*.q20`, each with a one-line description that
appears under the guess:

| Kind | Things | Examples |
|---|---|---|
| Person | 808 | actors, musicians, athletes, presidents, scientists, artists, explorers |
| Character | 909 | Disney/Pixar, Marvel/DC, Star Wars, Harry Potter, games, anime, books, myth |
| Animal | 307 | pets and breeds, wildlife, birds, sea life, bugs, dinosaurs, famous animals |
| Food or plant | 261 | fruit, vegetables, dishes, desserts, drinks, trees, flowers |
| Thing | 610 | kitchen, home, clothes, tech, tools, vehicles, car parts, toys, instruments |
| Place | 395 | countries, US states, cities, landmarks, natural wonders, everyday and fictional places |
| Something else | 589 | sports, holidays, weather, body parts, jobs, feelings, brands, car makes, titles |

There are 489 questions (`seed/00_questions.q20`) and 125 implications ("rapper"
implies "music", "after 2000" implies "after 1950"...). The builder rejects the seed
if two things in the same kind would answer every question the same way (**twins**).
There are none.

## How it reads your mind

- **Bayesian.** It holds a probability for every one of the 3,879 things and updates
  them all after each answer. A wrong or "Probably" answer only lowers a thing's
  chances; it never rules it out. "Don't know" changes nothing.
- **Best question.** It asks the question with the most *mutual information* about the
  current leaders. It scores two stages: every question on 16 representative
  candidates, then the best 32 exactly on up to 128 candidates.
- **Opener.** "What are you thinking of?" (the classic animal / vegetable / mineral)
  saves 2–3 questions. A borderline answer still works: Mickey Mouse is found after
  "Animal" too.
- **Famous first.** Popular things get a higher prior, and so does anything played
  recently.
- **Guessing.** It guesses as soon as one thing is 80% likely. Otherwise it guesses
  at 20, 25 and 30 questions, and at the end it gives a strong runner-up up to 2 more
  tries.
- **Learning.** It counts votes per fact. One family's answers shift a fact; it takes
  three contradicting games to flip a seeded one.
- **Teaching a new thing.** Its facts start from its nearest neighbours in the game
  just played, so it can be found again with different questions.
- **"You said... most people say..."** On a win, it points out answers that
  disagreed with what it knows (like the 20Q toy).
- **Typing.** The keyboard suggests names as you type and tolerates typos: "alladin"
  finds Aladdin. The search runs in SQLite on the card, so it needs no RAM.

## Measured (2026-11-25)

| | Mac (py2.7) | Emulator (Python 2.6.4, SQLite 3.7.13, TCG) |
|---|---|---|
| Start (open + load) | 30 ms | 1.4 s idle, 3.5 s while the HMI boots |
| Next question, median / p95 / max | 1.9 / 2.6 / 4.2 ms | 122 / 170 / 229 ms idle; 170–280 ms while booting |
| Name search per keystroke | ≤ 1.3 ms | 5–90 ms |
| Memory (RSS) | — | 10.7 MB for engine and data; 19.7 MB for the whole game with GTK |

The emulator runs about 75× slower than the Mac. The car's real Atom is untested
(Excursion 12 asks for its log lines).

Simulated players (`tools/q20card/q20_sim.py`, 900 games per row; targets drawn by
popularity, answers drawn from the knowledge base, then flipped at random):

| Wrong answers | Won | Questions per win |
|---|---|---|
| 0% | 96–97% | ~15 |
| 5% | 87–89% | ~17 |
| 10% | 75–80% | ~18 |

**Emulator demo** (instance 1, overlay `q20`, card in `/navi`, launched as
`/tmp/AppUpgrade -SD` the way UISM does): `PASS`. It guessed Aladdin after 11
questions. Game 2 missed Paul McCartney and Ed Sheeran, gave up, and learned
"Zorblax" from the keyboard. Learning was written to the card, and the card was
remounted read-only on exit. The keyboard grab again returned
`GDK_GRAB_ALREADY_GRABBED` (pointer grab OK). v1's car log showed the same on the car,
so the tilts and push can't reach the game; touch works (gtkgamecontrols.md §2).

## Screens and controls

The controls are unchanged from v1: large text at the top, buttons at the bottom, the
most-used one (**Yes**) at the bottom right, rare ones (Undo, Quit, Skip, Cancel) at
the bottom left (gtkgamecontrols.md §5). Touch only; taps act on press, and a second
tap within 350 ms is ignored (bumpy road).

| Screen | Buttons |
|---|---|
| Title | Quit · Start |
| What are you thinking of? | Thing · Place · Food or plant · Animal / Not sure · Something else · Person · Character |
| Question | Probably not · Don't know · Probably / Undo · No · Yes, plus Menu at the top right |
| Guess (with description) | Undo · No · Yes! |
| Got it (description, contradictions) | Play again |
| You stumped me (best candidates, 9 per page) | the names · Skip · More names · Someone else… |
| Keyboard (up to 4 suggestions) | Cancel · Space · Save (reads "Save: <Name>" for a known name) |
| Menu | Quit (tap twice) · New game · Resume |

## Editing the knowledge

1. Edit `seed/*.q20` (language: DESIGN.md §5). Tag every true fact, because a missing
   fact is assumed false.
2. `python3 tools/q20card/build_db.py --report`: must show 0 errors and 0 twins.
3. `python3 tools/q20card/q20_sim.py --noise 0,0.05,0.1`, and
   `--target "Name"` for one thing.
4. Tests: `tests/test_q20_engine.py`, `tests/test_q20_ui_flow.py` and
   `tests/test_q20_py26.py`, under python3 and py2.7.

A new seed changes the `build_id`. On its first run the card's learned `q20.db`
migrates onto the new base and keeps what it learned.

## Files

| Path | What |
|---|---|
| `games/q20/DESIGN.md` | spec: maths, seed language, DB schema, budgets, tests |
| `games/q20/q20.py` | PyGTK/Cairo UI (Python 2.6), demo mode; runs headless for tests |
| `games/q20/q20_engine.py` | `Model` + `Game`: posterior, question choice, guesses, undo, learning |
| `games/q20/q20_store.py` | SQLite: open/repair/upgrade, load, record a game, teach, SQL name search, v1 import |
| `games/q20/q20_search.py` | name normalisation, typo distance, in-RAM index (fallback and test reference) |
| `games/q20/seed/*.q20` | the knowledge |
| `tools/q20card/build_db.py` | seed → `q20_base.db`, validation report, opening book, search tables |
| `tools/q20card/q20_sim.py` | simulated players: win rate, questions, timing, tuning |
| `tools/q20card/make_sd.sh` | build the card folder (`build/images/q20_sd`) |
| `tools/q20card/install_card.sh` | add the game to a mounted card, keeping its learned DB |
| `tools/q20card/AppUpgrade` | launcher (2 h cap, remount rw, logs to `g80q20/logs/`) |

On the card (`g80q20/`):
- `q20_base.db` is the pristine database (6.9 MB), replaced by every install.
- `q20.db` is the learned one. It is created from the base on the first run and
  migrated when a new base arrives.
- v1's `q20_kb.txt` and `save.txt` are imported once, then renamed `*.imported`.
- `logs/` keeps the last 10 runs.

Rebuild and install: `tools/q20card/make_sd.sh build/images/q20_sd`, then
`tools/q20card/install_card.sh /Volumes/<card>`.

## Where it came from

v1 (2026-11-24) was a port of **[rouge8/20questions](https://github.com/rouge8/20questions)**
by Andy Freeland and Dan Levy (2010, MIT, `LICENSE`). It knew 189 characters and 121
questions, learned on a college campus, and it couldn't find Aladdin. v2 is a new
engine and a new hand-written knowledge base. From v1 it keeps the undo-by-replay and
the 20/25/30 guess milestones. v1's knowledge base is kept as
`tests/fixtures/q20_kb_v1.txt` for the import test.
