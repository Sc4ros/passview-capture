"""Generates assets/camera/placeholder.png: the image the PassView virtual camera shows
while PassView is closed or has no picture to send.

Usage (from the repository root):  python tools/make_placeholder.py
Needs Pillow (pip install pillow).
"""
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = Path(__file__).resolve().parent.parent
W, H = 1920, 1080
BG = (0x0F, 0x11, 0x17)
ACCENT = (0x7C, 0x5C, 0xFF)


def main() -> None:
    img = Image.new("RGB", (W, H), BG)

    # Soft violet glow behind the logo.
    glow = Image.new("RGB", (W, H), BG)
    ImageDraw.Draw(glow).ellipse((W / 2 - 520, H / 2 - 380, W / 2 + 520, H / 2 + 220), fill=(0x22, 0x1C, 0x44))
    img = Image.blend(img, glow.filter(ImageFilter.GaussianBlur(160)), 0.85)

    logo = Image.open(ROOT / "assets/brand/png/passview-horizontal-violet-blanc.png").convert("RGBA")
    logo_h = 150
    logo = logo.resize((round(logo.width * logo_h / logo.height), logo_h), Image.LANCZOS)
    img.paste(logo, ((W - logo.width) // 2, 340), logo)

    draw = ImageDraw.Draw(img)
    title = ImageFont.truetype(str(ROOT / "assets/fonts/Inter-SemiBold.ttf"), 64)
    body = ImageFont.truetype(str(ROOT / "assets/fonts/Inter-Regular.ttf"), 36)

    def centered(text: str, y: int, font, fill) -> None:
        w = draw.textlength(text, font=font)
        draw.text(((W - w) / 2, y), text, font=font, fill=fill)

    centered("Pas de signal", 580, title, (0xF3, 0xF4, 0xF8))
    centered("Ouvre PassView et branche ta carte de capture.", 676, body, (0x9C, 0xA2, 0xB4))

    # Thin accent line, a quiet brand touch.
    draw.rounded_rectangle((W / 2 - 40, 770, W / 2 + 40, 776), radius=3, fill=ACCENT)

    out = ROOT / "assets/camera/placeholder.png"
    out.parent.mkdir(parents=True, exist_ok=True)
    img.save(out, optimize=True)
    print(f"{out} ({out.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
