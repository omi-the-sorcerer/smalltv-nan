#!/usr/bin/env python3
"""Genera src/assets.h: fuentes VLW (antialias) y el wordmark de NaN en RGB565.

VLW (formato Processing / TFT_eSPI / LovyanGFX), todo int32 big-endian:
  cabecera: nGlyphs, 11, size, 0, ascent, descent
  por glifo: unicode, height, width, xAdvance, dY(top desde baseline), dX, 0
  después: bitmaps de 8 bits (w*h) en el mismo orden.
"""
import io, os, struct, subprocess, sys
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSETS = os.path.expanduser("~/.local/share/nan-smalltv")
ARCHIVO = f"{ASSETS}/archivo-latin.woff2"
MONO = "/usr/share/fonts/TTF/JetBrainsMonoNLNerdFont-Regular.ttf"
WORDMARK = f"{ASSETS}/nan-wordmark.svg"

ASCII = "".join(chr(c) for c in range(32, 127))
LATIN = "áéíóúüñÁÉÍÓÚÜÑ·¿¡º€°"
DIGITS = " 0123456789.,-/"

BG = (0x0B, 0x0B, 0x0C)
VIOLET = (0x7D, 0x39, 0xEB)


def ttf(path, size, weight=None):
    f = ImageFont.truetype(path, size)
    if weight is not None:
        f.set_variation_by_axes([weight, 100])
    return f


def vlw(font, size, chars):
    chars = sorted(set(chars), key=ord)
    asc, desc = font.getmetrics()
    head, bitmaps = [], []
    for ch in chars:
        l, t, r, b = font.getbbox(ch, anchor="ls")
        w, h = max(0, r - l), max(0, b - t)
        adv = round(font.getlength(ch))
        if w and h:
            im = Image.new("L", (w, h), 0)
            ImageDraw.Draw(im).text((-l, -t), ch, font=font, fill=255, anchor="ls")
            bitmaps.append(im.tobytes())
        else:
            w = h = 0
            bitmaps.append(b"")
        head.append(struct.pack(">7i", ord(ch), h, w, adv, -t if h else 0, l if w else 0, 0))
    out = struct.pack(">6i", len(chars), 11, size, 0, asc, desc) + b"".join(head) + b"".join(bitmaps)
    return out


def wordmark_rgb565(height):
    png = subprocess.run(["rsvg-convert", "-h", str(height * 4), WORDMARK], capture_output=True, check=True).stdout
    m = Image.open(io.BytesIO(png)).convert("RGBA")
    m = m.resize((round(m.width * height / m.height), height), Image.LANCZOS)
    a = m.getchannel("A")
    px = []
    for y in range(m.height):
        for x in range(m.width):
            k = a.getpixel((x, y)) / 255
            r, g, b = (round(BG[i] * (1 - k) + VIOLET[i] * k) for i in range(3))
            v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
            px.append(v)
    return m.width, m.height, px


def c_bytes(name, data):
    rows = [", ".join(f"0x{b:02x}" for b in data[i:i + 24]) for i in range(0, len(data), 24)]
    return f"static const uint8_t {name}[{len(data)}] PROGMEM = {{\n  " + ",\n  ".join(rows) + "\n};\n"


def web_index():
    import gzip, re
    html = open(os.path.join(ROOT, "web", "index.html"), encoding="utf-8").read()
    svg = open(WORDMARK, encoding="utf-8").read()
    svg = re.sub(r"<\?xml[^>]*>", "", svg).strip()
    svg = re.sub(r'fill="(?!none)[^"]*"', "", svg)
    svg = svg.replace("<svg ", '<svg class="wm" aria-label="NaN" ', 1)
    html = html.replace("%WORDMARK%", svg)
    return gzip.compress(html.encode("utf-8"), 9)


def main():
    fonts = {
        "FONT_NUM_BIG": vlw(ttf(ARCHIVO, 50, 500), 50, DIGITS),
        "FONT_NUM_MED": vlw(ttf(ARCHIVO, 22, 500), 22, ASCII),
        "FONT_NUM_28": vlw(ttf(ARCHIVO, 28, 500), 28, DIGITS + "%"),
        "FONT_MONO_11": vlw(ttf(MONO, 11), 11, ASCII + LATIN),
        "FONT_MONO_10": vlw(ttf(MONO, 10), 10, ASCII + LATIN),
    }
    w, h, px = wordmark_rgb565(15)
    out = ["// GENERADO por tools/gen_assets.py — no editar a mano", "#pragma once", "#include <Arduino.h>", ""]
    for k, v in fonts.items():
        out.append(c_bytes(k, v))
    out.append(f"static const uint16_t WORDMARK_W = {w}, WORDMARK_H = {h};")
    rows = [", ".join(f"0x{v:04x}" for v in px[i:i + 16]) for i in range(0, len(px), 16)]
    out.append(f"static const uint16_t WORDMARK[{len(px)}] PROGMEM = {{\n  " + ",\n  ".join(rows) + "\n};\n")
    web = web_index()
    out.append(c_bytes("WEB_INDEX_GZ", web))
    open(os.path.join(ROOT, "common", "assets.h"), "w").write("\n".join(out))
    print(f"WEB_INDEX_GZ: {len(web)} bytes")
    for k, v in fonts.items():
        print(f"{k}: {len(v)} bytes")
    print(f"WORDMARK: {w}x{h}")


if __name__ == "__main__":
    main()
