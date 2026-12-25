#!/usr/bin/env python3
"""Verify XenonRecomp-style local register promotion in recomp/emit.py."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from recomp import emit


class _Mod:
    def __init__(self, image: bytes):
        self.image = image


class _Fn:
    def __init__(self, start: int, end: int):
        self.start = start
        self.end = end


class _An:
    def __init__(self, image: bytes, fns):
        self.module = _Mod(image)
        self.functions = fns
        self.jump_tables = {}
        self.plt = {}


def _build_image():
    # Two small AArch64 functions:
    # fn0 @ 0x00: loops over [x0..x0+x1*8), writes sum + x2 (read-only) to [x0+i*8],
    #             calls fn1 @ 0x40 via bl, adds returned x0 to x3, updates q0, returns.
    # fn1 @ 0x40: x0 = x0 + 7; v0 = v0 + v1 (fadd.4s); ret.
    fn0 = [
        0xD2800003,  # mov x3, #0
        0xF8617804,  # ldr x4, [x0, x1, lsl #3]  (actually use simpler offset addressing)
    ]
    # Use clean, unambiguous AArch64 encodings:
    fn0 = [
        0xD2800003,  # 0x00: mov x3, #0
        0xD2800004,  # 0x04: mov x4, #0
        # loop @ 0x08:
        0xF9400005,  # 0x08: ldr x5, [x0]
        0x8B0200A5,  # 0x0C: add x5, x5, x2
        0xF9000005,  # 0x10: str x5, [x0]
        0x8B050063,  # 0x14: add x3, x3, x5
        0x91002000,  # 0x18: add x0, x0, #8
        0x91000484,  # 0x1C: add x4, x4, #1
        0xEB01009F,  # 0x20: cmp x4, x1
        0x54FFFF23,  # 0x24: b.lo 0x08 (-28 bytes = -7 insns)
        0xAA0303E0,  # 0x28: mov x0, x3
        0x94000006,  # 0x2C: bl 0x44 (+24 bytes = +6 insns)
        0x8B020000,  # 0x30: add x0, x0, x2
        0x3D800000,  # 0x34: str q0, [x0, #0]  -> wait x0 is sum, use x6 as out ptr!
    ]
    fn0 = [
        0xD2800003,  # 0x00: mov x3, #0
        0xD2800004,  # 0x04: mov x4, #0
        # loop @ 0x08:
        0xF9400005,  # 0x08: ldr x5, [x0]
        0x8B0200A5,  # 0x0C: add x5, x5, x2
        0xF9000005,  # 0x10: str x5, [x0]
        0x8B050063,  # 0x14: add x3, x3, x5
        0x91002000,  # 0x18: add x0, x0, #8
        0x91000484,  # 0x1C: add x4, x4, #1
        0xEB01009F,  # 0x20: cmp x4, x1
        0x54FFFF23,  # 0x24: b.lo 0x08
        0xAA0303E0,  # 0x28: mov x0, x3
        0x94000005,  # 0x2C: bl 0x40 (+20 bytes = +5 insns)
        0x8B020000,  # 0x30: add x0, x0, x2
        0x3D8000C0,  # 0x34: str q0, [x6]
        0xD65F03C0,  # 0x38: ret
        0xD503201F,  # 0x3C: nop
    ]
    fn1 = [
        0x91001C00,  # 0x40: add x0, x0, #7
        0x4E21D400,  # 0x44: fadd v0.4s, v0.4s, v1.4s
        0xD65F03C0,  # 0x48: ret
    ]
    raw = struct.pack(f"<{len(fn0) + len(fn1)}I", *(fn0 + fn1))
    return raw, [_Fn(0x00, 0x3C), _Fn(0x40, 0x4C)]


def main():
    raw, fns = _build_image()
    an = _An(raw, fns)

    e_loc = emit.Emitter(an, prefix="loc", local_regs=True)
    loc_f0 = e_loc.function(fns[0])
    loc_f1 = e_loc.function(fns[1])

    e_ref = emit.Emitter(an, prefix="ref", local_regs=False)
    ref_f0 = e_ref.function(fns[0])
    ref_f1 = e_ref.function(fns[1])

    # Static checks on emitted code:
    assert "uint64_t rx0 = c.x[0]" in loc_f0, loc_f0
    assert "nx::V128 rv0 = c.v[0]" in loc_f0, loc_f0
    assert "nx::Flags rfl{c.nf, c.zf, c.cf, c.vf};" in loc_f0, loc_f0
    assert "nx::subs64(rfl," in loc_f0, loc_f0
    assert "c.nf = rfl.nf; c.zf = rfl.zf; c.cf = rfl.cf; c.vf = rfl.vf;" in loc_f0, loc_f0
    # fn1 never uses flags, so it must not declare rfl
    assert "nx::Flags rfl" not in loc_f1, loc_f1
    # x2 is read-only in fn0, so it must NOT be flushed back to c.x[2]
    assert "c.x[2] = rx2;" not in loc_f0, loc_f0
    # x0 is written, so it MUST be flushed before bl and before ret
    assert "c.x[0] = rx0;" in loc_f0, loc_f0
    assert "rx0 = c.x[0];" in loc_f0, loc_f0
    assert "/*FL*/" not in loc_f0 and "/*RL*/" not in loc_f0, loc_f0
    assert "/*FL*/" not in ref_f0 and "/*RL*/" not in ref_f0, ref_f0

    compiler = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("g++")
    assert compiler, "C++ compiler required"

    harness = f"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <nx/cpu.h>
#define NX_RESTRICT __restrict
constexpr uint64_t NXB = 0x10000000ull;

namespace nx {{
void call(CPU&, uint64_t) {{ std::abort(); }}
void unimpl(CPU&, uint64_t, const char*) {{ std::abort(); }}
void svc(CPU&, uint32_t, uint64_t) {{ std::abort(); }}
}}

void loc_00000040(nx::CPU& NX_RESTRICT c);
void ref_00000040(nx::CPU& NX_RESTRICT c);

{loc_f0}
{loc_f1}
{ref_f0}
{ref_f1}

int main() {{
    uint64_t buf_loc[8] = {{10, 20, 30, 40, 50, 60, 70, 80}};
    uint64_t buf_ref[8] = {{10, 20, 30, 40, 50, 60, 70, 80}};
    alignas(16) float out_loc[4] = {{}}, out_ref[4] = {{}};

    nx::CPU cl{{}}, cr{{}};
    cl.x[0] = reinterpret_cast<uint64_t>(buf_loc);
    cr.x[0] = reinterpret_cast<uint64_t>(buf_ref);
    cl.x[1] = cr.x[1] = 8;
    cl.x[2] = cr.x[2] = 5;
    cl.x[6] = reinterpret_cast<uint64_t>(out_loc);
    cr.x[6] = reinterpret_cast<uint64_t>(out_ref);
    for (int i = 0; i < 4; ++i) {{
        cl.v[0].f32[i] = cr.v[0].f32[i] = float(i + 1);
        cl.v[1].f32[i] = cr.v[1].f32[i] = float(10 * (i + 1));
    }}

    loc_00000000(cl);
    ref_00000000(cr);

    assert(cl.x[0] == cr.x[0]);
    assert(cl.x[2] == 5 && cr.x[2] == 5);
    assert(cl.x[3] == cr.x[3]);
    assert(cl.x[4] == cr.x[4]);
    assert(cl.x[5] == cr.x[5]);
    assert(std::memcmp(buf_loc, buf_ref, sizeof(buf_loc)) == 0);
    assert(std::memcmp(out_loc, out_ref, sizeof(out_loc)) == 0);
    assert(std::memcmp(&cl.v[0], &cr.v[0], sizeof(cl.v[0])) == 0);
    assert(cl.nf == cr.nf && cl.zf == cr.zf && cl.cf == cr.cf && cl.vf == cr.vf);
    std::puts("recomp local regs: OK");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory(prefix="recomp-local-regs-") as td:
        src = Path(td) / "test.cpp"
        exe = Path(td) / ("test.exe" if os.name == "nt" else "test")
        src.write_text(harness, encoding="utf-8")
        subprocess.run([compiler, "-std=c++20", "-O2", f"-I{ROOT / 'runtime' / 'include'}", str(src), "-o", str(exe)],
                       check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
