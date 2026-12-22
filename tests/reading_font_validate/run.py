# SPDX-License-Identifier: Apache-2.0
"""Host regression tests for reading_font_validate.c."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.dont_write_bytecode = True


def main():
    spec = importlib.util.spec_from_file_location("compiler", ROOT / "tests/reader_prefetch/cache_run.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    cc, env = mod.compiler_environment(os.environ.get("CC"))

    with tempfile.TemporaryDirectory(prefix="reading-font-validate-") as tmp:
        build = Path(tmp)
        exe = build / ("reading_font_validate_host.exe" if os.name == "nt" else "reading_font_validate_host")
        includes = [
            HERE / "stubs",
            ROOT / "src/services",
            ROOT / "src/platform",
            ROOT / "src/ui",
        ]
        sources = [
            ROOT / "src/services/reading_font_validate.c",
            HERE / "host.c",
        ]
        if Path(cc).stem.lower() == "cl":
            cmd = [
                cc, "/nologo", "/std:c11", "/utf-8", "/W3", "/WX", "/O2",
                "/D_CRT_SECURE_NO_WARNINGS",
                *(f"/I{p}" for p in includes), *map(str, sources), f"/Fe:{exe}",
            ]
        else:
            cmd = [
                cc, "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                "-fno-omit-frame-pointer",
                *(f"-I{p}" for p in includes), *map(str, sources), "-o", str(exe),
            ]
        subprocess.run(cmd, cwd=build, env=env, check=True, timeout=60)
        subprocess.run([str(exe), *sys.argv[1:]], cwd=build, env=env, check=True, timeout=60)


if __name__ == "__main__":
    main()
