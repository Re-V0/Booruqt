#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
#
# Makes resources/blairqt.ico, the icon of blairqt.exe, from
# resources/blairqt.svg. Run it after changing the SVG; the .ico is kept in
# the repository so that a Windows build needs no SVG tools.
#
# Needs rsvg-convert (librsvg) and Python 3 with Pillow. The sizes are the
# ones Windows asks for (Explorer, taskbar, title bar, at 100-200 % scale).
# Below 32 px the "LAIR" lettering would be a grey smear, so those sizes
# show the cat alone.
set -e
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

python3 -I - resources/blairqt.svg "$work/plain.svg" <<'PY'
import sys
svg = open(sys.argv[1], encoding="utf-8").read()
start = svg.rindex('<g fill="#f2f2f2"><path transform')  # the lettering
end = svg.index("</g>", start) + len("</g>")
open(sys.argv[2], "w", encoding="utf-8").write(svg[:start] + svg[end:])
PY

for size in 16 20 24 32 40 48 64 96 128 256; do
    source=resources/blairqt.svg
    [ "$size" -lt 32 ] && source="$work/plain.svg"
    rsvg-convert -w "$size" -h "$size" "$source" -o "$work/$size.png"
done

python3 -I - "$work" resources/blairqt.ico <<'PY'
import sys
from PIL import Image
work, target = sys.argv[1], sys.argv[2]
sizes = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]
images = [Image.open(f"{work}/{size}.png").convert("RGBA") for size in sizes]
# Each size as rendered, not scaled down from the largest one.
images[-1].save(target, format="ICO", sizes=[(s, s) for s in sizes], append_images=images[:-1])
PY
echo "resources/blairqt.ico written"
