"""Compile the edited Xbox startup sources with the project's actual UWP flags."""
import json
import shlex
import subprocess
import sys
from pathlib import Path


def main():
    names = {"uwp_rpcn_protection.cpp", "uwp_rpcn_recovery.cpp", "uwp_rpcn.cpp", "rpcn_config.cpp", "rpcn_client.cpp", "uwp_lbp_patchwork.cpp",
             "uwp_diagnostics.cpp", "uwp_link_inbox.cpp", "qrcodegen.c", "ISO.cpp", "uwp_game_download.cpp", "uwp_firmware.cpp", "uwp_frontend.cpp", "uwp_main.cpp", "uwp_xaml.cpp",
             "uwp_patches.cpp", "uwp_update.cpp", "uwp_input.cpp", "system_utils.cpp", "JITLLVM.cpp", "cellDmuxPamf.cpp",
             "System.cpp", "Thread.cpp", "uwp_heap_guard.cpp", "uwp_d3d12_watch.cpp",
             "cellVpost.cpp", "RSXZCULL.cpp", "VKCommandStream.cpp", "sync.cpp", "VKPipelineCompiler.cpp", "VKProgramPipeline.cpp", "PPUThread.cpp", "PPUModule.cpp", "sys_rsx.cpp", "BufferUtils.cpp",
             "PadHandler.cpp", "pad_types.cpp", "cellPad.cpp", "RSXFIFO.cpp", "cellJpgDec.cpp", "cellSaveData.cpp",
             "RSXThread.cpp", "RSXGraphEngine.cpp", "RSXDisplayEngine.cpp", "cellAudio.cpp", "XAudio2Backend.cpp", "lv2.cpp", "sys_fs.cpp", "nv406e.cpp",
             "overlay_user_list_dialog.cpp", "cellSysutil.cpp", "cellSsl.cpp", "np_handler.cpp", "sceNp.cpp", "audio_resampler.cpp",
             "VKGSRender.cpp", "VKFragmentProgram.cpp", "GLSLCommon.cpp", "RegisterDependencyPass.cpp", "FragmentProgramDecompiler.cpp",
             "VKPresent.cpp", "VKDraw.cpp", "VKTextureCache.cpp", "VKShaderInterpreter.cpp", "instance.cpp", "swapchain.cpp",
             "bin_patch.cpp", "SPUThread.cpp", "cellCamera.cpp", "cellFont.cpp", "cellGame.cpp", "cellGifDec.cpp",
             "cellRec.cpp", "cellSail.cpp", "sys_ppu_thread_.cpp", "serialization_ext.cpp",
             "ProgramStateCache.cpp", "SPUCommonRecompiler.cpp", "SPULLVMRecompiler.cpp", "cellAdec.cpp", "cellVdec.cpp"}
    build = Path(sys.argv[1]).parent
    rules = (build / "CMakeFiles" / "rules.ninja").read_text()
    for lang in ("C", "CXX"):
        for tool in ("AR", "RANLIB"):
            if f"CMAKE_{lang}_COMPILER_{tool}-NOTFOUND" in rules:
                raise SystemExit(f"Missing {lang} {tool} for release archives")
    checked = set()
    failed = []
    for entry in json.loads(Path(sys.argv[1]).read_text()):
        name = Path(entry["file"]).name
        if name not in names or name in checked:
            continue
        args = entry.get("arguments") or shlex.split(entry["command"])
        print(f"Compiling {name}", flush=True)
        if subprocess.run(args, cwd=entry["directory"]).returncode:
            failed.append(name)
        checked.add(name)
    if missing := names - checked:
        raise SystemExit(f"Missing translation units: {sorted(missing)}")
    if failed:
        raise SystemExit(f"Xbox startup sources failed to compile: {', '.join(failed)}")


if __name__ == "__main__":
    main()
