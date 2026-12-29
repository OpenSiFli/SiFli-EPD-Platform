"""Host invariant verification runner for Books 85.4 Hz Continuous Vertical Scroll."""
import glob
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BOOKS = ROOT / "modules" / "books"


def find_msvc():
    for pat in (
        r"C:\Program Files\Microsoft Visual Studio\2022\*\VC\Auxiliary\Build\vcvars64.bat",
        r"C:\Program Files (x86)\Microsoft Visual Studio\2022\*\VC\Auxiliary\Build\vcvars64.bat",
    ):
        hits = glob.glob(pat)
        if hits:
            return hits[0]
    return None


def main():
    with tempfile.TemporaryDirectory(prefix="books_vscroll_") as tmp:
        out_dir = Path(tmp)
        exe = out_dir / ("vscroll_host.exe" if os.name == "nt" else "vscroll_host")
        srcs = [str(HERE / "host.c"), str(BOOKS / "reader_vscroll.c")]
        if os.name == "nt":
            vcvars = find_msvc()
            if not vcvars:
                raise RuntimeError("Visual Studio 2022 vcvars64.bat not found")
            cmd = (
                f'call "{vcvars}" >nul && cl /nologo /std:c11 /utf-8 /O2 /W4 /WX '
                f'/D_CRT_SECURE_NO_WARNINGS /DREADER_VSCROLL_HOST_ONLY '
                f'/I"{BOOKS}" "{srcs[0]}" "{srcs[1]}" /Fe:"{exe}"'
            )
            subprocess.run(cmd, shell=True, cwd=out_dir, check=True)
        else:
            flags = [
                "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-DREADER_VSCROLL_HOST_ONLY", f"-I{BOOKS}",
            ]
            subprocess.run(["cc", *flags, *srcs, "-o", str(exe)], cwd=out_dir, check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
