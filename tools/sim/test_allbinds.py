"""Every binding source and every action the remapper's lists offer, one by one, on the virtual controller:
each source (all 81 the page lists, normal and in a mode shift where it has one) fires its binding and
lets go of it, and each action code does what its name says."""
import sys, math, traceback
from simlib import *
from test_remap import fresh, touch, lift

R = []
def check(name, ok, info=""):
    R.append((name, ok, info))
held = lambda e: e.kbd()[-1] if e.kbd() else None

# ---- how to make each source active (and inactive again): profile setup + input
STK = {30: (0, "lsy", 30000), 31: (0, "lsy", -30000), 32: (0, "lsx", -30000), 33: (0, "lsx", 30000),
       34: (1, "rsy", 30000), 35: (1, "rsy", -30000), 36: (1, "rsx", -30000), 37: (1, "rsx", 30000)}
PADD = {38: (0, 0, 25000), 39: (0, 0, -25000), 40: (0, -25000, 0), 41: (0, 25000, 0),
        42: (1, 0, 25000), 43: (1, 0, -25000), 44: (1, -25000, 0), 45: (1, 25000, 0)}
GATE = {0: (-20000, 20000), 1: (20000, 20000), 2: (-20000, -20000), 3: (20000, -20000)}  # TL TR BL BR
SDIAG = {0: (30000, 30000), 1: (30000, -30000), 2: (-30000, -30000), 3: (-30000, 30000)}   # UR DR DL UL

def setup(p, s):
    """profile changes so source s exists; returns (on(sim) -> events, off(sim) -> events)"""
    if s < 30 and s != 16:
        n = [k for k, v in BTN.items() if v == s][0]
        return (lambda m: m.run(30, **{n: 1})), (lambda m: m.run(30, **{n: 0}))
    if s in STK:
        i, ax, v = STK[s]; p.analog(i, DPAD4, dz_in=3000)
        return (lambda m: m.run(30, **{ax: v})), (lambda m: m.run(30, **{ax: 0}))
    if s in PADD:
        side, x, y = PADD[s]; p.analog(2 + side, DPAD4, dz_in=3000)
        return (lambda m: touch(m, side, x, y, ms=30)), (lambda m: lift(m, side, ms=30))
    if 46 <= s <= 53:
        side, k = (s - 46) // 4, (s - 46) % 4; p.analog(2 + side, GATES, dz_in=2000); x, y = GATE[k]
        return (lambda m: touch(m, side, x, y, ms=30)), (lambda m: lift(m, side, ms=30))
    if 54 <= s <= 57:
        side, cw = (s - 54) // 2, (s - 54) % 2 == 0; p.analog(2 + side, SCROLL, speed=30)
        def on(m):
            ev = Events()
            for i in range(0, 200, 5):
                a = math.radians(90 - i if cw else 90 + i); ev += touch(m, side, int(25000 * math.cos(a)), int(25000 * math.sin(a)), ms=5)
            return ev
        return on, (lambda m: lift(m, side, ms=60))
    if s in (58, 59):
        t = "tl" if s == 58 else "tr"; p.trig_soft(s - 58, 30)
        return (lambda m: m.run(30, **{t: 15000})), (lambda m: m.run(30, **{t: 0}))
    if s in (60, 61):
        i = s - 60; p.analog(i, DPAD8, dz_in=2000, ring=9000); ax = "lsy" if i == 0 else "rsy"
        return (lambda m: m.run(30, **{ax: 32000})), (lambda m: m.run(30, **{ax: 0}))
    if s in (62, 63):
        side = s - 62; p.analog(2 + side, DPAD8, dz_in=2000, ring=9000)
        return (lambda m: touch(m, side, 0, 32000, ms=30)), (lambda m: lift(m, side, ms=30))
    if s in (64, 65):
        side = s - 64; p.analog(2 + side, GRID)
        return (lambda m: touch(m, side, 0, 0, ms=30)), (lambda m: lift(m, side, ms=30))
    if 70 <= s <= 77:
        i, k = (s - 70) // 4, (s - 70) % 4; p.analog(i, DPAD8, dz_in=3000); p.diag(1 + i, on=True)
        x, y = SDIAG[k]; ax = ("lsx", "lsy") if i == 0 else ("rsx", "rsy")
        return (lambda m: m.run(40, **{ax[0]: x, ax[1]: y})), (lambda m: m.run(40, **{ax[0]: 0, ax[1]: 0}))
    if 78 <= s <= 81:
        k = s - 78; p.diag(0, on=True); bt = [("DUP", "DRIGHT"), ("DDOWN", "DRIGHT"), ("DDOWN", "DLEFT"), ("DUP", "DLEFT")][k]
        return (lambda m: m.run(40, **{bt[0]: 1, bt[1]: 1})), (lambda m: m.run(40, **{bt[0]: 0, bt[1]: 0}))
    return None, None

SOURCES = [s for s in range(82) if s != 16 and not 66 <= s <= 69]   # gyro tilt: test_gyro.py
for s in SOURCES:
    p = Profile(); on, off = setup(p, s)
    if not on: check(f"source {s}", False, "no recipe"); continue
    p.bind(s, key("k"))
    try:
        m = fresh(p); e1 = on(m); e2 = off(m)
        a = e1.taps(key("k")) >= 1 or (held(e1) and key("k") in held(e1))
        b = not held(m.run(60)) and (held(e2) is None or key("k") not in held(e2))
        check(f"source {s} fires its binding", a, f"on: {e1.kbd()[-3:]}")
        check(f"source {s} lets it go", b, f"off: {e2.kbd()[-3:]}")
    except Exception as ex:
        check(f"source {s}", False, "threw " + repr(ex))

# ---- gyro tilt (the gyro's tilt mode): forward, back, left, right, from the accelerometer's gravity
for src, kw in ((66, dict(ay=-9000, az=13000)), (67, dict(ay=9000, az=13000)), (68, dict(ax=9000, az=13000)), (69, dict(ax=-9000, az=13000))):
    p = Profile(); p.flags(PF_GYRO); p.gyx(mode=1); p.bind(src, key("k"))
    m = Sim(); m.use(p); m.set(ax=0, ay=0, az=16000); m.run(30)
    e1 = m.run(40, **kw); e2 = m.run(40, ax=0, ay=0, az=16000)
    check(f"gyro tilt source {src} fires and lets go", bool(e1.kbd()) and key("k") in e1.kbd()[-1] and bool(e2.kbd()) and e2.kbd()[-1] == (), f"{e1.kbd()} {e2.kbd()}")

# ---- the same sources in a mode shift (shift button: L5), where their group has one
SHIFT_GROUPS = [[0, 1, 2, 3], [13, 10, 12, 11], [30, 31, 32, 33, 60], [34, 35, 36, 37, 61],
                [38, 39, 40, 41, 46, 47, 48, 49, 54, 55, 62, 64], [42, 43, 44, 45, 50, 51, 52, 53, 56, 57, 63, 65], [58, 27], [59, 23]]
for g, lst in enumerate(SHIFT_GROUPS):
    for idx, s in enumerate(lst):
        p = Profile(); on, off = setup(p, s)
        an = {}
        if 2 <= g <= 5:   # the shifted analog: the same mode as the normal one
            o = 256 + 18 * (g - 2); an = dict(mode=p.b[o])
        p.shift(g, BTN["L5"], **({k: v for k, v in an.items()} if an else {}))
        if 2 <= g <= 5:   # the shifted analog copy as the page makes it
            o = 256 + 18 * (g - 2); so = 328 + 20 * g + 2; p.b[so:so + 18] = p.b[o:o + 18]
        p.bind(s, key("n"))
        p.bind(s, key("s"), shifted_index=sum(len(x) for x in SHIFT_GROUPS[:g]) + idx)
        try:
            m = fresh(p); m.run(30, L5=1); e1 = on(m); e2 = off(m); m.run(30, L5=0)
            a = (e1.taps(key("s")) >= 1 or (held(e1) and key("s") in held(e1))) and not e1.taps(key("n"))
            check(f"shifted source {s} (group {g}) fires the shifted binding", a, f"{e1.kbd()[-3:]}")
            check(f"shifted source {s} lets it go", held(e2) is None or key("s") not in held(e2), f"{e2.kbd()[-3:]}")
        except Exception as ex:
            check(f"shifted source {s}", False, "threw " + repr(ex))

# ---- the stick and trackpad clicks while their group is shifted (v8: bindings of their own)
for g, (click, an_i, mode) in {2: ("L3", 0, DPAD4), 3: ("R3", 1, DPAD4), 4: ("LP_CLICK", 2, DPAD4), 5: ("RP_CLICK", 3, DPAD4)}.items():
    p = Profile(); p.analog(an_i, mode, dz_in=3000); p.shift(g, BTN["L5"], mode=mode, dz_in=3000)
    p.bind(click, key("n")); p.bind(click, key("s"), shifted_click=True)
    m = fresh(p); m.run(30, L5=1)
    kw = {click: 1}
    if click.endswith("CLICK"): kw["LP_TOUCH" if click.startswith("LP") else "RP_TOUCH"] = 1
    e = m.run(30, **kw); kw = {k: 0 for k in kw}; e2 = m.run(30, **kw)
    check(f"shifted click {click} fires its own binding", bool(e.kbd()) and key("s") in e.kbd()[-1] and key("n") not in e.kbd()[-1], f"{e.kbd()}")
    check(f"shifted click {click} lets go", held(e2) is None or held(e2) == (), f"{e2.kbd()}")

# ---- every action code the page lists, on A
KEYS = [*range(4, 50), *range(51, 100), 101]
for c in KEYS:
    p = Profile(); p.bind("A", c); m = fresh(p); e = m.run(20, A=1)
    ok = bool(e.kbd()) and c in e.kbd()[-1]; e2 = m.run(20, A=0)
    check(f"key 0x{c:02x}", ok and e2.kbd()[-1] == (), f"{e.kbd()} {e2.kbd()}")
for c in range(0xE0, 0xE8):
    p = Profile(); p.bind("A", c); m = fresh(p); e = m.run(20, A=1); e2 = m.run(20, A=0)
    check(f"modifier 0x{c:02x}", bool(e.kbd()) and c in e.kbd()[-1] and e2.kbd()[-1] == (), f"{e.kbd()}")
for c, bit in ((0x70, 1), (0x71, 2), (0x7A, 4), (0x7B, 8), (0x7C, 16)):
    p = Profile(); p.bind("A", c); m = fresh(p); e = m.run(20, A=1); e2 = m.run(20, A=0)
    mb = e.mouse()[-1][0] if e.mouse() else None; mb2 = e2.mouse()[-1][0] if e2.mouse() else None
    check(f"mouse button 0x{c:02x}", mb == bit and mb2 == 0, f"{e.mouse()[-2:]} {e2.mouse()[-2:]}")
for c, (fi, sign) in ((0x72, (3, 1)), (0x73, (3, -1)), (0x74, (4, -1)), (0x75, (4, 1))):
    p = Profile(); p.bind("A", c); m = fresh(p); e = m.run(30, A=1) + m.run(30, A=0)
    tot = sum(x[fi] for x in Events(e).mouse()) if Events(e).mouse() and len(Events(e).mouse()[0]) > fi else None
    check(f"wheel 0x{c:02x}", tot is not None and tot * sign > 0, f"{Events(e).mouse()[:3]}")
for c, (fi, sign) in ((0x76, (2, -1)), (0x77, (2, 1)), (0x78, (1, -1)), (0x79, (1, 1))):
    p = Profile(); p.move_speed(1000); p.bind("A", c); m = fresh(p); e = m.run(300, A=1); m.run(20, A=0)
    tot = sum(x[fi] for x in e.mouse())
    check(f"mouse move 0x{c:02x}", tot * sign > 200, f"{tot}")
PADB = [0, 1, 2, 3, 19, 9, 27, 23, 17, 18, 7, 8, 13, 10, 12, 11, 6, 14, 4, 15, 5, 26, 22]
for b in PADB:
    p = Profile(); p.bind("L5" if b != 18 else "L4", PAD + b); src = "L5" if b != 18 else "L4"
    m = fresh(p); m.run(20, **{src: 1}); on = bool(m.out["buttons"] & (1 << b)); m.run(20, **{src: 0}); offv = not (m.out["buttons"] & (1 << b))
    check(f"pad button {b}", on and offv)
XBOXB = [16, 0, 1, 2, 3, 19, 9, 27, 23, 6, 14, 15, 5, 13, 10, 12, 11]
for b in XBOXB:
    p = Profile(); p.bind("L5", XBOX + b); m = fresh(p); m.run(20, L5=1)
    on = bool(m.lib.sim_xbox_buttons() & (1 << b)) and not (m.out["buttons"] & (1 << b)); m.run(20, L5=0)
    check(f"xbox button {b}", on and not (m.lib.sim_xbox_buttons() & (1 << b)), hex(m.lib.sim_xbox_buttons()))
for k, (f, sign) in enumerate((("lsy", 1), ("lsy", -1), ("lsx", -1), ("lsx", 1), ("rsy", 1), ("rsy", -1), ("rsx", -1), ("rsx", 1), ("tl", 1), ("tr", 1))):
    p = Profile(); p.bind("A", STICK + k); m = fresh(p); m.run(20, A=1); v = m.out[f]; m.run(20, A=0)
    check(f"stick / trigger output 0x{STICK + k:02x}", v * sign >= 30000 and m.out[f] == 0, f"{f}={v}")
for k in (0, 1):
    p = Profile(); p.bind("A", XTRIG_L + k); m = fresh(p); m.run(20, A=1); v = m.lib.sim_xbox_trigger(k); m.run(20, A=0)
    check(f"xbox trigger 0x{XTRIG_L + k:02x}", v > 200 and m.lib.sim_xbox_trigger(k) == 0, str(v))

# ---- every press mode with every kind of action: something fires, and after the input is let go nothing
# stays held (key, mouse button, Steam / Xbox pad button, stick or trigger output)
ACTS = {"key": key("k"), "mod": 0xE1, "mouse": 0x70, "wheel": 0x72, "move": 0x79, "pad": PAD + 0, "xbox": XBOX + 1,
        "stick": STICK + 3, "trig": STICK + 9, "xtrig": XTRIG_L}
MODES = {"press": 0, "long": M_HOLD, "double": M_DOUBLE, "toggle": M_TOGGLE, "start": M_START, "release": M_RELEASE,
         "turbo": M_TURBO, "cycle": M_CYCLE, "long+turbo": M_HOLD | M_TURBO, "double+toggle": M_DOUBLE | M_TOGGLE,
         "long+release": M_HOLD | M_RELEASE}
def quiet(m):
    h = m.host(); x = m.lib.sim_xbox_buttons(); o = m.out
    return (h["kbd"] == bytes(8) and h["mb"] == 0 and not (o["buttons"] & 1) and not (x & 2) and o["lsx"] == 0
            and o["tr"] == 0 and m.lib.sim_xbox_trigger(0) == 0)
def fired(ev, m, a):
    return bool(ev) or m.host()["mb"] or m.out["buttons"] & 1 or m.lib.sim_xbox_buttons() & 2 or m.out["lsx"] or m.out["tr"] or m.lib.sim_xbox_trigger(0)
for an, a in ACTS.items():
    for mn, mo in MODES.items():
        p = Profile(); p.move_speed(1000)
        acts = (a, a, a) if mo & (M_HOLD | M_DOUBLE) else (a, (), ())
        if mo & M_CYCLE: acts = (a, (), ())
        p.bind("A", *acts, mode=mo); m = fresh(p)
        ev = Events(); seen = False
        for pat in ((40, 80), (400, 80), (40, 60, 40, 300)):   # tap, long press, double tap
            for k, ms in enumerate(pat):
                for t in range(0, ms, 5):   # look every 5 ms: turbo goes on and off
                    e = m.run(5, A=1 if k % 2 == 0 else 0); ev += e
                    seen = seen or fired(e.kbd() or e.mouse(), m, a)
        if mo & M_TOGGLE:   # a toggle stays on until the next press: one more press / double press to turn it off
            for k, ms in enumerate((40, 60, 40, 300)): m.run(ms, A=1 if k % 2 == 0 else 0)
            if not quiet(m):
                for k, ms in enumerate((40, 300)): m.run(ms, A=1 if k % 2 == 0 else 0)
        m.run(600)
        check(f"{mn} with {an}: fires", seen)
        check(f"{mn} with {an}: nothing stays held after", quiet(m) or (mo & M_TOGGLE and an in ("wheel", "move")),
              f"host {m.host()} pad {m.out['buttons']:#x} xbox {m.lib.sim_xbox_buttons():#x} lsx {m.out['lsx']} tr {m.out['tr']}")

# ---- chords: A fires only while the chord button is held, for every button the page offers as a chord
for cb in [v for v in range(30) if v != 16 and v != 0]:
    n = [k for k, v in BTN.items() if v == cb][0]
    p = Profile(); p.bind("A", key("a")); p.b[488 + 13] = (cb + 1) << 2; m = fresh(p)
    alone = m.run(30, A=1).kbd(); m.run(30, A=0)
    m.run(30, **{n: 1}); e = m.run(30, A=1); m.run(30, A=0); m.run(30, **{n: 0})
    check(f"chord {n}", (not alone or alone[-1] == ()) and bool(e.kbd()) and key("a") in e.kbd()[-1], f"alone {alone} with {e.kbd()}")

bad = [r for r in R if not r[1]]
for n, ok, i in bad: print("FAIL", n, "—", i)
print(f"{len(R) - len(bad)}/{len(R)} passed")
sys.exit(1 if bad else 0)
