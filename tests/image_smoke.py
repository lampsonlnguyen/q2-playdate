"""Lua API smoke test for graphics.image / imagetable / sprite / display.
Builds a bundle with PDI/PDT fixture files and PDZ image entries, then
runs the host runner on a Lua chunk that asserts the API behaviour.

Usage: python3 tests/image_smoke.py build/luac build/host/q2-playdate
"""
import pathlib
import struct
import subprocess
import sys
import tempfile
import zlib

from image_check import pdi_file, pdt_file, pdi_payload, pdt_payload, pad4


def entry(name, flags, data, offset=0):
    header = struct.pack("<I", (len(data) << 8) | flags) + name + b"\0"
    return header + bytes(-(offset + len(header)) % 4) + data


TEST_LUA = r"""
local gfx = playdate.graphics
local w, h = gfx.image.new("Assets/checker"):getSize()
assert(w == 4 and h == 4, "checker size")
local checker = gfx.image.new("Assets/checker")
assert(checker:getPixel(0, 0) == 1, "checker white")
assert(checker:getPixel(1, 0) == 0, "checker black")
assert(checker:getPixel(0, 1) == 0, "checker black row 2")
local alpha = gfx.image.new("Assets/alpha")
assert(alpha:getPixel(0, 0) == 2, "alpha transparent")
assert(alpha:getPixel(1, 0) == 1, "alpha white")
local blank = gfx.image.new(8, 8)
local bw, bh = blank:getSize()
assert(bw == 8 and bh == 8, "blank size")
assert(blank:getPixel(0, 0) == 2, "blank defaults to clear")
-- Particle effects may calculate bitmap dimensions using fractional sizes.
local fractional = gfx.image.new(12.75, 6.5)
local fw, fh = fractional:getSize()
assert(fw == 12 and fh == 6, "fractional bitmap dimensions")
assert(not pcall(gfx.image.new, 0/0, 8))
assert(not pcall(gfx.image.new, math.huge, 8))
assert(not pcall(gfx.image.new, -0.5, 8))
assert(not pcall(gfx.image.new, 8, 4097))
local target = gfx.image.new(4, 4, gfx.kColorClear)
gfx.pushContext(target)
gfx.setColor(gfx.kColorBlack)
gfx.fillRect(0, 0, 2, 4)
gfx.popContext()
assert(target:getPixel(0, 0) == 0, "pushContext fill black")
assert(target:getPixel(3, 0) == 2, "pushContext clear stays clear")
local img2 = gfx.image.new(4, 4, gfx.kColorClear)
gfx.pushContext(img2)
checker:draw(0, 0)
gfx.popContext()
assert(img2:getPixel(0, 0) == 1, "image draw into context")
assert(img2:getPixel(1, 0) == 0, "image draw black")
-- drawRotated: a single white pixel at (0,0) of a 3x3 image, rotated
-- 90 deg clockwise about the image center (1,1), lands at (2,0);
-- 180 deg lands it at (2,2).
local dot = gfx.image.new(3, 3, gfx.kColorClear)
gfx.pushContext(dot)
gfx.setColor(gfx.kColorWhite)
gfx.fillRect(0, 0, 1, 1)
gfx.popContext()
assert(dot:getPixel(0, 0) == 1, "dot white")
local rot90 = gfx.image.new(3, 3, gfx.kColorClear)
gfx.pushContext(rot90)
dot:drawRotated(1, 1, 90)
gfx.popContext()
assert(rot90:getPixel(2, 0) == 1, "drawRotated 90 moves corner")
assert(rot90:getPixel(0, 0) == 2, "drawRotated 90 leaves old corner")
assert(rot90:getPixel(0, 2) == 2, "drawRotated 90 no stray")
assert(rot90:getPixel(2, 2) == 2, "drawRotated 90 no stray 2")
local rot180 = gfx.image.new(3, 3, gfx.kColorClear)
gfx.pushContext(rot180)
dot:drawRotated(1, 1, 180)
gfx.popContext()
assert(rot180:getPixel(2, 2) == 1, "drawRotated 180 moves corner")
-- drawRotated with a fractional angle must not error (Frogger's logo).
local rotFrac = gfx.image.new(3, 3, gfx.kColorClear)
gfx.pushContext(rotFrac)
dot:drawRotated(1, 1, math.cos(0.5))
gfx.popContext()
-- rotatedImage: same geometry as drawRotated (90 deg moves the corner
-- pixel (0,0) to (2,0); 180 deg to (2,2)). XTRIS rotates title icons.
local rotimg = dot:rotatedImage(90)
local rw, rh = rotimg:getSize()
assert(rw == 3 and rh == 3, "rotatedImage size")
assert(rotimg:getPixel(2, 0) == 1, "rotatedImage 90 moves corner")
assert(rotimg:getPixel(0, 0) == 2, "rotatedImage 90 leaves old corner")
local rot180img = dot:rotatedImage(180)
assert(rot180img:getPixel(2, 2) == 1, "rotatedImage 180 moves corner")
-- setPattern: a checkerboard table fill paints both black and white.
local pat = gfx.image.new(8, 8, gfx.kColorClear)
gfx.pushContext(pat)
gfx.setPattern({0xaa, 0x55, 0xaa, 0x55, 0xaa, 0x55, 0xaa, 0x55})
gfx.fillRect(0, 0, 8, 8)
gfx.popContext()
assert(pat:getPixel(0, 0) == 1, "setPattern row 0 col 0 white")
assert(pat:getPixel(1, 0) == 0, "setPattern row 0 col 1 black")
assert(pat:getPixel(0, 1) == 0, "setPattern row 1 col 0 black")
assert(pat:getPixel(1, 1) == 1, "setPattern row 1 col 1 white")
assert(pat:getPixel(7, 7) == 1, "setPattern last pixel white")
-- setPattern with an alpha mask: masked-out pixels stay clear.
local patm = gfx.image.new(8, 8, gfx.kColorClear)
gfx.pushContext(patm)
gfx.setPattern({0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00})
gfx.fillRect(0, 0, 8, 8)
gfx.popContext()
assert(patm:getPixel(0, 0) == 2, "setPattern mask leaves clear")
-- getPattern returns the table form; setColor clears the pattern.
gfx.pushContext(pat)
gfx.setPattern({255, 0, 255, 0, 255, 0, 255, 0})
local got = gfx.getPattern()
assert(type(got) == "table" and got[1] == 255 and got[2] == 0, "getPattern")
gfx.setColor(gfx.kColorBlack)
gfx.fillRect(0, 0, 8, 8)
gfx.popContext()
assert(pat:getPixel(0, 0) == 0, "setColor clears pattern")
assert(pat:getPixel(1, 0) == 0, "setColor clears pattern 2")
assert(gfx.getPattern() == nil, "getPattern nil after setColor")
-- setDitherPattern: 0.5 Bayer 8x8 draws exactly half the pixels black.
local dith = gfx.image.new(8, 8, gfx.kColorWhite)
gfx.pushContext(dith)
gfx.setColor(gfx.kColorBlack)
gfx.setDitherPattern(0.5, gfx.image.kDitherTypeBayer8x8)
gfx.fillRect(0, 0, 8, 8)
gfx.popContext()
local black = 0
for y = 0, 7 do for x = 0, 7 do if dith:getPixel(x, y) == 0 then black = black + 1 end end end
assert(black == 32, "setDitherPattern 0.5 Bayer8x8 draws 32 of 64")
-- setDitherPattern 0 draws nothing, 1 draws everything (black pattern).
local d0 = gfx.image.new(8, 8, gfx.kColorWhite)
gfx.pushContext(d0)
gfx.setColor(gfx.kColorBlack)
gfx.setDitherPattern(0, gfx.image.kDitherTypeBayer8x8)
gfx.fillRect(0, 0, 8, 8)
gfx.popContext()
assert(d0:getPixel(0, 0) == 1 and d0:getPixel(7, 7) == 1, "setDitherPattern 0 transparent")
local d1 = gfx.image.new(8, 8, gfx.kColorWhite)
gfx.pushContext(d1)
gfx.setColor(gfx.kColorBlack)
gfx.setDitherPattern(1, gfx.image.kDitherTypeBayer8x8)
gfx.fillRect(0, 0, 8, 8)
gfx.popContext()
assert(d1:getPixel(0, 0) == 0 and d1:getPixel(7, 7) == 0, "setDitherPattern 1 opaque")
-- setDitherPattern with a white current colour inverts alpha (SDK bug):
-- 0 is opaque, 1 is transparent.
local dw = gfx.image.new(8, 8, gfx.kColorBlack)
gfx.pushContext(dw)
gfx.setColor(gfx.kColorWhite)
gfx.setDitherPattern(0, gfx.image.kDitherTypeBayer8x8)
gfx.fillRect(0, 0, 8, 8)
gfx.popContext()
assert(dw:getPixel(0, 0) == 1 and dw:getPixel(7, 7) == 1, "setDitherPattern white 0 opaque")
local dw1 = gfx.image.new(8, 8, gfx.kColorBlack)
gfx.pushContext(dw1)
gfx.setColor(gfx.kColorWhite)
gfx.setDitherPattern(1, gfx.image.kDitherTypeBayer8x8)
gfx.fillRect(0, 0, 8, 8)
gfx.popContext()
assert(dw1:getPixel(0, 0) == 0 and dw1:getPixel(7, 7) == 0, "setDitherPattern white 1 transparent")
-- setDitherPattern with no type defaults to Bayer 8x8 (same 32/64 at 0.5).
local dd = gfx.image.new(8, 8, gfx.kColorWhite)
gfx.pushContext(dd)
gfx.setColor(gfx.kColorBlack)
gfx.setDitherPattern(0.5)
gfx.fillRect(0, 0, 8, 8)
gfx.popContext()
local black2 = 0
for y = 0, 7 do for x = 0, 7 do if dd:getPixel(x, y) == 0 then black2 = black2 + 1 end end end
assert(black2 == 32, "setDitherPattern default type draws 32 of 64")
-- Image masks (XTRIS achievement toasts use addMask/hasMask/setMaskImage).
local masked = gfx.image.new(4, 4, gfx.kColorWhite)
assert(masked:hasMask() == false, "hasMask false on blank")
masked:addMask(true)
assert(masked:hasMask() == true, "hasMask true after addMask")
assert(masked:getPixel(0, 0) == 1, "addMask true keeps opaque")
masked:addMask(false)
assert(masked:getPixel(0, 0) == 1, "addMask no-op when a mask exists")
masked:clearMask(false)
assert(masked:getPixel(0, 0) == 2, "clearMask false makes transparent")
masked:clearMask(true)
assert(masked:getPixel(0, 0) == 1, "clearMask true makes opaque")
masked:removeMask()
assert(masked:hasMask() == false, "hasMask false after removeMask")
local msrc = gfx.image.new(4, 4, gfx.kColorClear)
gfx.pushContext(msrc)
gfx.setColor(gfx.kColorWhite)
gfx.fillRect(0, 0, 2, 4)
gfx.popContext()
assert(msrc:getPixel(0, 0) == 1 and msrc:getPixel(2, 0) == 2, "mask source pixels")
local mtarget = gfx.image.new(4, 4, gfx.kColorWhite)
mtarget:setMaskImage(msrc)
assert(mtarget:getPixel(0, 0) == 1, "setMaskImage opaque where mask white")
assert(mtarget:getPixel(2, 0) == 2, "setMaskImage transparent where mask clear")
assert(mtarget:hasMask() == true, "setMaskImage creates a mask")
assert(mtarget:getMaskImage() ~= nil, "getMaskImage non-nil")
assert(gfx.image.new(4, 4, gfx.kColorWhite):getMaskImage() == nil, "getMaskImage nil without mask")
-- Round rects and line caps (XTRIS uses fillRoundRect/drawRoundRect
-- heavily and setLineCapStyle at startup).
local rr = gfx.image.new(10, 10, gfx.kColorWhite)
gfx.pushContext(rr)
gfx.setColor(gfx.kColorBlack)
gfx.fillRoundRect(0, 0, 10, 10, 3)
gfx.popContext()
assert(rr:getPixel(0, 0) == 1, "fillRoundRect corner stays white")
assert(rr:getPixel(5, 0) == 0, "fillRoundRect top edge black")
assert(rr:getPixel(5, 5) == 0, "fillRoundRect center black")
assert(rr:getPixel(9, 9) == 1, "fillRoundRect far corner stays white")
local dr = gfx.image.new(10, 10, gfx.kColorWhite)
gfx.pushContext(dr)
gfx.setColor(gfx.kColorBlack)
gfx.drawRoundRect(0, 0, 10, 10, 3)
gfx.popContext()
assert(dr:getPixel(5, 0) == 0, "drawRoundRect top edge black")
assert(dr:getPixel(5, 5) == 1, "drawRoundRect center stays white")
assert(dr:getPixel(0, 0) == 1, "drawRoundRect corner stays white")
gfx.setLineCapStyle(gfx.kLineCapStyleRound)
assert(gfx.getLineCapStyle() == 2, "getLineCapStyle round")
gfx.setLineCapStyle(gfx.kLineCapStyleButt)
assert(gfx.getLineCapStyle() == 0, "getLineCapStyle butt")
-- The debug library is open (CoreLibs/utilities/where needs debug.getinfo).
local info = debug.getinfo(1, "S")
assert(type(info) == "table" and info.source ~= nil, "debug.getinfo")
local table = gfx.imagetable.new("Assets/trimmed")
assert(table:getLength() == 2, "imagetable length")
assert(#table == 2, "imagetable len operator")
local cw, ch = table:getImage(1):getSize()
assert(cw == 10 and ch == 10, "imagetable logical size")
table:drawImage(1, 0, 0)
table:drawImage(2, 20, 0, gfx.image.kImageFlippedX)
local okDraw, errDraw = pcall(function() table:drawImage(3, 0, 0) end)
assert(not okDraw, "imagetable drawImage out of range errors")
assert(table:getImage(1):getPixel(0, 0) == 2, "trimmed cell transparent edge")
assert(table:getImage(1):getPixel(1, 0) == 1, "trimmed cell white")
local map = gfx.tilemap.new()
map:setTiles({1, 0, 2, 0}, 2)
map:setImageTable(table)
local mw, mh = map:getSize()
assert(mw == 2 and mh == 2, "tilemap size")
local rects = map:getCollisionRects({0})
assert(#rects == 2, "collision rects")
assert(rects[1].x == 0 and rects[1].y == 0 and rects[1].width == 1, "rect 1")
local r = playdate.geometry.rect.new(1, 2, 3, 4)
assert(r.x == 1 and r.y == 2 and r.width == 3 and r.w == 3 and r.height == 4, "rect fields")
local r2 = r:offsetBy(1, 1)
assert(r2.x == 2 and r2.y == 3, "rect offsetBy")
assert(r:intersects(playdate.geometry.rect.new(2, 3, 5, 5)), "rect intersects")
assert(not r:intersects(playdate.geometry.rect.new(100, 100, 5, 5)), "rect disjoint")
assert(r:containsPoint(2, 3), "rect containsPoint")
assert(r:containsRect(playdate.geometry.rect.new(2, 3, 1, 1)), "rect containsRect")
local u = r:union(playdate.geometry.rect.new(0, 0, 1, 1))
assert(u.x == 0 and u.width == 4, "rect union")
assert(r:copy().x == 1, "rect copy")
assert(not r:isEmpty(), "rect isEmpty false")
assert(playdate.geometry.rect.new(0, 0, 0, 5):isEmpty(), "rect isEmpty true")
assert(r:isEqual(r:copy()), "rect isEqual")
assert(r:unpack() == 1, "rect unpack")
local p = playdate.geometry.point.new(1, 2)
assert(p.x == 1 and p.y == 2, "point fields")
assert(p:unpack() == 1, "point unpack")
local p2 = p:offsetBy(1, 1)
assert(p2.x == 2 and p2.y == 3, "point offsetBy")
p.x = 5
assert(p.x == 5, "point field set")
local ix, iy, iw, ih = playdate.geometry.rect.fast_intersection(0, 0, 10, 10, 5, 5, 10, 10)
assert(ix == 5 and iy == 5 and iw == 5 and ih == 5, "rect fast_intersection")
local ux, uy, uw, uh = playdate.geometry.rect.fast_union(0, 0, 10, 10, 5, 5, 10, 10)
local pa = playdate.geometry.point.new(1, 2)
local pb = playdate.geometry.point.new(10, 20)
local ps = pa + pb
assert(ps.x == 11 and ps.y == 22, "point add")
local pd = pb - pa
assert(pd.x == 9 and pd.y == 18, "point sub")
local pm = pd * 2
assert(pm.x == 18 and pm.y == 36, "point mul")
local pm2 = 2 * pd
assert(pm2.x == 18 and pm2.y == 36, "point mul reversed")
local pq = pm / 2
assert(pq.x == 9 and pq.y == 18, "point div")
local pn = -pa
assert(pn.x == -1 and pn.y == -2, "point unm")
assert(pa == playdate.geometry.point.new(1, 2), "point eq")
-- CoreLibs/animator.lua interpolates points as start + (end - start) * t
local interp = pa + (pb - pa) * 0.5
assert(interp.x == 5.5 and interp.y == 11, "point animator interpolation")
assert(ux == 0 and uy == 0 and uw == 15 and uh == 15, "rect fast_union")
local sprite = gfx.sprite.new()
sprite:setImage(checker)
sprite:moveTo(10, 10)
sprite:setCollideRect(0, 0, sprite:getSize())  -- queries see collide rects only, as in the SDK
sprite:add()
local wall = gfx.sprite.new()
wall:setBounds(0, 0, 10, 10)
wall:setCollideRect(0, 0, 10, 10)
wall:add()
local wall2 = gfx.sprite.new()
wall2:setBounds(20, 20, 10, 10)
wall2:setCollideRect(playdate.geometry.rect.new(1, 1, 8, 8))
wall2:add()
local crx, cry, crw, crh = wall2:getCollideRect():unpack()  -- the SDK returns a rect
assert(crx == 1 and cry == 1 and crw == 8 and crh == 8, "setCollideRect rect form")
local found = gfx.sprite.querySpritesInRect(5, 5, 10, 10)
assert(#found == 2, "querySpritesInRect")
local foundRect = gfx.sprite.querySpritesInRect(playdate.geometry.rect.new(5, 5, 10, 10))
sprite:addDirtyRect(1, 2, 3, 4)
gfx.sprite.addDirtyRect(1, 2, 3, 4)
assert(#foundRect == 2, "querySpritesInRect rect form")
gfx.sprite.update()
playdate.display.setScale(2)
assert(playdate.display.getWidth() == 200 and playdate.display.getHeight() == 120, "scale 2")
playdate.display.setScale(1)
local font = gfx.font.new("Assets/pico")
assert(font:getHeight() == 16, "font height")
font:setTracking(2)
assert(font:getTracking() == 2, "font setTracking/getTracking")
assert(font:getTextWidth("hi") == 20, "font getTextWidth estimate")
local tw, th = font:getTextSize("hi")
assert(tw == 20 and th == 16, "font getTextSize estimate")
local gw, gh = gfx.getTextSize("hi")
assert(gw >= 8 and gw <= 24 and gh == 17, "getTextSize with the system font")
local zero = gfx.image.new(0, 16)
local zw, zh = zero:getSize()
assert(zw == 1 and zh == 16, "image.new 0 width clamps to 1")
gfx.setFont(font)
assert(gfx.getFont() == font, "setFont/getFont")
assert(gfx.drawText("hi", 0, 0) == 20, "drawText returns advance")
local menu = playdate.getSystemMenu()
menu:addMenuItem("Test", function() end)
menu:addCheckmarkMenuItem("Check", true, function() end)
local player = playdate.sound.fileplayer.new("Sounds/music/40")
player:setStopOnUnderrun(false)
player:play(0)
assert(player:isPlaying() == false, "fileplayer silent")
player:stop()
local fx = playdate.sound.sampleplayer.new(playdate.sound.sample.new("Sounds/sfx"))
fx:setVolume(0.125)
fx:play()
assert(playdate.getSecondsSinceEpoch() > 0, "epoch")
local t = playdate.getTime()
assert(t.year and t.month and t.day and t.hour ~= nil, "getTime")
assert(t.millisecond ~= nil and t.millisecond >= 0 and t.millisecond < 1000, "getTime millisecond")
assert(playdate.epochFromTime(t) > 0, "epochFromTime")
local pdzImage = import("Assets/pdz-image")
assert(getmetatable(pdzImage) == gfx.image, "imported image metatable")
local iw, ih = pdzImage:getSize()
assert(iw == 4 and ih == 4, "imported image size")
local pdzTable = import("Assets/pdz-table")
assert(getmetatable(pdzTable) == gfx.imagetable, "imported imagetable metatable")
assert(pdzTable:getLength() == 2, "imported imagetable length")
local namedFont = assert(gfx.font.new("Assets/pdz-font"))
assert(namedFont:getHeight() == 24)
assert(gfx.font.new("Assets/pdz-font.pft"):getHeight() == 24)
assert(gfx.font.new("Assets/filefont"):getHeight() == 24, "compressed .pft file")
playdate.setAutoLockDisabled(true)
assert(gfx.font.new("Assets/pdz-image") == nil)
local embeddedFont = assert(import("Assets/pdz-font"))
assert(embeddedFont:getHeight() == 24)
assert(import("Assets/pdz-font") == embeddedFont)
embeddedFont:setLeading(3)
assert(embeddedFont:getLeading() == 3)
assert(embeddedFont:getTextWidth('ABC') == 18)
local fw,fh = embeddedFont:getTextSize('A\nB')
assert(fw == 6 and fh == 51)
local click = assert(import("Assets/pdz-click"))
assert(click:getSampleRate() == 22050)
assert(math.abs(click:getLength() - 4/22050) < 0.00001)
assert(import("Assets/pdz-click") == click)
local compressedClick = assert(import("Assets/pdz-click-compressed"))
assert(compressedClick:getSampleRate() == 44100)
assert(math.abs(compressedClick:getLength() - 2/44100) < 0.00001)
assert(import("Assets/pdz-click-compressed") == compressedClick)
local player = playdate.sound.sampleplayer.new(click)
assert(player:getSample() == click)
player:play()
function playdate.update() end
"""


def main():
    _, luac, runner, *wrapper = sys.argv
    with tempfile.TemporaryDirectory() as temp:
        bundle = pathlib.Path(temp) / "image.pdx"
        assets = bundle / "Assets"
        assets.mkdir(parents=True)
        (assets / "checker.pdi").write_bytes(
            pdi_file(4, 4, [0xa0, 0x50, 0xa0, 0x50]))
        (assets / "alpha.pdi").write_bytes(
            pdi_file(4, 4, [0x70, 0xf0, 0xf0, 0xf0], mask=[0x70, 0xf0, 0xf0, 0xf0]))
        cell0 = pad4(pdi_payload(9, 10, [0xff, 0xff] * 10, xoff=1, yoff=0))
        cell1 = pad4(pdi_payload(10, 8, [0x00, 0x00] * 8, xoff=0, yoff=1))
        (assets / "trimmed.pdt").write_bytes(pdt_file(10, 10, [cell0, cell1]))
        (assets / "pico.fnt").write_bytes(b"")
        # A compressed .pft laid out as pdc writes it: the zlib stream at 32.
        pft = bytes([12, 24, 0, 0]) + bytes(64)
        (assets / "filefont.pft").write_bytes(
            b"Playdate FNT" + struct.pack("<II", 0x80000000, len(pft)) + bytes(12) + zlib.compress(pft))
        source = bundle / "main.lua"
        bytecode = bundle / "main.luac"
        source.write_text(TEST_LUA)
        subprocess.run([luac, "-o", bytecode, source], check=True)
        chunk = bytecode.read_bytes()
        header = b"Playdate PDZ" + bytes(4)
        image_payload = pdi_payload(4, 4, [0xf0] * 4)
        table_payload = pdt_payload([pad4(pdi_payload(4, 4, [0xf0] * 4)),
                                     pad4(pdi_payload(4, 4, [0x00] * 4))])
        # Entries are 4-byte aligned relative to the file, so each one is
        # built at its real offset (compressed sizes vary between zlib builds).
        prefix = header
        prefix += entry(b"Assets/pdz-image", 130,
                        struct.pack("<I", len(image_payload)) +
                        zlib.compress(image_payload), len(prefix))
        prefix += entry(b"Assets/pdz-table", 131,
                        struct.pack("<I", len(table_payload)) +
                        zlib.compress(table_payload), len(prefix))
        font_payload = bytes([12, 24, 0, 0]) + bytes(64)
        font_entry = entry(b"Assets/pdz-font", 135,
                           struct.pack("<I", len(font_payload)) + zlib.compress(font_payload), len(prefix))
        prefix += font_entry
        audio = struct.pack("<I", 22050) + bytes([128, 129, 130, 131])
        prefix += entry(b"Assets/pdz-click", 5, audio, len(prefix))
        pcm = bytes(8)  # two stereo 16-bit frames
        audio = struct.pack("<II", 44100 | (3 << 24), len(pcm)) + zlib.compress(pcm)
        prefix += entry(b"Assets/pdz-click-compressed", 133, audio, len(prefix))
        pdz = prefix + entry(b"main", 1, chunk, len(prefix))
        (bundle / "main.pdz").write_bytes(pdz)
        result = subprocess.run([*wrapper, runner, bundle], capture_output=True, text=True, timeout=10)
        assert result.returncode == 0, result
        assert "Executed main Lua chunk" in result.stdout, result
        print("Image Lua API smoke test passed")


if __name__ == "__main__":
    main()
