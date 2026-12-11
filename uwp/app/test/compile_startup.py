"""Type-check the changed startup sources with the project's real cross-compiler flags."""
import json
import shlex
import subprocess
import sys
from pathlib import Path


def main():
    names = {"uwp_firmware.cpp", "uwp_frontend.cpp", "uwp_main.cpp", "uwp_xaml.cpp",
             "uwp_patches.cpp", "uwp_update.cpp", "PPUThread.cpp"}
    checked = set()
    for entry in json.loads(Path(sys.argv[1]).read_text()):
        name = Path(entry["file"]).name
        if name not in names or name in checked:
            continue
        args = entry.get("arguments") or shlex.split(entry["command"])
        output = args.index("-o")
        del args[output:output + 2]
        args[args.index("-c")] = "-fsyntax-only"
        print(f"Checking {name}", flush=True)
        subprocess.run(args, cwd=entry["directory"], check=True)
        checked.add(name)
    if checked != names:
        raise SystemExit(f"Missing translation units: {sorted(names - checked)}")


if __name__ == "__main__":
    main()
