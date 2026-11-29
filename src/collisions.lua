-- Sprite collisions for Lua games: playdate.graphics.sprite's
-- moveWithCollisions and checkCollisions, with the slide, freeze, overlap
-- and bounce responses.
--
-- A swept axis-aligned box test: the moving collide rect against each
-- other one's, through their Minkowski difference, with the earliest
-- contact resolved first (the approach the bump.lua library popularised;
-- this is a fresh implementation for q2-playdate, no Panic code is used).
--
-- Run by runtime.c after the sprite library, with the playdate table.
local pd = ...
local spritelib = pd.graphics.sprite
local geometry = pd.geometry

local SLIDE, FREEZE, OVERLAP, BOUNCE = 0, 1, 2, 3
spritelib.kCollisionTypeSlide = SLIDE
spritelib.kCollisionTypeFreeze = FREEZE
spritelib.kCollisionTypeOverlap = OVERLAP
spritelib.kCollisionTypeBounce = BOUNCE
local byName = {slide = SLIDE, freeze = FREEZE, overlap = OVERLAP, bounce = BOUNCE}

local DELTA = 1e-10
local abs, huge, min = math.abs, math.huge, math.min

local function sign(v) return v > 0 and 1 or (v < 0 and -1 or 0) end

local function point(x, y)
  if geometry and geometry.point then return geometry.point.new(x, y) end
  return {x = x, y = y}
end

local function vector(x, y)
  if geometry and geometry.vector2D then return geometry.vector2D.new(x, y) end
  return {x = x, y = y, dx = x, dy = y}
end

local function rect(x, y, w, h)
  if geometry and geometry.rect then return geometry.rect.new(x, y, w, h) end
  return {x = x, y = y, width = w, height = h}
end

-- The sprite's collide rect in screen coordinates, or nil without one.
local function collideRect(sprite)
  local r = sprite.collideRect
  if r == nil or r.width <= 0 or r.height <= 0 then return nil end
  local bx, by = sprite:getBounds()
  return bx + r.x, by + r.y, r.width, r.height
end

local function inList(list, group)
  for _, g in ipairs(list) do if g == group then return true end end
  return false
end

-- Group masks: a sprite collides with another when one of its
-- collidesWith groups is one of the other's groups (no lists: everything).
local function groupsAllow(a, b)
  if a.collidesWith == nil or b.groups == nil then return true end
  for _, g in ipairs(a.collidesWith) do if inList(b.groups, g) then return true end end
  return false
end

local function responseOf(sprite, other)
  local response = sprite.collisionResponse
  if type(response) == "function" then response = response(sprite, other) end
  if response == nil then return FREEZE end
  if type(response) == "string" then return byName[response] or FREEZE end
  return response
end

-- Clip the segment (x1, y1)-(x2, y2) against the box: entry and exit
-- times along it and the box sides crossed (Liang-Barsky).
local function clip(x, y, w, h, x1, y1, x2, y2, t1, t2)
  local dx, dy = x2 - x1, y2 - y1
  local nx1, ny1, nx2, ny2 = 0, 0, 0, 0
  for side = 1, 4 do
    local nx, ny, p, q
    if side == 1 then nx, ny, p, q = -1, 0, -dx, x1 - x
    elseif side == 2 then nx, ny, p, q = 1, 0, dx, x + w - x1
    elseif side == 3 then nx, ny, p, q = 0, -1, -dy, y1 - y
    else nx, ny, p, q = 0, 1, dy, y + h - y1 end
    if p == 0 then
      if q <= 0 then return nil end
    else
      local r = q / p
      if p < 0 then
        if r > t2 then return nil end
        if r > t1 then t1, nx1, ny1 = r, nx, ny end
      else
        if r < t1 then return nil end
        if r < t2 then t2, nx2, ny2 = r, nx, ny end
      end
    end
  end
  return t1, t2, nx1, ny1, nx2, ny2
end

local function nearest(v, a, b) if abs(a - v) < abs(b - v) then return a end return b end

-- Moving box 1 toward (gx, gy) against box 2. Returns the contact or nil.
local function sweep(x1, y1, w1, h1, x2, y2, w2, h2, gx, gy)
  local dx, dy = gx - x1, gy - y1
  -- The difference box: box 1 touches box 2 when the origin is inside it.
  local x, y, w, h = x2 - x1 - w1, y2 - y1 - h1, w1 + w2, h1 + h2
  local overlaps, ti, nx, ny
  if x < -DELTA and y < -DELTA and x + w > DELTA and y + h > DELTA then
    -- Already overlapping: order by (negative) overlap area.
    local px, py = nearest(0, x, x + w), nearest(0, y, y + h)
    ti = -min(w1, abs(px)) * min(h1, abs(py))
    overlaps = true
  else
    local t1, t2, n1x, n1y = clip(x, y, w, h, 0, 0, dx, dy, -huge, huge)
    if t1 and t1 < 1 and abs(t1 - t2) >= DELTA and (0 < t1 + DELTA or (t1 == 0 and t2 > 0)) then
      ti, nx, ny = t1, n1x, n1y
      overlaps = false
    end
  end
  if ti == nil then return nil end
  local tx, ty
  if overlaps then
    if dx == 0 and dy == 0 then
      -- Not moving: push out along the shorter way.
      local px, py = nearest(0, x, x + w), nearest(0, y, y + h)
      if abs(px) < abs(py) then py = 0 else px = 0 end
      nx, ny = sign(px), sign(py)
      tx, ty = x1 + px, y1 + py
    else
      local t1, _, n1x, n1y = clip(x, y, w, h, 0, 0, dx, dy, -huge, 1)
      if not t1 then return nil end
      nx, ny = n1x, n1y
      tx, ty = x1 + dx * t1, y1 + dy * t1
    end
  else
    tx, ty = x1 + dx * ti, y1 + dy * ti
  end
  return {overlaps = overlaps, ti = ti, dx = dx, dy = dy, nx = nx, ny = ny, tx = tx, ty = ty}
end

local function centreDistance(ax, ay, aw, ah, bx, by, bw, bh)
  local dx = ax - bx + (aw - bw) / 2
  local dy = ay - by + (ah - bh) / 2
  return dx * dx + dy * dy
end

-- Every contact moving the box (x, y, w, h) to (gx, gy) would make,
-- earliest first. `skip` holds the sprites already resolved.
local function project(sprite, x, y, w, h, gx, gy, skip)
  local found = {}
  for _, other in ipairs(spritelib.getAllSprites()) do
    if other ~= sprite and not skip[other] and other.collisionsEnabled ~= false
      and groupsAllow(sprite, other) then
      local ox, oy, ow, oh = collideRect(other)
      if ox then
        local c = sweep(x, y, w, h, ox, oy, ow, oh, gx, gy)
        if c then
          c.other, c.type = other, responseOf(sprite, other)
          c.ox, c.oy, c.ow, c.oh = ox, oy, ow, oh
          c.distance = centreDistance(x, y, w, h, ox, oy, ow, oh)
          found[#found + 1] = c
        end
      end
    end
  end
  table.sort(found, function(a, b)
    if a.ti == b.ti then return a.distance < b.distance end
    return a.ti < b.ti
  end)
  return found
end

-- Resolve a move of the sprite's collide rect to (gx, gy): the rect's
-- final position and the collision list, in the SDK's collision format.
local function resolve(sprite, gx, gy)
  local x, y, w, h = collideRect(sprite)
  if x == nil or sprite.collisionsEnabled == false then return gx, gy, {} end
  local offsetX, offsetY = sprite.x - x, sprite.y - y
  local skip, collisions = {}, {}
  local contacts = project(sprite, x, y, w, h, gx, gy, skip)
  while #contacts > 0 do
    local c = contacts[1]
    skip[c.other] = true
    local info = {
      sprite = sprite, other = c.other, type = c.type, overlaps = c.overlaps, ti = c.ti,
      move = vector(c.dx, c.dy), normal = vector(c.nx, c.ny),
      touch = point(c.tx + offsetX, c.ty + offsetY),
      spriteRect = rect(x, y, w, h), otherRect = rect(c.ox, c.oy, c.ow, c.oh),
    }
    collisions[#collisions + 1] = info
    if c.type == OVERLAP then
      contacts = project(sprite, x, y, w, h, gx, gy, skip)
    elseif c.type == SLIDE then
      if c.dx ~= 0 or c.dy ~= 0 then
        if c.nx ~= 0 then gx = c.tx else gy = c.ty end
      end
      info.slide = point(gx + offsetX, gy + offsetY)
      contacts = project(sprite, c.tx, c.ty, w, h, gx, gy, skip)
    elseif c.type == BOUNCE then
      local bx, by = c.tx, c.ty
      if c.dx ~= 0 or c.dy ~= 0 then
        local rx, ry = gx - c.tx, gy - c.ty
        if c.nx == 0 then ry = -ry else rx = -rx end
        bx, by = c.tx + rx, c.ty + ry
      end
      info.bounce = point(bx + offsetX, by + offsetY)
      gx, gy = bx, by
      contacts = project(sprite, c.tx, c.ty, w, h, gx, gy, skip)
    else
      gx, gy = c.tx, c.ty
      contacts = {}
    end
  end
  return gx + offsetX, gy + offsetY, collisions
end

local function goal(sprite, x, y)
  if type(x) ~= "number" then x, y = x.x, x.y end   -- a point
  local cx, cy = collideRect(sprite)
  if cx == nil then return nil end
  return x - (sprite.x - cx), y - (sprite.y - cy)
end

function spritelib:checkCollisions(x, y)
  if type(x) ~= "number" then x, y = x.x, x.y end
  local gx, gy = goal(self, x, y)
  if gx == nil then return x, y, {}, 0 end
  local ax, ay, collisions = resolve(self, gx, gy)
  return ax, ay, collisions, #collisions
end

function spritelib:moveWithCollisions(x, y)
  local ax, ay, collisions, count = self:checkCollisions(x, y)
  self:moveTo(ax, ay)
  return ax, ay, collisions, count
end

-- Sprites whose collide rects overlap this one's now.
function spritelib:overlappingSprites()
  local found = {}
  local x, y, w, h = collideRect(self)
  if x == nil then return found end
  for _, other in ipairs(spritelib.getAllSprites()) do
    if other ~= self and groupsAllow(self, other) then
      local ox, oy, ow, oh = collideRect(other)
      if ox and x < ox + ow and ox < x + w and y < oy + oh and oy < y + h then
        found[#found + 1] = other
      end
    end
  end
  return found
end

function spritelib.allOverlappingSprites()
  local pairsFound, seen = {}, {}
  for _, a in ipairs(spritelib.getAllSprites()) do
    seen[a] = true
    for _, b in ipairs(a:overlappingSprites()) do
      if not seen[b] then pairsFound[#pairsFound + 1] = {a, b} end
    end
  end
  return pairsFound
end
