"""v51.23: no key or mouse button stays held at the PC after the wireless link dropped, however long."""
from simlib import *
ok = fail = 0
def check(name, cond, info=""):
    global ok, fail
    if cond: ok += 1; print("PASS", name)
    else: fail += 1; print("FAIL", name, info)

WIN = 0xE3
def new(mode=1, prof=None):
    p = prof or Profile()
    if prof is None: p.bind("A", WIN); p.bind("B", key("b")); p.bind("X", MOUSE_L)
    s = Sim(); s.use(p); s.transport(mode, 1); s.run(50)
    return s
def held(s): h = s.host(); return bytes(h["kbd"]), h["mb"]
NONE = (bytes(8), 0)

# let go d ms before the link dies: the release may be lost with the queue (each input alone, as a
# click and a key together leave the queue at other times)
for mode, nm in ((1, "Puck"), (2, "Bluetooth")):
    for down in (300, 5200, 20000):
        for btn, what in (("A", "Win"), ("B", "b"), ("X", "left click")):
            bad = []
            for d in range(24):
                s = new(mode); s.run(400, **{btn: 1}); s.set(**{btn: 0})
                if d: s.run(d)
                s.link(0); s.run(down); s.link(1); s.run(400)
                if held(s) != NONE: bad.append((d, held(s)))
            check("%s: %s let go, then %d ms without link" % (nm, what, down), not bad, bad)
# let go during the outage
s = new(); s.run(400, A=1, X=1); s.link(0); s.run(8000); s.run(8000, A=0, X=0); s.link(1); s.run(100)
check("let go during the outage", held(s) == NONE, held(s))
# still held after it: stays held, and goes up when let go
s = new(); s.run(400, A=1, X=1); s.link(0); s.run(8000); s.link(1); s.run(100)
check("still held: held again", held(s)[0][0] == 8 and held(s)[1] == 1, held(s))
s.run(6000); check("still held 6 s later", held(s)[0][0] == 8 and held(s)[1] == 1, held(s))
s.run(100, A=0, X=0); check("then let go", held(s) == NONE, held(s))
# switched to the empty state while away: remapper off sends nothing of its own (lizard mode's part)
s = new(); s.run(400); s.cfg("remap_on", 0); s.run(6000); s.link(0); s.run(100); s.link(1)
check("remapper off: the keyboard is left to lizard mode", not s.run(6000).kbd())
print(); print("%d passed, %d failed" % (ok, fail))
raise SystemExit(1 if fail else 0)
