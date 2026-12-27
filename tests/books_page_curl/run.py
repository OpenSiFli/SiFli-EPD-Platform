"""Host invariant & visual verification runner for Books 3D Cylindrical Page Curl."""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BOOKS = ROOT / "modules" / "books"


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


def compile_host(out_dir: Path, asan: bool = False) -> Path:
    exe = out_dir / ("curl_host.exe" if os.name == "nt" else "curl_host")
    srcs = [str(HERE / "host.c"), str(BOOKS / "reader_curl.c")]
    if os.name == "nt":
        vcvars = find_msvc()
        if not vcvars:
            raise RuntimeError("Visual Studio 2022 vcvars64.bat not found")
        cmd = (
            f'call "{vcvars}" >nul && cl /nologo /std:c11 /utf-8 /O2 /W4 /WX '
            f'/D_CRT_SECURE_NO_WARNINGS /DREADER_CURL_HOST_ONLY '
            f'/I"{BOOKS}" "{srcs[0]}" "{srcs[1]}" /Fe:"{exe}"'
        )
        subprocess.run(cmd, shell=True, cwd=out_dir, check=True)
    else:
        flags = ["-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-DREADER_CURL_HOST_ONLY", f"-I{BOOKS}"]
        if asan:
            flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"]
        subprocess.run(["cc", *flags, *srcs, "-o", str(exe)], cwd=out_dir, check=True)
    return exe


def render_visual_sheets(exe: Path, out_dir: Path):
    from PIL import Image, ImageDraw, ImageFont

    W, H = 684, 1106
    font_candidates = [
        r"C:\Windows\Fonts\msyh.ttc",
        r"C:\Windows\Fonts\simhei.ttf",
        str(ROOT / "assets" / "fonts" / "MiSans-Medium.ttf"),
    ]
    font_path = next((p for p in font_candidates if Path(p).is_file()), None)
    f_title = ImageFont.truetype(font_path, 34) if font_path else ImageFont.load_default()
    f_body = ImageFont.truetype(font_path, 28) if font_path else ImageFont.load_default()
    f_cap = ImageFont.truetype(font_path, 20) if font_path else ImageFont.load_default()

    def make_book_page(title, paragraphs, draw_illus=False):
        img = Image.new("L", (W, H), 255)
        d = ImageDraw.Draw(img)
        y = 48
        d.text((48, y), title, fill=0, font=f_title)
        y += 58
        d.line([(48, y), (W - 48, y)], fill=120, width=2)
        y += 30
        for para in paragraphs:
            line = "　　"
            for ch in para:
                test = line + ch
                if d.textlength(test, font=f_body) > W - 96:
                    d.text((48, y), line, fill=0, font=f_body)
                    y += 44
                    line = ch
                else:
                    line = test
            if line:
                d.text((48, y), line, fill=0, font=f_body)
                y += 58
            if draw_illus and y > 460 and y < 560:
                # Draw a crisp woodcut-style illustration frame mid-page
                box = [68, y + 8, W - 68, y + 210]
                d.rectangle(box, fill=242, outline=0, width=2)
                d.ellipse([260, y + 34, 424, y + 184], fill=215, outline=0, width=2)
                d.polygon([(80, y + 208), (240, y + 96), (390, y + 208)], fill=110, outline=0)
                d.polygon([(280, y + 208), (470, y + 72), (610, y + 208)], fill=64, outline=0)
                y += 236
                draw_illus = False
        d.text((W // 2 - 40, H - 46), "— 12 —" if "第一章" in title else "— 13 —", fill=90, font=f_cap)
        return img

    p1 = make_book_page(
        "第一章  纸墨流光与微秒时序",
        [
            "在4.7英寸电子纸玻璃之上，每一颗微胶囊都像是一粒沉睡的墨珠。当85.4Hz的环形查找表驱动脉冲精准落到像素边界，指尖划过屏幕的刹那，纸角便如真实宣纸般轻盈卷起。",
            "Unlike traditional full-panel synchronous refreshes that lock the screen for hundreds of milliseconds, independent per-pixel state machines allow shadows, specular ridges, and translucent text bleed-through to ripple smoothly across the glass.",
            "仔细观察卷曲纸背的透字效果：正面排版的汉字经过圆柱面弧长展开与镜像映射，在背面的浅灰纸纹上隐约透出约四分之一的墨色，纸缘留下一道利落的微影轮廓。",
            "而圆柱脊背后的柔光投影则通过8×8有序拜耳抖动算法化作细腻的半调网点，轻柔地覆盖在即将展现的下一页正文之上。",
        ],
        draw_illus=True,
    )
    p2 = make_book_page(
        "第二章  下一页的全新世界",
        [
            "当你将指尖继续向左轻推，原本藏于纸页之下的全新篇章便从右下角缓缓展开。所有字形均直接复用后台预渲染完成的零拷贝页面缓存，无需等待重新排版。",
            "松手之后，弹簧缓动曲线自动接管剩余行程，让纸页干净利落地翻过装订线；紧接着一帧无闪烁的16级灰阶GL16_FAST静默精修，将整页排版还原至印刷级锐利质感。",
            "无论是竖屏单手执握、横屏宽幅阅读，还是夜间反色深墨模式，这套纯32位定点圆柱曲面引擎都能以零浮点开销稳定流畅运行，让每一次翻阅都充满纸书的温润手感。",
            "The calm tactile rhythm of paper meets the instant responsiveness of modern embedded graphics—quiet, crisp, and effortlessly fluid.",
        ],
        draw_illus=False,
    )

    p1_raw = out_dir / "p1.raw"
    p2_raw = out_dir / "p2.raw"
    p1_raw.write_bytes(p1.tobytes())
    p2_raw.write_bytes(p2.tobytes())

    subprocess.run([str(exe), "render", str(p1_raw), str(p2_raw), str(W), str(H), str(out_dir)], check=True)

    # Build 2 crisp visual contact sheets: (1) exact E-Ink 8x8 Bayer 1-bit glass view, (2) raw L8 shading view
    names = ["01_corner_br_20", "02_corner_br_45", "03_corner_br_72",
             "04_corner_tr_42", "05_mid_roll_50", "06_dark_br_45"]
    for suffix in ("bayer", "l8"):
        cols, rows = 3, 2
        pad = 24
        tw, th = W // 2, H // 2
        sheet = Image.new("L", (cols * tw + (cols + 1) * pad, rows * th + (rows + 1) * pad + 28 * rows), 220)
        sd = ImageDraw.Draw(sheet)
        for idx, nm in enumerate(names):
            im = Image.open(out_dir / f"{nm}_{suffix}.pgm")
            # Save individual full-res PNG for close-up inspection of 02_corner_br_45
            if nm == "02_corner_br_45":
                im.save(out_dir / f"closeup_{nm}_{suffix}.png")
            r, c = divmod(idx, cols)
            x = pad + c * (tw + pad)
            y = pad + r * (th + pad + 28)
            sd.text((x, y), nm, fill=0, font=f_cap)
            sheet.paste(im.resize((tw, th), Image.Resampling.BILINEAR), (x, y + 26))
        sheet.save(out_dir / f"curl_sheet_{suffix}.png")
    print(f"Visual sheets saved to: {out_dir}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--visual-dir", type=Path, help="Output directory for visual PNG verification sheets")
    ap.add_argument("--asan", action="store_true")
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix="books-curl-") as tmp:
        tmp_dir = Path(tmp)
        exe = compile_host(tmp_dir, asan=args.asan)
        if args.visual_dir:
            args.visual_dir.mkdir(parents=True, exist_ok=True)
            render_visual_sheets(exe, args.visual_dir)
        else:
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
