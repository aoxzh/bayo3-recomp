#!/usr/bin/env python3
"""Build and run the standalone background texture prep unit test."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    compiler = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("g++")
    assert compiler, "C++ compiler required"

    vk_inc = os.environ.get("VULKAN_HEADERS")
    if not vk_inc:
        for cand in [
            ROOT / "private" / "vulkan-headers" / "include",
            ROOT / "third_party" / "Vulkan-Headers" / "include",
        ]:
            if (cand / "vulkan" / "vulkan.h").exists():
                vk_inc = str(cand)
                break

    with tempfile.TemporaryDirectory(prefix="b3-tex-prep-") as td:
        exe = Path(td) / ("tex_prep_test.exe" if os.name == "nt" else "tex_prep_test")
        cmd = [
            compiler,
            "-std=c++20",
            "-O2",
            f"-I{ROOT / 'runtime' / 'include'}",
            f"-I{ROOT / 'runtime' / 'src'}",
            f"-I{ROOT / 'runtime' / 'src' / 'nvn'}",
        ]
        if vk_inc:
            cmd.append(f"-I{vk_inc}")
        cmd += [
            str(ROOT / "tests" / "bayonetta3_nvn_tex_prep_test.cpp"),
            str(ROOT / "runtime" / "src" / "nvn" / "nvn_tex_prep.cpp"),
            str(ROOT / "runtime" / "src" / "nvn" / "nvn_tiling.cpp"),
            str(ROOT / "runtime" / "src" / "nvn" / "nvn_astc.cpp"),
            "-pthread",
            "-o",
            str(exe),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
