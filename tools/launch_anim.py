#!/usr/bin/env python3
"""Turn a GIF into the launch animation (.q2la) that plays when a game opens.

    tools/launch_anim.py assets/launch.gif assets/launch.q2la

The GIF's backdrop colour (its top-left pixel) is taken as the background.
The part of the picture that moves or differs from the backdrop is cropped,
with a margin, and scaled to fit the Q2's 375 x 320 landscape view; the rest
of the screen is filled with the backdrop colour.

File layout (little-endian):
    "Q2LA" u8 version (1) u16 width u16 height u16 frames u8 r g b (backdrop)
    per frame: u16 delay (ms) u16 colours, colours x (r g b),
               u32 length, zlib-compressed width*height palette indices
"""
import struct
import sys
import zlib

from PIL import Image, ImageChops

VIEW_W, VIEW_H = 375, 320
MARGIN = 12


def main(src, dst):
    gif = Image.open(src)
    frames, delays = [], []
    for i in range(gif.n_frames):
        gif.seek(i)
        frames.append(gif.convert('RGB'))
        delays.append(max(20, min(5000, gif.info.get('duration', 100) or 100)))
    bg = frames[0].getpixel((0, 0))

    box = None
    plain = Image.new('RGB', frames[0].size, bg)
    for f in frames:
        diff = ImageChops.difference(f, plain).convert('L').point(lambda v: 255 if v > 30 else 0)
        b = diff.getbbox()
        if b:
            box = b if box is None else (min(box[0], b[0]), min(box[1], b[1]),
                                         max(box[2], b[2]), max(box[3], b[3]))
    if box is None:
        box = (0, 0) + frames[0].size
    w0, h0 = frames[0].size
    box = (max(0, box[0] - MARGIN), max(0, box[1] - MARGIN),
           min(w0, box[2] + MARGIN), min(h0, box[3] + MARGIN))
    bw, bh = box[2] - box[0], box[3] - box[1]
    scale = min(VIEW_W / bw, VIEW_H / bh)
    w, h = max(1, round(bw * scale)), max(1, round(bh * scale))

    out = bytearray(b'Q2LA')
    out += struct.pack('<BHHH3B', 1, w, h, len(frames), *bg)
    for f, delay in zip(frames, delays):
        small = f.crop(box).resize((w, h), Image.LANCZOS)
        pal = small.quantize(colors=256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
        colours = pal.getpalette()[:3 * 256]
        used = max(pal.tobytes()) + 1
        data = zlib.compress(pal.tobytes(), 9)
        out += struct.pack('<HH', delay, used) + bytes(colours[:3 * used])
        out += struct.pack('<I', len(data)) + data
    with open(dst, 'wb') as fh:
        fh.write(out)
    print(f'{dst}: {len(frames)} frames, {w}x{h}, {len(out)} bytes')


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit('usage: launch_anim.py input.gif output.q2la')
    main(sys.argv[1], sys.argv[2])
