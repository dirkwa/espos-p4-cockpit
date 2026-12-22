#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Regenerates main/jlp/fonts/jlp_font_<px>.c: Montserrat Medium with
# Latin-1 and the common typographic marks, which LVGL's built-in
# Montserrat (ASCII only) lacks, so labels such as "Kühlwasser" or
# "Bank 12 · 1" render instead of showing boxes. Each font falls back to
# the built-in one of its size for the LV_SYMBOL_* icons.
#
# Needs Node. The face is LVGL 9.6.0's copy of Montserrat Medium, kept in
# main/jlp/fonts because LVGL 9.6.1 no longer ships it; the browser build
# renders the same file for scaled text. Keep the sizes in step with
# main/jlp/fonts/jlp_fonts.h.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

ttf=main/jlp/fonts/Montserrat-Medium.ttf

# ASCII, Latin-1, – —, ‘ ’ ‚ “ ” „, •, …, €, minus sign.
range=0x20-0x7E,0xA0-0xFF,0x2013-0x2014,0x2018-0x201E,0x2022,0x2026,0x20AC,0x2212

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

for px in 14 16 20 28 36; do
  npx --yes lv_font_conv@1.5.3 --no-compress --no-prefilter --bpp 4 \
    --size "$px" --font "$ttf" -r "$range" \
    --format lvgl --lv-include lvgl.h \
    --lv-fallback "lv_font_montserrat_$px" --force-fast-kern-format \
    -o "main/jlp/fonts/jlp_font_$px.c"
  # printf, not sed -i '1i': BSD sed on macOS rejects that form.
  {
    printf '%s\n' '/* SPDX-License-Identifier: OFL-1.1 */' \
      '/* Montserrat, Copyright 2011 The Montserrat Project Authors; see OFL.txt. */'
    cat "main/jlp/fonts/jlp_font_$px.c"
  } > "$tmp/font.c"
  mv "$tmp/font.c" "main/jlp/fonts/jlp_font_$px.c"
done
