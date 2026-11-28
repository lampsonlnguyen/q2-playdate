"""Native (C) game smoke test.

Compiles tests/native/game.c for the Playdate's Cortex-M7 (clang + ld.lld,
or arm-none-eabi-gcc), packs it into a pdex.bin, and runs it headless in
q2-playdate. The game checks the API bridge itself and stops with
system->error on the first failure. The final frame is checked too.

Skips (exit 0) when no ARM toolchain is installed.

Usage: python3 tests/native_smoke.py build/host/q2-playdate [qemu-mipsel]
"""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
FLAGS = ["-mthumb", "-mcpu=cortex-m7", "-mfloat-abi=hard", "-mfpu=fpv5-sp-d16",
         "-O2", "-ffreestanding", "-fno-builtin", "-nostdlib", "-Wall", "-Wextra", "-Werror"]


def build(work):
    source = ROOT / "tests/native/game.c"
    obj, elf = work / "game.o", work / "pdex.elf"
    script = ROOT / "tests/native/game.ld"
    if shutil.which("arm-none-eabi-gcc") and shutil.which("arm-none-eabi-ld"):
        # As the Playdate SDK builds: word relocations only.
        subprocess.run(["arm-none-eabi-gcc", *FLAGS, "-mword-relocations",
                        "-fno-tree-loop-distribute-patterns", "-c", str(source),
                        "-o", str(obj)], check=True)
        subprocess.run(["arm-none-eabi-ld", "--emit-relocs", "-T", str(script), "-o", str(elf),
                        str(obj)], check=True)
    elif shutil.which("clang") and shutil.which("ld.lld"):
        subprocess.run(["clang", "--target=thumbv7em-none-eabihf", *FLAGS, "-mno-movt", "-c",
                        str(source), "-o", str(obj)], check=True)
        subprocess.run(["ld.lld", "--emit-relocs", "-T", str(script), "-o", str(elf), str(obj)],
                       check=True)
    else:
        return None
    bundle = work / "NativeTest.pdx"
    bundle.mkdir()
    (bundle / "pdxinfo").write_text("name=Native Test\nauthor=q2-playdate\n"
                                    "bundleID=org.q2pod.nativetest\nversion=1.0\npdxversion=20700\n")
    subprocess.run([sys.executable, str(ROOT / "tools/pdex_pack.py"), str(elf), str(bundle)], check=True)
    # Assets: an 8x8 image table of two cells (white, then black), and a
    # 4x4 checker image, in the formats pdc writes.
    sys.path.insert(0, str(ROOT / "tests"))
    from image_check import pad4, pdi_file, pdi_payload, pdt_file
    (bundle / "tiles.pdt").write_bytes(pdt_file(8, 8, [pad4(pdi_payload(8, 8, [0xff] * 8)),
                                                       pad4(pdi_payload(8, 8, [0x00] * 8))]))
    (bundle / "images").mkdir()
    (bundle / "images/checker.pdi").write_bytes(pdi_file(4, 4, [0xa0, 0x50, 0xa0, 0x50]))
    return bundle


def main():
    runner = sys.argv[1]
    prefix = sys.argv[2:]
    with tempfile.TemporaryDirectory() as tmp:
        work = pathlib.Path(tmp)
        bundle = build(work)
        if bundle is None:
            print("Native smoke test skipped (no ARM toolchain)")
            return
        env = dict(os.environ, Q2_CARD_ROOT=str(work / "card"), Q2_FRAMES="6", Q2_CRANK="10",
                   Q2_BUTTONS="2:32", Q2_FRAME_OUT=str(work / "frame.pbm"))
        result = subprocess.run([*prefix, runner, str(bundle)], env=env, capture_output=True,
                                text=True, timeout=120)
        sys.stdout.write(result.stderr if result.returncode else "")
        assert result.returncode == 0, result
        assert "done 3 frames 0.500000" in result.stderr, result.stderr
        assert "sound done" in result.stderr, result.stderr
        assert "Ran native game (6 frames, 6 displayed)" in result.stdout, result.stdout
        saved = work / "card/saves/game-NativeTest.pdx/save/test.txt"
        assert saved.read_text() == "hello", "file written to the saves folder"
        pbm = (work / "frame.pbm").read_bytes()
        header = b"P4\n400 240\n"
        assert pbm.startswith(header) and len(pbm) == len(header) + 50 * 240, "frame dump"
        bits = pbm[len(header):]

        def ink(x, y):
            return (bits[y * 50 + x // 8] >> (7 - x % 8)) & 1

        assert ink(5, 210) == 1 and ink(1, 1) == 0, "bar and background"
        assert ink(300, 10) == 1 and ink(306, 16) == 0, "bitmap on screen"
        assert any(ink(x, y) for x in range(10, 60) for y in range(10, 28)), "text drawn"
    print("Native game smoke test passed")


if __name__ == "__main__":
    main()
