"""Regenerate the desktop's indexed artwork and 4-bit glyphs.

Requires Pillow and a directory of DejaVu fonts. Generated data is checked
in, so these dependencies are optional when building the kernel.
"""
from itertools import groupby
from math import sin, hypot
from pathlib import Path
from random import Random
from sys import argv
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]
W, H, WATER = 400, 300, 190
rng = Random(49)
rand = rng.randint


def mix(a, b, t):
    t = max(0, min(1, t))
    return tuple(round(i + (j-i)*t) for i, j in zip(a, b))


def color(code):
    return bytes.fromhex(code)


def sky(y):
    stops = [(0, '0b253e'), (65, '245876'), (102, '5795a8'),
             (133, 'f8ae89'), (159, 'ffda9e'), (190, 'f8b07c')]
    for (a, c), (b, d) in zip(stops, stops[1:]):
        if y <= b:
            return mix(color(c), color(d), (y-a)/(b-a))


def landscape():
    rng.seed(49)
    im = Image.new('RGB', (W, H))
    draw = ImageDraw.Draw(im)
    for y in range(WATER):
        for x in range(W):
            distance = hypot(x-278, (y-117)*1.24)
            glow = max(0, 1-distance/120)
            im.putpixel((x, y), mix(sky(y), (255, 208, 135), glow**2))
    for _ in range(68):
        x, y = rand(0, W-1), rand(13, 80)
        if x > 150 or y < 26:
            im.putpixel((x, y), mix(im.getpixel((x, y)), (255, 255, 230), rand(2, 7)/10))
    draw.ellipse((256, 95, 300, 139), fill='#fff2c2')
    for x, y, w in [(200, 90, 43), (319, 87, 68), (334, 74, 22), (233, 109, 57),
                    (90, 115, 70), (292, 123, 46), (152, 103, 28), (7, 98, 38)]:
        for _ in range(12):
            a, b = rand(-w, w), rand(-4, 4)
            l = rand(6, 24)
            draw.line((x+a, y+b, x+a+l, y+b), fill='#ffda9f' if y > 100 else '#f6b492')

    def ridge(points, tint, snow=None, woods=0):
        for (x0, y0), (x1, y1) in zip(points, points[1:]):
            for x in range(x0, x1):
                y = round(y0 + (y1-y0)*(x-x0)/(x1-x0) + 1.4*sin(x*.42) + sin(x*.91))
                draw.line((x, y, x, WATER), fill=tint)
                if snow and y < 136:
                    depth = int((136-y)*(.28+.2*sin(x*.45)+.15*sin(x*.87))) + rand(0, 3)
                    if y1 < y0:
                        draw.line((x, y, x-depth, y+depth*2), fill=snow)
                    else:
                        draw.line((x, y, x-depth//2, y+depth), fill='#708899')
                if woods:
                    draw.line((x, y-rand(0, woods), x, y+1), fill=tint)

    ridge([(0, 124),(56, 146),(106, 126),(135, 134),(177, 108),(207, 136),
           (224, 124),(254, 146),(282, 138),(301, 143),(342, 105),(400, 130)], '#9c7c85')
    ridge([(0, 137),(43, 121),(64, 137),(91, 108),(105, 118),(125, 95),(140, 111),
           (149, 109),(187, 140),(200, 136),(232, 155),(264, 149),(285, 160),
           (326, 119),(340, 130),(378, 99),(400, 114)], '#4b6580', '#f6d1b0')
    ridge([(0, 149),(55, 138),(90, 150),(144, 138),(190, 158),(240, 165),
           (257, 170),(289, 160),(330, 144),(365, 136),(400, 120)], '#375874', woods=2)
    ridge([(0, 132),(42, 143),(84, 159),(130, 164),(170, 175),(217, 181),
           (253, 176),(283, 177),(348, 151),(400, 151)], '#254965', woods=3)
    ridge([(0, 154),(56, 160),(91, 172),(114, 176),(148, 186),(199, 190),
           (281, 190),(327, 178),(400, 148)], '#16344b', woods=4)

    for y in range(WATER, H):
        d = y-WATER
        for x in range(W):
            sx = min(W-1, max(0, x+rand(-2, 2)))
            sy = min(WATER-1, WATER-d+int(2*sin(x*.17+y))+rand(-1, 1))
            c = mix(im.getpixel((sx, sy)), (34, 97, 123), .5)
            t = max(0, 1-abs(x-268)/116)
            c = mix(c, (254, 176, 125), t*t)
            im.putpixel((x, y), mix(c, (9, 27, 46), d/92))
        for _ in range(5):
            x = rand(75, 355)
            c = mix(im.getpixel((x, y)), (159, 190, 193), rand(1, 6)/20)
            draw.line((x, y, x+rand(3, 19), y), fill=c)
        if d < 60 and rand(0, 3):
            x = 270+rand(-20, 14)
            draw.line((x, y, x+rand(3, 20), y), fill='#ffdca2' if d < 28 else '#db937e')

    def pine(x, y, h, tint):
        draw.line((x, y-h, x, y), fill=tint, width=max(1, h//38))
        for i in range(3, h-4):
            w = int((i*.19+1)*rng.uniform(.55, 1.12))
            for side in [-1, 1]:
                draw.line((x, y-h+i, x+side*w, y-h+i+rand(1, max(1, w//2))), fill=tint)

    for side, col in [(0, '#102839'), (1, '#0c2536')]:
        for i in range(122):
            x = W-i if side else i
            y = 262-int((122-i)**2/195)+rand(0, 2)
            draw.line((x, y, x, 300), fill=col)
            if rand(0, 2) == 0:
                pine(x, y, rand(5, 10+(122-i)//3), col)
    draw.polygon([(0, 220),(43, 237),(130, 256),(170, 274),(295, 269),
                  (351, 227),(400, 201),(400, 300),(0, 300)], fill='#091c2a')
    for x in range(0, 400, 4):
        scale = max(0, abs(x-183)-97)
        pine(x, 294-scale//2, rand(12, 22+scale//2), '#091c2a')
    for x, h in [(6, 97), (20, 76), (55, 56), (346, 70), (365, 104), (388, 139)]:
        pine(x, 250, h, '#081a29')
    for x, y, w in [(211, 99, 4), (220, 94, 3), (231, 96, 2), (225, 102, 2)]:
        draw.line((x-w, y, x, y+2, x+w, y-1), fill='#273c50')
    return im.quantize(160, dither=Image.Dither.NONE)


def emit(out, name, data, ctype='uint8_t'):
    out.write(f'static const {ctype} {name}[] = {{\n')
    for i in range(0, len(data), 24):
        out.write('    ' + ','.join(map(str, data[i:i+24])) + ',\n')
    out.write('};\n')


def make_font(out, directory, family, name, size, height, baseline, chars):
    font = ImageFont.truetype(str(directory / (family+'.ttf')), size)
    offsets, coverage = [], []
    for ch in chars:
        offsets.append(len(coverage)//height)
        width = round(font.getlength(ch))
        glyph = Image.new('L', (width, height))
        ImageDraw.Draw(glyph).text((0, baseline), ch, fill=255, font=font, anchor='ls')
        for x in range(width):
            for y in range(height):
                coverage.append(round(glyph.getpixel((x, y))/17))
    offsets.append(len(coverage)//height)
    emit(out, name+'_offsets', offsets, 'uint16_t')
    emit(out, name+'_pixels', [lo+16*hi for lo, hi in zip(coverage[::2], coverage[1::2])])


def main(directory):
    scene = landscape()
    palette = scene.getpalette()
    runs = []
    for value, group in groupby(scene.tobytes()):
        size = len(list(group))
        while size:
            runs.extend([min(255, size), value])
            size -= min(255, size)
    with (ROOT/'include'/'desktop_art.h').open('w', newline='\n') as out:
        out.write('/* Generated by tools/artwork.py. Glyph license in assets/LICENSE_DEJAVU. */\n')
        emit(out, 'lake_colors', ['0x%02x%02x%02x' % tuple(palette[i:i+3])
                                  for i in range(0, len(palette), 3)], 'uint32_t')
        emit(out, 'lake_runs', runs)
        chars = [chr(i) for i in range(32, 127)]
        make_font(out, directory, 'DejaVuSans', 'body', 13, 18, 14, chars)
        make_font(out, directory, 'DejaVuSans-Bold', 'title', 15, 20, 15, chars)
        make_font(out, directory, 'DejaVuSansMono', 'mono', 13, 18, 14, chars)
        make_font(out, directory, 'DejaVuSans', 'digits', 56, 48, 44, '0123456789:')
    print(f'Lake artwork uses {len(runs)} bytes')
    (ROOT / "build").mkdir(exist_ok=True)
    scene.resize((800, 600), Image.Resampling.NEAREST).save(ROOT/'build'/'lake.png')


if __name__ == '__main__':
    main(Path(argv[1]))
