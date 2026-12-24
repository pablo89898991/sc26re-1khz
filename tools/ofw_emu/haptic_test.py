#!/usr/bin/env python3
"""
"Stock haptics": Valve's firmware against ours, from the PC's report to what the actuators get.

Valve's side runs in an ARM emulator (Unicorn) as it is, OFW 6B19C043: its report handlers, its
effect driver and its mixer. Ours is the firmware's haptics.c and haptics_pwm_ibex.c compiled for the
PC (host/), with the setting on. Both get the same reports at the same moments; compared are the PWM
values of the trackpads and the I2S samples of the grips, every sample.

  python3 tools/ofw_emu/haptic_test.py <IBEX_FW_6B19C043.fw> [cases]

Exit code 0 = the same in every case (one step of rounding allowed: 1 of 256 / 3 of 32768; for sweeps
also the last bit of exp(), see sweep_rounding). Not compared: PCM streams, which do not go through this mode.
"""
import ctypes, math, os, random, struct, subprocess, sys, tempfile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE, UcError
from unicorn.arm_const import *

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..", "..")
RUMBLE, PULSE, COMMAND, LFO, SWEEP, SCRIPT = 0x80, 0x81, 0x82, 0x83, 0x84, 0x85
HANDLERS = {RUMBLE: 0x17CD0, PULSE: 0x1F778, COMMAND: 0x1F528, LFO: 0x1F600, SWEEP: 0x1F6B4, SCRIPT: 0x4574E}
BASE, STOP, BUF, MSG, RPT = 0x8000, 0x7FFF0, 0x20030000, 0x20032000, 0x20033000
PADS, GRIPS = 0, 1
PARENT = (0x535D8, 0x535F8)  # the two output devices; +4 = their config
BLOCK = (32, 64)  # 8 ms at 4 kHz / 8 kHz
PAD_L, PAD_R, GRIP_R, GRIP_L = 0x53618, 0x53638, 0x53658, 0x53678


class Valve:
    def __init__(self, path):
        self.img = open(path, "rb").read()[32:]
        uc = self.uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
        uc.mem_map(0, 0x100000)
        uc.mem_map(0x20000000, 0x40000)
        uc.mem_map(0xE000E000, 0x1000)
        uc.reg_write(UC_ARM_REG_C1_C0_2, uc.reg_read(UC_ARM_REG_C1_C0_2) | (0xF << 20))
        uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
        uc.mem_write(BASE, self.img)
        w = lambda a: struct.unpack_from("<I", self.img, a - BASE)[0]
        self.cfg = [w(p + 4) for p in PARENT]
        self.queue = {w(c + 4): i for i, c in enumerate(self.cfg)}
        self.stub(0x512E0, self._put)                       # k_msgq_put
        self.stub(0x3FC78, self._get)                       # k_msgq_get
        self.stub(0x3FB50, self._alloc)                     # buffer for a block of samples
        self.stub(0x40478, self._schedule)                  # k_work_schedule (scripts)
        self.stub(0x1B364, lambda: self.settings.get(uc.reg_read(UC_ARM_REG_R0), 0))
        for a in (0x471E2, 0x471F4, 0x47208):
            self.stub(a, lambda: 0)                         # log
        for i, c in enumerate(self.cfg):
            api = w(w(c + 8) + 8)
            self.stub(w(api + 0xC) & ~1, self._write)       # the block goes to the hardware
        self.reset()

    def stub(self, addr, fn):
        def hook(uc, a, size, _):
            uc.reg_write(UC_ARM_REG_R0, fn() & 0xFFFFFFFF)
            uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))
        self.uc.hook_add(UC_HOOK_CODE, hook, begin=addr, end=addr)

    def reset(self):
        # initial RAM as the start-up code copies it (0x6d860 -> 0x20002ed4)
        off = 0x6D860 - BASE - 0x2ED4
        self.uc.mem_write(0x20000000, b"\0" * 0x20000)
        self.uc.mem_write(0x20001C00, self.img[off + 0x1C00:])
        self.settings, self.msgs, self.timers, self.refused = {}, [], {}, 0
        for dev in (PAD_L, PAD_R, GRIP_L, GRIP_R):
            self.master(dev, 0)

    def call(self, fn, *ints):
        uc = self.uc
        uc.reg_write(UC_ARM_REG_SP, 0x2003F000)
        for r, v in zip((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3), ints):
            uc.reg_write(r, v & 0xFFFFFFFF)
        uc.reg_write(UC_ARM_REG_LR, STOP | 1)
        uc.emu_start(fn | 1, STOP)
        r = uc.reg_read(UC_ARM_REG_R0)
        return r - (1 << 32) if r >> 31 else r

    def _put(self):
        self.msgs.append((self.queue[self.uc.reg_read(UC_ARM_REG_R0)],
                          bytes(self.uc.mem_read(self.uc.reg_read(UC_ARM_REG_R1), 28))))
        return 0

    def _get(self):
        if self.pending is None:
            return -35
        self.uc.mem_write(self.uc.reg_read(UC_ARM_REG_R1), self.pending)
        self.pending = None
        return 0

    def _alloc(self):
        self.uc.mem_write(self.uc.reg_read(UC_ARM_REG_R1), struct.pack("<I", BUF))
        return 0

    def _write(self):
        self.out = bytes(self.uc.mem_read(BUF, 4 * self.n))
        return 0

    def _schedule(self):
        ticks = self.uc.reg_read(UC_ARM_REG_R2)
        self.timers[self.uc.reg_read(UC_ARM_REG_R0)] = ticks
        return 1

    def deliver(self):
        for q, m in self.msgs:
            self.pending = m
            self.call(0x3E860, self.cfg[q], 0, 0, 0)
        self.msgs = []

    def master(self, dev, db):
        q = PADS if dev in (PAD_L, PAD_R) else GRIPS
        self.msgs.append((q, struct.pack("<BBxxIb19x", 1, 0, dev, db)))
        self.deliver()

    def report(self, rid, data):
        self.uc.mem_write(RPT, data + b"\0" * 32)
        r = self.call(HANDLERS[rid], RPT, len(data))
        self.last = list(self.msgs)
        self.deliver()
        return r

    def script_timer(self):
        """run the steps that are due next; returns their delay in ms, or None"""
        if not self.timers:
            return None
        t = self.timers
        self.timers = {}
        for work in t:
            fn = struct.unpack("<I", self.uc.mem_read(work + 4, 4))[0]
            self.call(fn & ~1, work)
        self.last = list(self.msgs)
        self.deliver()
        return max(t.values()) * 1000 // 32768

    def render(self, out):
        self.n = BLOCK[out]
        self.call(0x3EA94, PARENT[out], 0)  # second argument: silence before the first block
        s = struct.unpack("<%dh" % (2 * self.n), self.out)
        # channel 0 / 1 of the device: trackpads right / left, grips left / right
        return (s[1::2], s[0::2]) if out == PADS else (s[0::2], s[1::2])


class Ours:
    def __init__(self):
        d = tempfile.mkdtemp()
        wav = os.path.join(ROOT, "app/assets/haptics")
        subprocess.check_call([sys.executable, os.path.join(ROOT, "scripts/haptics-wav-to-header.py"),
                               "--output", d + "/haptics_waveforms.h"] +
                              sum((["--input", "haptics_waveform_%s=%s/%s.wav" % (n, wav, n)]
                                   for n in ("tick", "click", "scream", "meow")), []))
        so = d + "/haptic_host.so"
        subprocess.check_call(["gcc", "-O1", "-g", "-shared", "-fPIC", "-w", "-I" + HERE + "/host",
                               "-I" + ROOT + "/app/src", "-I" + d, "-Wl,-z,defs", "-o", so,
                               HERE + "/host/haptic_host.c", HERE + "/host/driver_host.c", "-lm"])
        self.l = ctypes.CDLL(so)

    def reset(self, stock=1):
        self.l.host_reset(stock)

    def report(self, rid, data):
        return self.l.host_report(rid, data, len(data))

    def render(self, out):
        n = BLOCK[out]
        a, b = (ctypes.c_int32 * n)(), (ctypes.c_int32 * n)()
        self.l.host_render(out, n, a, b)
        return tuple(a), tuple(b)


def rumble(i, l, r, gl=0, gr=0): return RUMBLE, struct.pack("<BHHbHb", 0, i, l, gl, r, gr)
def pulse(side, on, off, n): return PULSE, struct.pack("<BHHHb", side, on, off, n, 0)
def command(side, cmd, db): return COMMAND, struct.pack("<BBb", side, cmd, db)
def lfo(side, db, hz, ms, rate, depth): return LFO, struct.pack("<BbHHHB", side, db, hz, ms, rate, depth)
def sweep(side, db, ms, a, b): return SWEEP, struct.pack("<BbHHH", side, db, ms, a, b)


def sweep_rounding(events):
    """Both sides compute a sweep's phase as scale * (exp(x) - 1) in single precision, with different
    exp() of the C library (each right to the last bit but one). What that bit is worth at the output,
    as a part of full scale."""
    worst = 0.0
    for e in events.values():
        for rid, d in e:
            if rid == SWEEP:
                _, db, ms, a, b = struct.unpack("<BbHHH", d)
                ratio = math.log(b / a)
                scale = ms / 1000 * a * 2 * math.pi / abs(ratio)
                gain = 10 ** (max(-30, min(30, db)) / 20)
                worst += gain * scale * max(1, b / a) * 2 ** -22
    return worst


class Check:
    def __init__(self, valve, ours):
        self.v, self.o, self.fails, self.cases, self.samples = valve, ours, 0, 0, 0
        self.worst = [0, 0]

    def run(self, name, events, blocks, settings=None):
        """events: {block number: [reports]}"""
        v, o = self.v, self.o
        self.cases += 1
        v.reset()
        o.reset()
        for k, x in (settings or {}).items():
            v.settings[k] = x
            o.l.host_setting(k, x)
            if k == 76:
                for dev in (PAD_L, PAD_R, GRIP_L, GRIP_R):
                    v.master(dev, x)
        loud, extra = 0, sweep_rounding(events)
        tol = (1 + math.ceil(128 * extra), 3 + math.ceil(32768 * extra))
        for b in range(blocks):
            for rid, data in events.get(b, ()):
                rv, ro = v.report(rid, data), o.report(rid, data)
                if rv != ro:
                    return self.fail(name, "report %02x %s: Valve returns %d, ours %d" % (rid, data.hex(), rv, ro))
            for out in (PADS, GRIPS):
                for side, a, c in zip("LR", v.render(out), o.render(out)):
                    self.samples += len(a)
                    d = [abs(x - y) for x, y in zip(a, c)]
                    self.worst[out] = max(self.worst[out], max(d))
                    zero = 128 if out == PADS else 0
                    loud = max(loud, max(abs(x - zero) for x in a))
                    if max(d) > tol[out]:
                        i = next(i for i, x in enumerate(d) if x > tol[out])
                        return self.fail(name, "%s %s block %d sample %d: Valve %d, ours %d" %
                                         (("trackpad", "grip")[out], side, b, i, a[i], c[i]))
        return loud

    def fail(self, name, why):
        self.fails += 1
        if self.fails <= 25:
            print("DIFFERENT  %s: %s" % (name, why))


def scripts(ck):
    """scripts: the same steps after the same delays"""
    v, o = ck.v, ck.o
    for sid in range(0, 19):
        for side in (0, 1, 3, 4):
            ck.cases += 1
            v.reset(); o.reset()
            data = struct.pack("<BBb", side, sid, -3)
            v.report(SCRIPT, data); o.report(SCRIPT, data)
            for step in range(200):
                ov = o.l.host_timer_ms()
                tv = v.script_timer()
                if (tv is None) != (ov < 0) or (tv is not None and abs(tv - ov) > 1):
                    ck.fail("script %d side %d" % (sid, side), "step %d after %s ms, ours %s" % (step, tv, ov))
                    break
                if tv is None:
                    break
                o.l.host_timer()
                nxt = max(1, min(6, (o.l.host_timer_ms() + 7) // 8))
                bad = False
                for b in range(nxt):
                    for out in (PADS, GRIPS):
                        for a, c in zip(v.render(out), o.render(out)):
                            ck.samples += len(a)
                            if max(abs(x - y) for x, y in zip(a, c)) > (2, 80)[out]:
                                bad = True
                if bad:
                    ck.fail("script %d side %d" % (sid, side), "step %d sounds different" % step)
                    break


def main():
    valve, ours = Valve(sys.argv[1]), Ours()
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 400
    ck = Check(valve, ours)
    R = random.Random(20261224)

    for side in range(9):
        for cmd, db in ((1, 0), (1, -9), (1, -6), (1, -3), (1, 24), (1, 125), (2, 0), (2, -20), (2, 6), (0, 0), (3, 0)):
            ck.run("command side %d cmd %d %d dB" % (side, cmd, db), {0: [command(side, cmd, db)]}, 5)
        ck.run("lfo side %d" % side, {0: [lfo(side, -6, 120, 60, 9, 80)]}, 10)
        ck.run("sweep side %d" % side, {0: [sweep(side, -3, 120, 40, 220)]}, 17)
    for side in range(9):
        for on, off, cnt in ((0, 0, 0), (900, 0, 1), (900, 900, 3), (900, 900, 4), (900, 900, 0), (3000, 5000, 6), (600, 9000, 2), (250, 250, 9)):
            ck.run("pulse side %d %d/%d x%d" % (side, on, off, cnt), {0: [pulse(side, on, off, cnt)]}, 10)
    ck.run("tick again while it sounds", {i: [command(1, 1, -6)] for i in range(12)}, 14)
    ck.run("click over tick", {0: [command(1, 1, 0)], 1: [command(1, 2, 3)]}, 6)
    ck.run("tone goes on, its phase too", {0: [lfo(3, 0, 77, 200, 5, 100)], 9: [lfo(3, -6, 99, 100, 7, 50)]}, 24)
    ck.run("OFF ends everything", {0: [lfo(0, 0, 77, 2000, 0, 0), sweep(0, -6, 900, 50, 90), pulse(1, 900, 900, 90), command(0, 1, 6)], 1: [command(0, 0, 0)]}, 8)
    ck.run("OFF on the grips", {0: [lfo(5, 0, 77, 2000, 0, 0), rumble(0x8000, 40000, 40000)], 5: [command(3, 0, 0)], 9: [command(4, 0, 0)]}, 14)
    ck.run("volume", {0: [command(2, 1, 0), lfo(5, 0, 60, 60, 0, 0)]}, 10, {76: -12})
    ck.run("volume -28", {0: [command(2, 1, 0), lfo(5, 0, 60, 60, 0, 0)]}, 10, {76: -28})
    ck.run("long tone", {0: [lfo(0, -3, 50, 5000, 3, 60)]}, 640)
    for inten in (0, 16, 60, 100, 200, 1000, 8000, 16000, 32768, 65535):
        for l, r in ((0, 0), (999, 999), (1000, 1000), (13107, 9999), (13200, 10000), (30000, 0), (0, 30000), (65535, 65535)):
            ck.run("rumble %d %d/%d" % (inten, l, r), {0: [rumble(inten, l, r, 5, 5)]}, 12, {27: R.choice((0, -3, 4))})
    ck.run("rumble refreshed", {i * 6: [rumble(0, 20000 + i * 3000, 50000 - i * 4000)] for i in range(10)} | {60: [rumble(0, 0, 0)]}, 66)
    ck.run("rumble left to end", {0: [rumble(0, 50000, 50000)]}, 66)

    for i in range(n):
        ev = {}
        for _ in range(R.randint(1, 7)):
            k = R.randrange(5)
            side = R.randrange(9) | R.choice((0, 0, 0x80))
            e = (rumble(R.choice((0, 16, 60, 100, 200, 1000, 8000, 16000, 32768)), R.randrange(65536), R.randrange(65536)),
                 pulse(R.randrange(8), R.randrange(250, 4000), R.choice((0, R.randrange(5000))), R.randrange(8)),
                 command(side, R.randrange(4), R.randint(-128, 127)),
                 lfo(side, R.randint(-40, 40), R.randrange(1, 900), R.randrange(1, 200), R.randrange(60), R.randrange(101)),
                 sweep(side, R.randint(-40, 40), R.randrange(100, 400), R.randrange(20, 300), R.randrange(301, 900)))[k]
            ev.setdefault(R.randrange(12), []).append(e)
        ck.run("random %d %s" % (i, {b: [(hex(r), d.hex()) for r, d in e] for b, e in ev.items()}), ev, 30, {27: R.randint(-6, 6)})
    scripts(ck)

    print("%d cases, %d samples: %d different; largest rounding difference: trackpads %d of 256, grips %d of 32768" %
          (ck.cases, ck.samples, ck.fails, ck.worst[0], ck.worst[1]))
    return 1 if ck.fails else 0


if __name__ == "__main__":
    sys.exit(main())
