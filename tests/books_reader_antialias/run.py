# SPDX-License-Identifier: Apache-2.0
"""Cross-platform host regression tests for Books reading menu controls, AA, marks, keyboard, pagination."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.dont_write_bytecode = True


def load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def main():
    compiler = load_mod("compiler", ROOT / "tests/reader_prefetch/cache_run.py")
    extractor = load_mod("extractor", ROOT / "tests/reader_view_async/run.py")
    cc, env = compiler.compiler_environment(os.environ.get("CC"))
    extract = extractor.extract

    reader_src = (ROOT / "modules/common/reader/reader_view.c").read_text(encoding="utf-8")
    controls_src = (ROOT / "modules/books/reader_controls.c").read_text(encoding="utf-8")

    # Guardrail 1: reading menu must use normal 16-gray partial refresh (GL16), never 1-bit fast_ui (DU_FAST).
    assert "epd_app_fast_ui_begin" not in controls_src and "epd_app_fast_ui_end" not in controls_src, (
        "reader_controls.c must not force 1-bit fast_ui (DU_FAST); reading menu must use normal partial refresh"
    )
    # Guardrail 2: draw_night_icon() must read menu_appearance() (which wraps epd_reader_appearance()).
    night_fn = extract("draw_night_icon", controls_src)
    assert "menu_appearance()" in night_fn, (
        "draw_night_icon() must read menu_appearance()"
    )
    # Guardrail 3: worker loop must publish pagination_snapshot AFTER window_service so final chapter count is never lost.
    ws_pos = reader_src.index("else window_service(current, &speculative);")
    ps_pos = reader_src.index("pagination_snapshot(state, &published);", ws_pos)
    assert ps_pos > ws_pos, "pagination_snapshot(state, &published) must run after window_service()"

    # Guardrail 4: landscape TYPE includes reading guides and landscape DISPLAY includes tone/tap/chrome/key_swap.
    type_pane_fn = extract("ensure_type_pane", controls_src)
    disp_pane_fn = extract("ensure_display_pane", controls_src)
    wide_type_block = type_pane_fn.split("if(wide){", 1)[1].split("return;", 1)[0]
    wide_disp_block = disp_pane_fn.split("if(wide){", 1)[1].split("return;", 1)[0]
    assert "GUIDE_OFF" in wide_type_block and "menu.type_guides" in wide_type_block, (
        "landscape TYPE pane must include reading guide controls"
    )
    for token in ("menu.disp_tones", "menu.disp_taps", "menu.disp_autoturn", "CHROME_CYCLE", "KEY_SWAP"):
        assert token in wide_disp_block, f"landscape DISPLAY pane missing {token}"
    portrait_disp_block = disp_pane_fn.split("return;", 1)[1]
    assert "menu.disp_autoturn" in portrait_disp_block, "portrait DISPLAY pane missing menu.disp_autoturn"

    with tempfile.TemporaryDirectory(prefix="books-reader-aa-") as tmp:
        build = Path(tmp)
        reader_fns = (
            "epd_reader_request_appearance",
            "epd_reader_appearance",
        )
        (build / "reader_appearance.inc").write_text(
            "\n\n".join(extract(fn, reader_src) for fn in reader_fns) + "\n",
            encoding="utf-8",
        )

        menu_state = controls_src[
            controls_src.index("enum { CLOSE=") : controls_src.index("static lv_obj_t *label(")
        ]
        ctrl_fns = (
            "sheet_height_for",
            "books_menu_active",
            "books_menu_reflow_deferred",
            "books_menu_commit_appearance_for_reflow",
            "books_menu_close",
            "books_menu_pause",
            "keyboard_hide",
            "sync_type",
            "sync_display",
            "chapter_update",
            "books_menu_process",
            "books_menu_action",
        )
        (build / "controls_aa.inc").write_text(
            menu_state + "\n\n" + "\n\n".join(extract(fn, controls_src) for fn in ctrl_fns) + "\n",
            encoding="utf-8",
        )

        exe = build / ("books_reader_aa_host.exe" if os.name == "nt" else "books_reader_aa_host")
        includes = [build, ROOT / "src/ui", HERE]
        sources = [HERE / "host.c"]
        if Path(cc).stem.lower() == "cl":
            cmd = [
                cc, "/nologo", "/std:c11", "/utf-8", "/W3", "/WX",
                "/wd4100", "/wd4505", "/Od", "/RTC1",
                "/D_CRT_SECURE_NO_WARNINGS",
                *(f"/I{p}" for p in includes), *map(str, sources), f"/Fe:{exe}",
            ]
        else:
            cmd = [
                cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-misleading-indentation",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                "-fno-omit-frame-pointer",
                *(f"-I{p}" for p in includes), *map(str, sources), "-o", str(exe),
            ]
        subprocess.run(cmd, cwd=build, env=env, check=True, timeout=60)
        subprocess.run([str(exe)], cwd=build, env=env, check=True, timeout=15)


if __name__ == "__main__":
    main()
