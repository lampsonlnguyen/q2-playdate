"""playdate.graphics.video smoke test.

Writes a small .pdv (I, P and combined frames, in the layout documented
at github.com/cranksters/playdate-reverse-engineering formats/pdv.md) and
a main.pdz that plays it into an image context and onto the screen.

Usage: python3 tests/video_smoke.py build/luac build/host/q2-playdate [qemu-mipsel]
"""
import os
import pathlib
import struct
import subprocess
import sys
import tempfile
import zlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from smoke import entry  # noqa: E402

W, H = 20, 16
RB = (W + 7) // 8


def bitmap(black):
    """Rows of RB bytes, 1 = white; black(x, y) picks black pixels."""
    out = bytearray()
    for y in range(H):
        for bx in range(RB):
            byte = 0
            for b in range(8):
                x = bx * 8 + b
                if not (x < W and black(x, y)):
                    byte |= 0x80 >> b
            out.append(byte)
    return bytes(out)


def xor(a, b):
    return bytes(p ^ q for p, q in zip(a, b))


def pdv():
    f0 = bitmap(lambda x, y: x < 10)                 # left half black
    f1 = bitmap(lambda x, y: x < 10 or y < 4)        # plus a top band
    f2 = bitmap(lambda x, y: True)                   # all black
    frames = [
        (1, zlib.compress(f0)),
        (2, zlib.compress(xor(f0, f1))),
        (3, (lambda i: struct.pack("<H", len(i)) + i + zlib.compress(xor(f1, f2)))(zlib.compress(f2))),
    ]
    table, data = [], b""
    for kind, blob in frames:
        table.append(len(data) << 2 | kind)
        data += blob
    table.append(len(data) << 2)
    header = b"Playdate VID" + struct.pack("<IHHfHH", 0, len(frames), 0, 12.5, W, H)
    return header + struct.pack(f"<{len(table)}I", *table) + data


MAIN = r'''
local gfx = playdate.graphics
assert(gfx.video.new("missing") == nil, "missing video")
local v = gfx.video.new("clip")
local w, h = v:getSize()
assert(w == 20 and h == 16 and v:getFrameCount() == 3 and v:getFrameRate() == 12.5, "info")
local ctx = v:getContext()
assert(ctx:getSize() == 20, "context size")
v:renderFrame(0)
assert(ctx:getPixel(2, 10) == 0 and ctx:getPixel(15, 10) == 1, "I frame")
v:renderFrame(1)
assert(ctx:getPixel(15, 1) == 0 and ctx:getPixel(15, 10) == 1, "P frame")
v:renderFrame(2)
assert(ctx:getPixel(19, 15) == 0, "combined frame")
v:renderFrame(1)   -- seek back
assert(ctx:getPixel(15, 1) == 0 and ctx:getPixel(15, 10) == 1, "seek back")
local other = gfx.image.new(20, 16, gfx.kColorWhite)
v:setContext(other)
v:renderFrame(0)
assert(other:getPixel(2, 2) == 0 and other:getPixel(15, 2) == 1, "setContext")
v:useScreenContext()
function playdate.update()
    gfx.clear(gfx.kColorWhite)
    v:renderFrame(1)
end
print("video ok")
'''


def main():
    luac, runner, *prefix = sys.argv[1:]
    with tempfile.TemporaryDirectory() as tmp:
        work = pathlib.Path(tmp)
        bundle = work / "Video.pdx"
        bundle.mkdir()
        (bundle / "clip.pdv").write_bytes(pdv())
        (work / "main.lua").write_text(MAIN)
        subprocess.run([luac, "-o", str(work / "main.luac"), str(work / "main.lua")], check=True)
        chunk = (work / "main.luac").read_bytes()
        (bundle / "main.pdz").write_bytes(b"Playdate PDZ" + bytes(4) + entry(b"main", 1, chunk))
        env = dict(os.environ, Q2_CARD_ROOT=str(work / "card"), Q2_FRAME_OUT=str(work / "frame.pbm"))
        result = subprocess.run([*prefix, runner, str(bundle)], env=env, capture_output=True,
                                text=True, timeout=60)
        assert result.returncode == 0 and "video ok" in result.stdout, result
        bits = (work / "frame.pbm").read_bytes()[len(b"P4\n400 240\n"):]

        def ink(x, y):
            return (bits[y * 50 + x // 8] >> (7 - x % 8)) & 1

        assert ink(2, 10) and ink(15, 1) and not ink(15, 10) and not ink(25, 1), "screen frame"
    print("Video smoke test passed")


if __name__ == "__main__":
    main()
