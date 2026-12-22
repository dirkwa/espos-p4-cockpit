#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Regenerates the tab strip icons from main/jlp/icons/icons.json:
# main/jlp/fonts/jlp_icons_<px>.c, main/jlp/fonts/jlp_icons.h, and
# main/jlp/icons/jlp_icons.{ttf,json}. The TTF and the JSON are for the
# browser build and the designer, which draw the same icons.
#
# Needs Python 3, Node and npm. The Python tools go into a throwaway venv;
# the icon packages come from npm at the versions icons.json pins.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

python3 -m venv "$tmp/venv"
"$tmp/venv/bin/pip" install --quiet picosvg==0.23.0 fonttools==4.69.1
"$tmp/venv/bin/python" scripts/gen_icons.py
