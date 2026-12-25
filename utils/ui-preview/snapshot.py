#!/usr/bin/env python3
"""Fetch one frame from a running preview and save it as PNG (headless check)."""
import sys
import urllib.request
from PIL import Image

url = sys.argv[1] if len(sys.argv) > 1 else "http://127.0.0.1:8765"
out = sys.argv[2] if len(sys.argv) > 2 else "/tmp/uip-frame.png"
with urllib.request.urlopen(url + "/frame?seq=-1", timeout=5) as response:
    width = int(response.headers["X-Width"])
    height = int(response.headers["X-Height"])
    data = response.read()
Image.frombytes("RGBA", (width, height), data).save(out)
print(out, width, height)
