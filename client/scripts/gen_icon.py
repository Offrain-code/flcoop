"""Build flcoop.exe's icon (client/launcher/flim.ico, multi-resolution) from a PNG logo.
Usage: python client/scripts/gen_icon.py [source.png]   (default: assets/flcoop-logo.png)"""
from PIL import Image
import os
import sys

here = os.path.dirname(os.path.abspath(__file__))
client_root = os.path.dirname(here)
repo_root = os.path.dirname(client_root)
src = sys.argv[1] if len(sys.argv) > 1 else os.path.join(repo_root, "assets", "flcoop-logo.png")
out = os.path.join(client_root, "launcher", "flim.ico")

img = Image.open(src).convert("RGBA")
w, h = img.size
side = max(w, h)  # pad to a square, centred
sq = Image.new("RGBA", (side, side), (0, 0, 0, 0))
sq.paste(img, ((side - w) // 2, (side - h) // 2))
sizes = [16, 24, 32, 48, 64, 128, 256]
sq.save(out, format="ICO", sizes=[(s, s) for s in sizes])
print("wrote", out, "sizes", sizes)
