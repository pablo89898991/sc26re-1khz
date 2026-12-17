#!/usr/bin/env python3
"""
Stock IMU unit conversions: Valve's own instructions (6AE90BC5, accel 0x3bbac..0x3bc02 and gyro
0x3bd9c..0x3be00, run as slices of its IMU handler) against ofw_accel_to_report() /
ofw_gyro_to_report() in app/src/imu.c, in the ARM emulator.

  python3 tools/ofw_emu/imu_test.py <IBEX_FW_6AE90BC5.fw> <zephyr.elf>
"""
import random, struct, sys
from elftools.elf.elffile import ELFFile
from unicorn.arm_const import *
from pos_test import Cpu, OFW_BASE, RAM

F = lambda v: struct.unpack("<I", struct.pack("<f", v))[0]
U = lambda u: struct.unpack("<f", struct.pack("<I", u & 0xFFFFFFFF))[0]
SP = RAM + 0x38000
S = [globals()[f"UC_ARM_REG_S{i}"] for i in range(32)]


def f32(v):
    return U(F(v))


def main():
    fw, elf = sys.argv[1], sys.argv[2]
    v = Cpu()
    v.uc.mem_write(OFW_BASE, open(fw, "rb").read()[32:])
    o = Cpu()
    with open(elf, "rb") as fh:
        e = ELFFile(fh)
        for seg in e.iter_segments():
            if seg["p_type"] == "PT_LOAD" and seg["p_filesz"]:
                a = seg["p_paddr"] if seg["p_paddr"] < 0x100000 else seg["p_vaddr"]
                o.uc.mem_write(a, seg.data())
        sym = e.get_section_by_name(".symtab")
        fa = sym.get_symbol_by_name("ofw_accel_to_report")[0]["st_value"] & ~1
        fg = sym.get_symbol_by_name("ofw_gyro_to_report")[0]["st_value"] & ~1
    rnd = random.Random(5)
    two31 = 2.0 ** -31
    bad = [0, 0]
    n = 30000
    for i in range(n):
        # accel: three readings in m/s^2 as the decoder gives them (float of the q31 value)
        raw = [float(rnd.randint(-2**31, 2**31 - 1)) * rnd.choice([0.5, 0.25, 1.0]) for _ in range(3)]
        uc = v.uc
        uc.reg_write(UC_ARM_REG_SP, SP)
        uc.mem_write(SP, bytes(64))
        uc.reg_write(S[16], F(two31))
        uc.reg_write(S[18], F(f32(raw[0])))
        uc.reg_write(S[17], F(f32(raw[1])))
        uc.reg_write(UC_ARM_REG_R0, F(f32(raw[2])))
        uc.emu_start(0x3BBAC | 1, 0x3BC02, count=100)
        va = struct.unpack("<3h", uc.mem_read(SP + 36, 6))
        oa = []
        for r in raw:
            o.call(fa, floats=(f32(f32(r) * two31),))
            oa.append(struct.unpack("<h", struct.pack("<H", o.uc.reg_read(UC_ARM_REG_R0) & 0xFFFF))[0])
        if list(va) != oa:
            bad[0] += 1
            if bad[0] < 4:
                print(f"  DIFF accel {raw}: Valve {va} ours {oa}")
        # gyro: rad/s
        g = [f32(rnd.uniform(-40.0, 40.0)) for _ in range(3)]
        uc.mem_write(SP, bytes(64))
        uc.reg_write(S[20], F(g[0]))
        uc.reg_write(S[19], F(g[1]))
        uc.reg_write(S[18], F(g[2]))
        uc.reg_write(S[17], F(32767.0))
        uc.emu_start(0x3BD9C | 1, 0x3BE00, count=100)
        vg = struct.unpack("<3h", uc.mem_read(SP + 42, 6))
        og = []
        for x in g:
            o.call(fg, floats=(x,))
            og.append(struct.unpack("<h", struct.pack("<H", o.uc.reg_read(UC_ARM_REG_R0) & 0xFFFF))[0])
        if list(vg) != og:
            bad[1] += 1
            if bad[1] < 4:
                print(f"  DIFF gyro {g}: Valve {vg} ours {og}")
    print(f"accel: {bad[0]} of {n} differ, gyro: {bad[1]} of {n} differ")
    sys.exit(1 if any(bad) else 0)


if __name__ == "__main__":
    main()
