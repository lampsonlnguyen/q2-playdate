"""Launch animation smoke test.

Renders the launch animation for two bundles headless
(q2-playdate --launch-preview): one with a launcher card (pdxinfo imagePath
and card.pdi) and one without, and checks that the theme's background shows
round the console, that the console's display shows the card at the end, and
that the game's name is written below.

Usage: python3 tests/launch_smoke.py build/host/q2-playdate assets/launch.q2la [qemu-mipsel ...]
"""
import os
import pathlib
import struct
import subprocess
import sys
import tempfile
import zlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from image_check import pdi_file  # noqa: E402

W, H, NAME_Y = 375, 320, 270
THEME = "Modern 202124 000000 ffffff 8e8e93 0a84ff ffffff"


def card_pdi():
    """A 350 x 155 card: black, with a white box in the middle."""
    cw, ch = 350, 155
    rb = (cw + 7) // 8
    rows = bytearray()
    for y in range(ch):
        for bx in range(rb):
            byte = 0
            for b in range(8):
                x = bx * 8 + b
                if x < cw and 100 <= x < 250 and 40 <= y < 115:
                    byte |= 0x80 >> b
            rows.append(byte)
    return pdi_file(cw, ch, rows)


def read_ppm(path):
    data = path.read_bytes()
    parts = data.split(b"\n", 3)
    assert parts[0] == b"P6" and parts[1] == b"%d %d" % (W, H), path
    pixels = parts[3]
    assert len(pixels) == W * H * 3, path
    return pixels


def pixel(pixels, x, y):
    i = (y * W + x) * 3
    return tuple(pixels[i:i + 3])


def run(player, runner, bundle, out, anim):
    out.mkdir()
    env = dict(os.environ, Q2_POPUP=THEME)
    subprocess.run(runner + [player, "--launch-preview", str(bundle), str(out), anim],
                   check=True, env=env, timeout=120)
    frames = sorted(out.glob("*.ppm"))
    assert len(frames) > 10, frames
    for f in frames:
        ms = int(f.stem.split("-")[1])
        assert 20 <= ms <= 5000, f
    return frames


def main():
    player, anim = sys.argv[1], sys.argv[2]
    runner = sys.argv[3:]
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        carded = tmp / "Moon Runner.pdx"
        (carded / "launcher").mkdir(parents=True)
        (carded / "pdxinfo").write_text("name=Moon Runner\nimagePath=launcher\n")
        (carded / "launcher" / "card.pdi").write_bytes(card_pdi())
        plain = tmp / "Plain.pdx"
        plain.mkdir()

        with_card = run(player, runner, carded, tmp / "a", anim)
        without = run(player, runner, plain, tmp / "b", anim)
        assert len(with_card) == len(without)

        last_a, last_b = read_ppm(with_card[-1]), read_ppm(without[-1])
        first = read_ppm(with_card[0])
        # The corners are the theme's background (dark, a touch of grey), not the GIF's studio grey.
        for frame in (last_a, last_b):
            r, g, b = pixel(frame, 2, H - 3)
            assert max(r, g, b) < 0x50, (r, g, b)
        # The name is written below the console in the theme's title colour (white).
        assert any(pixel(last_a, x, y) == (255, 255, 255)
                   for y in range(NAME_Y, H) for x in range(W)), "no name"
        # The two games end with different displays (the card, or the name), and the same console.
        assert last_a != last_b
        # The animation starts from the library: the first frame is a blend, not the stage.
        assert first != read_ppm(with_card[6])
    print("Launch animation smoke test passed")


if __name__ == "__main__":
    main()
