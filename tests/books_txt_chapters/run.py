"""Host tests for unified TXT encoding detection, chapter recognition, ACPU spooling,
and HCPU document.c TXT TOC scanning + disk cache persistence (under MSVC ASan)."""
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "tests/reader_prefetch"))
from cache_run import compiler_environment


def write_novel_fixtures(folder: Path):
    body_para = (
        "这是一段很长的正文叙述，用来模拟真实小说中的长段落。第一章里说，他后来去了长安，"
        "第一回合他并没有落于下风，第一节课上老师也没有提过这件事。Chapter 1 was long. "
    ) * 4
    novel = (
        "书名测试\n\n"
        "楔子\n"
        "天地玄黄，宇宙洪荒。\n\n"
        "第一卷 潜龙在渊\n\n"
        "　　第一回　张天师祈禳瘟疫　洪太尉误走妖魔\n"
        + body_para + "\n"
        "第一章里说他后来回到了故乡。\n"
        "（第一章）\n"
        "《第一章》\n\n"
        "第二章：风起云涌 [1]\n"
        + body_para + "\n"
        "Chapter IV - The Return\n"
        "The night was quiet across the valley.\n\n"
        "尾声\n"
        "全书完。\n"
    )
    utf8_lf = folder / "novel_utf8.txt"
    utf8_lf.write_bytes(novel.encode("utf-8"))

    utf8_bom = folder / "novel_utf8_bom.txt"
    utf8_bom.write_bytes(b"\xef\xbb\xbf" + novel.replace("\n", "\r\n").encode("utf-8"))

    gbk_crlf = folder / "novel_gbk.txt"
    gbk_crlf.write_bytes(novel.replace("\n", "\r\n").encode("gbk"))

    utf16le = folder / "novel_utf16le.txt"
    utf16le.write_bytes(novel.replace("\n", "\r\n").encode("utf-16"))

    utf16be = folder / "novel_utf16be.txt"
    utf16be.write_bytes(b"\xfe\xff" + novel.encode("utf-16-be"))

    flat_shuihu = folder / "flat_shuihu.txt"
    flat_shuihu.write_bytes((
        "第一回 张天师祈禳瘟疫 洪太尉误走妖魔\n" + body_para + "\n"
        "第二回 王教头私走延安府 九纹龙大闹史家村\n" + body_para + "\n"
        "第三回 史大郎夜走华阴县 鲁提辖拳打镇关西\n" + body_para + "\n"
    ).encode("gbk"))

    plain = folder / "plain_no_chapters.txt"
    plain.write_bytes(("这是一段没有任何章节标题的普通文本。\n" + body_para + "\n").encode("utf-8"))

    # Multi-chunk GBK novel (>20 KiB) with chapter lines landing right across 4096-byte boundaries
    pad_line = ("正文测试填充内容，用于构造跨4096字节分块边界的长篇小说段落。" * 3) + "\r\n"
    pad_gbk = pad_line.encode("gbk")
    mc = bytearray()
    mc += "第一回 起始篇章\r\n".encode("gbk")
    while len(mc) < 4094:
        mc += pad_gbk
    # Force next chapter's '第' GBK bytes to straddle 4096 boundary if possible
    mc = mc[:4093] + b"\r\n" + "第二回 跨块边界测试\r\n".encode("gbk")
    while len(mc) < 8190:
        mc += pad_gbk
    mc = mc[:8189] + b"\r\n" + "第三回 八千字节边界\r\n".encode("gbk")
    while len(mc) < 20000:
        mc += pad_gbk
    mc += "第四回 终章测试\r\n".encode("gbk") + pad_gbk
    (folder / "multichunk_gbk.txt").write_bytes(bytes(mc))

    return [utf8_lf, utf8_bom, gbk_crlf, utf16le, utf16be]


def run_hcpu_document_tests(cc, env, build: Path):
    shims = build / "hcpu_shims"
    shims.mkdir(exist_ok=True)
    for name in ("app_service.h", "rtthread.h", "rthw.h", "storage.h",
                 "storage_file.h", "epd_memory.h", "reader_compute_client.h",
                 "unistd.h", "dirent.h", "platform/epd_app.h", "platform/epd_app_library.h"):
        hdr = shims / name
        hdr.parent.mkdir(parents=True, exist_ok=True)
        hdr.write_text('#include "hcpu_host.h"\n', encoding="utf-8")
    stubs = (ROOT / "tests/reader_document_compute/hcpu_compute_stubs.h").read_text(encoding="utf-8")
    stubs = stubs.replace(
        "assert(r && !r->active && current_document->image_render == r);",
        'assert(!"unexpected remote renderer");',
    )
    (shims / "hcpu_compute_stubs.h").write_text(stubs, encoding="utf-8")

    exe = build / "hcpu_txt_toc_host.exe"
    includes = [
        shims,
        ROOT / "tests/reader_document_compute",
        ROOT / "modules/books/document",
        ROOT / "modules/books/compute",
        ROOT / "components/compute/include",
        ROOT / "components/compute_reader_render/include",
        ROOT / "components/compute_reading_data/include",
        ROOT / "modules/common/reader",
        ROOT / "src/platform",
        ROOT / "tests/unified_resource",
        ROOT / "tests/unified_resource/stubs",
    ]
    units = [
        HERE / "hcpu_txt_toc_host.c",
        ROOT / "components/compute_reader_render/render_kernel.c",
        ROOT / "components/compute_reader_render/render_format.c",
        ROOT / "src/platform/epd_resource.c",
    ]
    cmd = [
        cc, "/nologo", "/std:c11", "/utf-8", "/Od", "/Zi", "/Gy", "/W3",
        "/D_CRT_SECURE_NO_WARNINGS", "/fsanitize=address",
        *[f"/I{p}" for p in includes],
        *map(str, units),
        f"/Fe{exe}", "/link", "/OPT:REF",
    ]
    res = subprocess.run(cmd, cwd=build, env=env, capture_output=True, text=True)
    if res.returncode:
        raise RuntimeError(f"HCPU compile failed:\n{res.stdout}\n{res.stderr}")
    run = subprocess.run([str(exe), str(build)], cwd=build, env=env, capture_output=True, text=True)
    print(run.stdout, end="")
    if run.stderr:
        print(run.stderr, end="", file=sys.stderr)
    if run.returncode or "AddressSanitizer" in (run.stdout + run.stderr):
        raise RuntimeError(f"HCPU test failed (rc={run.returncode})")


def run_parser_and_converter_tests(cc, env, build: Path):
    fixtures = write_novel_fixtures(build)
    exe = build / "txt_chapter_host.exe"
    includes = [
        ROOT / "modules/books/compute",
        ROOT / "modules/books/formats",
        ROOT / "modules/books/third_party/libxml2",
        ROOT / "modules/books/third_party/libxml2/include",
        ROOT / "components/compute_reader_render/include",
        ROOT / "modules/common/reader",
        ROOT / "src/platform",
    ]
    units = [
        HERE / "txt_chapter_host.c",
        ROOT / "modules/books/compute/book_compute_txt.c",
    ]
    cmd = [
        cc, "/nologo", "/std:c11", "/utf-8", "/Od", "/Zi", "/W3", "/WX",
        "/D_CRT_SECURE_NO_WARNINGS", "/DBOOK_FORMAT_ACPU", "/DLIBXML_STATIC", "/fsanitize=address",
        *[f"/I{p}" for p in includes],
        *map(str, units),
        f"/Fe{exe}",
    ]
    res = subprocess.run(cmd, cwd=build, env=env, capture_output=True, text=True)
    if res.returncode:
        raise RuntimeError(f"Compile failed:\n{res.stdout}\n{res.stderr}")
    run = subprocess.run([str(exe), *map(str, fixtures)], cwd=build, env=env, capture_output=True, text=True)
    print(run.stdout, end="")
    if run.stderr:
        print(run.stderr, end="", file=sys.stderr)
    if run.returncode or "AddressSanitizer" in (run.stdout + run.stderr):
        raise RuntimeError(f"Test failed (rc={run.returncode})")


def run_compute_bind_test(cc, env, build: Path):
    shims = build / "bind_shims"
    shims.mkdir(exist_ok=True)
    for name in ("app_service.h", "epd_memory.h", "epd_resource_runtime.h",
                 "rthw.h", "reader_wire.h", "platform/epd_app.h"):
        hdr = shims / name
        hdr.parent.mkdir(parents=True, exist_ok=True)
        hdr.write_text("/* host stub */\n", encoding="utf-8")
    exe = build / "compute_bind_host.exe"
    includes = [
        shims,
        ROOT / "src/platform",
        ROOT / "components/compute/include",
        ROOT / "modules/common/reader/compute/include",
        ROOT / "modules/common/reader",
    ]
    cmd = [
        cc, "/nologo", "/std:c11", "/utf-8", "/Od", "/Zi", "/W3", "/WX",
        "/D_CRT_SECURE_NO_WARNINGS", "/fsanitize=address",
        *[f"/I{p}" for p in includes],
        str(HERE / "compute_bind_host.c"),
        f"/Fe{exe}",
    ]
    res = subprocess.run(cmd, cwd=build, env=env, capture_output=True, text=True)
    if res.returncode:
        raise RuntimeError(f"compute_bind compile failed:\n{res.stdout}\n{res.stderr}")
    run = subprocess.run([str(exe)], cwd=build, env=env, capture_output=True, text=True)
    print(run.stdout, end="")
    if run.stderr:
        print(run.stderr, end="", file=sys.stderr)
    if run.returncode or "AddressSanitizer" in (run.stdout + run.stderr):
        raise RuntimeError(f"compute_bind test failed (rc={run.returncode})")


def main():
    cc, env = compiler_environment(None)
    if Path(cc).stem.lower() != "cl":
        raise SystemExit("Requires MSVC cl.exe")
    with tempfile.TemporaryDirectory(prefix="books-txt-chapters-") as tmp:
        build = Path(tmp)
        run_parser_and_converter_tests(cc, env, build)
        run_hcpu_document_tests(cc, env, build)
        run_compute_bind_test(cc, env, build)
    print("PASS tests/books_txt_chapters/run.py")


if __name__ == "__main__":
    main()
