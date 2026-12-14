"""Builds the app icon assets in assets/ from the transparent logo in Vidz.png."""
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
PADDING = 0.04  # fraction of the icon side kept clear around the artwork

source = Image.open(ROOT / "Vidz.png").convert("RGBA")
# Ignore the faint glow so the artwork fills the icon.
alpha = source.getchannel("A").point(lambda v: 255 if v > 24 else 0)
art = source.crop(alpha.getbbox())

side = round(max(art.size) * (1 + 2 * PADDING))
square = Image.new("RGBA", (side, side), (0, 0, 0, 0))
square.paste(art, ((side - art.width) // 2, (side - art.height) // 2), art)

assets = ROOT / "assets"
assets.mkdir(exist_ok=True)
square.resize((256, 256), Image.Resampling.LANCZOS).save(assets / "vidz_icon.png")
square.save(assets / "vidz.ico", sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
