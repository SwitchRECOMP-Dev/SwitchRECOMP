#!/usr/bin/env python3
"""Regenerate runtime/f6_joycon_images.h (and PNGs) from runtime/f6_joycon_source.svg.

Uses the public-domain "Nintendo Switch Joy-Con illustration" SVG directly:
render it with rsvg-convert, crop the left-blue and right-red front views
without rotating them, and embed PNGs in a C header.
The runtime itself only draws pixels; it does not need an SVG renderer.
"""
from __future__ import annotations
import subprocess
import tempfile
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "runtime" / "f6_joycon_source.svg"
OUT = ROOT / "runtime"
BG = (22, 32, 43, 255)
PANEL_W, PANEL_H = 380, 150

# Front-view crops in the rendered 1200x800 source image.
L_BOX = (29, 194, 181, 618)
R_BOX = (1019, 194, 1171, 619)


def render_svg(src: Path, dst: Path) -> None:
    subprocess.run(["rsvg-convert", "-w", "1200", "-h", "800", str(src), "-o", str(dst)], check=True)


def fit(src: Image.Image) -> Image.Image:
    sw, sh = src.size
    s = min(PANEL_W / sw, PANEL_H / sh)
    nw, nh = round(sw * s), round(sh * s)
    out = Image.new("RGBA", (PANEL_W, PANEL_H), BG)
    thumb = src.resize((nw, nh), Image.LANCZOS)
    out.alpha_composite(thumb, ((PANEL_W - nw) // 2, (PANEL_H - nh) // 2))
    return out


def main() -> None:
    with tempfile.TemporaryDirectory() as td:
        rendered = Path(td) / "joycon_illustration.png"
        render_svg(SRC, rendered)
        im = Image.open(rendered).convert("RGBA")

    # Keep the source SVG/crop orientation untouched: no image rotation.
    left_src = im.crop(L_BOX)
    right_src = im.crop(R_BOX)

    left = fit(left_src)
    right = fit(right_src)
    left_png = OUT / "f6_joycon_left.png"
    right_png = OUT / "f6_joycon_right.png"
    left.convert("RGB").save(left_png, optimize=True)
    right.convert("RGB").save(right_png, optimize=True)

    parts = [
        "/* Joy-Con front views from Nintendo_Switch_Joy-Con_illustration.svg (public domain),",
        "   cropped without rotating the source. Generated; do not edit by hand. */",
        "#ifndef SWR_F6_JOYCON_H",
        "#define SWR_F6_JOYCON_H",
        "",
    ]
    for label, path in [("left", left_png), ("right", right_png)]:
        data = path.read_bytes()
        parts.append(f"static const unsigned char f6_joycon_{label}_png[] = {{")
        for i in range(0, len(data), 16):
            parts.append("  " + ",".join(str(b) for b in data[i:i + 16]) + ",")
        parts += ["};", f"#define F6_JOYCON_{label.upper()}_PNG_LEN {len(data)}", ""]
    parts += ["#endif", ""]
    (OUT / "f6_joycon_images.h").write_text("\n".join(parts))
    print("wrote", left_png, right_png, OUT / "f6_joycon_images.h")


if __name__ == "__main__":
    main()
