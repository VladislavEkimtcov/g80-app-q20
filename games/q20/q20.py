# -*- coding: utf-8 -*-
"""20 Questions v2 for the Genesis G80 front display (1280x720): think of anything.

Python 2.6+ (the head unit runs 2.6.4) + PyGTK + pycairo. Engine: q20_engine.py
(Bayesian posterior + mutual information), storage: q20_store.py (SQLite on the card),
name search: q20_search.py. Spec: DESIGN.md (section 7 is this file). Car platform
rules: games/gtkgamecontrols.md.

Layout (the owner's request): the text is large at the top, the buttons are at the
bottom. The most used buttons sit bottom-right, nearest the passenger (left-hand
drive); rare ones (Undo, Quit, Skip) are on the left.

    y   0..430   header (progress pips, Menu) + the question in large letters
    y 448..568   row A: Probably not | Don't know | Probably
    y 584..704   row B: Undo | No | Yes

Touch only. Jog push and tilts don't reach a game on the car, so nothing needs them.
Every tap acts on press; taps within 350 ms of the last one are ignored (bumpy road).

Without GTK (the Mac, the tests) Q20App still runs the whole game logic: drive it with
Q20App.tap(action) and read app.screen.

Environment (set by AppUpgrade):
  Q20_DB          learned database on the SD card (created from the base, migrated)
  Q20_DB_BASE     pristine database (replaced by every install)
  Q20_LEGACY_KB   v1 knowledge base to import once (renamed *.imported after)
  Q20_SAVE        v1 score file to import once (games / me / you)
  Q20_LOG         log file           Q20_SECONDS  run cap (0 = none)
  Q20_MODE        'play' or 'demo' (scripted run for the emulator, see Demo)
  Q20_SHOTDIR     demo: save a screenshot of each screen here
  Q20_RESULT      demo: write PASS/FAIL summary here
  Q20_DEMO_TARGET demo: what game 1 thinks of (default Aladdin); Q20_DEMO_MS step time
"""
import os
import random
import sys
import time

try:
    import gtk
    import gobject
except ImportError:
    gtk = None
    gobject = None
try:
    import cairo
except ImportError:
    cairo = None

here = os.path.dirname(os.path.abspath(__file__))
if here not in sys.path:
    sys.path.insert(0, here)
import q20_engine as E  # noqa: E402
import q20_search as SR  # noqa: E402
import q20_store as ST  # noqa: E402

W, H = 1280, 720
M = 16                                   # margin / gap
ROW_A = (448, 120)                       # y, height
ROW_B = (584, 120)
WIDE = 508                               # No / Yes / Save / Start: 16+200+16+508+16+508+16 = 1280
SMALL = 200                              # Undo / Quit / Skip width
DEBOUNCE = 0.35
KB_FIELD = (60, 84)                      # keyboard: text field y, h
KB_CHIPS = (156, 84)                     # suggestion chips y, h (4 x 300 px)
KB_ROWS = (252, 356, 460)                # key rows y (h 92)
KB_KEY_H = 92
CHIP_W = (W - 5 * M) // 4              # 300

DB_PATH = os.environ.get('Q20_DB', '') or os.path.join(here, 'q20.db')
DB_BASE = os.environ.get('Q20_DB_BASE', '') or os.path.join(here, 'q20_base.db')
LEGACY_KB = os.environ.get('Q20_LEGACY_KB', '')
SAVEF = os.environ.get('Q20_SAVE', '')
LOGF = os.environ.get('Q20_LOG', '')
SECONDS = int(os.environ.get('Q20_SECONDS', '0') or 0)
MODE = os.environ.get('Q20_MODE', 'play')
SHOTDIR = os.environ.get('Q20_SHOTDIR', '')
RESULTF = os.environ.get('Q20_RESULT', '')
DEMO_TARGET = os.environ.get('Q20_DEMO_TARGET', '') or 'Aladdin'
DEMO_NEW = 'ZORBLAX'

TITLE_TEXT = (u'Think of anything: a person, a character, an animal, a food, a thing, '
              u'a place…')
DOT = u'  ·  '
# kind screen: (label, kind index or None, subtitle); row A then row B, left to right
KIND_ROW_A = ((u'Thing', 4, None), (u'Place', 5, None), (u'Food or plant', 3, None),
              (u'Animal', 2, None))
KIND_ROW_B = ((u'Not sure', None, None), (u'Something else', 6, None),
              (u'Person', 0, u'a real one'), (u'Character', 1, None))
ANSWER_WORDS = {E.YES: u'Yes', E.PROBABLY: u'Probably', E.UNSURE: u"Don't know",
                E.PROBABLY_NOT: u'Probably not', E.NO: u'No'}
TAP_ANSWERS = {'yes': E.YES, 'probably': E.PROBABLY, 'unsure': E.UNSURE,
               'probnot': E.PROBABLY_NOT, 'no': E.NO}

# colours (r, g, b)
BG_TOP = (0.04, 0.08, 0.13)
BG_BOT = (0.08, 0.13, 0.21)
CYAN = (0.0, 0.90, 1.0)
WHITE = (1.0, 1.0, 1.0)
GREY = (0.62, 0.68, 0.76)
C_YES = (0.16, 0.60, 0.33)
C_PROB = (0.24, 0.45, 0.31)
C_UNSURE = (0.27, 0.32, 0.40)
C_PNOT = (0.52, 0.27, 0.22)
C_NO = (0.74, 0.22, 0.18)
C_DIM = (0.16, 0.22, 0.30)
C_GO = (0.05, 0.50, 0.70)
C_NAME = (0.17, 0.25, 0.36)
C_CHIP = (0.10, 0.36, 0.46)


def thousands(n):
    """'3,214' by hand: Python 2.6 has no thousands separator in str.format."""
    s = str(int(n))
    neg = s.startswith('-')
    if neg:
        s = s[1:]
    parts = []
    while len(s) > 3:
        parts.insert(0, s[-3:])
        s = s[:-3]
    parts.insert(0, s)
    return ('-' if neg else '') + ','.join(parts)


def rss_mb():
    """VmRSS of this process in MB from /proc/self/status, or None."""
    try:
        f = open('/proc/self/status')
        try:
            for line in f:
                if line.startswith('VmRSS:'):
                    return int(line.split()[1]) / 1024.0
        finally:
            f.close()
    except Exception:
        pass
    return None


def u_str(s):
    """UTF-8 bytes for cairo on py2, text on py3."""
    try:
        if isinstance(s, unicode):          # noqa: F821
            return s.encode('utf-8')
    except NameError:
        return s
    return s


def log(msg):
    if not LOGF:
        return
    try:
        f = open(LOGF, 'a')
        f.write('[%s] %s\n' % (time.strftime('%H:%M:%S'), u_str(msg)))
        f.close()
    except Exception:
        pass


def rrect(cr, x, y, w, h, r):
    cr.new_sub_path()
    cr.arc(x + w - r, y + r, r, -1.5708, 0)
    cr.arc(x + w - r, y + h - r, r, 0, 1.5708)
    cr.arc(x + r, y + h - r, r, 1.5708, 3.1416)
    cr.arc(x + r, y + r, r, 3.1416, 4.7124)
    cr.close_path()


def wrap(cr, text, size, width):
    cr.set_font_size(size)
    lines, cur = [], ''
    for word in text.split():
        trial = (cur + ' ' + word).strip()
        if cur and cr.text_extents(u_str(trial))[4] > width:
            lines.append(cur)
            cur = word
        else:
            cur = trial
    if cur:
        lines.append(cur)
    return lines


def fit(cr, text, width, height, big, small, max_lines=3):
    """Largest font size (big..small) at which <text> wraps into the box."""
    size = big
    while True:
        lines = wrap(cr, text, size, width)
        widest = max([cr.text_extents(u_str(l))[4] for l in lines] or [0])
        if (len(lines) <= max_lines and len(lines) * size * 1.22 <= height
                and widest <= width) or size <= small:
            return size, lines
        size -= 4


def bold(cr):
    cr.select_font_face('Sans', cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)


def plain(cr):
    cr.select_font_face('Sans', cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_NORMAL)


def text_block(cr, text, x, y, w, h, big, small, colour, max_lines=3, valign='center'):
    """Centered, wrapped, auto-sized text in the box (x, y, w, h)."""
    size, lines = fit(cr, text, w, h, big, small, max_lines)
    cr.set_font_size(size)
    lh = size * 1.22
    total = lh * len(lines)
    top = y + (h - total) / 2.0 if valign == 'center' else y
    cr.set_source_rgb(*colour)
    for i, line in enumerate(lines):
        ext = cr.text_extents(u_str(line))
        cr.move_to(x + (w - ext[4]) / 2.0 - ext[0], top + i * lh + size * 0.95)
        cr.show_text(u_str(line))
    return size


class Q20App(object):
    def __init__(self, db=None, base=None, legacy_kb=None, save=None, mode=None):
        self.db_path = db or DB_PATH
        self.base_path = base or DB_BASE
        self.mode = mode or MODE
        self.rng = random.Random()
        self.store = None
        self.model = None
        self.book = {}
        self.index = None            # name search (Store.name_search), made when the keyboard opens
        self.open_store(legacy_kb if legacy_kb is not None else LEGACY_KB,
                        save if save is not None else SAVEF)
        self.game = None
        self.screen = 'title'
        self.menu = False
        self.quit_armed = False
        self.qid = None              # question on screen
        self.guess_oid = None        # guess on screen
        self.toast = u''
        self.name = u''              # keyboard entry
        self.suggest = []            # keyboard suggestion oids
        self.exact = None            # oid the typed name names exactly
        self.boost = None            # posterior weights for the suggestions (one game)
        self.contra = []             # won screen: [(qid, value, p)]
        self.recorded = False        # the current game is saved
        self.thanks_name = u''
        self.pick_page = 0
        self.buttons = []            # [(x, y, w, h, action)] rebuilt every draw
        self.last_tap = 0.0
        self.quitting = False
        self.result = {'PASS': 'FAIL', 'SCREENS': ''}
        self.shots = []
        self.kb_grabbed = self.ptr_grabbed = False
        self.ticks = 0
        self.demo = None
        if gtk is None:
            return
        self.back = cairo.ImageSurface(cairo.FORMAT_ARGB32, W, H)
        self.backcr = cairo.Context(self.back)
        self.bg = self.make_bg()
        self.win = gtk.Window(gtk.WINDOW_POPUP)
        self.win.set_default_size(W, H)
        self.win.move(0, 0)
        mask = (gtk.gdk.BUTTON_PRESS_MASK | gtk.gdk.BUTTON_RELEASE_MASK |
                gtk.gdk.POINTER_MOTION_MASK | gtk.gdk.KEY_PRESS_MASK)
        self.win.add_events(mask)
        self.area = gtk.DrawingArea()
        self.area.set_size_request(W, H)
        self.area.add_events(mask)
        self.win.add(self.area)
        self.area.connect('expose-event', self.on_expose)
        # under an active pointer grab the events go to the grab window: hook both
        for w in (self.win, self.area):
            w.connect('button-press-event', self.on_press)
            w.connect('key-press-event', self.on_key)
        self.win.connect('map-event', self.on_map)
        self.win.connect('destroy', lambda w: self.quit())
        self.win.show_all()
        self.win.set_keep_above(True)
        if self.win.window:
            self.win.window.raise_()
        gobject.timeout_add(50, self.tick)
        if SECONDS > 0:
            gobject.timeout_add(SECONDS * 1000, self.on_timeout)
        if self.mode == 'demo':
            self.demo = Demo(self)
            gobject.timeout_add(int(os.environ.get('Q20_DEMO_MS', '400')), self.demo.tick)

    # ------------------------------------------------------------ data
    def open_store(self, legacy_kb='', save=''):
        t0 = time.time()
        self.store = ST.Store(self.db_path, self.base_path, log)
        self.store.open()
        if (legacy_kb and os.path.isfile(legacy_kb)) or (save and os.path.isfile(save)):
            try:
                self.store.import_legacy(legacy_kb, save)
            except Exception as e:
                log('legacy import failed: %r' % (e,))
        self.model = self.store.load_model()
        self.book = self.store.book()
        rss = rss_mb()
        log('database %s: %d things (%d taught), %d questions, %d book rows, loaded in '
            '%.0f ms (store %.0f ms), RSS %s'
            % (self.db_path, self.model.n, self.model.n - self.model.n_seed, self.model.nq,
               len(self.book), (time.time() - t0) * 1000.0, self.store.load_ms,
               '%.1f MB' % rss if rss is not None else 'n/a'))

    def name_index(self):
        """The keyboard's name search: SQL on the card (Store.name_search), no index in
        RAM; an old database without the tables gets the in-RAM index instead."""
        if self.index is None:
            t0 = time.time()
            self.index = self.store.name_search()
            log('name search: %s ready in %.0f ms'
                % (self.index.__class__.__name__, (time.time() - t0) * 1000.0))
        return self.index

    def stats(self):
        return self.store.stats

    def describe(self, oid):
        try:
            return self.store.describe(oid)
        except Exception as e:
            log('describe failed: %r' % (e,))
            return None

    def record(self, oid, outcome):
        """Save the finished game once (errors are logged, the game goes on)."""
        if self.recorded or self.game is None:
            return
        self.recorded = True
        try:
            self.store.record_game(self.game, oid, outcome)
        except Exception as e:
            log('record_game failed: %r' % (e,))

    # ------------------------------------------------------------ platform
    def on_map(self, widget, event):
        self.grab()
        return False

    def grab(self):
        win = self.win.window
        if win is None:
            return
        if not self.kb_grabbed:
            try:
                r = gtk.gdk.keyboard_grab(win, False)
                self.kb_grabbed = (r == gtk.gdk.GRAB_SUCCESS)
                if self.ticks == 0 or self.kb_grabbed:
                    log('keyboard grab: %s' % ('ok' if self.kb_grabbed else r))
            except Exception as e:
                log('keyboard grab error: %r' % (e,))
        if not self.ptr_grabbed:
            try:
                mask = (gtk.gdk.BUTTON_PRESS_MASK | gtk.gdk.BUTTON_RELEASE_MASK |
                        gtk.gdk.POINTER_MOTION_MASK)
                r = gtk.gdk.pointer_grab(win, False, mask)
                self.ptr_grabbed = (r == gtk.gdk.GRAB_SUCCESS)
                if self.ticks == 0 or self.ptr_grabbed:
                    log('pointer grab: %s' % ('ok' if self.ptr_grabbed else r))
            except Exception as e:
                log('pointer grab error: %r' % (e,))

    def tick(self):
        if self.quitting:
            return False
        self.ticks += 1
        if self.win.window is not None and self.ticks % 5 == 0:
            self.win.window.raise_()          # the native HMI repaints over us
            if not (self.kb_grabbed and self.ptr_grabbed):
                self.grab()
        return True

    def on_timeout(self):
        log('run cap reached (%ds)' % SECONDS)
        self.quit()
        return False

    def redraw(self):
        if gtk is not None:
            self.area.queue_draw()

    def quit(self):
        if self.quitting:
            return
        self.quitting = True
        log('quit')
        if gtk is not None:
            for flag, fn in (('kb_grabbed', 'keyboard_ungrab'),
                             ('ptr_grabbed', 'pointer_ungrab')):
                if getattr(self, flag, False):
                    try:
                        getattr(gtk.gdk, fn)(gtk.get_current_event_time())
                    except Exception:
                        pass
        try:
            self.store.close()
        except Exception:
            pass
        self.write_result()
        if gtk is not None and gtk.main_level() > 0:
            gtk.main_quit()

    def write_result(self):
        if not RESULTF:
            return
        try:
            f = open(RESULTF, 'w')
            for k in sorted(self.result):
                f.write('%s=%s\n' % (k, self.result[k]))
            f.close()
        except Exception:
            pass

    def shot(self, name):
        """Demo: save what X shows (front display = top 1280x720 of the X screen)."""
        if not SHOTDIR or gtk is None:
            self.shots.append(name)
            return
        try:
            root = gtk.gdk.get_default_root_window()
            pb = gtk.gdk.Pixbuf(gtk.gdk.COLORSPACE_RGB, False, 8, W, H)
            pb = pb.get_from_drawable(root, root.get_colormap(), 0, 0, 0, 0, W, H)
            path = os.path.join(SHOTDIR, '%02d_%s.png' % (len(self.shots) + 1, name))
            pb.save(path, 'png')
            self.shots.append(name)
            log('screenshot %s' % path)
        except Exception as e:
            log('screenshot failed: %r' % (e,))

    # ------------------------------------------------------------ game flow
    def new_game(self):
        self.game = E.Game(self.model, self.rng, recent=self.store.recent, book=self.book)
        self.menu = False
        self.toast = u''
        self.contra = []
        self.recorded = False
        self.boost = None
        self.name = u''
        log('new game (seed %d)' % self.game.seed)
        self.advance()

    def top3(self):
        return u', '.join([u'%s %.2f' % (self.model.names[o], p)
                           for p, o in self.game.ranking(3)])

    def advance(self):
        t0 = time.time()
        act, arg = self.game.next_action()
        self.last_ms = (time.time() - t0) * 1000.0
        if act == 'kind':
            self.screen = 'kind'
        elif act == 'ask':
            self.screen, self.qid = 'ask', arg
        elif act == 'guess':
            self.screen, self.guess_oid = 'guess', arg
            log('guess %s (p %.2f) after %d questions, next_action %.0f ms'
                % (self.model.names[arg], self.game.top_probability(), self.game.count,
                   self.last_ms))
        elif act == 'won':
            self.screen, self.guess_oid = 'won', arg
        else:
            self.screen, self.pick_page = 'pick', 0
            log('give up after %d questions; top3: %s' % (self.game.count, self.top3()))
        self.redraw()

    def do_kind(self, kind):
        self.game.answer_kind(kind)
        log('kind=%s' % ('not sure' if kind is None else E.KIND_NAMES[kind]))
        self.advance()

    def do_answer(self, value):
        q = self.qid
        self.game.answer(q, value)
        self.toast = u''
        self.advance()
        log('%s=%s  top3: %s  (next_action %.0f ms)'
            % (self.model.qkey[q], ANSWER_WORDS.get(value, value), self.top3(), self.last_ms))

    def do_guess(self, correct):
        oid = self.guess_oid
        log('guess %s: %s' % (self.model.names[oid], 'right' if correct else 'wrong'))
        self.game.guess_result(oid, correct)
        if correct:
            self.contra = self.game.contradictions(oid, 2)    # before learning
            self.record(oid, 'won')
        else:
            self.toast = u'Not %s? OK, keep going.' % self.model.names[oid]
        self.advance()

    def do_undo(self):
        if self.game and self.game.can_undo():
            self.game.undo()
            self.toast = u''
            log('undo')
            self.advance()

    def finish(self, oid, outcome):
        """The player named the thing (picked or typed an existing one)."""
        self.record(oid, outcome)
        self.thanks_name = self.model.names[oid]
        log('%s %s' % (outcome, self.thanks_name))
        self.screen = 'thanks'
        self.redraw()

    def teach(self, name):
        kind = self.game.kind_answer
        kind = kind if isinstance(kind, int) else None
        try:
            oid = self.store.teach(self.game, name, kind)
            self.recorded = True
            if self.index is not None:
                self.index.add(oid, self.model.names[oid])
            self.thanks_name = self.model.names[oid]
            log('taught %s (%s)' % (self.thanks_name, E.KIND_NAMES[self.model.kind[oid]]))
        except Exception as e:
            log('teach failed: %r' % (e,))
            self.thanks_name = name
        self.screen = 'thanks'
        self.redraw()

    def skip_learning(self):
        self.record(None, 'skipped')
        self.screen = 'title'
        self.redraw()

    def candidates(self):
        return [oid for _, oid in self.game.ranking()]

    def open_keyboard(self):
        self.name = u''
        self.suggest = []
        self.exact = None
        if self.boost is None:
            self.boost = list(self.game.weights()[0])
        self.name_index()
        self.screen = 'keyboard'

    def update_suggestions(self):
        ix = self.name_index()
        if self.name.strip():
            t0 = time.time()
            self.suggest = ix.search(self.name, 4, self.boost)
            self.exact = ix.exact(self.name)
            log('search %r: %d suggestions in %.0f ms'
                % (self.name, len(self.suggest), (time.time() - t0) * 1000.0))
        else:
            self.suggest, self.exact = [], None

    # ------------------------------------------------------------ input
    def on_press(self, widget, event):
        if event.button != 1:
            return True
        now = time.time()
        if now - self.last_tap < DEBOUNCE:
            return True
        x, y = event.x, event.y
        for bx, by, bw, bh, action in reversed(self.buttons):
            if bx <= x < bx + bw and by <= y < by + bh:
                self.last_tap = now
                self.tap(action)
                break
        return True

    def on_key(self, widget, event):
        name = gtk.gdk.keyval_name(event.keyval) or ''
        if name == 'Escape':
            self.tap('menu' if not self.menu else 'resume')
        elif name in ('Return', 'KP_Enter'):
            primary = {'title': 'start', 'ask': 'yes', 'guess': 'right', 'won': 'again',
                       'thanks': 'again', 'keyboard': 'save'}.get(self.screen)
            if primary and not self.menu:
                self.tap(primary)
        return True

    def tap(self, action):
        log('tap %s (screen %s%s)' % (action, self.screen, ', menu' if self.menu else ''))
        if action != 'quit':
            self.quit_armed = False
        if action == 'menu':
            self.menu = True
        elif action == 'resume':
            self.menu = False
        elif action == 'quit':
            if self.quit_armed:
                self.quit()
                return
            self.quit_armed = True
        elif action in ('start', 'again', 'newgame'):
            if action == 'newgame' and self.game is not None and not self.recorded \
                    and self.game.events:
                log('game abandoned')
            self.new_game()
            return
        elif action.startswith('kind:'):
            k = action[5:]
            self.do_kind(None if k == '-' else int(k))
            return
        elif action in TAP_ANSWERS:
            self.do_answer(TAP_ANSWERS[action])
            return
        elif action == 'undo':
            self.do_undo()
            return
        elif action in ('right', 'wrong'):
            self.do_guess(action == 'right')
            return
        elif action == 'more':
            self.pick_page += 1
        elif action.startswith('pick:') or action.startswith('chip:'):
            self.finish(int(action[5:]), 'picked')
            return
        elif action == 'type':
            self.open_keyboard()
        elif action == 'skip':
            self.skip_learning()
            return
        elif action.startswith('key:'):
            self.type_key(action[4:])
            self.update_suggestions()
        elif action == 'save':
            if self.name.strip():
                if self.exact is not None:
                    self.finish(self.exact, 'picked')
                else:
                    self.teach(self.name.strip())
                return
        elif action == 'cancel':
            self.screen = 'pick'
        self.redraw()

    def type_key(self, k):
        if k == 'BS':
            self.name = self.name[:-1]
        elif k == ' ':
            if self.name and not self.name.endswith(' '):
                self.name += u' '
        elif len(self.name) < 28:
            start = not self.name or self.name[-1] in u' -'
            self.name += (k.upper() if start else k.lower())

    # ------------------------------------------------------------ text for the screens
    def title_info(self):
        s = self.stats()
        info = u'I know %s things' % thousands(self.model.n)
        if s['games']:
            info += DOT + u'Games %d%sMe %d%sYou %d' % (s['games'], DOT, s['me'], DOT,
                                                       s['you'])
        return info

    def last_line(self):
        lg = self.store.last_game()
        if not lg:
            return u''
        return u'Last time: %s in %d questions' % (lg[0], lg[1])

    def question_number(self):
        g = self.game
        k = 1 if g.kind_answer not in ('unset', None) else 0
        return len(g.asked) + 1 + k

    def contradiction_lines(self):
        out = []
        for q, v, p in self.contra:
            out.append(u'You said %s to "%s" Most people say %s.'
                       % (ANSWER_WORDS[v], self.model.qtext[q], u'Yes' if p >= 0.5 else u'No'))
        return out

    def menu_line(self):
        s = self.stats()
        avg = (s['qsum'] / float(s['me'])) if s['me'] else 0.0
        return (u'Games %d%sMe %d%sYou %d%sI know %s things%sAvg %.1f questions'
                % (s['games'], DOT, s['me'], DOT, s['you'], DOT, thousands(self.model.n),
                   DOT, avg))

    def save_label(self):
        if self.exact is not None and self.name.strip():
            return u'Save: %s' % self.model.names[self.exact]
        return u'Save'

    # ------------------------------------------------------------ drawing
    def make_bg(self):
        s = cairo.ImageSurface(cairo.FORMAT_RGB24, W, H)
        cr = cairo.Context(s)
        g = cairo.LinearGradient(0, 0, 0, H)
        g.add_color_stop_rgb(0, *BG_TOP)
        g.add_color_stop_rgb(1, *BG_BOT)
        cr.set_source(g)
        cr.paint()
        return s

    def on_expose(self, widget, event):
        cr = widget.window.cairo_create()
        try:
            self.render(self.backcr)
            cr.set_source_surface(self.back, 0, 0)
            cr.paint()
        except Exception as e:
            log('draw error: %r' % (e,))
        return False

    def button(self, cr, x, y, w, h, label, colour, action, size=40, sub=None):
        rrect(cr, x, y, w, h, 18)
        cr.set_source_rgb(*colour)
        cr.fill_preserve()
        cr.set_source_rgba(1, 1, 1, 0.18)
        cr.set_line_width(2)
        cr.stroke()
        bold(cr)
        if sub:
            text_block(cr, label, x + 10, y + 8, w - 20, h * 0.62, size, 20, WHITE, 1)
            plain(cr)
            text_block(cr, sub, x + 10, y + h * 0.58, w - 20, h * 0.34, 22, 14, GREY, 1)
        else:
            text_block(cr, label, x + 10, y, w - 20, h, size, 18, WHITE, 2)
        self.buttons.append((x, y, w, h, action))

    def row(self, cr, ry, items):
        """items: [(width or None, label, colour, action[, sub])]; None widths share the rest."""
        y, h = ry
        fixed = sum([it[0] for it in items if it[0]])
        flex = [it for it in items if not it[0]]
        gaps = M * (len(items) + 1)
        fw = (W - gaps - fixed) / float(len(flex)) if flex else 0
        x = M
        for it in items:
            w = it[0] or fw
            if it[2] is not None:
                sub = it[4] if len(it) > 4 else None
                self.button(cr, int(x), y, int(w), h, it[1], it[2], it[3], 40 if not sub
                            else 38, sub)
            x += w + M

    def header(self, cr, label=None, pips=True):
        bold(cr)
        cr.set_font_size(34)
        cr.set_source_rgb(*CYAN)
        cr.move_to(M + 8, 66)
        cr.show_text('20Q')
        if label:
            plain(cr)
            cr.set_font_size(26)
            cr.set_source_rgb(*GREY)
            cr.move_to(M + 96, 64)
            cr.show_text(u_str(label))
        if pips and self.game:
            n = self.game.count
            for i in range(30 if n > 20 else 20):
                cx = 330 + i * (30 if n <= 20 else 20)
                cr.new_path()                 # no line from the previous text/pip
                cr.arc(cx, 56, 9 if n <= 20 else 7, 0, 6.2832)
                if i < n:
                    cr.set_source_rgb(*CYAN)
                    cr.fill()
                else:
                    cr.set_source_rgba(1, 1, 1, 0.25)
                    cr.set_line_width(2)
                    cr.stroke()
        self.button(cr, 1064, M, 200, 80, 'Menu', C_DIM, 'menu', 30)

    def render(self, cr):
        self.buttons = []
        cr.set_source_surface(self.bg, 0, 0)
        cr.paint()
        getattr(self, 'draw_' + self.screen)(cr)
        if self.menu:
            self.draw_menu(cr)

    def draw_title(self, cr):
        bold(cr)
        text_block(cr, '20 Questions', 40, 50, 1200, 140, 110, 60, CYAN, 1)
        plain(cr)
        text_block(cr, TITLE_TEXT, 90, 200, 1100, 130, 44, 28, WHITE)
        text_block(cr, self.title_info(), 90, 340, 1100, 50, 28, 18, GREY, 1)
        last = self.last_line()
        if last:
            text_block(cr, last, 90, 390, 1100, 44, 26, 18, GREY, 1)
        self.row(cr, ROW_B, [(SMALL, 'Quit', C_DIM, 'quit'), (None, '', None, None),
                             (WIDE, 'Start', C_GO, 'start')])
        if self.quit_armed:
            self.buttons = [b for b in self.buttons if b[4] != 'quit']
            self.button(cr, M, ROW_B[0], SMALL, ROW_B[1], 'Tap again to quit', C_NO, 'quit', 30)

    def draw_kind(self, cr):
        self.header(cr, 'Question 1', pips=False)
        bold(cr)
        text_block(cr, 'What are you thinking of?', 40, 150, 1200, 260, 84, 44, WHITE, 2)
        for ry, items in ((ROW_A, KIND_ROW_A), (ROW_B, KIND_ROW_B)):
            self.row(cr, ry, [(None, lab, C_NAME if k is not None else C_DIM,
                               'kind:%s' % ('-' if k is None else k), sub)
                              for lab, k, sub in items])

    def draw_ask(self, cr):
        self.header(cr, 'Question %d' % self.question_number())
        if self.toast:
            plain(cr)
            text_block(cr, self.toast, 40, 104, 1200, 44, 30, 20, GREY, 1)
        bold(cr)
        text_block(cr, self.model.qtext[self.qid], 40, 150, 1200, 280, 76, 40, WHITE)
        self.row(cr, ROW_A, [(None, 'Probably not', C_PNOT, 'probnot'),
                             (None, "Don't know", C_UNSURE, 'unsure'),
                             (None, 'Probably', C_PROB, 'probably')])
        self.row(cr, ROW_B, [(SMALL, 'Undo', C_DIM if self.game.can_undo() else None, 'undo'),
                             (WIDE, 'No', C_NO, 'no'), (WIDE, 'Yes', C_YES, 'yes')])

    def draw_guess(self, cr):
        self.header(cr, 'My guess')
        plain(cr)
        text_block(cr, 'After %d questions, I think it is...' % self.game.count,
                   40, 112, 1200, 56, 40, 24, GREY, 1)
        bold(cr)
        desc = self.describe(self.guess_oid)
        text_block(cr, self.model.names[self.guess_oid], 40, 172, 1200,
                   180 if desc else 250, 110, 48, CYAN, 2)
        if desc:
            plain(cr)
            text_block(cr, desc, 60, 356, 1160, 76, 30, 20, GREY, 2)
        self.row(cr, ROW_B, [(SMALL, 'Undo', C_DIM, 'undo'),
                             (WIDE, 'No', C_NO, 'wrong'), (WIDE, 'Yes!', C_YES, 'right')])

    def draw_won(self, cr):
        self.header(cr, 'I win!', pips=False)
        bold(cr)
        text_block(cr, 'Got it!', 40, 100, 1200, 80, 80, 48, CYAN, 1)
        text_block(cr, self.model.names[self.game.won], 40, 180, 1200, 100, 72, 40, WHITE, 1)
        plain(cr)
        y = 284
        desc = self.describe(self.game.won)
        if desc:
            text_block(cr, desc, 60, y, 1160, 64, 26, 18, GREY, 2)
            y += 66
        s = self.stats()
        text_block(cr, u'In %d questions%sScore: me %d, you %d'
                   % (self.game.count, DOT, s['me'], s['you']), 40, y, 1200, 44, 30, 20,
                   WHITE, 1)
        y += 48
        for line in self.contradiction_lines():
            text_block(cr, line, 40, y, 1200, 36, 24, 16, GREY, 1)
            y += 36
        self.row(cr, ROW_B, [(None, '', None, None), (WIDE, 'Play again', C_GO, 'again')])

    def draw_pick(self, cr):
        bold(cr)
        text_block(cr, 'You stumped me! What was it?', 40, 40, 1000, 110, 60, 36, CYAN, 1)
        self.header_menu_only(cr)
        names = self.candidates()
        per = 9
        pages = max(1, (len(names) + per - 1) // per)
        page = self.pick_page % pages
        shown = names[page * per:(page + 1) * per]
        cw = (W - 4 * M) / 3
        for i, oid in enumerate(shown):
            x = M + (i % 3) * (cw + M)
            y = 176 + (i // 3) * 136
            self.button(cr, x, y, cw, 120, self.model.names[oid], C_NAME, 'pick:%d' % oid, 34)
        self.row(cr, ROW_B, [(SMALL, 'Skip', C_DIM, 'skip'),
                             (WIDE, 'More names (%d/%d)' % (page + 1, pages), C_UNSURE, 'more'),
                             (WIDE, 'Something else...', C_GO, 'type')])

    def header_menu_only(self, cr):
        self.button(cr, 1064, M, 200, 80, 'Menu', C_DIM, 'menu', 30)

    KEYS = ['QWERTYUIOP', 'ASDFGHJKL\'', 'ZXCVBNM-.']

    def draw_keyboard(self, cr):
        plain(cr)
        text_block(cr, 'What were you thinking of?', 40, 10, 1000, 46, 32, 20, GREY, 1)
        self.header_menu_only(cr)
        fy, fh = KB_FIELD
        rrect(cr, 40, fy, 1000, fh, 14)
        cr.set_source_rgba(1, 1, 1, 0.08)
        cr.fill()
        bold(cr)
        text_block(cr, self.name + u'_', 60, fy, 960, fh, 52, 28, WHITE, 1)
        cy, ch = KB_CHIPS
        for i, oid in enumerate(self.suggest[:4]):
            self.button(cr, M + i * (CHIP_W + M), cy, CHIP_W, ch, self.model.names[oid],
                        C_CHIP, 'chip:%d' % oid, 30)
        kw = (W - 11 * M) / 10.0
        for r, keys in enumerate(self.KEYS):
            for i, k in enumerate(keys):
                x = M + i * (kw + M)
                self.button(cr, int(x), KB_ROWS[r], int(kw), KB_KEY_H, k, C_NAME, 'key:' + k, 44)
        x = M + 9 * (kw + M)
        self.button(cr, int(x), KB_ROWS[2], int(kw), KB_KEY_H, 'Del', C_DIM, 'key:BS', 32)
        self.row(cr, ROW_B, [(SMALL, 'Cancel', C_DIM, 'cancel'),
                             (WIDE, 'Space', C_NAME, 'key: '),
                             (WIDE, self.save_label(), C_YES if self.name.strip() else C_DIM,
                              'save')])

    def draw_thanks(self, cr):
        bold(cr)
        text_block(cr, 'Thanks! I will remember', 40, 110, 1200, 90, 60, 36, GREY, 1)
        text_block(cr, self.thanks_name, 40, 210, 1200, 150, 90, 40, CYAN, 2)
        plain(cr)
        text_block(cr, u'Now I know %s things.' % thousands(self.model.n),
                   40, 370, 1200, 50, 30, 20, GREY, 1)
        self.header_menu_only(cr)
        self.row(cr, ROW_B, [(None, '', None, None), (WIDE, 'Play again', C_GO, 'again')])

    def draw_menu(self, cr):
        self.buttons = []                       # the menu is modal
        cr.set_source_surface(self.bg, 0, 0)      # opaque: nothing shows through
        cr.paint()
        bold(cr)
        text_block(cr, 'Paused', 40, 60, 1200, 100, 80, 40, CYAN, 1)
        plain(cr)
        text_block(cr, self.menu_line(), 40, 200, 1200, 60, 34, 20, WHITE, 1)
        text_block(cr, 'The game also ends by itself after %d minutes.' % (SECONDS // 60)
                   if SECONDS else '', 40, 270, 1200, 50, 26, 18, GREY, 1)
        self.row(cr, ROW_B, [(SMALL, 'Tap again to quit' if self.quit_armed else 'Quit',
                              C_NO if self.quit_armed else C_DIM, 'quit'),
                             (WIDE, 'New game', C_UNSURE, 'newgame'),
                             (WIDE, 'Resume', C_GO, 'resume')])


class Demo(object):
    """Scripted run for the emulator (DESIGN 7.11): plays through every screen, taking
    screenshots. Works without GTK too (tests call step() until it returns False).

    Game 1: the player thinks of Q20_DEMO_TARGET (default Aladdin), answers the kind
    screen with its kind and every question from the model; it must be won. Game 2:
    contradictory answers, so it gives up; the player types ZORBLAX (screenshots of the
    empty and the typed keyboard, suggestions visible) and saves. Then the menu and Quit
    (two taps). PASS needs game 1 won and Zorblax known after a Store reopen. Taps go
    through Q20App.tap(), the same path as touch."""

    def __init__(self, app):
        self.app = app
        self.step_n = 0
        m = app.model
        self.target = None
        want = SR.normalize(DEMO_TARGET)
        for o, n in enumerate(m.names):
            if SR.normalize(n) == want:
                self.target = o
                break
        if self.target is None:
            log('demo: %s is not in the database' % DEMO_TARGET)
        self.seen = set()
        self.games = 0
        self.won_first = False

    def snap(self, name):
        if name not in self.seen:
            self.seen.add(name)
            if gtk is not None:
                while gtk.events_pending():
                    gtk.main_iteration(False)
            self.app.shot(name)

    def answer_for(self, qid):
        p = self.app.model.p(self.target, qid)
        if p >= 0.7:
            return 'yes'
        if p >= 0.55:
            return 'probably'
        if p > 0.45:
            return 'unsure'
        if p > 0.3:
            return 'probnot'
        return 'no'

    def tick(self):
        return self.step()

    def check(self):
        """PASS if game 1 was won and the new thing is known after reopening the DB."""
        a = self.app
        ok = self.won_first
        try:
            st = ST.Store(a.db_path, a.base_path, log).open()
            try:
                m = st.load_model()
                ix = st.name_search()
                ok = ok and ix.exact(DEMO_NEW) is not None
            finally:
                st.close()
        except Exception as e:
            log('demo check failed: %r' % (e,))
            ok = False
        return ok

    def step(self):
        a = self.app
        if a.quitting:
            return False
        self.step_n += 1
        if self.step_n > 600 or self.target is None:
            log('demo: gave up (step %d)' % self.step_n)
            a.quit()
            return False
        if a.menu:
            self.snap('menu')
            a.tap('quit')
            if not a.quitting:
                self.snap('menu_quit_armed')
                a.tap('quit')
            return False
        s = a.screen
        if s == 'title':
            self.snap('title')
            if self.games == 2:
                a.result['PASS'] = 'PASS' if self.check() else 'FAIL'
                a.result['SCREENS'] = ','.join(a.shots)
                log('demo result: %s' % a.result['PASS'])
                a.tap('menu')
            else:
                a.tap('start')
        elif s == 'kind':
            self.snap('kind')
            if self.games == 0:
                a.tap('kind:%d' % a.model.kind[self.target])
            else:
                a.tap('kind:-')
        elif s == 'ask':
            self.snap('ask' if not a.toast else 'ask_after_wrong_guess')
            if self.games == 0:
                a.tap(self.answer_for(a.qid))
            else:
                a.tap('no' if len(a.game.asked) % 2 else 'yes')
        elif s == 'guess':
            self.snap('guess')
            a.tap('right' if a.guess_oid == self.target and self.games == 0 else 'wrong')
        elif s == 'won':
            self.snap('won')
            self.games += 1
            self.won_first = self.won_first or self.games == 1
            a.tap('again')
        elif s == 'pick':
            self.snap('pick')
            if self.games == 0:          # game 1 must be won: count it as a failure
                self.games = 1
            a.tap('type')
        elif s == 'keyboard':
            if not a.name:
                self.snap('keyboard_empty')
            if len(a.name) < len(DEMO_NEW):
                a.tap('key:' + DEMO_NEW[len(a.name)])
            else:
                self.snap('keyboard_typed')
                a.tap('save')
        elif s == 'thanks':
            self.snap('thanks')
            self.games += 1
            a.screen = 'title'
            a.redraw()
        return True


def main():
    if gtk is None or cairo is None:
        print('PyGTK and pycairo are required')
        sys.exit(1)
    log('q20 v2 start (mode=%s, cap=%ss, db=%s, base=%s)' % (MODE, SECONDS, DB_PATH, DB_BASE))
    Q20App()
    gtk.main()


if __name__ == '__main__':
    main()
