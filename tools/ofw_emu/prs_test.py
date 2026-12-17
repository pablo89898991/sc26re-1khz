#!/usr/bin/env python3
"""
Trackpad pressure and click (Valve's stock 0x1c1ec init / 0x1c274 step, with its filter, normaliser
and click hysteresis) against ours, olympus_pad_pressure_init() / olympus_pad_pressure_step(), and
the grip thresholds (stock 0x3d094 against olympus_grip_thresholds()), in the ARM emulator.

  python3 tools/ofw_emu/prs_test.py <IBEX_FW_6AE90BC5.fw> <zephyr.elf>
"""
import math, random, struct, sys
from elftools.elf.elffile import ELFFile
from unicorn.arm_const import UC_ARM_REG_R0
from pos_test import Cpu, OFW_BASE, RAM

V_INIT, V_STEP, V_GRIP = 0x1C1EC, 0x1C274, 0x3D094
OBJ, OUT = RAM + 0x30000, RAM + 0x31000


def load_ours(elf):
    cpu = Cpu()
    with open(elf, "rb") as f:
        e = ELFFile(f)
        for seg in e.iter_segments():
            if seg["p_type"] == "PT_LOAD" and seg["p_filesz"]:
                a = seg["p_paddr"] if seg["p_paddr"] < 0x100000 else seg["p_vaddr"]
                cpu.uc.mem_write(a, seg.data())
        sym = e.get_section_by_name(".symtab")
        fn = {n: sym.get_symbol_by_name(n)[0]["st_value"] & ~1
              for n in ("olympus_pad_pressure_init", "olympus_pad_pressure_step", "olympus_grip_thresholds")}
    return cpu, fn


def load_valve(fw):
    cpu = Cpu()
    cpu.uc.mem_write(OFW_BASE, open(fw, "rb").read()[32:])
    return cpu


def cases(rnd):
    out = []
    for mode in (1, 128):
        for scale in (2000, 1500, 3100, 900):
            for setting in (-1, 0, 10, 40, 75, 100):
                lo = rnd.randint(-300, 1500)
                out.append((mode, lo, lo + rnd.randint(400, 7000), scale, setting))
    out += [(1, 0x7FFF, 3000, 2000, 40), (1, 200, 3000, 0, 40), (1, 500, 0, 2000, 40),
            (1, 3000, 500, 2000, 40), (1, 800, 800, 2000, 40), (2, 100, 3000, 2000, 40), (0, 100, 3000, 2000, 40)]
    return out


def signal(rnd, lo, hi, n=400):
    span = max(abs(hi - lo), 50)
    out, v = [], lo
    for i in range(n):
        if i % 100 < 50:
            target = lo + span * (0.5 + 0.6 * math.sin(i / 9.0))   # presses through the click region
        else:
            target = lo + span * rnd.uniform(-0.2, 1.3)            # jumps, below and beyond calibration
        v = int(target + rnd.gauss(0, span * 0.02))
        out.append(max(-32768, min(32767, v)))
    return out


def main():
    fw, elf = sys.argv[1], sys.argv[2]
    rnd = random.Random(7)
    ours, fn = load_ours(elf)
    valve = load_valve(fw)
    total = bad = 0
    for mode, cmin, cmax, scale, setting in cases(rnd):
        # Valve: handler's call 0x1c750: first = max (or max - min for 0x80), second = min (or 0)
        if mode in (1, 128):
            first = cmax if mode == 1 else ((cmax - cmin + 0x8000) & 0xFFFF) - 0x8000
            second = cmin if mode == 1 else 0
            valve.uc.mem_write(OBJ, bytes(128))
            valve.call(V_INIT, ints=(OBJ, first, second, scale), stack_args=(setting,))
        else:
            valve.uc.mem_write(OBJ, bytes(128))           # stock leaves the object off (never initialised)
        ours.uc.mem_write(OBJ, bytes(64))
        ours.call(fn["olympus_pad_pressure_init"], ints=(OBJ, mode, cmin, cmax),
                  stack_args=(scale, setting))  # AAPCS: the caller sign-extends
        prev, click = 0, 0
        n_bad, first_bad = 0, None
        for i, raw in enumerate(signal(rnd, cmin, cmax)):
            valve.call(V_STEP, ints=(OBJ, raw & 0xFFFF, OUT, OUT + 4))
            vp = struct.unpack("<H", valve.uc.mem_read(OUT, 2))[0]
            vc = valve.uc.mem_read(OUT + 4, 1)[0]
            # ours: decode_pad's filter, then the step
            s = prev * 3 + raw
            prev = ((int(s / 4) + 0x8000) & 0xFFFF) - 0x8000
            ours.uc.mem_write(OUT + 8, bytes([click]))
            ours.call(fn["olympus_pad_pressure_step"], ints=(OBJ, prev, OUT + 8))
            op = ours.uc.reg_read(UC_ARM_REG_R0) & 0xFFFF
            click = ours.uc.mem_read(OUT + 8, 1)[0]
            total += 1
            if (vp, vc) != (op, click):
                n_bad += 1
                first_bad = first_bad or (i, raw, (vp, vc), (op, click))
        bad += n_bad
        tag = f"mode {mode} min {cmin} max {cmax} scale {scale} click pressure {setting}"
        print(f"  DIFF {tag}: {n_bad}, first {first_bad}" if n_bad else f"  same: {tag}")
    print(f"pressure: {bad} of {total} frames differ")

    gbad = 0
    for p in range(25, 401):
        for r in range(25, 101, 5):
            valve.uc.mem_write(OBJ, bytes(32))
            valve.uc.mem_write(OBJ + 14, struct.pack("<HH", p, r))
            valve.call(V_GRIP, ints=(OBJ, OUT, OUT + 2))
            v = struct.unpack("<HH", valve.uc.mem_read(OUT, 4))
            ours.call(fn["olympus_grip_thresholds"], ints=(p, r, OUT + 8, OUT + 10))
            o = struct.unpack("<HH", ours.uc.mem_read(OUT + 8, 4))
            if v != o:
                gbad += 1
                if gbad < 5:
                    print(f"  DIFF grip {p}% / {r}%: Valve {v} ours {o}")
    print(f"grip thresholds: {gbad} differ")
    sys.exit(1 if bad or gbad else 0)


if __name__ == "__main__":
    main()
