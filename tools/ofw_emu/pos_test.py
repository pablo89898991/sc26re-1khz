#!/usr/bin/env python3
"""
Trackpad position step: Valve's stock firmware against ours, in an ARM emulator (Unicorn).

Both binaries run as they are: Valve's function at 0x1c0b0 (OFW 6AE90BC5, after its init 0x1c094)
and ours, olympus_pad_position() from zephyr.elf. Both get the same finger paths (normalised 0..1
positions, touch on/off) and the same Steam settings; every output sample is compared.

  python3 tools/ofw_emu/pos_test.py <IBEX_FW_6AE90BC5.fw> <zephyr.elf> [--stock-only]

Exit code 0 = Stock trackpads identical to Valve in every case.
"""
import math, random, struct, sys
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE
from unicorn.arm_const import *
from elftools.elf.elffile import ELFFile

OFW_BASE = 0x8000
OFW_INIT, OFW_POS, OFW_GETSET = 0x1C094, 0x1C0B0, 0x1B364
RAM, RAM_SIZE = 0x20000000, 0x40000
STOP = 0x7FFF0  # return address: the emulation stops here
STACK_TOP = RAM + RAM_SIZE - 0x100
STATE = RAM + 0x30000
ARGS = RAM + 0x31000
OUT = RAM + 0x31100


def f2u(f):
    return struct.unpack("<I", struct.pack("<f", f))[0]


class Cpu:
    def __init__(self, flash_size=0x100000):
        self.uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
        self.uc.mem_map(0, flash_size)
        self.uc.mem_map(RAM, RAM_SIZE)
        # VFP on: CPACR full access to CP10/11, FPEXC.EN
        self.uc.reg_write(UC_ARM_REG_C1_C0_2, self.uc.reg_read(UC_ARM_REG_C1_C0_2) | (0xF << 20))
        self.uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
        self.settings = {}
        self.stubs = {}
        self.uc.hook_add(UC_HOOK_CODE, self._hook)

    def _hook(self, uc, addr, size, _):
        fn = self.stubs.get(addr)
        if fn:
            uc.reg_write(UC_ARM_REG_R0, fn(uc) & 0xFFFFFFFF)
            uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))

    def call(self, fn, ints=(), floats=(), stack_args=()):
        uc = self.uc
        sp = STACK_TOP - 4 * len(stack_args)
        for i, v in enumerate(stack_args):
            uc.mem_write(sp + 4 * i, struct.pack("<I", v & 0xFFFFFFFF))
        uc.reg_write(UC_ARM_REG_SP, sp)
        for r, v in zip((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3), ints):
            uc.reg_write(r, v & 0xFFFFFFFF)
        for r, v in zip((UC_ARM_REG_S0, UC_ARM_REG_S1), floats):
            uc.reg_write(r, f2u(v))
        uc.reg_write(UC_ARM_REG_LR, STOP | 1)
        uc.emu_start(fn | 1, STOP, count=200000)

    def i32(self, a):
        return struct.unpack("<i", self.uc.mem_read(a, 4))[0]

    def i16(self, a):
        return struct.unpack("<h", self.uc.mem_read(a, 2))[0]


class Valve:
    def __init__(self, fw_path, right):
        img = open(fw_path, "rb").read()[32:]
        self.cpu = Cpu()
        self.cpu.uc.mem_write(OFW_BASE, img)
        self.cpu.stubs[OFW_GETSET] = lambda uc: self.settings.get(uc.reg_read(UC_ARM_REG_R0), 0)
        self.settings = {}
        self.ps = STATE + 4  # the step works on pad_state + 4
        self.cpu.uc.mem_write(STATE, b"\0" * 0x200)
        self.cpu.call(OFW_INIT, ints=(self.ps, 1 if right else 0))

    def step(self, touched, nx, ny):
        self.cpu.call(OFW_POS, ints=(self.ps, 1 if touched else 0, OUT, OUT + 4), floats=(nx, ny))
        return self.cpu.i32(OUT), self.cpu.i32(OUT + 4)


class Ours:
    def __init__(self, elf_path, right):
        self.cpu = Cpu()
        with open(elf_path, "rb") as f:
            elf = ELFFile(f)
            for seg in elf.iter_segments():
                if seg["p_type"] == "PT_LOAD" and seg["p_filesz"] and seg["p_paddr"] < 0x100000:
                    self.cpu.uc.mem_write(seg["p_paddr"], seg.data())
            sym = elf.get_section_by_name(".symtab")
            self.fn = sym.get_symbol_by_name("olympus_pad_position")[0]["st_value"] & ~1
            # .data initial values (euro_min_cutoff etc.) at their RAM addresses
            for seg in elf.iter_segments():
                if seg["p_type"] == "PT_LOAD" and seg["p_vaddr"] >= RAM and seg["p_filesz"]:
                    self.cpu.uc.mem_write(seg["p_vaddr"], seg.data())
        self.right = right
        self.cpu.uc.mem_write(STATE, b"\0" * 0x400)

    def step(self, touched, nx, ny, sp):
        # struct olympus_steam_pad: filter, rotate, angle(i16), stabilise, stock, strength(i16), rate(f32)
        blob = struct.pack("<??h??hf", sp["filter"], sp["rotate"], sp["angle"], sp["stabilise"],
                           sp["stock"], sp["strength"], sp["rate"])
        self.cpu.uc.mem_write(ARGS, blob)
        self.cpu.call(self.fn, ints=(STATE, 1 if self.right else 0, 1 if touched else 0, ARGS),
                      floats=(nx, ny), stack_args=(OUT, OUT + 2))
        return self.cpu.i16(OUT), self.cpu.i16(OUT + 2)


# ---- finger paths: (touched, nx, ny) per 250/s frame ----
def path_circle(n, r, turns, cx=0.5, cy=0.5):
    return [(True, cx + r * math.cos(2 * math.pi * turns * i / n), cy + r * math.sin(2 * math.pi * turns * i / n)) for i in range(n)]


def path_line(n, x0, y0, x1, y1):
    return [(True, x0 + (x1 - x0) * i / (n - 1), y0 + (y1 - y0) * i / (n - 1)) for i in range(n)]


def path_rest(n, x, y, noise, seed):
    rnd = random.Random(seed)
    return [(True, x + rnd.gauss(0, noise), y + rnd.gauss(0, noise)) for _ in range(n)]


def lift(n=3):
    return [(False, 0.5, 0.5)] * n


def scenarios():
    rnd = random.Random(7)
    taps = []
    for k in range(6):
        x, y = rnd.uniform(0.2, 0.8), rnd.uniform(0.2, 0.8)
        taps += path_rest(12, x, y, 0.002, k) + lift(4)
    return {
        "slow circle": lift() + path_circle(500, 0.3, 1) + lift(),
        "fast circle": lift() + path_circle(250, 0.35, 4) + lift(),
        "swipe and lift": lift() + path_line(40, 0.1, 0.5, 0.9, 0.5) + lift() + path_line(25, 0.8, 0.2, 0.2, 0.8) + lift(),
        "finger at rest (noise)": lift() + path_rest(400, 0.6, 0.4, 0.0015, 1) + lift(),
        "taps": lift() + taps,
        "edges and corners": lift() + path_line(60, 0.0, 0.0, 1.0, 1.0) + path_line(60, 1.0, 0.0, 0.0, 1.0) + lift(),
        "press, then move": lift() + path_rest(30, 0.5, 0.5, 0.001, 3) + path_line(80, 0.5, 0.5, 0.75, 0.3) + lift(),
    }


SETTINGS = {
    "Steam default (filter on)": {65: 1},
    "filter off": {65: 0},
    "rotation 15 deg": {65: 1, 24: 1, 2: 15},
    "rotation -33 deg": {65: 1, 24: 1, 2: -33},
    "rotation 2 deg": {65: 1, 24: 1, 2: 2},
    "stabiliser": {65: 1, 80: 2},
    "rotation + stabiliser": {65: 1, 24: 1, 2: 20, 80: 2},
}


def ours_settings(s, stock):
    return {"filter": s.get(65, 1) != 0, "rotate": s.get(24, 0) != 0, "angle": s.get(2, 0),
            "stabilise": s.get(80, 0) == 2, "stock": stock, "strength": 5, "rate": 250.0}


def main():
    fw, elf = sys.argv[1], sys.argv[2]
    stock_only = "--stock-only" in sys.argv
    modes = [("Stock trackpads", True)] + ([] if stock_only else [("this firmware (filter at the measured rate = 250/s here)", False)])
    total_bad = {m: 0 for m, _ in modes}
    total = 0
    for mode, stock in modes:
        print(f"== {mode}")
        for sname, s in SETTINGS.items():
            for right in (False, True):
                for pname, path in scenarios().items():
                    v, o = Valve(fw, right), Ours(elf, right)
                    v.settings = s
                    bad, worst, first = 0, 0, None
                    for i, (t, nx, ny) in enumerate(path):
                        a = v.step(t, nx, ny)
                        b = o.step(t, nx, ny, ours_settings(s, stock))
                        d = max(abs(a[0] - b[0]), abs(a[1] - b[1]))
                        if d:
                            bad += 1
                            worst = max(worst, d)
                            first = first if first is not None else (i, a, b)
                    total += len(path)
                    total_bad[mode] += bad
                    side = "right" if right else "left"
                    if bad:
                        print(f"  DIFF {sname} / {side} / {pname}: {bad} of {len(path)} samples, max {worst} (first at {first[0]}: Valve {first[1]} ours {first[2]})")
            print(f"  {sname}: done")
    print()
    for mode, _ in modes:
        print(f"{mode}: {total_bad[mode]} samples differ")
    sys.exit(0 if total_bad[modes[0][0]] == 0 else 1)


if __name__ == "__main__":
    main()
