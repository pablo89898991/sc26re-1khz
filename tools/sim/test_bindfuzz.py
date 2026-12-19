"""Random bindings on random buttons, sticks and trackpads (any press mode but toggle, up to 4 actions of any
kind per group, own timing, delays, chords, haptics, mode shifts, action layers, macros), pressed in random
patterns. Afterwards, with everything let go: nothing may stay held at the PC or at Steam / the Xbox pad.
Usage: python3 test_bindfuzz.py [first seed] [count]"""
import sys, random
from simlib import *
from test_remap import fresh

KEYS = [key(c) for c in "abcdefgh"] + [0xE0, 0xE1, 0xE2]
ACTS = KEYS + [0x70, 0x71, 0x7A, 0x7B, 0x7C, 0x72, 0x73, 0x74, 0x75, 0x76, 0x79] + \
       [PAD + b for b in (0, 1, 2, 3, 19, 9)] + [XBOX + b for b in (0, 1, 16, 19)] + \
       [STICK + k for k in range(10)] + [XTRIG_L, XTRIG_R] + [MACRO + k for k in range(4)] + [LAYER + 1]
BTNS = ["A", "B", "X", "Y", "LB", "RB", "L4", "L5", "R4", "R5", "DUP", "DDOWN", "DLEFT", "DRIGHT", "L3", "R3", "MENU", "VIEW"]
MODEBITS = [0, M_HOLD, M_DOUBLE, M_START, M_RELEASE, M_TURBO, M_CYCLE, M_HOLD | M_TURBO, M_DOUBLE | M_TURBO,
            M_HOLD | M_RELEASE, M_HOLD | M_DOUBLE, M_START | M_TURBO]

def quiet(m):
    h = m.host(); o = m.out
    return (h["kbd"] == bytes(8) and h["mb"] == 0 and o["buttons"] == 0 and m.lib.sim_xbox_buttons() == 0
            and o["lsx"] == 0 and o["lsy"] == 0 and o["rsx"] == 0 and o["rsy"] == 0 and o["tl"] == 0 and o["tr"] == 0
            and m.lib.sim_xbox_trigger(0) == 0 and m.lib.sim_xbox_trigger(1) == 0)

def rprof(r, layer=False):
    p = Profile(); p.move_speed(r.choice([0, 500, 3000]))
    p.times(hold=r.choice([0, 150, 400]), dbl=r.choice([0, 150, 300]), turbo=r.choice([0, 30, 100]))
    for b in r.sample(BTNS, r.randint(2, 7)):
        mo = r.choice(MODEBITS)
        g = lambda: tuple(r.choice(ACTS if not layer else [a for a in ACTS if a != LAYER + 1]) for _ in range(r.randint(0, 4)))
        p.bind(b, g(), g(), g(), mode=mo, haptic=r.randint(0, 3), chord=r.choice([None] * 6 + ["LB", "RB", "L4"]))
        if r.random() < 0.4:
            p.btime(b, hold=r.choice([0, 100, 500]), dbl=r.choice([0, 200]), turbo=r.choice([0, 20, 60]),
                    dstart=r.choice([0, 0, 50]), dend=r.choice([0, 0, 80]), interrupt=r.random() < 0.3,
                    keep=r.random() < 0.3, hap_when=r.randint(0, 2), hap_where=r.randint(0, 5))
    if r.random() < 0.5:   # left stick as a D-pad with bindings
        p.analog(0, r.choice([DPAD4, DPAD8]), dz_in=3000, ring=r.choice([0, 9000]))
        for s in (30, 31, 32, 33, 60): p.bind(s, tuple(r.choice(ACTS) for _ in range(r.randint(1, 2))), mode=r.choice([0, M_HOLD, M_TURBO]))
    if r.random() < 0.4:   # right trackpad as 4 zones / grid, triggers with soft pull
        p.analog(3, r.choice([DPAD4, GRID, GATES]), dz_in=2000)
        for s in (42, 43, 44, 45, 50, 51, 52, 53, 65): p.bind(s, tuple(r.choice(ACTS) for _ in range(r.randint(1, 2))), mode=r.choice([0, M_HOLD, M_RELEASE, M_TURBO]))
        p.trig_soft(1, 30); p.bind(59, tuple(r.choice(ACTS) for _ in range(r.randint(1, 2)))); p.bind("RT_CLICK", tuple(r.choice(ACTS) for _ in range(r.randint(1, 2))))
    if r.random() < 0.3:   # a mode shift of the face buttons
        p.shift(0, BTN[r.choice(["L5", "R5"])])
        for k in range(4): p.bind(k, tuple(r.choice(ACTS) for _ in range(r.randint(1, 2))), shifted_index=k, mode=r.choice([0, M_HOLD]))
    for mc in range(4):    # macros: a few steps of keys / buttons
        if r.random() < 0.5: p.macro(mc, [(r.choice(KEYS + [0x70, PAD + 0]), r.choice([1, 3, 5])) for _ in range(r.randint(1, 4))])
    return p

def run(seed):
    r = random.Random(seed)
    global ACTS
    base = list(ACTS)
    if seed % 3 == 0: ACTS = base + [PROFILE + k for k in range(4)]   # also profile switches (all four slots filled)
    m = Sim()
    for k in (1, 2, 3): m.upload(k, rprof(r, layer=True))
    m.use(rprof(r)); m.run(5)
    ACTS = base
    names = BTNS
    for _ in range(r.randint(10, 60)):
        kw = {n: r.randint(0, 1) for n in r.sample(names, r.randint(1, 3))}
        if r.random() < 0.3: kw.update(lsx=r.choice([0, 30000, -30000]), lsy=r.choice([0, 30000, -30000, 32500]))
        if r.random() < 0.3:
            t = r.random() < 0.6; kw.update(RP_TOUCH=1 if t else 0, rpx=r.choice([0, 25000, -25000]) if t else 0, rpy=r.choice([0, 25000, -25000]) if t else 0, RP_CLICK=1 if t and r.random() < 0.3 else 0)
        if r.random() < 0.2: v = r.choice([0, 15000, 32767]); kw.update(tr=v, RT_CLICK=1 if v == 32767 else 0)
        m.run(r.choice([5, 20, 60, 200, 450]), **kw)
    m.run(30, **{n: 0 for n in names}, lsx=0, lsy=0, RP_TOUCH=0, RP_CLICK=0, rpx=0, rpy=0, tr=0, RT_CLICK=0)
    m.run(1500)
    return quiet(m), m

if __name__ == "__main__":
    first = int(sys.argv[1]) if len(sys.argv) > 1 else 1; n = int(sys.argv[2]) if len(sys.argv) > 2 else 400
    bad = []
    for sd in range(first, first + n):
        try:
            ok, m = run(sd)
            if not ok: bad.append(sd); print("STUCK seed", sd, m.host(), hex(m.out["buttons"]), hex(m.lib.sim_xbox_buttons()),
                                          {k: m.out[k] for k in ("lsx", "lsy", "rsx", "rsy", "tl", "tr")})
        except Exception as e:
            bad.append(sd); print("THREW seed", sd, repr(e))
    print(f"{n - len(bad)}/{n} seeds: nothing held after letting go")
    sys.exit(1 if bad else 0)
