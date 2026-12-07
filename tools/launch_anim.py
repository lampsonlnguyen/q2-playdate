#!/usr/bin/env python3
"""Turn a GIF of a console into the launch animation (.q2la) played when a game opens.

    tools/launch_anim.py launch.gif launch.q2la [--screen X,Y,W,H] [--title-from N]

The GIF's backdrop (its top-left colour, a plain studio grey or white) is cut away, with the
console's soft shadow kept as a shadow, so the player can draw the console over the Q2 Pod
theme's own background, as N64 does with its console. The part that moves is cropped and scaled
to fit above the game's name.

--screen is the console's display in the GIF (pixels). From frame --title-from on, the player
draws the chosen game's card (its launcher picture) there, in the display's colours, instead of
what the GIF shows.

File layout (little-endian):
    "Q2LA" u8 version (2) u16 width u16 height u16 frames
    u16 screen x y w h (in the stored picture; w = 0: none) u16 title_from (0xffff: none)
    u8 paper r g b, u8 ink r g b (the display's colours)
    per frame: u16 delay (ms) u16 colours, colours x (r g b a),
               u32 length, zlib-compressed width*height palette indices
"""
import argparse
import struct
import zlib

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

AREA_W, AREA_H = 375, 256
MARGIN = 10


def cutout(rgb, bg):
    """RGBA: the backdrop transparent, its shadow black and partly transparent."""
    a = np.asarray(rgb).astype(np.int32)
    lum = (a[..., 0] * 3 + a[..., 1] * 6 + a[..., 2]) // 10
    sat = a.max(axis=2) - a.min(axis=2)
    bg_lum = (bg[0] * 3 + bg[1] * 6 + bg[2]) // 10
    # Backdrop and shadow: greys not far below the backdrop, joined to the picture's edge.
    candidate = (sat <= 18) & (lum >= bg_lum - 60) & (lum <= bg_lum + 30)
    mask = Image.fromarray((candidate * 255).astype(np.uint8)).copy()
    h, w = candidate.shape
    edge = [(x, 0) for x in range(w)] + [(x, h - 1) for x in range(w)] + \
           [(0, y) for y in range(h)] + [(w - 1, y) for y in range(h)]
    for xy in edge:
        if mask.getpixel(xy) == 255:
            ImageDraw.floodfill(mask, xy, 128)
    outside = np.asarray(mask) == 128
    # Specks the GIF's dithering leaves in the backdrop.
    outside = np.asarray(Image.fromarray((outside * 255).astype(np.uint8))
                         .filter(ImageFilter.MaxFilter(3)).filter(ImageFilter.MinFilter(3))) > 127
    shade = np.clip((bg_lum - 4 - lum) * 255 * 3 // (2 * max(bg_lum, 1)), 0, 200)
    out = np.zeros((h, w, 4), np.uint8)
    out[..., :3] = a.astype(np.uint8)
    out[..., 3] = 255
    out[outside, 0:3] = 0
    out[outside, 3] = shade[outside]
    return Image.fromarray(out, 'RGBA')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--screen', help='X,Y,W,H of the console\'s display in the GIF')
    ap.add_argument('--title-from', type=int, help='first frame that shows the game\'s card')
    args = ap.parse_args()

    gif = Image.open(args.src)
    frames, delays = [], []
    for i in range(gif.n_frames):
        gif.seek(i)
        frames.append(gif.convert('RGB'))
        delays.append(max(20, min(5000, gif.info.get('duration', 100) or 100)))
    bg = frames[0].getpixel((0, 0))
    cut = [cutout(f, bg) for f in frames]

    box = None
    for c in cut:
        b = c.getchannel('A').point(lambda v: 255 if v > 24 else 0).getbbox()
        if b:
            box = b if box is None else (min(box[0], b[0]), min(box[1], b[1]),
                                         max(box[2], b[2]), max(box[3], b[3]))
    w0, h0 = frames[0].size
    if box is None:
        box = (0, 0, w0, h0)
    box = (max(0, box[0] - MARGIN), max(0, box[1] - MARGIN),
           min(w0, box[2] + MARGIN), min(h0, box[3] + MARGIN))
    bw, bh = box[2] - box[0], box[3] - box[1]
    scale = min(AREA_W / bw, AREA_H / bh)
    w, h = max(1, round(bw * scale)), max(1, round(bh * scale))

    screen = (0, 0, 0, 0)
    paper, ink = (200, 200, 190), (30, 30, 30)
    title_from = 0xffff
    if args.screen:
        sx, sy, sw, sh = (int(v) for v in args.screen.split(','))
        paper = frames[0].getpixel((sx + 2, sy + 2))
        dark = min((frames[0].getpixel((sx + i, sy + sh // 2)) for i in range(sw)), key=sum)
        ink = dark if sum(dark) < sum(paper) - 150 else (30, 30, 30)
        screen = (round((sx - box[0]) * scale), round((sy - box[1]) * scale),
                  round(sw * scale), round(sh * scale))
        if args.title_from is not None:
            title_from = args.title_from

    out = bytearray(b'Q2LA')
    out += struct.pack('<BHHH', 2, w, h, len(frames))
    out += struct.pack('<4HH', *screen, title_from)
    out += bytes(paper) + bytes(ink)
    for c, delay in zip(cut, delays):
        small = c.crop(box).resize((w, h), Image.LANCZOS)
        pal = small.quantize(colors=256, method=Image.Quantize.FASTOCTREE, dither=Image.Dither.NONE)
        colours = pal.getpalette(rawmode='RGBA')[:4 * 256]
        used = max(pal.tobytes()) + 1
        data = zlib.compress(pal.tobytes(), 9)
        out += struct.pack('<HH', delay, used) + bytes(colours[:4 * used])
        out += struct.pack('<I', len(data)) + data
    with open(args.dst, 'wb') as fh:
        fh.write(out)
    print(f'{args.dst}: {len(frames)} frames, {w}x{h}, screen {screen}, {len(out)} bytes')


if __name__ == '__main__':
    main()
