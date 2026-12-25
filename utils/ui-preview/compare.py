#!/usr/bin/env python3
"""Compare two check-all.sh runs: per app and config, how many pixels differ."""
import sys
from pathlib import Path
from PIL import Image, ImageChops

before, after = Path(sys.argv[1]), Path(sys.argv[2])
configs = sys.argv[3:] or ["desk", "phone"]
for png in sorted(after.glob("*.png")):
    app, config = png.stem.rsplit("-", 1)
    if config not in configs:
        continue
    old = before / png.name
    if not old.exists():
        print(f"{png.stem:28} new")
        continue
    a, b = Image.open(old).convert("RGB"), Image.open(png).convert("RGB")
    if a.size != b.size:
        print(f"{png.stem:28} size {a.size} -> {b.size}")
        continue
    diff = ImageChops.difference(a, b)
    box = diff.getbbox()
    count = sum(1 for p in diff.getdata() if p != (0, 0, 0)) if box else 0
    print(f"{png.stem:28} {'same' if not box else f'{count} px in {box}'}")
