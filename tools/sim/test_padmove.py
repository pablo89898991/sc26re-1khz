"""v51.23: trackpad movement haptics (Steam Input style) in remapper trackpad modes."""
from simlib import *
ok = fail = 0
def check(name, cond, info=""):
    global ok, fail
    if cond: ok += 1; print("PASS", name)
    else: fail += 1; print("FAIL", name, info)
P = lambda e: [tuple(int(v) for v in x.split()[2:]) for x in e if x.split()[1] == "P"]

def drag(s, side, pts, ms=4):
    t, xk, yk = ("RP_TOUCH", "rpx", "rpy") if side else ("LP_TOUCH", "lpx", "lpy")
    ev = []
    for x, y in pts:
        ev += s.run(ms, **{t: 1, xk: x, yk: y})
    ev += s.run(20, **{t: 0})
    return P(ev)

line = [(-20000 + 400 * k, 0) for k in range(101)]          # 40000 units left to right, inside the edge
for mode, name in ((JOYSTICK, "joystick"), (MOUSE, "mouse"), (GRID, "grid"), (SCROLL, "scroll"), (14, "mouse joystick")):
    p = Profile(); p.analog(3, mode); s = Sim(); s.use(p); s.run(5)
    h = drag(s, 1, line)
    ticks = [x for x in h if x[1] == 0]
    check("%s: default on, medium ticks on the right pad" % name, 5 <= len(ticks) <= 7 and all(x == (2, 0, 1) for x in ticks), h)
# strength levels and off
for v, st in ((1, None), (2, 1), (3, 2), (4, 3)):
    p = Profile(); p.analog(2, JOYSTICK); p.pad_move(0, v); s = Sim(); s.use(p); s.run(5)
    h = drag(s, 0, line)
    check("pad_move=%d" % v, (not h) if st is None else (h and all(x[0] == st and x[2] == 0 for x in h)), h)
# a resting finger with noise: no ticks
import random
p = Profile(); p.analog(3, MOUSE); s = Sim(); s.use(p); s.run(5)
h = drag(s, 1, [(5000 + random.randint(-600, 600), random.randint(-600, 600)) for _ in range(500)], 1)
check("resting finger (noise) gives no ticks", not h, h)
# the edge: one stronger haptic, again only after coming back in
p = Profile(); p.analog(3, JOYSTICK); s = Sim(); s.use(p); s.run(5)
h = drag(s, 1, [(0, 0), (20000, 0), (31500, 0), (32000, 0), (31800, 0), (32500, 0), (20000, 0), (31500, 0)])
check("edge twice (left and came back)", [x for x in h if x[1] == 2] == [(2, 2, 1), (2, 2, 1)], h)
# dead zone exit (joystick with a 20 % centre dead zone)
p = Profile(); p.analog(3, JOYSTICK, dz_in=2000); s = Sim(); s.use(p); s.run(5)
h = drag(s, 1, [(0, 0), (3000, 0), (7000, 0), (8000, 0), (2000, 0), (8000, 0)])
check("dead zone exit twice", [x for x in h if x[1] == 1] == [(2, 1, 1), (2, 1, 1)], h)
# mouse (no centre dead zone): no dead-zone haptic
p = Profile(); p.analog(3, MOUSE, dz_in=2000); s = Sim(); s.use(p); s.run(5)
h = drag(s, 1, [(0, 0), (7000, 0)])
check("mouse: no dead-zone haptic", not [x for x in h if x[1] == 1], h)
# to Steam: nothing from the remapper
p = Profile(); p.analog(3, PASS); s = Sim(); s.use(p); s.run(5)
check("to Steam: no remapper ticks", not drag(s, 1, line))
# remapper off: nothing
p = Profile(); p.analog(3, MOUSE); s = Sim(); s.use(p); s.cfg("remap_on", 0); s.run(5)
check("remapper off: no remapper ticks", not drag(s, 1, line))
# per pad: left off, right on
p = Profile(); p.analog(2, MOUSE); p.analog(3, MOUSE); p.pad_move(0, 1); s = Sim(); s.use(p); s.run(5)
check("left off", not drag(s, 0, line)); check("right still on", drag(s, 1, line))
print(); print("%d passed, %d failed" % (ok, fail))
