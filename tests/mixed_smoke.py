"""Lua+C game smoke test.

Builds tests/native/mixed.c for the Playdate's Cortex-M7 (as
tests/native_smoke.py does) beside a main.pdz whose Lua code calls the
C functions and class it registers, and runs it headless. The Lua code
and the C code both draw; the final screen is checked.

Skips (exit 0) when no ARM toolchain is installed.

Usage: python3 tests/mixed_smoke.py build/luac build/host/q2-playdate [qemu-mipsel]
"""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
import native_smoke  # noqa: E402
from smoke import entry  # noqa: E402

MAIN = r'''
local gfx = playdate.graphics
assert(mix.add(2, 3) == 5, "add")
local t, d = mix.describe(1.25)
assert(t == 3 and d == 2.5, "describe float " .. tostring(t))
assert(mix.describe(4) == 2 and mix.describe("s") == 4 and mix.describe({}) == 5, "types")
local s, n = mix.echo("hi")
assert(s == "hi!" and n == 2, "echo")
assert(mix.counter.limit == 9 and mix.counter.label == "ctr", "class values")
local c = mix.counter.new(5)
c:inc(); c:inc()
assert(c:get() == 7, "object method")
assert(mix.counter.new():get() == 0, "nil argument")
got = nil
function answer(v) got = v end
mix.call()
assert(got == 7, "callFunction")
assert(mix.json() == '{"a":1,"b":[true,null,"x\\"y"],"c":[]}', "json")
for i = 1, 20 do mix.counter.new() end
frames = 0
function playdate.update()
    frames = frames + 1
    gfx.clear(gfx.kColorWhite)
    gfx.setColor(gfx.kColorBlack)
    gfx.fillRect(10, 10, 30, 30)      -- Lua, before C draws
    mix.box(100, 100)                 -- C
    gfx.fillRect(200, 10, 10, 10)     -- Lua, after C drew
    mix.poke(300, 200)                -- C, through getFrame
    if frames == 5 then print("mixed ok " .. c:get()) end
end
'''


def build(work, luac):
    obj, elf = work / "mixed.o", work / "pdex.elf"
    source, script = ROOT / "tests/native/mixed.c", ROOT / "tests/native/game.ld"
    flags = native_smoke.FLAGS
    if shutil.which("arm-none-eabi-gcc") and shutil.which("arm-none-eabi-ld"):
        subprocess.run(["arm-none-eabi-gcc", *flags, "-mword-relocations",
                        "-fno-tree-loop-distribute-patterns", "-c", str(source), "-o", str(obj)],
                       check=True)
        subprocess.run(["arm-none-eabi-ld", "--emit-relocs", "-T", str(script), "-o", str(elf),
                        str(obj)], check=True)
    elif shutil.which("clang") and shutil.which("ld.lld"):
        subprocess.run(["clang", "--target=thumbv7em-none-eabihf", *flags, "-mno-movt", "-c",
                        str(source), "-o", str(obj)], check=True)
        subprocess.run(["ld.lld", "--emit-relocs", "-T", str(script), "-o", str(elf), str(obj)],
                       check=True)
    else:
        return None
    bundle = work / "Mixed.pdx"
    bundle.mkdir()
    (bundle / "pdxinfo").write_text("name=Mixed Test\nauthor=q2-playdate\n"
                                    "bundleID=org.q2pod.mixedtest\nversion=1.0\npdxversion=20700\n")
    subprocess.run([sys.executable, str(ROOT / "tools/pdex_pack.py"), str(elf), str(bundle)],
                   check=True)
    import video_smoke
    (bundle / "clip.pdv").write_bytes(video_smoke.pdv())
    (work / "main.lua").write_text(MAIN)
    subprocess.run([luac, "-o", str(work / "main.luac"), str(work / "main.lua")], check=True)
    chunk = (work / "main.luac").read_bytes()
    (bundle / "main.pdz").write_bytes(b"Playdate PDZ" + bytes(4) + entry(b"main", 1, chunk))
    return bundle


def main():
    luac, runner, *prefix = sys.argv[1:]
    with tempfile.TemporaryDirectory() as tmp:
        work = pathlib.Path(tmp)
        bundle = build(work, luac)
        if bundle is None:
            print("Lua+C smoke test skipped (no ARM toolchain)")
            return
        env = dict(os.environ, Q2_CARD_ROOT=str(work / "card"),
                   Q2_FRAME_OUT=str(work / "frame.pbm"))
        result = subprocess.run([*prefix, runner, str(bundle)], env=env, capture_output=True,
                                text=True, timeout=120)
        assert result.returncode == 0, result
        assert "Executed main Lua chunk (5 frames)" in result.stdout, result
        assert "mixed ok 7" in result.stdout + result.stderr, result
        pbm = (work / "frame.pbm").read_bytes()
        header = b"P4\n400 240\n"
        assert pbm.startswith(header), "frame dump"
        bits = pbm[len(header):]

        def ink(x, y):
            return (bits[y * 50 + x // 8] >> (7 - x % 8)) & 1

        assert ink(15, 15) == 1, "Lua's square survives C drawing"
        assert ink(110, 110) == 1 and ink(125, 125) == 0, "C's square"
        assert ink(205, 15) == 1, "Lua drawing after C"
        assert ink(300, 200) == 1 and ink(301, 200) == 0, "getFrame pixel"
        assert ink(5, 230) == 0, "background"
    print("Lua+C game smoke test passed")


if __name__ == "__main__":
    main()
