"""Malum's mascot in the terminal: the logo's own pixels, as half blocks. It blinks, looks around and carries blocks.

Everything here is a picture for a moment in time. installer_ui.py decides when one is shown.
"""
from __future__ import annotations

import random

# The logo, 18x24: leaf, red body, dark screen with a face, yellow button and feet.
LOGO = """
.........gggg.....
........ggggg.....
........gggg......
........gg........
....rrr....rrr....
..rrrrrrrrrrrrrr..
.rrrrrrrrrrrrrrrr.
rrrrrrrrrrrrrrrrrr
rrrddddddddddddrrr
rrddddddddddddddrr
rrddddddddddddddrr
rrdddwddddddwdddrr
rrdddwddddddwdddrr
rrddddddddddddddrr
rrddddwddddwddddrr
rrdddddwwwwdddddrr
rrddddddddddddddrr
.rrddddddddddddrr.
.rrrrrrrrrrrrrrrr.
..rrrrrrrrrryyrr..
...rrrrrrrrrrrr...
....rrrr..rrrr....
....y.y...y.y.....
....y.y...y.y.....
""".split()
INK = {"g": (63, 155, 79), "r": (211, 39, 62), "d": (74, 20, 32), "w": (255, 241, 208), "y": (229, 168, 35),
       "s": (128, 128, 128)}  # s: steel, only for its tools
# Both have a contrast of about 4.5 on white and on black.
GREEN, RED = (0, 136, 62), (222, 48, 60)
GREY = INK["s"]
# For terminals with 256 colours, picked by eye.
NEAREST = {INK["g"]: 71, INK["r"]: 160, INK["d"]: 52, INK["w"]: 230, INK["y"]: 178, GREY: 244, GREEN: 28, RED: 160}

# The face, as (column, row) from the left eye, the right eye and the mouth's left end.
EYES = {"open": ((0, 0), (0, 1)), "closed": ((-1, 1), (0, 1), (1, 1)), "happy": ((0, 0), (-1, 1), (1, 1)),
        "wide": ((0, 0), (1, 0), (0, 1), (1, 1))}
SMILE = ((0, 0), (5, 0), (1, 1), (2, 1), (3, 1), (4, 1))
MOUTH = {"smile": SMILE, "laugh": SMILE + ((1, 0), (2, 0), (3, 0), (4, 0)),
         "worried": ((1, 0), (2, 0), (3, 0), (4, 0), (0, 1), (5, 1)), "oh": ((2, 0), (3, 0), (2, 1), (3, 1)),
         "yawn": tuple((x, y) for x in range(1, 5) for y in range(3))}
BROWS = ((4, 9), (5, 9), (6, 8), (13, 9), (12, 9), (11, 8))

WIDE, TALL = len(LOGO[0]), len(LOGO)
BLINKS = (2.0, 6.4, 9.2, 9.6, 14.1)  # in a round of 17 seconds, so it doesn't look like a clock
BUILD = 2.0  # seconds to draw itself


def figure(look: tuple = (0, 0), eyes: str = "open", mouth: str = "smile", leaf: int = 0, foot: int = 0,
           worried: bool = False) -> list:
    """The logo as rows of letters, with this face. look moves the face, foot lifts the left (1) or right (2) one."""
    grid = [list(row.replace("w", "d")) for row in LOGO]
    dx, dy = look
    for x in (5, 12):
        for px, py in EYES["open" if x == 5 else "closed"] if eyes == "wink" else EYES[eyes]:
            grid[11 + dy + py][x + dx + px] = "w"
    for px, py in MOUTH[mouth]:
        grid[14 + dy + py][6 + dx + px] = "w"
    if worried:
        for x, y in BROWS:
            grid[y + dy][x + dx] = "w"
    if leaf:
        for y in range(2):
            grid[y][7:17] = "." * 10
            for x, c in enumerate(LOGO[y]):
                if c == "g":
                    grid[y][x + leaf] = "g"
    for side, x in ((1, 4), (2, 10)):
        if foot == side:
            grid[23][x] = grid[23][x + 2] = "."
    return grid


def blinking(now: float) -> bool:
    return any(0 <= now % 17 - at < 0.2 for at in BLINKS)


def drawing(part: float) -> list:
    """The mascot while it draws itself block by block from the feet, 0 to 1. The eyes open last."""
    order = sorted(((TALL - y) * 4 + (x * 7 + y * 5) % 11, x, y)
                   for y in range(TALL) for x in range(WIDE) if LOGO[y][x] != ".")
    shown = {(x, y) for _, x, y in order[:round(len(order) * min(part / 0.85, 1))]}
    grid = figure(eyes="closed" if part < 1 else "open")
    return [[c if (x, y) in shown else "." for x, c in enumerate(row)] for y, row in enumerate(grid)]


def happy(now: float) -> list:
    """Two small hops, then it stands and smiles. Two rows of air above it."""
    air, blank = [["."] * WIDE for _ in range(2)], "." * WIDE
    up = {1: 1, 2: 2, 3: 1}.get(int(now / 0.125) % 7, 0) if now < 14 * 0.125 else 0
    leaf = (0, 1, 0, -1)[int(now / 0.25) % 4] if now < 2 else 0
    grid = air + figure(eyes="happy", mouth="laugh", leaf=leaf)
    return grid[up:] + [list(blank) for _ in range(up)]


def worry(now: float) -> list:
    """It shakes its head once, then it looks down at what is written there."""
    dx = (0, -1, -1, 0, 1, 1, 0, -1, -1, 0)[min(int(now / 0.125), 9)] if now < 1.25 else 0
    return figure((dx, 0), "closed" if 1.4 <= now < 1.6 else "open", "worried", worried=True)


# ---- while it works ------------------------------------------------------------------------------

STAGE, HIGH = 25, TALL + 2  # the picture while it works: two columns and two rows of air, the mascot, a gap, the pile
HOME = 2  # where the mascot stands, from the left and from the top
PILE_AT, PILE = 21, 24  # the pile's first column; it is two blocks wide, and this many blocks are a whole step
BOX = 4  # the height of the box that macOS comes out of
GROUND = HIGH - 2  # the row of a block that lies on the ground


def go(a: float, b: float, part: float) -> int:
    return round(a + (b - a) * max(0.0, min(1.0, part)))


def steps(now: float, every: float, *values):
    return values[int(now / every) % len(values)]


class Pose:
    """One moment: where the mascot is, its face, and the things around it."""

    def __init__(self, look: tuple = (2, 0)) -> None:
        self.x = self.y = 0
        self.look, self.eyes, self.mouth, self.leaf, self.foot = look, "open", "smile", 0, 0
        self.held = True  # the next block is on its head, if it carries one in this step
        self.flying = None  # where the block is that is on its way to the pile
        self.blocks = []  # others, (x, y, number)
        self.dots = []  # (x, y, letter), for tools and the like
        self.lean = 0  # the pile's upper half stands this far to the side


# Every scene is a function of its own time. It changes the pose and returns False when it is over. w is the Worker.

# How a block gets to the pile. (x, y) is its place there.

def over_the_top(p, t, x, y) -> bool:
    """From the head in one hop."""
    head = w_head(p)
    p.look = (2, -1) if t < 0.5 else (2, 1 if y > 12 else 0)
    p.flying = (go(head[0], x, t / 0.35), head[1] - (1 if 0.07 < t < 0.3 else 0)) if t < 0.35 else \
        (x, go(head[1], y, ((t - 0.35) / 0.5) ** 2))
    return t < 0.9


def throw(p, t, x, y) -> bool:
    """Gets down, throws it out of the picture and watches it come back."""
    p.x, p.y = (-1, 1) if t < 0.5 else (1, -1) if t < 0.75 else (0, 0)
    head = w_head(p)
    if t < 0.5:
        p.flying, p.look = head, (2, -1)
    elif t < 1.0:
        p.flying, p.look, p.mouth = (go(head[0], x, (t - 0.5) / 0.5), go(head[1], -5, (t - 0.5) / 0.4)), (2, -1), "oh"
    else:
        p.flying, p.look = (x, go(-5, y, max(0, (t - 1.3) / 0.6) ** 2)), (2, -1 if t < 1.6 else 1 if y > 12 else 0)
        p.mouth = "oh" if t < 1.9 else "laugh"
    return t < 2.5


def kick(p, t, x, y) -> bool:
    """Lets it fall, takes a run-up and kicks it onto the pile."""
    head = w_head(p)
    if t < 0.4:
        p.flying, p.look = (18, go(head[1], GROUND, (t / 0.4) ** 2)), (2, 1)
    elif t < 1.2:
        p.x, p.foot, p.flying, p.look = go(0, -2, (t - 0.4) / 0.6), steps(t, 0.15, 1, 2), (18, GROUND), (2, 1)
    elif t < 1.5:
        p.x, p.foot, p.flying, p.look = go(-2, 1, (t - 1.2) / 0.25), 2, (18, GROUND), (2, 1)
    else:
        part = (t - 1.5) / 0.7
        top = max(-3, y - 5)
        p.x, p.flying = (1 if t < 1.8 else 0), (go(18, x, part * 2), go(GROUND, top, part * 1.6) if part < 0.62 else
                                                go(top, y, ((part - 0.62) / 0.38) ** 2))
        p.look, p.eyes = (2, -1 if part < 0.7 else 0), "happy" if t > 2.2 else "open"
    return t < 2.8


def push(p, t, x, y) -> bool:
    """Pushes it along the ground, then heaves it up the pile."""
    head = w_head(p)
    p.look = (2, 1)
    if t < 0.4:
        p.x, p.flying = go(0, -2, t / 0.4), (16, go(head[1], GROUND, (t / 0.4) ** 2))
    elif t < 2.4:
        p.x, p.foot = go(-2, 1, (t - 0.4) / 2), steps(t, 0.25, 1, 2)
        p.flying = (go(16, 19, (t - 0.4) / 2), GROUND)
    elif t < 3.4:
        p.x, p.y, p.mouth = 1, (1 if t < 2.7 else 0), "oh"
        p.flying = (19, go(GROUND, y - 2, (t - 2.6) / 0.8))
        p.look = (2, 1 if p.flying[1] > 15 else 0 if p.flying[1] > 7 else -1)
    else:
        p.flying, p.look = (go(19, x, (t - 3.4) / 0.2), go(y - 2, y, (t - 3.6) / 0.2)), (2, 0)
    return t < 4.0


def jump(p, t, x, y) -> bool:
    """Jumps up with it and puts it down from above."""
    p.y = 1 if t < 0.35 else -2 if t < 0.95 else 0
    head = w_head(p)
    p.look, p.mouth = (2, 0 if t < 0.35 else 1), "laugh" if t > 0.95 else "smile"
    p.flying = head if t < 0.5 else (go(head[0], x, (t - 0.5) / 0.3), go(head[1], y, max(0, (t - 0.7) / 0.5) ** 2))
    return t < 1.7


def header(p, t, x, y) -> bool:
    """Plays it on its head, twice up and then over."""
    if t < 1.4:
        beat = t % 0.7
        p.y = 1 if beat < 0.15 else 0
        head = w_head(p)
        p.flying, p.look = (head[0], head[1] - (0, 2, 4, 4, 2, 0)[min(5, int(beat / 0.117))]), (1, -1)
        return True
    return over_the_top(p, t - 1.4, x, y)


def fall(p, t, x, y) -> bool:
    """Comes from above, straight onto the pile."""
    p.flying = (x, go(-2, y, (t / 0.8) ** 2))
    p.look = (2, -1 if p.flying[1] < 6 else 0 if p.flying[1] < 15 else 1)
    return t < 1.0


def catch(p, t, x, y) -> bool:
    """Comes from above, bounces on its head and goes on to the pile."""
    p.x = 0 if t < 0.2 else -1 if t < 0.5 else 0
    head = w_head(p)
    if t < 0.7:
        p.flying, p.look = (head[0], go(-2, head[1], (t / 0.7) ** 2)), (1, -1)
        return True
    p.y = 1 if t < 0.85 else 0
    if t < 0.85:
        p.flying, p.eyes = w_head(p), "closed"
        return True
    return over_the_top(p, t - 0.85, x, y)


def out_of_the_box(p, t, x, y) -> bool:
    """Up from the box to the top of the pile."""
    p.flying = (19, go(GROUND, y - 2, (t - 0.3) / 0.7)) if t < 1.0 else (go(19, x, (t - 1.0) / 0.2), go(y - 2, y, (t - 1.2) / 0.2))
    p.look = (2, 1 if p.flying[1] > 15 else 0 if p.flying[1] > 7 else -1)
    p.mouth = "oh" if t < 0.6 else "smile"
    return t < 1.6


# Between two blocks. n is how many lie on the pile.

def wink(p, t, n) -> bool:
    p.look, p.eyes = (0, 0), "wink" if 0.6 < t < 1.1 else "open"
    p.mouth = "laugh" if 0.6 < t < 1.6 else "smile"
    return t < 2.0


def drop(p, t, n) -> bool:
    """The block slips off its head. It looks at it, and gets it back."""
    head = w_head(p)
    p.held = False
    if t < 1.8:
        p.blocks = [(18, go(head[1], GROUND, (t / 0.45) ** 2), n)]
        p.look, p.eyes = (2, 1), "wide" if t < 1.2 else "closed" if t < 1.4 else "open"
        p.mouth = "oh"
    else:
        p.y = 1 if t < 2.3 else 0
        head = w_head(p)
        p.blocks = [(go(18, head[0], (t - 2.6) / 0.3), go(GROUND, head[1], (t - 2.1) / 0.5), n)]
        p.look = (2, go(1, -1, (t - 2.1) / 0.5))
    return t < 3.2


def balance(p, t, n) -> bool:
    """Another one lands on its other side, and it has to balance both for a while."""
    p.x = 0 if t < 0.6 else steps(t - 0.6, 0.4, -1, 0, 1, 0) if t < 3.4 else 0
    p.look, p.mouth = (go(0, -p.x, 1), -1), "oh" if t < 3.4 else "laugh"
    late = 0 if t < 0.8 else steps(t - 0.8, 0.4, -1, 0, 1, 0) if t < 3.4 else 0
    p.held = False
    p.blocks = [(HOME + 13 + late, HOME + 2, n)]
    y = go(-2, HOME + 2, (t / 0.5) ** 2) if t < 3.4 else go(HOME + 2, -3, (t - 3.4) / 0.4)
    p.blocks.append((HOME + 4 + late, y, n + 1))
    return t < 4.4


def steady(p, t, n) -> bool:
    """The pile wobbles, and it leans against it until it stands."""
    if n < 8:
        return inspect(p, t, n)
    p.lean = steps(t, 0.25, 0, -1) if t < 1.5 else 0
    p.x = 0 if t < 0.8 else 1 if t < 2.4 else 0
    p.look, p.eyes = (2, 0), "wide" if t < 1.5 else "closed" if t < 1.9 else "open"
    p.mouth = "oh" if t < 1.5 else "smile"
    return t < 2.8


def wipe(p, t, n) -> bool:
    """Stands still, breathes twice and shakes off a drop."""
    p.y = steps(t, 0.5, 1, 0) if t < 2 else 0
    p.look, p.eyes = (0, 0), "closed" if t < 2.3 else "open"
    p.mouth = "oh" if p.y == 0 and t < 2 else "smile"
    if t < 1.6:
        p.dots = [(HOME + go(2, -2, t / 0.4), HOME + go(5, 21, (t / 1.4) ** 2), "s")]
    return t < 2.8


def inspect(p, t, n) -> bool:
    """Looks the pile up and down, and nods."""
    p.x = 1 if t < 2.2 else 0
    p.look = (2, (1, 0, -1, -1, 0)[min(4, int(t / 0.45))]) if t < 2.2 else (0, steps(t, 0.2, 0, 1))
    return t < 3.0


def gust(p, t, n) -> bool:
    """Wind takes hold of the leaf."""
    p.leaf = 0 if t < 0.4 else steps(t, 0.125, 2, 1, 2, 3) if t < 2.2 else steps(t, 0.25, 1, 0)
    p.look, p.eyes = (-2, 0) if t < 0.5 else (1, -1), "closed" if 0.8 < t < 1.9 else "open"
    for i, (y, late) in enumerate(((1, 0.0), (7, 0.3), (4, 0.9), (0, 1.2))):
        x = int((t - 0.3 - late) * 26)
        p.dots += [(x + k, y, "s") for k in range(4 + i % 2)] if x >= 0 else []
    return t < 2.7


def look_up(p, t, n) -> bool:
    p.look = (steps(t, 0.9, 0, 2, 2, 0), -1)
    return t < 3.2


def sway(p, t, n) -> bool:
    """Has a tune in its head."""
    p.x, p.leaf = steps(t, 0.45, -1, 0, 1, 0), steps(t, 0.45, 1, 0, -1, 0)
    p.look, p.eyes = (0, 0), "happy"
    for late in (0.4, 2.2):
        y = 6 - int((t - late) * 4)
        if t > late:
            p.dots += [(19, y, "g"), (19, y + 1, "g"), (19, y + 2, "g"), (18, y + 2, "g"), (20, y, "g")]
    return t < 5.4


def sit(p, t, n) -> bool:
    """Sits down for a while."""
    p.y = 2 if 0.3 < t < 7.6 else 1
    p.look = (0, 0) if t < 2.5 else (2, 0) if t < 5 else (-1, 0) if t < 6.5 else (0, 0)
    return t < 7.8


def yawn(p, t, n) -> bool:
    p.look, p.eyes = (0, 0), "closed" if 0.3 < t < 2.4 else "open"
    p.mouth = "oh" if 0.3 < t < 0.7 or 1.9 < t < 2.2 else "yawn" if 0.7 <= t <= 1.9 else "smile"
    p.y = 1 if t > 1.9 and t < 2.4 else 0
    return t < 3.2


def tap(p, t, n) -> bool:
    """Taps with its foot."""
    p.look, p.foot = (2, 1), 2 if t % 0.5 < 0.25 else 0
    return t < 2.9


def cheer(p, t, n) -> bool:
    """A quarter, a half, three quarters."""
    p.eyes, p.mouth, p.look = "happy", "laugh", (0, 0)
    p.y, p.leaf = steps(t, 0.125, 0, -1, -2, -1) if t < 1.0 else 0, steps(t, 0.25, 1, -1) if t < 1.5 else 0
    return t < 1.9


def ticked(p, t, n) -> bool:
    """The step has its tick."""
    p.eyes, p.mouth, p.y = "happy", "laugh", -1 if 0.12 < t < 0.4 else 0
    return t < 1.0


ARRIVE = {"write": (over_the_top, throw, kick, push, jump, header), "download": (fall, catch), "unpack": (out_of_the_box,),
          "build": (over_the_top, jump, header, catch)}
BETWEEN = {"write": (wink, drop, balance, steady, wipe, inspect, gust),
           "download": (wink, look_up, sway, sit, gust, tap, inspect, yawn),
           "unpack": (wink, look_up, tap, gust), "build": (wink, balance, steady, inspect, gust),
           "kernel": (wipe, wink), "check": (wink, gust), "other": (wink, look_up, tap)}
CARRIES = ("write", "build")
PAUSE = {"write": (4, 9), "build": (4, 9), "download": (8, 16)}  # seconds from one scene to the next
TIRED = 600  # it doesn't yawn before that


def w_head(p) -> tuple:
    """Where a block sits on its head."""
    return HOME + 13 + p.x, HOME + 2 + p.y


class Worker:
    """The mascot during a step. It is told how far the step is; the pile always shows that, apart from the one block
    that is in the air. The same seed and the same progress give the same scenes."""

    def __init__(self, seed: int = 0) -> None:
        self.random = random.Random(seed)
        self.key, self.kind, self.count, self.began = None, "other", 0, 0.0
        self.scene, self.since, self.next = None, 0.0, 0.0
        self.waiting, self.quarter, self.last = [], 0, []
        self.played = []  # for the tests

    def pick(self, scenes: tuple, now: float) -> object:
        """One of them, but none of the last few."""
        fresh = [f for f in scenes if f is not yawn or now - self.began > TIRED]
        recent = [f for f in self.last if f in fresh][-min(3, len(fresh) - 1):] if len(fresh) > 1 else []
        found = self.random.choice([f for f in fresh if f not in recent])
        self.last.append(found)
        return found

    def grid(self, now: float, key: str | None, part: float | None, row: int, kind: str = "other",
             moves: bool = True) -> list:
        """part is how much of step key is done, or None if nobody knows; row is the line (0 to 11) its name is on.
        Without moves only the pile changes."""
        count = min(PILE, int(PILE * (part or 0) + 1e-9))
        if key != self.key:
            if self.key is not None:
                self.waiting = [ticked]
            self.key, self.kind, self.count, self.began = key, kind, count, now
            self.scene = None  # it belongs to the step that has ended: only that one knows where its block was going
            self.quarter, self.next = int((part or 0) * 4), now + 3
        elif count != self.count:
            if count == self.count + 1 and kind in ARRIVE and moves:
                self.waiting = [f for f in self.waiting if f not in ARRIVE[kind]] + [self.pick(ARRIVE[kind], now)]
            self.count = count
        if part and self.quarter < int(part * 4) < 4:
            self.waiting.append(cheer)
        self.quarter = max(self.quarter, int((part or 0) * 4))
        pose = Pose((2, -1 if row < 4 else 1 if row > 7 else 0))
        if moves:
            self.act(pose, now)
        else:
            self.scene = None
        return self.stage(pose, part, moves, now)

    def act(self, pose: Pose, now: float) -> None:
        if self.scene is None and (self.waiting or now >= self.next):
            self.scene = self.waiting.pop(0) if self.waiting else self.pick(BETWEEN[self.kind], now)
            self.since = now
            self.played.append((round(now, 1), self.scene.__name__))
        if self.kind == "write" and self.scene not in (wipe, sit):
            pose.foot = steps(now, 0.5, 1, 2)
        if self.scene:
            t = now - self.since
            if self.arriving():
                on = self.scene(pose, t, *self.place(self.count - 1))
            else:
                on = self.scene(pose, t, self.count)
            if not on:
                self.scene = pose.flying = None
                if not self.waiting:
                    self.next = max(self.next, now + self.random.uniform(*PAUSE.get(self.kind, (5, 10))))
        else:
            if (now - self.began) % 9 < 1.6:
                pose.look = (0, 0)
            if self.kind == "kernel":
                self.hammer(pose, now)
        if pose.eyes == "open" and blinking(now):
            pose.eyes = "closed"

    def arriving(self) -> bool:
        return self.scene in ARRIVE.get(self.kind, ())

    def place(self, i: int) -> tuple:
        """Where block i of the pile lies. The box takes some of the height, so the blocks on it move closer."""
        x, level = PILE_AT + 2 * (i % 2), i // 2
        return (x, GROUND - BOX - level * 20 // 12) if self.kind == "unpack" else (x, GROUND - 2 * level)

    @staticmethod
    def hammer(pose: Pose, now: float) -> None:
        """On a block, a blow every second and a half."""
        t = now % 1.5
        pose.look = (2, 1)
        if t < 1.0:
            pose.dots = [(x, y, "s") for x in (20, 21, 22) for y in (11, 12)] + [(19, 13, "y"), (18, 14, "y"), (17, 15, "y")]
        else:
            pose.dots = [(x, y, "s") for x in (21, 22, 23) for y in (20, 21)] + [(20, 20, "y"), (19, 19, "y"), (18, 18, "y")]
            if t < 1.25:
                pose.dots += [(20, 18, "y"), (24, 18, "y"), (22, 17, "y")]
                pose.eyes = "closed"

    def stage(self, pose: Pose, part: float | None, moves: bool, now: float) -> list:
        grid = [["."] * STAGE for _ in range(HIGH)]

        def put(x: int, y: int, letter: str) -> None:
            if 0 <= x < STAGE and 0 <= y < HIGH:
                grid[y][x] = letter

        def block(x: int, y: int, letter: str) -> None:
            for px, py in ((x, y), (x + 1, y), (x, y + 1), (x + 1, y + 1)):
                put(px, py, letter)

        for y, line in enumerate(figure(pose.look, pose.eyes, pose.mouth, pose.leaf, pose.foot)):
            for x, letter in enumerate(line):
                if letter != ".":
                    put(HOME + pose.x + x, HOME + pose.y + y, letter)
        landed = self.count - (1 if self.scene and self.arriving() and pose.flying else 0)
        if self.kind == "check" and part is not None:
            self.look_through(block, put, part, moves, now)
        elif part is not None:
            if self.kind == "unpack":
                for x in range(PILE_AT, PILE_AT + 4):
                    for y in range(HIGH - BOX, HIGH):
                        put(x, y, "s" if y > HIGH - BOX else "y")
            for i in range(landed):
                x, y = self.place(i)
                block(x + (pose.lean if i >= landed // 2 else 0), y, colour(i))
        if self.kind == "kernel":
            for x in range(PILE_AT, PILE_AT + 4):
                for y in range(HIGH - 4, HIGH):
                    put(x, y, "g")
        if pose.flying and part is not None:
            block(*pose.flying, colour(self.count - 1))
        elif self.kind in CARRIES and pose.held and part is not None and self.count < PILE:
            block(*w_head(pose), colour(self.count))
        for x, y, i in pose.blocks:
            if self.kind in CARRIES and self.count < PILE:
                block(x, y, colour(i))
        for dot in pose.dots:
            put(*dot)
        return grid

    def look_through(self, block, put, part: float, moves: bool, now: float) -> None:
        """What has been read back is green, and the magnifier is on the next one."""
        done = min(PILE, int(PILE * part))
        for i in range(PILE):
            block(*self.place(i), "g" if i < done else "yr"[i // 2 % 2])
        if done < PILE:
            x, y = self.place(done)
            y -= int(moves and now % 1 < 0.5)
            for px, py in ((x, y - 1), (x + 1, y - 1), (x - 1, y), (x - 1, y + 1), (x + 2, y), (x + 2, y + 1),
                           (x, y + 2), (x + 1, y + 2), (x - 2, y + 3), (x - 3, y + 4)):
                put(px, py, "s")


def colour(i: int) -> str:
    return "yygr"[(i + i // 2) % 4]


class Paint:
    def __init__(self, truecolor: bool) -> None:
        self.truecolor = truecolor

    def ink(self, rgb: tuple, layer: int = 38) -> str:
        return f"{layer};2;{rgb[0]};{rgb[1]};{rgb[2]}" if self.truecolor else f"{layer};5;{NEAREST[rgb]}"

    def bold(self, text: str) -> str:
        return f"\x1b[1m{text}\x1b[0m"

    def colour(self, text: str, rgb: tuple) -> str:
        return f"\x1b[1;{self.ink(rgb)}m{text}\x1b[0m"

    def cells(self, grid: list) -> list:
        """Two rows of letters become one line of (colour, half block)."""
        found = []
        for upper, lower in zip(grid[::2], grid[1::2]):
            line = []
            for a, b in zip(upper, lower):
                if a == b == ".":
                    line.append(("0", " "))
                elif b == "." or a == b:
                    line.append((f"0;{self.ink(INK[a])}", "\u2580" if b == "." else "\u2588"))
                elif a == ".":
                    line.append((f"0;{self.ink(INK[b])}", "\u2584"))
                else:
                    line.append((f"0;{self.ink(INK[a])};{self.ink(INK[b], 48)}", "\u2580"))
            found.append(line)
        return found

    def line(self, cells: list) -> str:
        text, now = "", ""
        for code, char in cells:
            text += ("" if code == now else f"\x1b[{code}m") + char
            now = code
        return text + "\x1b[0m"

    def picture(self, grid: list) -> list:
        return [self.line(cells) for cells in self.cells(grid)]

    def bar(self, part: float, columns: int) -> str:
        """The ground it stands on: how much of the whole installation is done."""
        done = round(columns * part)
        return f"\x1b[{self.ink(INK['g'])}m" + "\u2580" * done + f"\x1b[0;{self.ink(GREY)}m" + \
            "\u2594" * (columns - done) + "\x1b[0m"


def changes(paint: Paint, old: list, new: list) -> str:
    """What to write at the start of a line to turn the old cells into the new ones: only the part that differs."""
    differ = [i for i, (a, b) in enumerate(zip(old, new)) if a != b]
    if not differ:
        return ""
    first, last = differ[0], differ[-1]
    return (f"\x1b[{first}C" if first else "") + paint.line(new[first:last + 1])
