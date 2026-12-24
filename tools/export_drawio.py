"""Export a .drawio file to an editable SVG with an opaque white background.

Usage (from anywhere):  python tools/export_drawio.py [name]

Runs draw.io headless in Docker (rlespinasse/drawio-desktop-headless) with the
`-e` flag (diagram XML embedded, so the SVG can be reopened in draw.io), then
patches the result so it has a solid #ffffff background and a light colour
scheme instead of draw.io's transparent/adaptive default. That keeps the
diagram readable in GitHub's dark mode too.
"""

import os
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
NAME = sys.argv[1] if len(sys.argv) > 1 else "pinout"
DRAWIO = ROOT / f"{NAME}.drawio"
SVG = ROOT / f"{NAME}.svg"

if not DRAWIO.exists():
    raise SystemExit(f"not found: {DRAWIO}")

subprocess.run(
    [
        "docker", "run", "--rm",
        "-v", f"{ROOT.as_posix()}:/data",
        "rlespinasse/drawio-desktop-headless",
        "-x", "-f", "svg", "-e",
        "-o", f"/data/{NAME}.svg",
        f"/data/{NAME}.drawio",
    ],
    check=True,
)

svg = SVG.read_text(encoding="utf-8")

# 1. Solid white background + fixed light colour scheme on the root <svg>
svg, n = re.subn(
    r'(<svg\b[^>]*?)style="[^"]*"',
    r'\1style="background: #ffffff; background-color: #ffffff; color-scheme: light;"',
    svg,
    count=1,
)
if n != 1:
    raise SystemExit("could not patch the <svg> root style")

# 2. Explicit white rectangle behind the drawing (covers viewers that ignore root CSS)
if "<defs/>" in svg:
    svg = svg.replace(
        "<defs/>",
        '<defs/><rect width="100%" height="100%" fill="#ffffff"/>',
        1,
    )
else:
    insert_at = svg.find("</style>") + len("</style>")
    svg = svg[:insert_at] + '<rect width="100%" height="100%" fill="#ffffff"/>' + svg[insert_at:]

SVG.write_text(svg, encoding="utf-8")
print(f"exported {SVG} ({SVG.stat().st_size} bytes, white background)")
