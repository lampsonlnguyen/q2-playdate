"""Sprite collision smoke test: moveWithCollisions with the slide, freeze,
overlap and bounce responses, collision info, and group masks.

Usage: python3 tests/collision_smoke.py build/luac build/host/q2-playdate [qemu-mipsel]
"""
import os
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from smoke import entry  # noqa: E402

MAIN = r'''
local gfx = playdate.graphics
local S = gfx.sprite
local function box(x, y, w, h)
  local s = S.new()
  s:setSize(w, h)
  s:setCollideRect(0, 0, w, h)
  s:moveTo(x, y)
  s:add()
  return s
end
local wall = box(50, 50, 20, 20)          -- covers 40..60
local function near(a, b) return math.abs(a - b) < 1e-6 end
local function try(response, gx, gy)
  local m = box(20, 50, 10, 10)           -- covers 15..25, 45..55
  m.collisionResponse = response
  local x, y, cols, n = m:moveWithCollisions(gx, gy)
  m:remove()
  return x, y, cols, n, m
end

local x, y, cols, n = try(S.kCollisionTypeSlide, 40, 60)
assert(near(x, 35) and near(y, 60) and n == 1, "slide " .. x .. "," .. y)
local c = cols[1]
assert(c.other == wall and c.type == S.kCollisionTypeSlide and c.normal.x == -1 and c.normal.y == 0, "slide info")
assert(near(c.touch.x, 35) and near(c.touch.y, 57.5) and near(c.slide.x, 35) and near(c.slide.y, 60), "touch/slide")
assert(near(c.ti, 0.75) and c.overlaps == false and c.otherRect.x == 40, "ti/rects")

x, y, cols, n = try("freeze", 40, 60)
assert(near(x, 35) and near(y, 57.5) and n == 1, "freeze")

x, y, cols, n = try(function(self, other) return S.kCollisionTypeOverlap end, 40, 60)
assert(near(x, 40) and near(y, 60) and n == 1 and cols[1].type == S.kCollisionTypeOverlap, "overlap")

x, y, cols, n = try(S.kCollisionTypeBounce, 40, 60)
assert(near(x, 30) and near(y, 60) and n == 1 and near(cols[1].bounce.x, 30), "bounce " .. x .. "," .. y)

x, y, cols, n = try(S.kCollisionTypeSlide, 18, 70)  -- moving away: no contact
assert(near(x, 18) and near(y, 70) and n == 0, "miss")

local m = box(20, 50, 10, 10)
m:setCollidesWithGroups({2})
wall:setGroups({1})
x, y, cols, n = m:moveWithCollisions(40, 60)
assert(near(x, 40) and n == 0, "groups")
m:moveTo(45, 50)
assert(#m:overlappingSprites() == 0, "groups for overlaps")
m:setCollidesWithGroups({1})
assert(#m:overlappingSprites() == 1 and #S.allOverlappingSprites() == 1, "overlapping sprites")

local _, _, _, checked = m:checkCollisions(m.x, m.y)
assert(checked == 1 and m.x == 45, "checkCollisions doesn't move")
print("collisions ok")
function playdate.update() end
'''


def main():
    luac, runner, *prefix = sys.argv[1:]
    with tempfile.TemporaryDirectory() as tmp:
        work = pathlib.Path(tmp)
        bundle = work / "Collide.pdx"
        bundle.mkdir()
        (work / "main.lua").write_text(MAIN)
        subprocess.run([luac, "-o", str(work / "main.luac"), str(work / "main.lua")], check=True)
        chunk = (work / "main.luac").read_bytes()
        (bundle / "main.pdz").write_bytes(b"Playdate PDZ" + bytes(4) + entry(b"main", 1, chunk))
        env = dict(os.environ, Q2_CARD_ROOT=str(work / "card"))
        result = subprocess.run([*prefix, runner, str(bundle)], env=env, capture_output=True,
                                text=True, timeout=60)
        assert result.returncode == 0 and "collisions ok" in result.stdout, result
    print("Sprite collision smoke test passed")


if __name__ == "__main__":
    main()
