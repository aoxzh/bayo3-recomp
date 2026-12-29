#!/usr/bin/env python3
"""Standalone verification of runtime/src/nvn/nvn_spirv_patch.cpp Mali SPIR-V legalization.

Builds nvn_spirv_patch.cpp directly with host stubs, verifies synthetic edge cases (including
reordered gl_PerVertex members, TCS/TES arrays of gl_PerVertex, active interlock/ClipDistance
preservation, and Invariant deduplication), and sweeps all available Bayonetta 3 SPIR-V shaders
under a mock ARM Mali capability mask, validating 100% of outputs with spirv-val --target-env vulkan1.3.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

HARNESS_CPP = r'''
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "nvn/nvn_pipeline.h"

namespace nx {
void log(const char*, ...) {}
[[noreturn]] void fatal(const char*, ...) { std::_Exit(86); }
}  // namespace nx

namespace nx::nvn {
VkFormat vk_vertex_format(uint32_t) { return VK_FORMAT_UNDEFINED; }
}  // namespace nx::nvn

static bool read_spv(const std::string& path, std::vector<uint32_t>& words) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    auto sz = f.tellg();
    if (sz < 20 || sz % 4 != 0) return false;
    words.resize(size_t(sz) / 4);
    f.seekg(0);
    return bool(f.read(reinterpret_cast<char*>(words.data()), sz));
}

static bool write_spv(const std::string& path, const std::vector<uint32_t>& words) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    return bool(f.write(reinterpret_cast<const char*>(words.data()), std::streamsize(words.size() * 4)));
}

int main(int argc, char** argv) {
    using namespace nx::nvn;
    if (argc < 4) {
        std::fprintf(stderr, "usage: harness <single|batch|inv> <in> <out>\n");
        return 2;
    }
    const std::string mode = argv[1];
    // Strict ARM Mali (G610/G615/G710/G720/Immortalis-G925/Mali-G1-Ultra) capability mask:
    // subgroupSupportedStages = FRAGMENT | COMPUTE, no fragment shader interlock,
    // shaderClipDistance=0, shaderCullDistance=0, shaderTessellationAndGeometryPointSize=0.
    SpirvSanitizeCaps mali{};
    mali.subgroup_supported_stages = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    mali.fragment_shader_interlock = false;
    mali.clip_distance = false;
    mali.cull_distance = false;
    mali.tess_point_size = false;

    if (mode == "single") {
        std::vector<uint32_t> in, out;
        if (!read_spv(argv[2], in)) return 3;
        SpirvSanitizeStats st{};
        bool changed = sanitize_spirv_capabilities(in, mali, out, &st);
        const auto& emit = changed ? out : in;
        if (!write_spv(argv[3], emit)) return 4;
        std::printf("changed=%d interlock=%d subgroup=%d per_vertex=%u\n",
                    int(changed), int(st.stripped_interlock), int(st.stripped_subgroup_caps),
                    st.stripped_per_vertex_members);
        return 0;
    }
    if (mode == "inv") {
        // Test patched_spirv() invariant deduplication on a Vertex shader.
        std::vector<uint32_t> in;
        if (!read_spv(argv[2], in)) return 3;
        ShaderInfo s{};
        s.hash = "inv-test";
        s.stage = ShaderStage::Vertex;
        s.spirv = in;
        std::vector<uint32_t> out = patched_spirv(&s, nullptr, 0, nullptr);
        if (!write_spv(argv[3], out)) return 4;
        return 0;
    }
    if (mode == "batch") {
        namespace fs = std::filesystem;
        const fs::path in_dir = argv[2];
        const fs::path out_dir = argv[3];
        fs::create_directories(out_dir);
        size_t total = 0, changed_cnt = 0, interlock_cnt = 0, subgroup_cnt = 0, per_vertex_mods = 0;
        uint64_t per_vertex_members = 0;
        for (const auto& entry : fs::directory_iterator(in_dir)) {
            if (!entry.is_regular_file() || entry.path().extension() != ".spv") continue;
            std::vector<uint32_t> in, out;
            if (!read_spv(entry.path().string(), in)) {
                std::fprintf(stderr, "failed to read %s\n", entry.path().string().c_str());
                return 3;
            }
            SpirvSanitizeStats st{};
            bool changed = sanitize_spirv_capabilities(in, mali, out, &st);
            const auto& emit = changed ? out : in;
            if (!write_spv((out_dir / entry.path().filename()).string(), emit)) return 4;
            total++;
            if (changed) changed_cnt++;
            if (st.stripped_interlock) interlock_cnt++;
            if (st.stripped_subgroup_caps) subgroup_cnt++;
            if (st.stripped_per_vertex_members) {
                per_vertex_mods++;
                per_vertex_members += st.stripped_per_vertex_members;
            }
        }
        std::printf("total=%zu changed=%zu interlock=%zu subgroup=%zu per_vertex_mods=%zu per_vertex_members=%llu\n",
                    total, changed_cnt, interlock_cnt, subgroup_cnt, per_vertex_mods,
                    (unsigned long long)per_vertex_members);
        return 0;
    }
    return 2;
}
'''


def find_compiler():
    if env := os.environ.get('CXX'):
        if Path(env).is_file():
            return [env]
        return shlex.split(env, posix=(os.name != 'nt'))
    for name in ('clang++', 'g++', 'c++'):
        if p := shutil.which(name):
            return [p]
    for cand in (
        Path(r'C:\msys64\clang64\bin\clang++.exe'),
        Path(r'C:\msys64\ucrt64\bin\g++.exe'),
    ):
        if cand.is_file():
            return [str(cand)]
    raise SystemExit('No C++ compiler found (set CXX)')


def find_vulkan_include():
    candidates = [
        os.environ.get('VULKAN_HEADERS'),
        os.environ.get('VULKAN_SDK') and str(Path(os.environ['VULKAN_SDK']) / 'include'),
        str(ROOT / 'private/toolchains/Vulkan-Headers-1.4.357/include'),
        str(ROOT / 'private/win/tools/Vulkan-Headers/include'),
    ]
    for c in candidates:
        if c and (Path(c) / 'vulkan/vulkan.h').is_file():
            return Path(c)
    raise SystemExit('Vulkan headers not found (set VULKAN_HEADERS or VULKAN_SDK)')


def find_spirv_tool(name):
    if p := shutil.which(name):
        return p
    local_app = os.environ.get('LOCALAPPDATA')
    if local_app:
        ndk_root = Path(local_app) / 'Android/Sdk/ndk'
        if ndk_root.is_dir():
            for p in sorted(ndk_root.glob(f'*/shader-tools/*/{name}*'), reverse=True):
                if p.is_file():
                    return str(p)
    for base in (ROOT / 'private/win/tools/SPIRV-Tools', ROOT / 'private/toolchains/SPIRV-Tools'):
        for p in base.rglob(f'{name}*'):
            if p.is_file() and p.suffix in ('', '.exe'):
                return str(p)
    raise SystemExit(f'{name} not found on PATH or in Android NDK')


def inspect_spv(path: Path):
    raw = path.read_bytes()
    words = struct.unpack('<' + 'I' * (len(raw) // 4), raw)
    assert words[0] == 0x07230203
    caps, exts, member_builtins, var_builtins = set(), set(), set(), set()
    stage = None
    invariant_decs = 0
    i = 5
    while i < len(words):
        n = words[i] >> 16
        op = words[i] & 0xFFFF
        assert n > 0 and i + n <= len(words)
        w = words[i:i + n]
        if op == 17 and n == 2:
            caps.add(w[1])
        elif op == 10 and n >= 2:
            s = struct.pack('<' + 'I' * (n - 1), *w[1:]).split(b'\x00')[0].decode('ascii', 'replace')
            exts.add(s)
        elif op == 15 and n >= 3:
            stage = w[1]
        elif op == 71 and n >= 3:
            if w[2] == 11 and n >= 4:
                var_builtins.add(w[3])
            if w[2] == 18:
                invariant_decs += 1
        elif op == 72 and n >= 4:
            if w[3] == 11 and n >= 5:
                member_builtins.add(w[4])
            if w[3] == 18:
                invariant_decs += 1
        i += n
    return {
        'stage': stage,
        'caps': caps,
        'exts': exts,
        'var_builtins': var_builtins,
        'member_builtins': member_builtins,
        'invariant_decs': invariant_decs,
    }


def run_synthetic_tests(exe: Path, spirv_as: str, spirv_val: str, tmp: Path):
    def assemble(name: str, text: str) -> Path:
        asm = tmp / f'{name}.spvasm'
        spv = tmp / f'{name}.spv'
        asm.write_text(text, encoding='utf-8')
        subprocess.run([spirv_as, '--target-env', 'vulkan1.3', str(asm), '-o', str(spv)], check=True)
        subprocess.run([spirv_val, '--target-env', 'vulkan1.3', str(spv)], check=True)
        return spv

    def sanitize(name: str, src: Path):
        dst = tmp / f'{name}.out.spv'
        res = subprocess.run([str(exe), 'single', str(src), str(dst)], check=True, capture_output=True, text=True)
        subprocess.run([spirv_val, '--target-env', 'vulkan1.3', str(dst)], check=True)
        return dst, res.stdout.strip(), inspect_spv(dst)

    # 1. FS with unused SPV_EXT_fragment_shader_interlock -> stripped; active subgroup ops kept (FS is supported).
    fs_unused = assemble('fs_unused_interlock', '''
OpCapability Shader
OpCapability GroupNonUniformBallot
OpCapability GroupNonUniformShuffle
OpCapability FragmentShaderPixelInterlockEXT
OpExtension "SPV_EXT_fragment_shader_interlock"
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main" %color
OpExecutionMode %main OriginUpperLeft
OpDecorate %color Location 0
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%vec4 = OpTypeVector %float 4
%ptr = OpTypePointer Output %vec4
%color = OpVariable %ptr Output
%one = OpConstant %float 1
%v = OpConstantComposite %vec4 %one %one %one %one
%main = OpFunction %void None %fn
%l = OpLabel
OpStore %color %v
OpReturn
OpFunctionEnd
''')
    _, out_str, info = sanitize('fs_unused_interlock', fs_unused)
    assert 'changed=1 interlock=1 subgroup=0 per_vertex=0' in out_str, out_str
    assert 'SPV_EXT_fragment_shader_interlock' not in info['exts']
    assert 5378 not in info['caps']
    assert 64 in info['caps'] and 65 in info['caps']  # FRAGMENT is in subgroup_supported_stages

    # 2. FS with ACTUALLY USED OpBeginInvocationInterlockEXT/OpEndInvocationInterlockEXT -> NOT stripped!
    fs_used = assemble('fs_used_interlock', '''
OpCapability Shader
OpCapability FragmentShaderPixelInterlockEXT
OpExtension "SPV_EXT_fragment_shader_interlock"
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main" %color
OpExecutionMode %main OriginUpperLeft
OpExecutionMode %main PixelInterlockOrderedEXT
OpDecorate %color Location 0
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%vec4 = OpTypeVector %float 4
%ptr = OpTypePointer Output %vec4
%color = OpVariable %ptr Output
%one = OpConstant %float 1
%v = OpConstantComposite %vec4 %one %one %one %one
%main = OpFunction %void None %fn
%l = OpLabel
OpBeginInvocationInterlockEXT
OpStore %color %v
OpEndInvocationInterlockEXT
OpReturn
OpFunctionEnd
''')
    _, out_str, info = sanitize('fs_used_interlock', fs_used)
    assert 'changed=0 interlock=0' in out_str, out_str
    assert 'SPV_EXT_fragment_shader_interlock' in info['exts']
    assert 5378 in info['caps']

    # 3. VS with REORDERED gl_PerVertex {ClipDistance[8], Position, CullDistance[1], PointSize} + unused subgroup caps.
    # Verifies member index remapping: Position 1->0, PointSize 3->1, Clip/Cull dropped, subgroup caps dropped.
    vs_reordered = assemble('vs_reordered', '''
OpCapability Shader
OpCapability GroupNonUniformVote
OpCapability GroupNonUniformBallot
OpCapability GroupNonUniformShuffle
OpCapability ClipDistance
OpCapability CullDistance
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pv
OpName %PerVertex "gl_PerVertex"
OpMemberName %PerVertex 0 "gl_ClipDistance"
OpMemberName %PerVertex 1 "gl_Position"
OpMemberName %PerVertex 2 "gl_CullDistance"
OpMemberName %PerVertex 3 "gl_PointSize"
OpDecorate %PerVertex Block
OpMemberDecorate %PerVertex 0 BuiltIn ClipDistance
OpMemberDecorate %PerVertex 1 Invariant
OpMemberDecorate %PerVertex 1 BuiltIn Position
OpMemberDecorate %PerVertex 2 BuiltIn CullDistance
OpMemberDecorate %PerVertex 3 BuiltIn PointSize
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%vec4 = OpTypeVector %float 4
%uint = OpTypeInt 32 0
%int = OpTypeInt 32 1
%u8 = OpConstant %uint 8
%u1 = OpConstant %uint 1
%farr8 = OpTypeArray %float %u8
%farr1 = OpTypeArray %float %u1
%PerVertex = OpTypeStruct %farr8 %vec4 %farr1 %float
%ptr_pv = OpTypePointer Output %PerVertex
%ptr_v4 = OpTypePointer Output %vec4
%ptr_f = OpTypePointer Output %float
%pv = OpVariable %ptr_pv Output
%i1 = OpConstant %int 1
%i3 = OpConstant %int 3
%one = OpConstant %float 1
%pos = OpConstantComposite %vec4 %one %one %one %one
%main = OpFunction %void None %fn
%l = OpLabel
%p_pos = OpAccessChain %ptr_v4 %pv %i1
OpStore %p_pos %pos
%p_ps = OpAccessChain %ptr_f %pv %i3
OpStore %p_ps %one
OpReturn
OpFunctionEnd
''')
    _, out_str, info = sanitize('vs_reordered', vs_reordered)
    assert 'changed=1 interlock=0 subgroup=1 per_vertex=2' in out_str, out_str
    assert not ({62, 64, 65, 32, 33} & info['caps']), info['caps']
    assert 3 not in info['member_builtins'] and 4 not in info['member_builtins']
    assert 0 in info['member_builtins'] and 1 in info['member_builtins']

    # 4. VS where ClipDistance IS accessed -> ClipDistance kept, only unused CullDistance stripped.
    vs_clip_used = assemble('vs_clip_used', '''
OpCapability Shader
OpCapability ClipDistance
OpCapability CullDistance
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pv
OpDecorate %PerVertex Block
OpMemberDecorate %PerVertex 0 BuiltIn Position
OpMemberDecorate %PerVertex 1 BuiltIn ClipDistance
OpMemberDecorate %PerVertex 2 BuiltIn CullDistance
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%vec4 = OpTypeVector %float 4
%uint = OpTypeInt 32 0
%int = OpTypeInt 32 1
%u8 = OpConstant %uint 8
%u1 = OpConstant %uint 1
%farr8 = OpTypeArray %float %u8
%farr1 = OpTypeArray %float %u1
%PerVertex = OpTypeStruct %vec4 %farr8 %farr1
%ptr_pv = OpTypePointer Output %PerVertex
%ptr_v4 = OpTypePointer Output %vec4
%ptr_f = OpTypePointer Output %float
%pv = OpVariable %ptr_pv Output
%i0 = OpConstant %int 0
%i1 = OpConstant %int 1
%one = OpConstant %float 1
%pos = OpConstantComposite %vec4 %one %one %one %one
%main = OpFunction %void None %fn
%l = OpLabel
%p_pos = OpAccessChain %ptr_v4 %pv %i0
OpStore %p_pos %pos
%p_clip = OpAccessChain %ptr_f %pv %i1 %i0
OpStore %p_clip %one
OpReturn
OpFunctionEnd
''')
    _, out_str, info = sanitize('vs_clip_used', vs_clip_used)
    assert 'changed=1 interlock=0 subgroup=0 per_vertex=1' in out_str, out_str
    assert 3 in info['member_builtins'] and 4 not in info['member_builtins']
    assert 32 in info['caps'] and 33 not in info['caps']

    # 5. TCS with arrays of gl_PerVertex (gl_in[32], gl_out[3]): unused PointSize + ClipDistance + CullDistance stripped from BOTH.
    tcs_arr = assemble('tcs_arr', '''
OpCapability Shader
OpCapability Tessellation
OpCapability GroupNonUniformBallot
OpCapability TessellationPointSize
OpMemoryModel Logical GLSL450
OpEntryPoint TessellationControl %main "main" %gl_in %gl_out %inv_id
OpExecutionMode %main OutputVertices 3
OpDecorate %inv_id BuiltIn InvocationId
OpDecorate %PVIn Block
OpMemberDecorate %PVIn 0 BuiltIn Position
OpMemberDecorate %PVIn 1 BuiltIn PointSize
OpMemberDecorate %PVIn 2 BuiltIn ClipDistance
OpMemberDecorate %PVIn 3 BuiltIn CullDistance
OpDecorate %PVOut Block
OpMemberDecorate %PVOut 0 BuiltIn Position
OpMemberDecorate %PVOut 1 BuiltIn PointSize
OpMemberDecorate %PVOut 2 BuiltIn ClipDistance
OpMemberDecorate %PVOut 3 BuiltIn CullDistance
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%vec4 = OpTypeVector %float 4
%uint = OpTypeInt 32 0
%int = OpTypeInt 32 1
%u1 = OpConstant %uint 1
%u3 = OpConstant %uint 3
%u8 = OpConstant %uint 8
%u32 = OpConstant %uint 32
%farr8 = OpTypeArray %float %u8
%farr1 = OpTypeArray %float %u1
%PVIn = OpTypeStruct %vec4 %float %farr8 %farr1
%PVOut = OpTypeStruct %vec4 %float %farr8 %farr1
%arr_in = OpTypeArray %PVIn %u32
%arr_out = OpTypeArray %PVOut %u3
%ptr_in = OpTypePointer Input %arr_in
%ptr_out = OpTypePointer Output %arr_out
%ptr_in_v4 = OpTypePointer Input %vec4
%ptr_out_v4 = OpTypePointer Output %vec4
%ptr_in_i = OpTypePointer Input %int
%gl_in = OpVariable %ptr_in Input
%gl_out = OpVariable %ptr_out Output
%inv_id = OpVariable %ptr_in_i Input
%i0 = OpConstant %int 0
%main = OpFunction %void None %fn
%l = OpLabel
%id = OpLoad %int %inv_id
%pin = OpAccessChain %ptr_in_v4 %gl_in %id %i0
%val = OpLoad %vec4 %pin
%pout = OpAccessChain %ptr_out_v4 %gl_out %id %i0
OpStore %pout %val
OpReturn
OpFunctionEnd
''')
    _, out_str, info = sanitize('tcs_arr', tcs_arr)
    assert 'changed=1 interlock=0 subgroup=1 per_vertex=6' in out_str, out_str
    assert not ({64, 23} & info['caps']), info['caps']
    assert info['member_builtins'] == {0}, info['member_builtins']

    # 6. make_position_invariant deduplication check on VS that already has Invariant.
    inv_out = tmp / 'vs_inv.out.spv'
    subprocess.run([str(exe), 'inv', str(vs_reordered), str(inv_out)], check=True)
    subprocess.run([spirv_val, '--target-env', 'vulkan1.3', str(inv_out)], check=True)
    inv_info = inspect_spv(inv_out)
    assert inv_info['invariant_decs'] == 1, f'expected 1 Invariant decoration, got {inv_info["invariant_decs"]}'

    # 7. Literal-operand collision regression: OpExtInst (GLSL.std.450 Fma=50), OpCompositeExtract, OpVectorShuffle,
    #    OpSelectionMerge, OpFunctionControl must NOT cause a false-positive safety bailout even when literal operands
    #    numerically match candidate struct/pointer/variable IDs.
    vs_literal_collision = assemble('vs_literal_collision', '''
OpCapability Shader
OpCapability ClipDistance
OpCapability CullDistance
%glsl = OpExtInstImport "GLSL.std.450"
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pv
OpDecorate %PerVertex Block
OpMemberDecorate %PerVertex 0 BuiltIn Position
OpMemberDecorate %PerVertex 1 BuiltIn ClipDistance
OpMemberDecorate %PerVertex 2 BuiltIn CullDistance
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%vec4 = OpTypeVector %float 4
%uint = OpTypeInt 32 0
%int = OpTypeInt 32 1
%u8 = OpConstant %uint 8
%u1 = OpConstant %uint 1
%farr8 = OpTypeArray %float %u8
%farr1 = OpTypeArray %float %u1
%PerVertex = OpTypeStruct %vec4 %farr8 %farr1
%ptr_pv = OpTypePointer Output %PerVertex
%ptr_v4 = OpTypePointer Output %vec4
%pv = OpVariable %ptr_pv Output
%i0 = OpConstant %int 0
%one = OpConstant %float 1
%two = OpConstant %float 2
%pos = OpConstantComposite %vec4 %one %one %one %one
%main = OpFunction %void None %fn
%l = OpLabel
%fma = OpExtInst %float %glsl Fma %one %two %one
%shuf = OpVectorShuffle %vec4 %pos %pos 0 1 2 3
%x = OpCompositeExtract %float %shuf 0
%sum = OpFAdd %float %fma %x
%outv = OpCompositeInsert %vec4 %sum %shuf 0
%p_pos = OpAccessChain %ptr_v4 %pv %i0
OpStore %p_pos %outv
OpReturn
OpFunctionEnd
''')
    _, out_str, info = sanitize('vs_literal_collision', vs_literal_collision)
    assert 'changed=1 interlock=0 subgroup=0 per_vertex=2' in out_str, out_str
    assert 3 not in info['member_builtins'] and 4 not in info['member_builtins']
    assert 32 not in info['caps'] and 33 not in info['caps']

    # 8. Whole-struct OpLoad on gl_PerVertex -> genuinely unsafe to shrink struct; safety guard MUST bail out
    #    on per-vertex stripping while still stripping unused subgroup capabilities.
    vs_unsafe_load = assemble('vs_unsafe_load', '''
OpCapability Shader
OpCapability GroupNonUniformBallot
OpCapability ClipDistance
OpCapability CullDistance
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pv
OpDecorate %PerVertex Block
OpMemberDecorate %PerVertex 0 BuiltIn Position
OpMemberDecorate %PerVertex 1 BuiltIn ClipDistance
OpMemberDecorate %PerVertex 2 BuiltIn CullDistance
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%vec4 = OpTypeVector %float 4
%uint = OpTypeInt 32 0
%int = OpTypeInt 32 1
%u8 = OpConstant %uint 8
%u1 = OpConstant %uint 1
%farr8 = OpTypeArray %float %u8
%farr1 = OpTypeArray %float %u1
%PerVertex = OpTypeStruct %vec4 %farr8 %farr1
%ptr_pv = OpTypePointer Output %PerVertex
%ptr_v4 = OpTypePointer Output %vec4
%pv = OpVariable %ptr_pv Output
%i0 = OpConstant %int 0
%one = OpConstant %float 1
%pos = OpConstantComposite %vec4 %one %one %one %one
%main = OpFunction %void None %fn
%l = OpLabel
%p_pos = OpAccessChain %ptr_v4 %pv %i0
OpStore %p_pos %pos
%whole = OpLoad %PerVertex %pv
%pos_val = OpCompositeExtract %vec4 %whole 0
OpStore %p_pos %pos_val
OpReturn
OpFunctionEnd
''')
    _, out_str, info = sanitize('vs_unsafe_load', vs_unsafe_load)
    assert 'changed=1 interlock=0 subgroup=1 per_vertex=0' in out_str, out_str
    assert 64 not in info['caps']
    assert 3 in info['member_builtins'] and 4 in info['member_builtins']

    # 9. Malformed SPIR-V with duplicate OpTypeStruct result ID (1 member then 3 members): must NOT crash/OOB
    #    and must leave the duplicate struct untouched (per_vertex=0).
    def enc(op, *ops):
        return [((len(ops) + 1) << 16) | op, *ops]
    malformed_words = [
        0x07230203, 0x00010300, 0, 20, 0,  # header (bound=20)
        *enc(17, 1),          # OpCapability Shader
        *enc(17, 32),         # OpCapability ClipDistance
        *enc(17, 33),         # OpCapability CullDistance
        *enc(14, 0, 1),       # OpMemoryModel Logical GLSL450
        *enc(15, 0, 1, 0x6E69616D, 0),  # OpEntryPoint Vertex %1 "main"
        *enc(71, 10, 2),      # OpDecorate %10 Block
        *enc(72, 10, 0, 11, 0),  # BuiltIn Position
        *enc(72, 10, 1, 11, 3),  # BuiltIn ClipDistance
        *enc(72, 10, 2, 11, 4),  # BuiltIn CullDistance
        *enc(19, 2),          # %2 = OpTypeVoid
        *enc(33, 3, 2),       # %3 = OpTypeFunction %2
        *enc(22, 4, 32),      # %4 = OpTypeFloat 32
        *enc(23, 5, 4, 4),    # %5 = OpTypeVector %4 4
        *enc(30, 10, 5),      # %10 = OpTypeStruct %5 (1 member)
        *enc(30, 10, 5, 4, 4),  # duplicate %10 = OpTypeStruct %5 %4 %4 (3 members)
        *enc(54, 2, 1, 0, 3),   # OpFunction
        *enc(248, 11),          # OpLabel
        *enc(253),              # OpReturn
        *enc(56),               # OpFunctionEnd
    ]
    mal_in = tmp / 'malformed_dup_struct.spv'
    mal_out = tmp / 'malformed_dup_struct.out.spv'
    mal_in.write_bytes(struct.pack('<' + 'I' * len(malformed_words), *malformed_words))
    res = subprocess.run([str(exe), 'single', str(mal_in), str(mal_out)], check=True, capture_output=True, text=True)
    assert 'changed=0 interlock=0 subgroup=0 per_vertex=0' in res.stdout.strip(), res.stdout

    print('PASS synthetic tests (9/9)', flush=True)


def run_corpus_sweep(exe: Path, spirv_val: str, spirv_dir: Path, tmp: Path, jobs: int):
    out_dir = tmp / 'sanitized'
    res = subprocess.run([str(exe), 'batch', str(spirv_dir), str(out_dir)], check=True, capture_output=True, text=True)
    summary = res.stdout.strip()
    print(f'Corpus sanitize summary: {summary}', flush=True)
    files = sorted(out_dir.glob('*.spv'))
    assert files, f'no .spv outputs in {out_dir}'

    # Check capability/built-in invariants on every output module.
    stage_counts = {}
    for p in files:
        info = inspect_spv(p)
        st = info['stage']
        stage_counts[st] = stage_counts.get(st, 0) + 1
        assert 'SPV_EXT_fragment_shader_interlock' not in info['exts'], f'{p.name}: interlock ext left'
        assert not ({5363, 5372, 5378} & info['caps']), f'{p.name}: interlock cap left'
        if st in (0, 1, 2, 3):  # VS, TCS, TES, GS (not in Mali subgroupSupportedStages)
            assert not (set(range(61, 69)) & info['caps']), f'{p.name}: subgroup cap left in stage {st}'
            assert 3 not in info['member_builtins'], f'{p.name}: ClipDistance left'
            assert 4 not in info['member_builtins'], f'{p.name}: CullDistance left'
            assert 32 not in info['caps'] and 33 not in info['caps'], f'{p.name}: Clip/Cull cap left'
        if st in (1, 2):  # TCS, TES
            assert 1 not in info['member_builtins'], f'{p.name}: TCS/TES PointSize left'
            assert 23 not in info['caps'], f'{p.name}: TessellationPointSize cap left'

    # Validate 100% of sanitized outputs with spirv-val --target-env vulkan1.3 in parallel.
    def validate_one(path: Path):
        r = subprocess.run([spirv_val, '--target-env', 'vulkan1.3', str(path)], capture_output=True, text=True)
        return None if r.returncode == 0 else f'{path.name}: {r.stderr.strip()}'

    failures = []
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        for err in pool.map(validate_one, files):
            if err:
                failures.append(err)
    if failures:
        for e in failures[:10]:
            print('FAIL:', e, file=sys.stderr)
        raise SystemExit(f'{len(failures)}/{len(files)} sanitized shaders failed spirv-val')
    print(f'PASS corpus sweep: {len(files)}/{len(files)} spirv-val --target-env vulkan1.3 OK (stages={stage_counts})',
          flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--spirv-dir', type=Path,
                   default=ROOT / 'private/bayonetta3-shaders/spirv')
    p.add_argument('--jobs', type=int, default=min(16, os.cpu_count() or 4))
    p.add_argument('--synthetic-only', action='store_true')
    args = p.parse_args()

    compiler = find_compiler()
    vk_inc = find_vulkan_include()
    spirv_as = find_spirv_tool('spirv-as')
    spirv_val = find_spirv_tool('spirv-val')

    with tempfile.TemporaryDirectory(prefix='nvn-mali-sanitize-') as td:
        tmp = Path(td)
        harness = tmp / 'harness.cpp'
        harness.write_text(HARNESS_CPP, encoding='utf-8')
        exe = tmp / ('mali_sanitize_test.exe' if os.name == 'nt' else 'mali_sanitize_test')
        subprocess.run(
            compiler + [
                '-std=c++20', '-O2', '-Wall', '-Wextra', '-Wno-unused-parameter',
                '-I', str(vk_inc),
                '-I', str(ROOT / 'runtime/include'),
                '-I', str(ROOT / 'runtime/src'),
                '-I', str(ROOT / 'runtime/src/nvn'),
                str(harness),
                str(ROOT / 'runtime/src/nvn/nvn_spirv_patch.cpp'),
                '-o', str(exe),
            ],
            check=True,
        )
        run_synthetic_tests(exe, spirv_as, spirv_val, tmp)
        if not args.synthetic_only and args.spirv_dir.is_dir():
            run_corpus_sweep(exe, spirv_val, args.spirv_dir, tmp, args.jobs)
        else:
            print('NOTE: corpus dir not present or skipped; ran synthetic tests only', flush=True)


if __name__ == '__main__':
    main()
