#!/usr/bin/env python3
"""Compile reimpl/fastdiv.c for the host and compare it with native division."""
import pathlib, subprocess, sys, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
src = root / "vita/direct/source"
with tempfile.TemporaryDirectory() as tmp:
    exe = pathlib.Path(tmp) / "fastdiv"
    subprocess.run(["gcc", "-O2", "-std=gnu11", "-Wall", "-DPVZ2_FASTDIV_HOST_TEST=1", "-I", str(src),
                    str(root / "scripts/fixtures/fastdiv-host.c"), str(src / "reimpl/fastdiv.c"),
                    "-o", str(exe)], check=True)
    sys.exit(subprocess.run([str(exe)]).returncode)
