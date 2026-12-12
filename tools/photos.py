"""Resize photos for the panel's photo frame: python tools/photos.py <folder of photos> [out folder]

Fits each photo (EXIF rotation applied) inside the 1024x600 screen and saves it as a JPEG in sd/photos/ (default),
so the panel decodes it in a fraction of a second. Then copy it to the card: python tools/sd_upload.py <ip>.
While the screen would sleep, the panel shows one photo a minute, in name order, with the time (not at night).
"""
import sys
from pathlib import Path
from PIL import Image, ImageOps

src = Path(sys.argv[1])
out = Path(sys.argv[2]) if len(sys.argv) > 2 else Path(__file__).resolve().parent.parent / "sd" / "photos"
out.mkdir(parents=True, exist_ok=True)
n = 0
for f in sorted(src.iterdir()):
    if f.suffix.lower() not in (".jpg", ".jpeg", ".png", ".heic", ".webp", ".bmp"):
        continue
    try:
        im = ImageOps.exif_transpose(Image.open(f)).convert("RGB")
    except Exception as e:  # e.g. HEIC without pillow-heif
        print(f"skipped {f.name}: {e}")
        continue
    im.thumbnail((1024, 600), Image.LANCZOS)
    # baseline (not progressive): the panel's decoder only reads baseline JPEGs
    im.save(out / (f.stem + ".jpg"), quality=88, progressive=False)
    n += 1
print(f"{n} photos in {out}")
