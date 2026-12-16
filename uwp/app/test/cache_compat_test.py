"""Verify release-independent keys and the renderer integration points."""
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import cache_compat as compat

sdk = "uwp-llvm-v1-" + "a" * 40 + "-zig-0.15.2-" + "b" * 64
rev = "c" * 40
with tempfile.TemporaryDirectory() as name:
    root = Path(name)
    for path in compat.SPU_INPUTS + compat.GLSL_INPUTS:
        f = root / path
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_text(path)
    a, b = compat.identities(sdk, rev, root)
    assert len(a) == len(b) == 64 and a != b
    (root / "uwp/app/uwp_main.cpp").write_text("new menu")
    (root / "uwp/package").mkdir(exist_ok=True)
    (root / "uwp/package/AppxManifest.xml").write_text("different package version")
    assert compat.identities(sdk, rev, root) == (a, b)
    assert compat.identities("", rev, root) == ("", "")
    assert compat.identities(sdk, "", root) == (a, "")
    assert compat.identities(sdk, "d" * 40, root)[1] != b
    assert compat.identities(sdk[:-1] + "f", rev, root)[0] != a
    for path in compat.SPU_INPUTS + compat.GLSL_INPUTS:
        f = root / path
        f.write_text("changed")
        new_a, new_b = compat.identities(sdk, rev, root)
        assert (new_a != a) == (path in compat.SPU_INPUTS)
        assert (new_b != b) == (path in compat.GLSL_INPUTS)
        f.write_text(path)

# Wiring checks complement the host tests, which use the same selectors but
# cannot instantiate the Xbox renderer or LLVM engine.
def source(path):
    return (compat.ROOT / path).read_text()

main = source("uwp/app/uwp_main.cpp")
vk = source("rpcs3/Emu/RSX/VK/VKGSRender.cpp")
assert "inputs.begin(Emu.GetTitleID())" in main and "paired_glass(Emu.GetTitleID())" in main
assert "uwp_rsx::select_transform_window(" in vk
assert "uwp_lock_input(" in vk and "uwp_writes_input(" in vk and "!input_producer" in vk
assert "uwp_spu::object_abi = uwp_cache::identity(NEXIA_SPU_INPUTS" in main
assert "uwp_shader::spirv_abi = uwp_cache::identity(NEXIA_GLSL_INPUTS" in main
assert "<< uwp_spu::object_abi <<" in source("rpcs3/Emu/Cell/SPULLVMRecompiler.cpp")
assert " + spirv_abi + " in source("rpcs3/Emu/RSX/VK/VKProgramPipeline.cpp")
