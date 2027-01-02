"""Fingerprint the Xbox code generators, independently of the package version."""

import argparse
import hashlib
from pathlib import Path
import re
import subprocess


ROOT = Path(__file__).resolve().parents[2]
SPU_INPUTS = (
    "Utilities/JIT.h", "Utilities/JITLLVM.cpp",
    "rpcs3/Emu/CPU/CPUThread.h", "rpcs3/Emu/CPU/CPUTranslator.h",
    "rpcs3/Emu/CPU/CPUTranslator.cpp", "rpcs3/Emu/Cell/SPUThread.h",
    "rpcs3/Emu/Cell/SPURecompiler.h", "rpcs3/Emu/Cell/SPUCommonRecompiler.cpp",
    "rpcs3/Emu/Cell/SPULLVMRecompiler.cpp", "uwp/app/uwp_spu_cache.h",
    "uwp/app/uwp_spu_objects.h",
)
GLSL_INPUTS = (
    "3rdparty/glslang/CMakeLists.txt", "rpcs3/Emu/RSX/Program/SPIRVCommon.cpp",
    "rpcs3/Emu/RSX/Program/SPIRVCommon.h", "uwp/toolchain/toolchain-uwp.cmake",
    "uwp/toolchain/zig-c++",
)


def submodule_revision(path):
    if not (path / ".git").exists():
        return ""
    def git(*args):
        return subprocess.check_output(["git", "-C", str(path), *args], text=True).strip()
    try:
        if git("status", "--porcelain", "--untracked-files=normal"):
            return ""
        return git("rev-parse", "HEAD")
    except (OSError, subprocess.CalledProcessError):
        return ""


def fingerprint(domain, tool, files, root):
    digest = hashlib.sha256(f"nexia-x64-release/{domain}/1/{tool}\n".encode())
    for name in files:
        digest.update(name.encode() + b"\0")
        digest.update(hashlib.sha256((root / name).read_bytes()).digest())
    return digest.hexdigest()


def identities(sdk, glslang, root=ROOT):
    # The actual restored SDK key includes LLVM's gitlink, Zig version and
    # toolchain digest. Never substitute an arbitrary local SDK for that key.
    match = re.fullmatch(r"uwp-llvm-v[0-9]+-[0-9a-f]{40}-zig-([0-9.]+)-[0-9a-f]{64}", sdk)
    if not match:
        return "", ""
    spu = fingerprint("spu", sdk, SPU_INPUTS, root)
    glsl = ""
    if re.fullmatch(r"[0-9a-f]{40}", glslang):
        glsl = fingerprint("glslang", glslang + "/zig-" + match[1], GLSL_INPUTS, root)
    return spu, glsl


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--llvm-sdk", default="")
    parser.add_argument("--bundled-glslang", action="store_true")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    rev = submodule_revision(ROOT / "3rdparty/glslang/glslang") if args.bundled_glslang else ""
    spu, glsl = identities(args.llvm_sdk, rev)
    contents = (f'#define NEXIA_SPU_INPUTS "{spu}"\n'
                f'#define NEXIA_GLSL_INPUTS "{glsl}"\n')
    print("Xbox cache inputs", "SPU", spu or "isolated", "GLSL", glsl or "isolated")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if not args.output.exists() or args.output.read_text() != contents:
        args.output.write_text(contents)


if __name__ == "__main__":
    main()
