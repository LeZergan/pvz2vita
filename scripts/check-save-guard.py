#!/usr/bin/env python3
"""Kill utils/save_guard.c at every commit step on the host, run startup
recovery, and require a complete old or new save every time."""
import pathlib, subprocess, sys, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
src = root / "vita/direct/source"
with tempfile.TemporaryDirectory() as tmp:
    exe = pathlib.Path(tmp) / "save-guard"
    subprocess.run(["gcc", "-O1", "-g", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-DPVZ2_SAVE_GUARD_HOST=1", "-I", str(src),
                    str(root / "scripts/fixtures/save-guard-host.c"), str(src / "utils/save_guard.c"),
                    "-o", str(exe), "-lpthread"], check=True)
    sys.exit(subprocess.run([str(exe), str(pathlib.Path(tmp) / "data")]).returncode)
