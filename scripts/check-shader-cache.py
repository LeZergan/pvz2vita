#!/usr/bin/env python3
"""Corrupt, truncate and interrupt utils/shader_cache.c on the host and
require every load to return the exact stored pair or a miss."""
import pathlib, subprocess, sys, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
src = root / "vita/direct/source"
with tempfile.TemporaryDirectory() as tmp:
    exe = pathlib.Path(tmp) / "shader-cache"
    subprocess.run(["gcc", "-O1", "-g", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-DPVZ2_SHADER_CACHE_HOST=1", "-I", str(src),
                    str(root / "scripts/fixtures/shader-cache-host.c"), str(src / "utils/shader_cache.c"),
                    "-o", str(exe)], check=True)
    sys.exit(subprocess.run([str(exe), str(pathlib.Path(tmp) / "cache")], timeout=120).returncode)
