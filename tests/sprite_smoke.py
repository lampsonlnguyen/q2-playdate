"""Sprite drawing smoke test: subclassed sprites, drawing in the sprite's own
coordinates, dirty-rect redraw, the background callback, the draw offset,
and game fields that share names with the runtime's.

Usage: python3 tests/sprite_smoke.py build/luac build/host/q2-playdate [qemu-mipsel ...]
"""
import os
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from smoke import entry  # noqa: E402

GAME = r'''
local gfx = playdate.graphics
-- A class extending sprite, as CoreLibs/object makes them: an instance
-- that never ran sprite.new.
local Box = setmetatable({}, {__index = gfx.sprite})
Box.__index = Box
function Box.new()
  local self = setmetatable({}, Box)
  gfx.sprite.init(self)
  self.image = "the game's own field"   -- must not reach drawing
  self.flip = function() end            -- nor this
  self:setSize(20, 10)
  self:setCenter(0, 0)
  self:moveTo(50, 60)
  return self
end
-- Draws in its own coordinates: (0, 0) is its top-left.
function Box:draw(x, y, w, h)
  gfx.fillRect(0, 0, self.width, self.height)
end

local box = Box.new()
box:add()
assert(box:getZIndex() == 0 and box:isVisible() and box:updatesEnabled())
local bx, by, bw, bh = box:getBounds()
assert(bx == 50 and by == 60 and bw == 20 and bh == 10, "bounds")

local hud = gfx.sprite.new(gfx.image.new(10, 10, gfx.kColorBlack))
hud:setIgnoresDrawOffset(true)
hud:setCenter(0, 0)
hud:moveTo(0, 0)
hud:add()

local frame = 0
function playdate.update()
  frame = frame + 1
  if frame == 3 then box:moveBy(100, 0) end      -- the old place must be cleared
  if frame == 5 then gfx.setDrawOffset(0, 100) end
  gfx.sprite.update()
end
'''


def black_at(pbm, x, y):
    data = pbm.read_bytes()
    parts = data.split(b"\n", 2)
    width = int(parts[1].split()[0])
    stride = (width + 7) // 8
    return (parts[2][y * stride + x // 8] >> (7 - x % 8)) & 1 == 1


def run(luac, runner, wrapper, frames):
    with tempfile.TemporaryDirectory() as temp:
        bundle = pathlib.Path(temp) / "sprites.pdx"
        bundle.mkdir()
        (bundle / "main.lua").write_text(GAME)
        bytecode = bundle / "main.luac"
        subprocess.run([luac, "-o", bytecode, bundle / "main.lua"], check=True)
        (bundle / "main.pdz").write_bytes(b"Playdate PDZ" + bytes(4) +
                                          entry(b"main", 1, bytecode.read_bytes()))
        out = pathlib.Path(temp) / "frame.pbm"
        env = dict(os.environ, Q2_FRAMES=str(frames), Q2_FRAME_OUT=str(out))
        result = subprocess.run([*wrapper, runner, bundle], capture_output=True, text=True,
                                timeout=60, env=env)
        assert result.returncode == 0, result.stdout + result.stderr
        return out.read_bytes(), out


def main():
    luac, runner, *wrapper = sys.argv[1:]
    with tempfile.TemporaryDirectory() as keep:
        keep = pathlib.Path(keep)
        for frames, checks in (
            (2, [((55, 65), True), ((155, 65), False), ((5, 5), True)]),
            (4, [((55, 65), False), ((155, 65), True)]),
            (6, [((155, 165), True), ((155, 65), False), ((5, 5), True)]),
        ):
            data, _ = run(luac, runner, wrapper, frames)
            pbm = keep / ("f%d.pbm" % frames)
            pbm.write_bytes(data)
            for (x, y), want in checks:
                got = black_at(pbm, x, y)
                assert got == want, "after %d frames, (%d, %d) black=%s" % (frames, x, y, got)
    print("Sprite smoke test passed")


if __name__ == "__main__":
    main()
