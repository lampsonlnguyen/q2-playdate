"""Library UI smoke test.

Renders the colour library, pause menu and error screen headless
(q2-playdate --library-preview outdir selected game.pdx...) for two bundles,
one with a launcher card and one without, and checks the theme's colours:
the background, the Playdate-screen paper of the selected card, its
pick-colour ring, and the highlighted menu row.

Usage: python3 tests/library_smoke.py build/host/q2-playdate [qemu-mipsel ...]
"""
import os
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from launch_smoke import card_pdi, read_ppm, pixel  # noqa: E402

W, H = 375, 320
THEME = "Modern 202124 000000 ffffff 8e8e93 0a84ff ffffff"
PICK = (0x0a, 0x84, 0xff)


def near(a, b, slack=12):
    return all(abs(x - y) <= slack for x, y in zip(a, b))


def main():
    player, runner = sys.argv[1], sys.argv[2:]
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        carded = tmp / "Carded.pdx"
        (carded / "launcher").mkdir(parents=True)
        (carded / "pdxinfo").write_text("name=Carded Game\nauthor=Someone\nimagePath=launcher\n")
        (carded / "launcher" / "card.pdi").write_bytes(card_pdi())
        plain = tmp / "Plain.pdx"
        plain.mkdir()
        (plain / "pdxinfo").write_text("name=Plain Game\n")
        out = tmp / "out"
        out.mkdir()
        env = dict(os.environ, Q2_POPUP=THEME)
        subprocess.run(runner + [player, "--library-preview", str(out), "0", str(carded), str(plain)],
                       check=True, env=env, timeout=120)
        for name in ("library", "library-scroll", "menu", "error", "store", "store-download", "controls-touch", "controls-pad"):
            read_ppm(out / f"{name}.ppm")  # checks the size
        px = read_ppm(out / "library.ppm")
        # The corner is the theme's background (dark).
        assert sum(pixel(px, 2, H - 40)) < 3 * 70, pixel(px, 2, H - 40)
        # The selected card: the card's black band at its left edge on the
        # paper, and the pick-colour ring round its bezel.
        ring = [pixel(px, x, y) for y in range(55, 75) for x in range(W // 2 - 140, W // 2 - 110)]
        assert any(near(c, PICK) for c in ring), "no selection ring"
        centre = pixel(px, W // 2, 64 + 103 // 2 + 8)
        assert centre[0] > 120, centre  # the card's white box shows as paper
        menu = read_ppm(out / "menu.ppm")
        assert any(near(pixel(menu, x, 62 + 8 + 34 + 15), PICK) for x in range(60, 300)), "menu row"
        store = read_ppm(out / "store.ppm")
        # Row 1 (selected) of Get Games is highlighted in the accent.
        assert any(near(pixel(store, x, 48 + 4 + 31 + 15), PICK) for x in range(60, 300)), "store row"
        controls = read_ppm(out / "controls-touch.ppm")
        # The preview holds A and Right: both lit in the accent.
        assert near(pixel(controls, 328, 236), PICK), pixel(controls, 328, 236)
        assert near(pixel(controls, 66 + 36, 262 + 10), PICK), pixel(controls, 102, 272)
        # B is not held, and the crank's yellow handle shows.
        assert not near(pixel(controls, 268, 290), PICK)
        assert any(near(pixel(controls, x, y), (0xff, 0xc5, 0x00), 30)
                   for x in range(150, 206) for y in range(220, 275)), "crank handle"
    print("Library UI smoke test passed")


if __name__ == "__main__":
    main()
