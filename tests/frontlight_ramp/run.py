"""Host invariant test runner for smooth 100 Hz AW99703 frontlight ramp."""
import os
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BOARDS_INC = ROOT / "src" / "boards"


def find_msvc():
    import glob
    for pat in (
        r"C:\Program Files\Microsoft Visual Studio\2022\*\VC\Auxiliary\Build\vcvars64.bat",
        r"C:\Program Files (x86)\Microsoft Visual Studio\2022\*\VC\Auxiliary\Build\vcvars64.bat",
    ):
        hits = glob.glob(pat)
        if hits:
            return hits[0]
    return None


def main():
    with tempfile.TemporaryDirectory(prefix="frontlight-ramp-") as tmp:
        tmp_dir = Path(tmp)
        exe = tmp_dir / ("frontlight_ramp_host.exe" if os.name == "nt" else "frontlight_ramp_host")
        src = str(HERE / "host.c")
        if os.name == "nt":
            vcvars = find_msvc()
            if not vcvars:
                raise RuntimeError("Visual Studio 2022 vcvars64.bat not found")
            cmd = (
                f'call "{vcvars}" >nul && cl /nologo /std:c11 /utf-8 /O2 /W4 /WX '
                f'/D_CRT_SECURE_NO_WARNINGS /I"{BOARDS_INC}" "{src}" /Fe:"{exe}"'
            )
            subprocess.run(cmd, shell=True, cwd=tmp_dir, check=True)
        else:
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 f"-I{BOARDS_INC}", src, "-o", str(exe)],
                cwd=tmp_dir,
                check=True,
            )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
