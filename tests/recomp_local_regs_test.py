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

from recomp import __main__ as recomp_main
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
        0xD503201F,  # 0x4C: nop
    ]
    # fn2 @ 0x50: fcmp (float), fcmp #0.0, fccmp (float), fcmp (double), and branches reading flags.
    # Regression for issue #27: nx::fcmp<float>/<double>(c, ...) must rewrite to rfl and set writes_fl.
    fn2 = [
        0x1E212000,  # 0x50: fcmp s0, s1
        0x5400010A,  # 0x54: b.ge 0x74 (+8 insns)
        0x1E202008,  # 0x58: fcmp s0, #0.0
        0x1E221400,  # 0x5C: fccmp s0, s2, #0, ne
        0x540000EA,  # 0x60: b.ge 0x7C (+7 insns)
        0x1E642060,  # 0x64: fcmp d3, d4
        0x540000EB,  # 0x68: b.lt 0x84 (+7 insns)
        0xD2800020,  # 0x6C: mov x0, #1
        0xD65F03C0,  # 0x70: ret
        0xD2800040,  # 0x74: mov x0, #2
        0xD65F03C0,  # 0x78: ret
        0xD2800060,  # 0x7C: mov x0, #3
        0xD65F03C0,  # 0x80: ret
        0xD2800080,  # 0x84: mov x0, #4
        0xD65F03C0,  # 0x88: ret
        0xD503201F,  # 0x8C: nop
    ]
    # fn3 @ 0x90: only writes flags via fcmp (no flag reads in the function); must flush rfl on ret.
    fn3 = [
        0x1E212000,  # 0x90: fcmp s0, s1
        0xD65F03C0,  # 0x94: ret
    ]
    # fn4 @ 0x98: sqdmulh 32-bit and 16-bit lanes (INT32_MIN * INT32_MIN must saturate to INT32_MAX without UB).
    fn4 = [
        0x4EA2B420,  # 0x98: sqdmulh v0.4s, v1.4s, v2.4s
        0x4E64B463,  # 0x9C: sqdmulh v3.8h, v3.8h, v4.8h  (Rd=3, Rn=3, Rm=4 -> verify below: Rn=3<<5, Rm=4<<16, Rd=3)
        0xD65F03C0,  # 0xA0: ret
        0xD503201F,  # 0xA4: nop
    ]
    all_insns = fn0 + fn1 + fn2 + fn3 + fn4
    raw = struct.pack(f"<{len(all_insns)}I", *all_insns)
    return raw, [_Fn(0x00, 0x3C), _Fn(0x40, 0x4C), _Fn(0x50, 0x8C), _Fn(0x90, 0x98), _Fn(0x98, 0xA4)]


def main():
    raw, fns = _build_image()
    an = _An(raw, fns)

    e_loc = emit.Emitter(an, prefix="loc", local_regs=True)
    loc_f0 = e_loc.function(fns[0])
    loc_f1 = e_loc.function(fns[1])
    loc_f2 = e_loc.function(fns[2])
    loc_f3 = e_loc.function(fns[3])
    loc_f4 = e_loc.function(fns[4])

    e_ref = emit.Emitter(an, prefix="ref", local_regs=False)
    ref_f0 = e_ref.function(fns[0])
    ref_f1 = e_ref.function(fns[1])
    ref_f2 = e_ref.function(fns[2])
    ref_f3 = e_ref.function(fns[3])
    ref_f4 = e_ref.function(fns[4])

    # Mega-function cutoffs: exceeding max_insns or max_calls disables local_regs (Issue #26 compile cliff).
    e_cap_insns = emit.Emitter(an, prefix="capi", local_regs=True, local_regs_max_insns=5, local_regs_max_calls=300)
    capi_f0 = e_cap_insns.function(fns[0])  # 15 insns > 5 -> local_regs disabled
    capi_f1 = e_cap_insns.function(fns[1])  # 3 insns <= 5 -> local_regs enabled
    assert "uint64_t rx0 = c.x[0]" not in capi_f0 and "/*FL*/" not in capi_f0 and "/*RL*/" not in capi_f0, capi_f0
    assert "uint64_t rx0 = c.x[0]" in capi_f1, capi_f1

    e_cap_calls = emit.Emitter(an, prefix="capc", local_regs=True, local_regs_max_insns=2000, local_regs_max_calls=0)
    # 0 disables call limit; test with max_calls=1 vs 2 calls (fn0 has 1 call -> enabled, while a 2-call limit check):
    e_cap_calls_strict = emit.Emitter(an, prefix="capc", local_regs=True, local_regs_max_insns=2000, local_regs_max_calls=1)
    assert "uint64_t rx0 = c.x[0]" in e_cap_calls.function(fns[0])
    assert "uint64_t rx0 = c.x[0]" in e_cap_calls_strict.function(fns[0])
    # Build a synthetic 2-call function to verify call-count cutoff disables local_regs:
    two_call_raw = struct.pack("<IIII", 0x94000001, 0x94000000, 0xD65F03C0, 0xD65F03C0)
    two_call_fns = [_Fn(0x00, 0x0C), _Fn(0x0C, 0x10)]
    e_two = emit.Emitter(_An(two_call_raw, two_call_fns), prefix="tc", local_regs=True,
                         local_regs_max_insns=2000, local_regs_max_calls=1)
    tc_f0 = e_two.function(two_call_fns[0])
    assert "uint64_t rx30 = c.x[30]" not in tc_f0 and "/*FL*/" not in tc_f0 and "/*RL*/" not in tc_f0, tc_f0

    # Per-file minimal forward declarations (recomp/__main__.py): only directly called known module funcs are declared.
    known = {e_loc.fn(fn.start) for fn in fns}
    decls_f0 = recomp_main.referenced_decls(loc_f0, known, "loc")
    assert decls_f0 == "void loc_00000040(nx::CPU& c);\n", decls_f0
    assert recomp_main.referenced_decls(loc_f1, known, "loc") == ""
    assert "loc_00000000" not in decls_f0 and "loc_00000050" not in decls_f0

    # sqdmulh must guard INT32_MIN * INT32_MIN signed overflow.
    assert "int64_t(1) << 62" in loc_f4, loc_f4
    assert "int64_t(1) << 30" in loc_f4, loc_f4

    # Static checks on emitted code:
    assert "uint64_t rx0 = c.x[0]" in loc_f0, loc_f0
    assert "nx::V128 rv0 = c.v[0]" in loc_f0, loc_f0
    assert "nx::Flags rfl{c.nf, c.zf, c.cf, c.vf};" in loc_f0, loc_f0
    assert "nx::subs64(rfl," in loc_f0, loc_f0
    assert "c.nf = rfl.nf; c.zf = rfl.zf; c.cf = rfl.cf; c.vf = rfl.vf;" in loc_f0, loc_f0
    # fn1 never uses flags, so it must not declare rfl
    assert "nx::Flags rfl" not in loc_f1, loc_f1
    # fn2 uses fcmp<float>, fccmp<float>, and fcmp<double>: all must target rfl, never c
    assert "nx::Flags rfl{c.nf, c.zf, c.cf, c.vf};" in loc_f2, loc_f2
    assert "nx::fcmp<float>(rfl," in loc_f2, loc_f2
    assert "nx::fcmp<double>(rfl," in loc_f2, loc_f2
    assert "nx::set_nzcv(rfl," in loc_f2, loc_f2
    assert "nx::fcmp<float>(c," not in loc_f2, loc_f2
    assert "nx::fcmp<double>(c," not in loc_f2, loc_f2
    assert "c.nf = rfl.nf; c.zf = rfl.zf; c.cf = rfl.cf; c.vf = rfl.vf;" in loc_f2, loc_f2
    # fn3 only calls fcmp: must detect writes_fl and flush rfl back to c on ret
    assert "nx::Flags rfl{c.nf, c.zf, c.cf, c.vf};" in loc_f3, loc_f3
    assert "nx::fcmp<float>(rfl," in loc_f3, loc_f3
    assert "nx::fcmp<float>(c," not in loc_f3, loc_f3
    assert "c.nf = rfl.nf; c.zf = rfl.zf; c.cf = rfl.cf; c.vf = rfl.vf;" in loc_f3, loc_f3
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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <nx/cpu.h>
#define NX_RESTRICT __restrict
constexpr uint64_t NXB = 0x10000000ull;

namespace nx {{
void call(CPU&, uint64_t) {{ std::abort(); }}
void unimpl(CPU&, uint64_t, const char*) {{ std::abort(); }}
void svc(CPU&, uint32_t, uint64_t) {{ std::abort(); }}
}}

{decls_f0}
{recomp_main.referenced_decls(ref_f0, {e_ref.fn(fn.start) for fn in fns}, "ref")}

{loc_f0}
{loc_f1}
{loc_f2}
{loc_f3}
{loc_f4}
{ref_f0}
{ref_f1}
{ref_f2}
{ref_f3}
{ref_f4}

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

    // Exercise fcmp/fccmp/double fcmp with hostile initial flags so stale rfl fails loudly.
    struct FcmpCase {{ float s0, s1, s2; double d3, d4; uint64_t want; }};
    const FcmpCase cases[] = {{
        {{ 1.0f, 3.14f, 3.14f, 2.0, 1.0, 1 }},   // s0 < s1, s0 != 0, s0 < s2, d3 >= d4 -> 1
        {{ 3.5f, 3.14f, 3.14f, 2.0, 1.0, 2 }},   // s0 >= s1 -> 2
        {{ 0.0f, 3.14f, 3.14f, 2.0, 1.0, 3 }},   // s0 < s1, s0 == 0 -> fccmp else nzcv=0 (nf==vf) -> 3
        {{ 2.0f, 3.14f, 1.5f,  2.0, 1.0, 3 }},   // s0 < s1, s0 != 0, s0 >= s2 -> 3
        {{ 1.0f, 3.14f, 3.14f, 0.5, 1.0, 4 }},   // s0 < s1, s0 != 0, s0 < s2, d3 < d4 -> 4
        {{ std::numeric_limits<float>::quiet_NaN(), 1.0f, 1.0f, 1.0, 1.0, 1 }},
    }};
    for (const auto& tc : cases) {{
        for (int init_fl = 0; init_fl < 16; ++init_fl) {{
            nx::CPU fl{{}}, fr{{}};
            fl.nf = fr.nf = (init_fl >> 3) & 1;
            fl.zf = fr.zf = (init_fl >> 2) & 1;
            fl.cf = fr.cf = (init_fl >> 1) & 1;
            fl.vf = fr.vf = init_fl & 1;
            fl.v[0].f32[0] = fr.v[0].f32[0] = tc.s0;
            fl.v[1].f32[0] = fr.v[1].f32[0] = tc.s1;
            fl.v[2].f32[0] = fr.v[2].f32[0] = tc.s2;
            fl.v[3].f64[0] = fr.v[3].f64[0] = tc.d3;
            fl.v[4].f64[0] = fr.v[4].f64[0] = tc.d4;
            loc_00000050(fl);
            ref_00000050(fr);
            assert(fl.x[0] == fr.x[0]);
            if (!std::isnan(tc.s0)) assert(fl.x[0] == tc.want);
            assert(fl.nf == fr.nf && fl.zf == fr.zf && fl.cf == fr.cf && fl.vf == fr.vf);
        }}
    }}
    // fn3: fcmp-only function must flush flags back to CPU.
    {{
        nx::CPU fl{{}}, fr{{}};
        fl.nf = fr.nf = 0; fl.zf = fr.zf = 1; fl.cf = fr.cf = 0; fl.vf = fr.vf = 1;
        fl.v[0].f32[0] = fr.v[0].f32[0] = -1.0f;
        fl.v[1].f32[0] = fr.v[1].f32[0] = 2.0f;
        loc_00000090(fl);
        ref_00000090(fr);
        assert(fl.nf == 1 && fl.zf == 0 && fl.cf == 0 && fl.vf == 0);
        assert(fl.nf == fr.nf && fl.zf == fr.zf && fl.cf == fr.cf && fl.vf == fr.vf);
    }}
    // fn4: sqdmulh INT32_MIN * INT32_MIN and INT16_MIN * INT16_MIN must saturate to MAX without UB.
    {{
        nx::CPU sl{{}}, sr{{}};
        sl.v[1].s32[0] = sr.v[1].s32[0] = INT32_MIN;
        sl.v[2].s32[0] = sr.v[2].s32[0] = INT32_MIN;
        sl.v[1].s32[1] = sr.v[1].s32[1] = INT32_MIN;
        sl.v[2].s32[1] = sr.v[2].s32[1] = INT32_MAX;
        sl.v[1].s32[2] = sr.v[1].s32[2] = 0x40000000;
        sl.v[2].s32[2] = sr.v[2].s32[2] = 0x40000000;
        sl.v[1].s32[3] = sr.v[1].s32[3] = -0x40000000;
        sl.v[2].s32[3] = sr.v[2].s32[3] = 0x40000000;
        sl.v[3].s16[0] = sr.v[3].s16[0] = INT16_MIN;
        sl.v[4].s16[0] = sr.v[4].s16[0] = INT16_MIN;
        sl.v[3].s16[1] = sr.v[3].s16[1] = 0x4000;
        sl.v[4].s16[1] = sr.v[4].s16[1] = 0x4000;
        loc_00000098(sl);
        ref_00000098(sr);
        assert(sl.v[0].s32[0] == INT32_MAX && sr.v[0].s32[0] == INT32_MAX);
        assert(sl.v[0].s32[1] == -INT32_MAX && sr.v[0].s32[1] == -INT32_MAX);
        assert(sl.v[0].s32[2] == 0x20000000 && sr.v[0].s32[2] == 0x20000000);
        assert(sl.v[0].s32[3] == -0x20000000 && sr.v[0].s32[3] == -0x20000000);
        assert(sl.v[3].s16[0] == INT16_MAX && sr.v[3].s16[0] == INT16_MAX);
        assert(sl.v[3].s16[1] == 0x2000 && sr.v[3].s16[1] == 0x2000);
    }}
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
