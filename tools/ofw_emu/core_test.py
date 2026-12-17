#!/usr/bin/env python3
"""
Trackpad core (electrodes -> touch and normalised position): Valve's stock 0x3d590 against ours,
olympus_pad_core(), in the ARM emulator. Same synthetic electrode frames for both: a finger as a
bump over the 8 x and 8 y electrodes, moving, pressing lighter and harder, at the edges, lifting.

  python3 tools/ofw_emu/core_test.py <IBEX_FW_6AE90BC5.fw> <zephyr.elf>
"""
import math, random, struct, sys
from unicorn.arm_const import *
from elftools.elf.elffile import ELFFile
from pos_test import Cpu, OFW_BASE, RAM, STATE, ARGS

OFW_CORE = 0x3D590
CAL = {False: 0x5673C, True: 0x5674C}  # stock tables: left, right
XS, YS, CALRAM = RAM + 0x32000, RAM + 0x32100, RAM + 0x32200


def u2f(u):
    return struct.unpack("<f", struct.pack("<I", u))[0]


class Valve:
    def __init__(self, fw, right, thr_on, thr_off, cal_on):
        self.cpu = Cpu()
        self.cpu.uc.mem_write(OFW_BASE, open(fw, "rb").read()[32:])
        st = bytearray(64)
        struct.pack_into("<I", st, 24, CAL[right])
        struct.pack_into("<hh?", st, 28, thr_on, thr_off, cal_on)
        self.cpu.uc.mem_write(STATE, bytes(st))

    def step(self, xs, ys):
        uc = self.cpu.uc
        uc.mem_write(XS, struct.pack("<8i", *xs))
        uc.mem_write(YS, struct.pack("<8i", *ys))
        self.cpu.call(OFW_CORE, ints=(STATE, XS, YS))
        m = uc.mem_read(STATE, 24)
        t = m[0]
        nx, ny, tp = struct.unpack_from("<IIi", m, 4)
        return t, nx, ny, tp


class Ours:
    def __init__(self, elf, right, thr_on, thr_off, cal_on, fw):
        self.cpu = Cpu()
        with open(elf, "rb") as f:
            e = ELFFile(f)
            for seg in e.iter_segments():
                if seg["p_type"] == "PT_LOAD" and seg["p_filesz"]:
                    a = seg["p_paddr"] if seg["p_paddr"] < 0x100000 else seg["p_vaddr"]
                    self.cpu.uc.mem_write(a, seg.data())
            self.fn = e.get_section_by_name(".symtab").get_symbol_by_name("olympus_pad_core")[0]["st_value"] & ~1
        img = open(fw, "rb").read()[32:]
        off = CAL[right] - OFW_BASE
        self.cpu.uc.mem_write(CALRAM, img[off:off + 16])  # the same four floats the stock code reads
        st = bytearray(32)
        struct.pack_into("<hh?", st, 24, thr_on, thr_off, cal_on)
        self.cpu.uc.mem_write(STATE, bytes(st))

    def step(self, xs, ys):
        uc = self.cpu.uc
        uc.mem_write(XS, struct.pack("<8i", *xs))
        uc.mem_write(YS, struct.pack("<8i", *ys))
        self.cpu.call(self.fn, ints=(STATE, XS, YS, CALRAM))
        m = uc.mem_read(STATE, 16)
        t = m[0]
        nx, ny, tp = struct.unpack_from("<IIi", m, 4)
        return t, nx, ny, tp


def finger(px, py, amp, width, rnd, noise=12, base=30):
    def axis(p):
        return [max(0, int(base + amp * math.exp(-((i / 7.0 - p) ** 2) / (2 * width * width)) + rnd.gauss(0, noise))) for i in range(8)]
    return axis(px), axis(py)


def frames(seed):
    rnd = random.Random(seed)
    out = []
    lift = lambda n=4: [finger(0.5, 0.5, 0, 0.1, rnd) for _ in range(n)]
    # slow circle, firm
    out += lift() + [finger(0.5 + 0.3 * math.cos(i / 40), 0.5 + 0.3 * math.sin(i / 40), 3000, 0.12, rnd) for i in range(250)] + lift()
    # light touch hovering around the thresholds (blend path)
    out += [finger(0.4, 0.6, a, 0.13, rnd) for a in list(range(200, 2600, 60)) + list(range(2600, 200, -45))] + lift()
    # edges and corners
    out += [finger(x, y, 2500, 0.1, rnd) for x, y in [(0.02, 0.5), (0.98, 0.5), (0.5, 0.01), (0.5, 0.99), (0.0, 0.0), (1.0, 1.0)] for _ in range(25)] + lift()
    # quick taps
    for k in range(10):
        p = (rnd.random(), rnd.random())
        out += [finger(p[0], p[1], 2800, 0.11, rnd) for _ in range(6)] + lift(3)
    # pressing harder and softer while moving
    out += [finger(0.2 + i / 300, 0.7 - i / 400, 1500 + 1400 * math.sin(i / 15), 0.12, rnd) for i in range(200)] + lift()
    # a wide, flat contact (palm-ish) and a thin one
    out += [finger(0.5, 0.5, 2000, 0.3, rnd) for _ in range(40)] + [finger(0.3, 0.3, 4000, 0.05, rnd) for _ in range(40)] + lift()
    return out


def main():
    fw, elf = sys.argv[1], sys.argv[2]
    total = bad = 0
    for right in (False, True):
        for thr_on, thr_off in ((1300, 1000), (1600, 1200), (900, 700)):
            for cal_on in (True, False):
                v = Valve(fw, right, thr_on, thr_off, cal_on)
                o = Ours(elf, right, thr_on, thr_off, cal_on, fw)
                n_bad, first = 0, None
                for i, (xs, ys) in enumerate(frames(1 + right)):
                    a, b = v.step(xs, ys), o.step(xs, ys)
                    total += 1
                    if a != b:
                        n_bad += 1
                        first = first or (i, a, b)
                bad += n_bad
                tag = f"{'right' if right else 'left'} thresholds {thr_on}/{thr_off} calibration {'on' if cal_on else 'off'}"
                if n_bad:
                    i, a, b = first
                    print(f"  DIFF {tag}: {n_bad} frames, first {i}: Valve touched={a[0]} x={u2f(a[1]):.7f} y={u2f(a[2]):.7f} p={a[3]} | ours touched={b[0]} x={u2f(b[1]):.7f} y={u2f(b[2]):.7f} p={b[3]}")
                else:
                    print(f"  same: {tag}")
    print(f"core: {bad} of {total} frames differ")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
