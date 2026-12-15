"""The frames a run saved (frame-<n>.ppm, ps3_render's screenshot.txt) as PNGs and one contact sheet.

    python shots_sheet.py <folder with frame-*.ppm> <out folder>

Writes <out>/frame-<n>.png for each, and <out>/sheet.png: two across at 640x360, each labelled with its frame.
Needs Pillow.
"""
import pathlib
import sys

from PIL import Image, ImageDraw

TILE = (640, 360)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    frames = sorted(src.glob("frame-*.ppm"))
    if not frames:
        sys.exit(f"no frame-*.ppm in {src}")
    sheet = Image.new("RGB", (TILE[0] * 2, TILE[1] * ((len(frames) + 1) // 2)), (30, 30, 30))
    for i, path in enumerate(frames):
        image = Image.open(path).convert("RGB")
        image.save(out / (path.stem + ".png"))
        tile = image.resize(TILE)
        ImageDraw.Draw(tile).text((8, 6), path.stem, fill=(255, 255, 0))
        sheet.paste(tile, ((i % 2) * TILE[0], (i // 2) * TILE[1]))
    sheet.save(out / "sheet.png")
    print(f"{len(frames)} frames -> {out}")


if __name__ == "__main__":
    main()
