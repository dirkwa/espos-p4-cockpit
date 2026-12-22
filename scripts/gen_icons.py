#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Builds the tab strip icons from main/jlp/icons/icons.json.

Run through scripts/gen-icons.sh, which provides picosvg and fontTools.
Each icon is taken from the pinned npm package its `from` names, cleaned
by picosvg and written into one TrueType font. lv_font_conv then renders
that font at the manifest's sizes into main/jlp/fonts/jlp_icons_<px>.c.

picosvg matters: a font fills by the nonzero rule, and many OpenBridge
icons cut their holes with fill-rule="evenodd". picosvg rewrites every
shape as plain nonzero outlines, strokes and transforms included.
"""
import json
import os
import re
import subprocess
import sys
import tarfile
import tempfile

from fontTools.fontBuilder import FontBuilder
from fontTools.pens.cu2quPen import Cu2QuPen
from fontTools.pens.transformPen import TransformPen
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.svgLib.path import parse_path
from picosvg.svg import SVG

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
ICONS = os.path.join(ROOT, "main/jlp/icons")
FONTS = os.path.join(ROOT, "main/jlp/fonts")
UPM = 960
FIRST = 0xE000  # Private Use Area, clear of the U+F000 block LV_SYMBOL_* uses
LV_FONT_CONV = "lv_font_conv@1.5.3"


def fetch(pkg, version, into):
    """Unpacks pkg@version from npm into `into`/package."""
    subprocess.run(["npm", "pack", "--silent", f"{pkg}@{version}", "--pack-destination", into],
                   check=True, stdout=subprocess.DEVNULL)
    tgz = [f for f in os.listdir(into) if f.endswith(".tgz")][0]
    with tarfile.open(os.path.join(into, tgz)) as t:
        t.extractall(into, filter="data")
    return os.path.join(into, "package")


def source_svg(kind, pkg_dir, name):
    if kind == "mdi":
        return open(os.path.join(pkg_dir, "svg", name + ".svg"), encoding="utf-8").read()
    if kind == "openbridge":
        # Each icon is a Lit element whose `icon` holds the SVG.
        js = open(os.path.join(pkg_dir, "dist/icons", f"icon-{name}.js"), encoding="utf-8").read()
        m = re.search(r"this\.icon = svg`(<svg[\s\S]*?</svg>)\s*`", js)
        if not m:
            sys.exit(f"{name}: no SVG in the OpenBridge module")
        return m.group(1)
    sys.exit(f"unknown source {kind}")


def utf8_escape(cp):
    return "".join(f"\\x{b:02X}" for b in chr(cp).encode("utf-8"))


def main():
    manifest = json.load(open(os.path.join(ICONS, "icons.json"), encoding="utf-8"))
    sources = manifest["sources"]
    icons = manifest["icons"]
    names = [i["name"] for i in icons]
    if len(set(names)) != len(names):
        sys.exit("duplicate icon name")
    for n in names:
        if not re.fullmatch(r"[a-z][a-z0-9-]*", n):
            sys.exit(f"{n}: names are lower case, digits and dashes")

    with tempfile.TemporaryDirectory() as tmp:
        pkgs = {}
        for kind in {i["from"].split(":", 1)[0] for i in icons}:
            s = sources[kind]
            d = os.path.join(tmp, kind)
            os.makedirs(d)
            pkgs[kind] = fetch(s["package"], s["version"], d)

        fb = FontBuilder(UPM, isTTF=True)
        order = [".notdef"] + names
        fb.setupGlyphOrder(order)
        fb.setupCharacterMap({FIRST + k: n for k, n in enumerate(names)})
        glyphs = {".notdef": TTGlyphPen(None).glyph()}
        listing = []
        for k, icon in enumerate(icons):
            kind, src_name = icon["from"].split(":", 1)
            pico = SVG.fromstring(source_svg(kind, pkgs[kind], src_name)).topicosvg()
            vb = pico.view_box()
            if vb.w != vb.h:
                sys.exit(f"{icon['name']}: not square ({vb})")
            d = " ".join(shape.d for shape in pico.shapes()).strip()
            if not d:
                sys.exit(f"{icon['name']}: {icon['from']} has no outline to draw")
            # SVG runs y down, a font y up; the icon fills the whole em.
            s = UPM / vb.w
            pen = TTGlyphPen(None)
            parse_path(d, TransformPen(Cu2QuPen(pen, max_err=1.0, reverse_direction=True),
                                       (s, 0, 0, -s, -vb.x * s, UPM + vb.y * s)))
            glyphs[icon["name"]] = pen.glyph()
            listing.append({
                "name": icon["name"],
                "codepoint": f"U+{FIRST + k:04X}",
                "source": f"{sources[kind]['package']} {sources[kind]['version']}",
                "source_name": src_name,
                "license": sources[kind]["license"],
                "viewBox": f"{vb.x:g} {vb.y:g} {vb.w:g} {vb.h:g}",
                "d": d,
            })

        fb.setupGlyf(glyphs)
        # The bearing must be the outline's xMin: renderers place a glyph
        # by it, and a narrow icon would otherwise sit left of center.
        glyf = fb.font["glyf"]
        fb.setupHorizontalMetrics({n: (UPM, getattr(glyf[n], "xMin", 0)) for n in order})
        fb.setupHorizontalHeader(ascent=UPM, descent=0)
        fb.setupNameTable({"familyName": "jlp icons", "styleName": "Regular"})
        fb.setupOS2(sTypoAscender=UPM, sTypoDescender=0, usWinAscent=UPM, usWinDescent=0)
        fb.setupPost()
        # A fixed date, so an unchanged list regenerates the same file.
        fb.updateHead(created=0, modified=0)
        ttf = os.path.join(ICONS, "jlp_icons.ttf")
        fb.save(ttf)

    last = FIRST + len(names) - 1
    for px in manifest["sizes"]:
        out = os.path.join(FONTS, f"jlp_icons_{px}.c")
        # Relative paths: lv_font_conv writes its command line into the file.
        subprocess.run(["npx", "--yes", LV_FONT_CONV, "--no-compress", "--no-prefilter", "--bpp", "4",
                        "--size", str(px), "--font", os.path.relpath(ttf, ROOT),
                        "-r", f"0x{FIRST:X}-0x{last:X}", "--format", "lvgl", "--lv-include", "lvgl.h",
                        "--force-fast-kern-format", "-o", os.path.relpath(out, ROOT)],
                       check=True, cwd=ROOT)
        body = open(out, encoding="utf-8").read()
        with open(out, "w", encoding="utf-8") as f:
            f.write("/* SPDX-License-Identifier: Apache-2.0 */\n"
                    "/* Tab icons from OpenBridge and Material Design Icons; see main/jlp/icons/icons.json. */\n")
            f.write(body)

    with open(os.path.join(ICONS, "jlp_icons.json"), "w", encoding="utf-8") as f:
        json.dump({"_comment": "Generated by scripts/gen-icons.sh from icons.json; do not edit.",
                   "sizes": manifest["sizes"], "icons": listing}, f, indent=1)
        f.write("\n")

    sizes = manifest["sizes"]
    with open(os.path.join(FONTS, "jlp_icons.h"), "w", encoding="utf-8") as f:
        f.write("// SPDX-License-Identifier: Apache-2.0\n"
                "// Generated by scripts/gen-icons.sh from main/jlp/icons/icons.json; do not edit.\n"
                "#pragma once\n\n#include <cstdint>\n\n#include \"lvgl.h\"\n\n")
        for px in sizes:
            f.write(f"LV_FONT_DECLARE(jlp_icons_{px})\n")
        f.write("\nnamespace jlp::icons {\n\n"
                "struct Entry {\n  const char* name;\n  const char* glyph;  // UTF-8, one code point\n};\n\n"
                "inline constexpr Entry kTable[] = {\n")
        for k, n in enumerate(names):
            f.write(f"    {{\"{n}\", \"{utf8_escape(FIRST + k)}\"}},\n")
        f.write("};\n\n// Compiled sizes, smallest first.\n"
                "inline constexpr struct {\n  int32_t px;\n  const lv_font_t* font;\n} kFonts[] = {\n")
        for px in sizes:
            f.write(f"    {{{px}, &jlp_icons_{px}}},\n")
        f.write("};\n\n}  // namespace jlp::icons\n")
    print(f"{len(names)} icons, U+{FIRST:04X}-U+{last:04X}, sizes {sizes}")


if __name__ == "__main__":
    main()
