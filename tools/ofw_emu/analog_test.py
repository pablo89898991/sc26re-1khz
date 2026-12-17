#!/usr/bin/env python3
"""
Sticks and triggers: Valve's stock code against ours (app/src/analog.c, stock switches) in the ARM
emulator:
  - the range normaliser 0x3c590 against ofw_norm_step(), on random states and readings;
  - a stick axis, init 0x1c924 + step 0x1c994, against ofw_axis_init() / ofw_axis_step();
  - a trigger, init 0x1c9c8 + step 0x1ca60 (value and click), against ofw_trigger_init/step();
  - millivolts to SAADC counts, 0x3f2fc, against ofw_mv_to_counts().

  python3 tools/ofw_emu/analog_test.py <IBEX_FW_6AE90BC5.fw> <zephyr.elf>
"""
import random, struct, sys
from elftools.elf.elffile import ELFFile
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_S0
from pos_test import Cpu, OFW_BASE, RAM

V_NORM, V_AXIS_INIT, V_AXIS_STEP = 0x3C590, 0x1C924, 0x1C994
V_TRIG_INIT, V_TRIG_STEP, V_MV2CNT, V_CNT2MV = 0x1C9C8, 0x1CA60, 0x3F2FC, 0x3F380
OBJ, CAL, OUT = RAM + 0x30000, RAM + 0x31000, RAM + 0x31100
NAMES = ("ofw_norm_step", "ofw_axis_init", "ofw_axis_step", "ofw_trigger_init", "ofw_trigger_step",
         "ofw_mv_to_counts")


def f2u(f):
    return struct.unpack("<I", struct.pack("<f", f))[0]


def load(fw, elf):
    v = Cpu()
    v.uc.mem_write(OFW_BASE, open(fw, "rb").read()[32:])
    o = Cpu()
    with open(elf, "rb") as f:
        e = ELFFile(f)
        for seg in e.iter_segments():
            if seg["p_type"] == "PT_LOAD" and seg["p_filesz"]:
                a = seg["p_paddr"] if seg["p_paddr"] < 0x100000 else seg["p_vaddr"]
                o.uc.mem_write(a, seg.data())
        sym = e.get_section_by_name(".symtab")
        fn = {n: sym.get_symbol_by_name(n)[0]["st_value"] & ~1 for n in NAMES}
    return v, o, fn


def rand_norm(rnd):
    lo = rnd.randint(-500, 3500)
    hi = lo + rnd.choice([0, rnd.randint(-2000, 3000)])
    if rnd.random() < 0.05:
        hi = 0
    return struct.pack("<ffffBBxxfffB3xfBBxx",
                       rnd.choice([1.0, 0.15, 0.5]),
                       rnd.choice([0.0, 0.0, float(rnd.randint(-100, 4000))]),
                       float(lo), float(hi),
                       rnd.randint(0, 1), rnd.randint(0, 1),
                       rnd.choice([5.0, 10.0, 0.0, 3.3]),
                       rnd.choice([0.0, 0.4, 0.9, 1.0, rnd.random()]),
                       rnd.choice([0.05, 0.08, 10.0]),
                       rnd.randint(0, 1),
                       0.0,
                       rnd.randint(0, 1), rnd.randint(0, 1))


def main():
    fw, elf = sys.argv[1], sys.argv[2]
    rnd = random.Random(11)
    v, o, fn = load(fw, elf)
    fails = 0

    # 1. normaliser, 20000 random steps from random states
    bad = 0
    for i in range(20000):
        st = rand_norm(rnd)
        x = rnd.randint(-1000, 5000)
        v.uc.mem_write(OBJ, st)
        o.uc.mem_write(OBJ, st)
        v.call(V_NORM, ints=(OBJ, x))
        o.call(fn["ofw_norm_step"], ints=(OBJ, x))
        a = (v.uc.reg_read(UC_ARM_REG_S0), bytes(v.uc.mem_read(OBJ, 44)))
        b = (o.uc.reg_read(UC_ARM_REG_S0), bytes(o.uc.mem_read(OBJ, 44)))
        if a != b:
            bad += 1
            if bad < 4:
                print(f"  DIFF normaliser {i}: x={x} Valve {a[0]:#x} ours {b[0]:#x} state {a[1] == b[1]}")
    print(f"normaliser: {bad} of 20000 differ")
    fails += bad

    # 2. stick axes: random calibrations (counts), sweeps through and past both ends
    bad = total = 0
    for k in range(300):
        mn = rnd.randint(0, 900)
        c0 = rnd.randint(mn + 300, 2200)
        c1 = c0 + rnd.randint(0, 120)
        mx = rnd.randint(c1 + 300, 4095)
        cal = struct.pack("<4H", mn, mx, c0, c1)
        v.uc.mem_write(OBJ, bytes(96))
        o.uc.mem_write(OBJ, bytes(96))
        v.uc.mem_write(CAL, cal)
        o.uc.mem_write(CAL, cal)
        v.call(V_AXIS_INIT, ints=(CAL, OBJ))
        o.call(fn["ofw_axis_init"], ints=(OBJ, CAL))
        for x in list(range(mn - 60, mx + 60, 7)) + [c0, c1, (c0 + c1) >> 1, 65535]:
            v.call(V_AXIS_STEP, ints=(OBJ, x, OUT))
            o.call(fn["ofw_axis_step"], ints=(OBJ, x))
            a = struct.unpack("<h", v.uc.mem_read(OUT, 2))[0]
            b = struct.unpack("<h", struct.pack("<H", o.uc.reg_read(UC_ARM_REG_R0) & 0xFFFF))[0]
            total += 1
            if a != b:
                bad += 1
                if bad < 4:
                    print(f"  DIFF stick cal {mn},{mx},{c0},{c1} x={x}: Valve {a} ours {b}")
    print(f"stick axes: {bad} of {total} differ")
    fails += bad

    # 3. triggers: both directions, click thresholds, press and release sweeps
    bad = total = 0
    for k in range(300):
        idle = rnd.randint(100, 1200)
        pressed = idle + rnd.choice([1, -1]) * rnd.randint(50, 2500)
        pressed = max(0, min(4095, pressed))
        inv = rnd.randint(0, 1)
        setting = rnd.choice([40, 68, 90, 99, rnd.randint(40, 99)])
        v.uc.mem_write(RAM + 0x2FFF8, bytes(8 + 64))
        o.uc.mem_write(OBJ, bytes(64))
        tv = OBJ  # Valve's object starts with the normaliser, [44] = on
        v.call(V_TRIG_INIT, ints=(tv, pressed, idle, inv), stack_args=(setting,))
        o.call(fn["ofw_trigger_init"], ints=(OBJ, pressed, idle, inv), stack_args=(setting,))
        lo, hi = min(idle, pressed), max(idle, pressed)
        sweep = list(range(lo - 80, hi + 80, 5)) + list(range(hi + 80, lo - 80, -9)) + list(range(lo, hi, 3))
        for x in sweep:
            x = max(0, x)
            v.call(V_TRIG_STEP, ints=(tv, x, OUT))
            vc = v.uc.reg_read(UC_ARM_REG_R0) & 0xFF
            vo = struct.unpack("<H", v.uc.mem_read(OUT, 2))[0]
            o.call(fn["ofw_trigger_step"], ints=(OBJ, x, OUT + 8))
            oo = o.uc.reg_read(UC_ARM_REG_R0) & 0xFFFF
            oc = o.uc.mem_read(OUT + 8, 1)[0]
            total += 1
            if (vo, vc) != (oo, oc):
                bad += 1
                if bad < 4:
                    print(f"  DIFF trigger idle {idle} pressed {pressed} inv {inv} click {setting}% x={x}: Valve {vo},{vc} ours {oo},{oc}")
    print(f"triggers: {bad} of {total} differ")
    fails += bad

    # 4. millivolts -> counts on the stick (0) and trigger (4) channels
    bad = 0
    for ch in (0, 4):
        v.call(V_CNT2MV, ints=(ch, 4095))
        full = v.uc.reg_read(UC_ARM_REG_R0) & 0xFFFF
        for mv in list(range(0, 3400)) + [65535, 40000]:
            v.call(V_MV2CNT, ints=(ch, mv))
            o.call(fn["ofw_mv_to_counts"], ints=(full, mv))
            a, b = v.uc.reg_read(UC_ARM_REG_R0) & 0xFFFF, o.uc.reg_read(UC_ARM_REG_R0) & 0xFFFF
            if a != b:
                bad += 1
                if bad < 4:
                    print(f"  DIFF mV->counts ch {ch} (full {full} mV) {mv} mV: Valve {a} ours {b}")
        print(f"  channel {ch}: count 4095 = {full} mV")
    print(f"mV to counts: {bad} differ")
    fails += bad
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
