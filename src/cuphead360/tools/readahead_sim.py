#!/usr/bin/env python3
"""readahead_sim.py: the console's texture memory and read-ahead replayed from a level's drawn trace, per policy.

    readahead_sim.py LEVEL[,LEVEL...] [--room 190[,170,...]] [--policy p0,p5,...] [--usb 15.8] [--why]

The traces are tools/level_textures.py's (work/leveltex/drawn_<Level>.txt); the learned lists console/learned's, by the
level's scene (work/t57/level_scenes.txt: "<Level> <scene>" lines, from a sweep_levels.py run's rows). This chose the
console's rules of 2026-12-02: p6 everywhere and p5 (the warm start) for the scenes console/readahead.txt names.

Models console/xsdk/main.cpp's Renderer as of 068021a:
  - room: decoded page bytes (textures) at most ROOM MB; a load that doesn't fit makes room first (make_image ->
    release_unused: pages not drawn in the last 2 frames, oldest (last use + reload credit) first);
  - the loader: one thread; the frames' own pages first (drawn ring), then read-ahead (pre ring, 8 MB in flight at most);
    a page costs stored MB / usb + decoded MB / decode;
  - asks (the trace's A lines, wanted 1): a loaded page asked for counts as used 3 frames ago; an unloaded one goes to
    the backlog, fed while room can be made (feed_prefetch: release_aged, pages older than AHEAD_AGE + credit);
  - reload credit: RELOAD_CREDIT frames younger per reload, RELOAD_CAP reloads at most;
  - the scene's first seconds: at the load's last stage (S x 0) the pages the level drew in its first 120 play frames are
    read under the hold, as learn_begin/first do (the level's own trace stands in for its learned list);
  - a frame waits for every page it draws that isn't loaded; frames marked loading wait without counting.
  - each level begins with nothing loaded. On the console the scene before's pages fill the memory, and every rule takes
    room from them first (scene_read_ahead makes them old as the load's read-ahead begins); the warm start too since the
    forty-eighth run, which showed it reading nothing while it was allowed free room only (release_for_warm).
Counts per level and policy: frames that waited (hitches), the wait in all, pages read on demand / ahead / again.

Policies (the read-ahead's room and the on-demand victims); p5 and p6 are what the console does since 2026-12-02, the
others the ideas tried on the way (all worse somewhere: the learned schedule's guesses from other plays cost room and the
drive's time; next use from this play's history went stale):
  p0   the console's: read-ahead takes room only from pages not used for AHEAD_AGE (180) frames + credit
  p1   p0 with AHEAD_AGE 60
  p2   next use: each loaded page's next use is predicted from this play's own history (a page drawn again after a gap
       is expected again one gap after its last use; a page in use, drawn within ACTIVE frames, now; one never seen
       again since its first drawing: not expected, oldest first). Room is made from the page expected latest, for the
       read-ahead only if that page isn't expected before the asked page (now + LEAD frames) and isn't in use; for a
       frame's own page as before but in the same order.
  p4   the learned schedule: the level's learned pages read under the hold and, in play, WINDOW frames before their frame
  p5   the warm start: the level's learned pages (not the player's art) read under the hold into free room only, the first
       to give way until drawn (the latest expected first); with p6's credit
  p6   p0 with a reload's credit only for a page drawn before it was let go
  p7   p5 with the rest of the learned atlases' pages after the list
  p8   p5, and the read-ahead never makes room from the player's art (the player, chalice and weapon atlases)
  p9   p6 with p8's rule (no warm start)
  oracle  eviction by each page's real next use (the trace's future): a bound, not a policy
"""
import argparse, collections, os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import level_textures as lt  # noqa: E402
import texture_cache_sim as tcs  # noqa: E402

RELOAD_CREDIT, RELOAD_CAP, PRE_CAP, PAGE_MAX = 240, 2, 8 << 20, 4 << 20
FIRST_FRAMES = 120
NEVER = 1 << 40


class Page:
    __slots__ = ('bytes', 'stored', 'res', 'last', 'reloads', 'loaded_once', 'pre', 'busy', 'drawn', 'first',
                 'ep_end', 'gap', 'asked_at')

    def __init__(self, stored, n):
        self.stored, self.bytes = stored, n
        self.res = False
        self.last = -NEVER
        self.reloads = 0
        self.loaded_once = False
        self.pre = False      # in the backlog
        self.busy = None      # 'drawn' / 'pre' when queued or being read
        self.drawn = False    # drawn at least once this play
        self.first = -1       # first frame drawn
        self.ep_end = -NEVER  # the end of its last run of drawn frames
        self.gap = 0          # its last gap between runs (0: none seen)
        self.asked_at = -NEVER


class Sim:
    def __init__(self, a, policy, room_mb, pages):
        self.a, self.policy = a, policy
        self.room = room_mb << 20
        self.pages = pages
        self.bytes = 0
        self.res = set()
        self.frame = 0
        self.t = 0.0
        self.cur = None             # (id, done, kind)
        self.qd = collections.deque()
        self.qp = collections.deque()
        self.backlog = collections.deque()
        self.sched = collections.deque()     # p4: the learned schedule's asks, read only when nothing more urgent waits
        self.st = collections.Counter()
        self.waits = []
        self.hold = False
        self.age = 60 if policy == 'p1' else 180

    # ---------------------------------------------------------------- predictions
    def credit(self, p):
        return min(p.reloads, RELOAD_CAP) * RELOAD_CREDIT

    def true_next(self, i):
        """The oracle: the frame this page is really drawn next (from the trace's future)."""
        lst = self.future.get(i)
        if not lst:
            return NEVER
        import bisect
        k = bisect.bisect_right(lst, self.frame)
        return lst[k] if k < len(lst) else NEVER

    def next_use(self, p):
        """p2: the frame this page is expected to be drawn next."""
        if self.frame - p.last <= self.a.active:
            return self.frame
        if p.asked_at >= self.frame - 30 and p.asked_at > p.last:
            return self.frame + self.a.lead        # asked for: expected soon
        if p.gap:
            due = p.last + p.gap
            return max(due, self.frame + 1)
        return NEVER - (self.frame - p.last)       # never seen again: the oldest furthest

    # ---------------------------------------------------------------- room
    def player_art(self, i):
        c = getattr(self, 'pa_cache', None)
        if c is None:
            c = self.pa_cache = {}
        if i not in c:
            c[i] = re.match(SCHEDULE_SKIP, getattr(self, 'keyname', {}).get(i, '')) is not None
        return c[i]

    def victims(self, ahead, asked=None):
        """Loaded pages that may go, best first."""
        out = []
        self.vcat = {}
        for i in self.res:
            p = self.pages[i]
            if self.frame - p.last <= 2:
                continue
            if self.policy == 'oracle':
                nu = self.true_next(i)
                if ahead and asked is not None and nu <= asked:
                    continue
                out.append((-nu, i))
                continue
            if self.policy == 'p4':
                lf = self.lframe.get(i)
                pf = self.frame - self.play_start
                recent = self.frame - max(p.last, p.asked_at) <= self.age
                if not p.drawn and lf is None and not recent:
                    out.append((0, p.last, i))                 # another scene's leftover
                    self.vcat[i] = 'leftover'
                    continue
                if not p.drawn and lf is not None and not recent:
                    if lf + self.a.window * 2 < pf:
                        out.append((0, p.last, i))             # its time passed without a drawing: another play's
                        self.vcat[i] = 'passed'
                        continue
                    if ahead and (lf <= pf + self.a.window or (asked is not None and lf <= asked + self.a.margin)):
                        continue                               # due soon (or before the asked page): kept from the read-ahead
                    out.append((1, -lf, i))                    # read ahead, expected later: the latest first
                    self.vcat[i] = 'later'
                    continue
                if ahead and self.frame - (p.last + self.credit(p)) <= self.age:
                    continue
                out.append((2, p.last + self.credit(p), i))
                self.vcat[i] = 'drawn' if p.drawn else 'recent'
                continue
            if self.policy in ('p0', 'p1', 'p5', 'p6', 'p7', 'p8', 'p9'):
                if ahead and self.frame - (p.last + self.credit(p)) <= self.age:
                    continue
                if ahead and self.policy in ('p8', 'p9') and self.player_art(i):
                    continue
                out.append((p.last + self.credit(p), i))
            else:
                nu = self.next_use(p)
                if ahead:
                    if self.frame - p.last <= self.a.active:
                        continue
                    if nu <= self.frame + self.a.lead:
                        continue
                out.append((-nu, i))
        out.sort()
        return [x[-1] for x in out]

    def make_room(self, need, ahead, asked=None):
        if self.bytes + need <= self.room:
            return True
        for i in self.victims(ahead, asked):
            if self.bytes + need <= self.room:
                break
            p = self.pages[i]
            self.res.discard(i)
            p.res = False
            if getattr(self, 'evcat', None) is not None:
                self.evcat[(getattr(self, 'vcat', {}).get(i, '?'), 'ahead' if ahead else 'demand', 'drawn' if p.drawn else 'undrawn')] += 1
            self.bytes -= p.bytes
            self.st['let go'] += 1
        return self.bytes + need <= self.room

    # ---------------------------------------------------------------- loader
    def job_ms(self, p):
        return p.stored / (self.a.usb * 1048.576) + p.bytes / (self.a.decode * 1048.576)

    def complete(self, i, kind):
        p = self.pages[i]
        p.busy = None
        if p.res:
            return
        self.make_room(p.bytes, False)
        if p.last < self.frame:
            p.last = self.frame                 # make_image: in use from its load
        p.res = True
        self.res.add(i)
        self.bytes += p.bytes
        self.st['loaded'] += 1
        if p.loaded_once:
            self.st['read again'] += 1
            p.reloads += 1
        if self.policy not in ('p5', 'p6', 'p7', 'p8', 'p9'):
            p.loaded_once = True                # p5: a reload earns credit only if the page was drawn before
        if kind == 'drawn':
            self.st['on demand'] += 1
        else:
            self.st['ahead'] += 1

    def advance(self, until):
        while True:
            if self.cur is not None:
                i, done, kind = self.cur
                if done > until:
                    return
                self.t = done
                self.cur = None
                self.complete(i, kind)
            q = self.qd if self.qd else self.qp
            if not q:
                self.t = max(self.t, until)
                return
            i = q.popleft()
            p = self.pages[i]
            if p.res or p.busy is None:
                continue
            self.cur = (i, max(self.t, 0) + self.job_ms(p), p.busy)

    def inflight_pre(self):
        b = sum(self.pages[i].bytes for i in self.qp if self.pages[i].busy == 'pre')
        if self.cur is not None and self.cur[2] == 'pre':
            b += self.pages[self.cur[0]].bytes
        return b

    def inflight(self):
        b = sum(self.pages[i].bytes for i in list(self.qp) + list(self.qd) if self.pages[i].busy)
        if self.cur is not None:
            b += self.pages[self.cur[0]].bytes
        return b

    def feed(self):
        self.feed_urgent()
        if self.backlog:
            return
        while self.sched:
            i = self.sched[0]
            p = self.pages[i]
            if p.res or p.busy or p.drawn:
                self.sched.popleft()
                continue
            if self.cur is not None or self.qd or self.qp:
                return                          # the loader busy: the schedule waits for an idle moment
            asked = self.lframe.get(i, 0)
            if not self.make_room(self.inflight() + PAGE_MAX, True, asked):
                self.st['schedule held'] += 1
                return
            self.sched.popleft()
            p.busy = 'sched'
            self.qp.append(i)
            return                              # one at a time

    def feed_urgent(self):
        while self.backlog:
            i = self.backlog[0]
            p = self.pages[i]
            if p.res or p.busy:
                self.backlog.popleft()
                p.pre = False
                continue
            if self.inflight_pre() > PRE_CAP:
                return
            asked = self.true_next(i) if self.policy == 'oracle' else (self.lframe.get(i, self.frame - self.play_start) if self.policy == 'p4' else None)
            if not self.make_room(self.inflight() + PAGE_MAX, True, asked):
                self.st['held back'] += 1
                return
            self.backlog.popleft()
            p.pre = False
            p.busy = 'pre'
            self.qp.append(i)

    def ask(self, i, fr):
        p = self.pages[i]
        p.asked_at = fr
        if p.res:
            if self.frame - p.last > 3:
                p.last = self.frame - 3
            return
        if p.busy or p.pre or len(self.backlog) >= 1024:
            return
        p.pre = True
        self.backlog.append(i)

    def draw(self, ids, now):
        for i in ids:
            p = self.pages[i]
            if self.frame - p.last > 1:
                if p.drawn and self.frame - p.ep_end > 1:
                    p.gap = self.frame - p.ep_end
            p.last = self.frame
            p.ep_end = self.frame
            if p.res:
                p.loaded_once = True
            if not p.drawn:
                p.drawn = True
                p.first = self.frame
        missing = [i for i in ids if not self.pages[i].res]
        if not missing:
            return now
        if getattr(self, 'why', None) is not None:
            for i in missing:
                p = self.pages[i]
                kind = 'reload' if p.loaded_once else 'cold'
                if getattr(self, 'miss_atlas', None) is not None:
                    k = self.keyname.get(i, '?')
                    m = re.match(r'bundles_atlas_(\w+?)_CAB-', k)
                    self.miss_atlas[m.group(1) if m else k.split('_')[0]] += 1
                lead = self.frame - p.asked_at if p.asked_at > -NEVER else None
                if p.busy:
                    how = 'being read'
                elif p.pre:
                    how = 'held back'
                elif lead is None:
                    how = 'never asked'
                else:
                    how = 'asked, not queued'
                self.why[(kind, how)] += 1
                if lead is not None and kind == 'cold':
                    self.leads.append(lead)
        for i in missing:
            p = self.pages[i]
            if self.cur is not None and self.cur[0] == i:
                continue
            if p.busy in ('pre', 'sched'):
                try:
                    self.qp.remove(i)
                except ValueError:
                    pass
            if p.busy != 'drawn':
                p.busy = 'drawn'
                self.qd.append(i)
        if self.a.preempt and self.cur is not None and self.cur[2] == 'sched':
            ci, done, kind = self.cur
            chunk_ms = (256 << 10) / (self.a.usb * 1048.576)
            if done > now + chunk_ms and ci not in missing:
                # the schedule's read yields at its next chunk; it goes back to the queue's end
                self.cur = None
                self.t = max(self.t, now) + chunk_ms
                cp = self.pages[ci]
                cp.busy = None
                self.st['yielded'] += 1
        t = now
        while any(not self.pages[i].res for i in missing):
            nxt = self.cur[1] if self.cur is not None else t
            self.advance(max(nxt, t))
            t = max(t, self.t)
            if self.cur is None and not self.qd and not self.qp:
                break
        return t

    def drain(self, now):
        while self.cur is not None or self.qd or self.qp or self.backlog:
            before = (self.cur, len(self.qp), len(self.backlog))
            self.advance(self.cur[1] if self.cur is not None else now)
            now = max(now, self.t)
            self.feed()
            if (self.cur, len(self.qp), len(self.backlog)) == before:
                break
        return now

    def run(self, ev, first_pages):
        self.lframe = {i: lf for lf, i in getattr(self, 'learned', [])}
        self.lorder = list(getattr(self, 'learned', []))
        self.play_start = 0
        self.lnext = 0
        self.future = collections.defaultdict(list)
        for e in ev:
            if e[0] == 'F' and not e[2]:
                for i in e[3]:
                    self.future[i].append(e[1])
        now = 0.0
        frame_ms = 1000.0 / 60
        for e in ev:
            k = e[0]
            if k == 'S':
                if e[2] == 0:
                    self.hold = True
                    for i in first_pages:   # the first seconds' pages under the hold (first/release_for_first)
                        self.ask(i, e[1])
                    if self.policy == 'p7' and not getattr(self, 'warm_list', None):
                        # the learned pages first, then every other page of the same atlases (in key order)
                        atl = set()
                        for lf, i in self.learned:
                            m = re.match(r'(bundles_atlas_\w+?_CAB-[0-9a-f]+)', self.keyname.get(i, ''))
                            if m:
                                atl.add(m.group(1))
                        seen = set(i for _, i in self.learned)
                        extra = sorted((k, i) for i, k in self.keyname.items() if i in self.pages and i not in seen
                                       and any(k.startswith(a) for a in atl))
                        last = self.learned[-1][0] if self.learned else 0
                        self.warm_list = list(self.learned) + [(last + 1 + n, i) for n, (k, i) in enumerate(extra)]
                    if self.policy in ('p5', 'p7', 'p8'):
                        # the warm start: the level's own learned pages, in order, decoded into free room under the hold
                        # (the hold waits for them; nothing is let go for them)
                        free = self.room - (self.a.reserve << 20)
                        # --warm-cap: at most this many MB (the console's warm start got 23-64 MB in the forty-ninth
                        # run: the player's art and the load's asks hold the rest of its memory)
                        cap = (getattr(self.a, 'warm_cap', 0) or 0) << 20
                        got = 0
                        for lf, i in (self.warm_list if self.policy == 'p7' else self.learned):
                            p = self.pages.get(i)
                            if p is None or p.res:
                                continue
                            if self.bytes + p.bytes > free or (cap and got + p.bytes > cap):
                                continue
                            got += p.bytes
                            p.res = True
                            self.res.add(i)
                            self.bytes += p.bytes
                            p.last = e[1] - 100000 - lf        # not drawn yet: the first to give way, the latest expected first
                            self.st['warm'] += 1
                    if self.policy == 'p4':
                        budget = self.a.hold_mb << 20
                        for lf, i in self.learned:
                            p = self.pages.get(i)
                            if p is None:
                                continue
                            if budget < p.bytes:
                                break
                            budget -= p.bytes
                            self.ask(i, e[1])
                    self.feed()
                if e[2] == 2:
                    for i in self.backlog:
                        self.pages[i].pre = False
                    self.backlog.clear()
            elif k == 'A':
                _, fr, i, wanted = e
                if wanted and i in self.pages:
                    self.ask(i, fr)
                    if not self.hold:
                        self.feed()
            elif k == 'F':
                _, fr, loading, ids = e
                ids = [i for i in ids if i in self.pages]
                self.frame = fr
                self.advance(now)
                self.feed()
                if self.hold and not loading:
                    self.play_start = fr
                    self.lnext = 0
                    now = self.drain(now)
                    now = max(now, self.draw(ids, now))
                    self.hold = False
                    now += frame_ms
                    continue
                if self.policy == 'p4' and not loading and self.lorder and not self.a.no_play_schedule:
                    pf = fr - self.play_start
                    idle = self.cur is None and not self.qd and not self.qp
                    while self.lnext < len(self.lorder) and self.lorder[self.lnext][0] <= pf + self.a.window:
                        if self.a.idle_only and not idle:
                            break
                        lf, i = self.lorder[self.lnext]
                        self.lnext += 1
                        p = self.pages.get(i)
                        if p is not None and not p.drawn and not p.res and not p.busy:
                            self.sched.append(i)
                    self.feed()
                t = self.draw(ids, now)
                if t > now and not loading:
                    self.waits.append((fr, t - now))
                now = max(now, t) + frame_ms
        return self


LEARNED_BY_LEVEL = {}
# The player's own art (whoever plays, whatever they carry): not scheduled from other plays' lists.
SCHEDULE_SKIP = r'bundles_atlas_(player|chalice|weapon)'


def learned_for(level, keys, sizes):
    """The console's learned list (console/learned) that names most of this trace's pages: [(frame, page id)]."""
    if level in LEARNED_BY_LEVEL:
        return LEARNED_BY_LEVEL[level]
    byk = {}
    for i, k in keys.items():
        byk[k] = i
    best, best_n = None, 0
    d = os.path.join(ROOT, 'console', 'learned')
    scenes = dict(ln.split() for ln in open(os.path.join(ROOT, 'work', 't57', 'level_scenes.txt')) if ln.strip())
    want = scenes.get(level)
    for f in os.listdir(d):
        if want and f != want + '.txt':
            continue
        rows = []
        for ln in open(os.path.join(d, f), encoding='utf-8'):
            q = ln.split()
            if len(q) == 2 and q[1] in byk and sizes.get(q[1]):
                if SCHEDULE_SKIP and re.match(SCHEDULE_SKIP, q[1]):
                    continue
                rows.append((int(q[0]), byk[q[1]]))
        if len(rows) > best_n:
            best, best_n = rows, len(rows)
    LEARNED_BY_LEVEL[level] = sorted(best or [])
    return LEARNED_BY_LEVEL[level]


KEYS = {}


def load(level, sizes):
    path = os.path.join(lt.OUT, 'drawn_%s.txt' % level)
    rng = lt.level_range(level)
    keys = {e[1]: e[2] for e in tcs.read_trace(path, -1, -1) if e[0] == 'K'}
    KEYS[level] = keys
    ev = [e for e in tcs.read_trace(path, rng[0], rng[1]) if e[0] in 'SAF']
    pages = {}
    for i, k in keys.items():
        r = sizes.get(k)
        if r:
            pages[i] = r
    first, seen, start = [], set(), None
    for e in ev:
        if e[0] == 'F' and not e[2]:
            if start is None:
                start = e[1]
            if e[1] - start >= FIRST_FRAMES:
                break
            for i in e[3]:
                if i in pages and i not in seen:
                    seen.add(i)
                    first.append(i)
    return ev, pages, first, learned_for(level, keys, sizes)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('levels')
    ap.add_argument('--room', default='190')
    ap.add_argument('--policy', default='p0,p1,p2')
    ap.add_argument('--usb', type=float, default=15.8)
    ap.add_argument('--decode', type=float, default=170.0)
    ap.add_argument('--active', type=int, default=30, help='p2: frames since drawn that count as in use')
    ap.add_argument('--lead', type=int, default=60, help='p2: frames an asked page is expected within')
    ap.add_argument('--why', action='store_true')
    ap.add_argument('--window', type=int, default=300, help='p4: learned pages asked this many frames before their frame')
    ap.add_argument('--margin', type=int, default=60, help='p4: a read-ahead takes room from a page expected this much later')
    ap.add_argument('--hold-mb', type=int, default=96, help='p4: the learned pages read under the hold, MB')
    ap.add_argument('--idle-only', action='store_true', help='p4: learned asks only while the loader is idle')
    ap.add_argument('--preempt', action='store_true', help='p4: a schedule read yields within a 256 KB chunk to a page a frame waits for')
    ap.add_argument('--no-play-schedule', action='store_true', help='p4: the schedule only under the hold')
    ap.add_argument('--reserve', type=int, default=16, help='p5: MB the warm start leaves free')
    ap.add_argument('--hitch-ms', type=float, default=8.0, help='a frame waiting longer is a hitch')
    a = ap.parse_args()
    rows = tcs.pack_sizes()

    class Sizes(dict):
        def get(self, k, d=None):
            if k in self:
                return self[k]
            r = rows.get(tcs.fnv64(k))
            v = (r[0], max(r[1] - 28, 1)) if r else None
            self[k] = v
            return v
    sizes = Sizes()
    totals = collections.defaultdict(lambda: [0, 0.0])
    for level in a.levels.split(','):
        ev, sz, first, learned = load(level, sizes)
        for room in [int(x) for x in a.room.split(',')]:
            line = []
            for pol in a.policy.split(','):
                pages = {i: Page(s, n) for i, (s, n) in sz.items()}
                sim = Sim(a, pol, room, pages)
                sim.why = collections.Counter(); sim.leads = []; sim.evcat = collections.Counter()
                sim.miss_atlas = collections.Counter(); sim.keyname = KEYS.get(level, {})
                sim.learned = learned
                sim.run(ev, first)
                if a.why:
                    print('   missed pages by atlas:', dict(sim.miss_atlas.most_common(8)))
                    print('   %s %s: %s; cold asked lead (frames) median %s' % (level, pol, dict(sim.why.most_common()),
                          sorted(sim.leads)[len(sim.leads) // 2] if sim.leads else '-'))
                w = sim.waits
                hit = sum(1 for _, x in w if x > a.hitch_ms)
                ms = sum(x for _, x in w)
                totals[(pol, room)][0] += hit
                totals[(pol, room)][1] += ms
                line.append('%s %4d hitches %6.0f ms (od %4d ahead %4d again %4d held %5d)' % (
                    pol, hit, ms, sim.st['on demand'], sim.st['ahead'], sim.st['read again'], sim.st['held back']))
            print('%-24s %3d MB | %s' % (level, room, ' | '.join(line)), flush=True)
    for (pol, room), (h, ms) in sorted(totals.items()):
        print('TOTAL %s %d MB: %d hitches, %.0f ms' % (pol, room, h, ms))


if __name__ == '__main__':
    main()
