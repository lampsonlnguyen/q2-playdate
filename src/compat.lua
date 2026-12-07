-- The parts of the Playdate Lua API that games call on the runtime itself
-- and that are simplest in Lua: input callbacks and input handlers, the
-- crank, system functions, the runtime's table helpers, and silent stand-ins
-- for hardware the Q2 lacks. A fresh implementation for q2-playdate from the
-- SDK documentation (Inside Playdate); no Panic code is used.
--
-- Run by runtime.c after the sprite library and collisions, with the
-- playdate table and a table of C helpers.
local pd, native = ...
local gfx = pd.graphics

---------------------------------------------------------------------------
-- Input: button and crank callbacks, input handlers.
---------------------------------------------------------------------------

local A, B, UP, DOWN, LEFT, RIGHT = 32, 16, 4, 8, 1, 2
local buttonNames = {
  [A] = "AButton", [B] = "BButton", [UP] = "upButton", [DOWN] = "downButton",
  [LEFT] = "leftButton", [RIGHT] = "rightButton",
}
local order = {LEFT, RIGHT, UP, DOWN, B, A}

-- The stack of handler tables; the playdate table is always beneath it.
local handlers = {}

pd.inputHandlers = {}
function pd.inputHandlers.push(handler, masksPreviousHandlers)
  handlers[#handlers + 1] = {table = handler, masks = masksPreviousHandlers and true or false}
end
function pd.inputHandlers.pop()
  handlers[#handlers] = nil
end

-- The function for an event: the newest handler that has it, unless a
-- handler above masks the ones below; then the playdate table.
local function handlerFor(name)
  for i = #handlers, 1, -1 do
    local entry = handlers[i]
    local fn = type(entry.table) == "table" and rawget(entry.table, name) or nil
    if fn == nil and type(entry.table) == "table" then fn = entry.table[name] end
    if type(fn) == "function" then return fn end
    if entry.masks then return nil end
  end
  local fn = pd[name]
  if type(fn) == "function" then return fn end
  return nil
end

local current = 0
local heldSince = {}
local heldFired = {}
local crankAngle = 0
local crankDocked = false
local lastChange, lastAccelerated = 0, 0

function pd.getButtonState()
  return current, native.pressed(), native.released()
end

function pd.getCrankPosition() return crankAngle end
function pd.isCrankDocked() return crankDocked end
function pd.setCrankSoundsDisabled() end

local function accelerate(change)
  local speed = math.abs(change)
  local factor = 1
  if speed > 2 then factor = math.min(4, 1 + (speed - 2) / 8) end
  return change * factor
end

-- getCrankChange: the change since the last call, or since cranked().
function pd.getCrankChange()
  local change = native.takeCrank()
  return change, accelerate(change)
end

-- Called by the runner before each playdate.update with the buttons now
-- down, those pressed and released since the last frame, and the crank's
-- turn in degrees since the last frame (not consumed).
local inputFrames = 0
function pd._q2input(down, pressed, released, crank)
  inputFrames = inputFrames + 1
  if native.env("Q2_DEBUG_SPRITES") then
    if pd._q2frameDebug then
      print("  black at the next frame " .. native.screenBlack())
      pd._q2frameDebug = nil
    end
    if inputFrames == 299 then
      local calls = {}
      for k, v in pairs(pd._q2calls or {}) do calls[#calls + 1] = k .. "=" .. v end
      table.sort(calls)
      local screen, depth, ox, oy = native.target()
      print(string.format("frame 299: black %d, screen %s, stack %d, offset %d,%d, inverted %s, calls %s",
        native.screenBlack(), tostring(screen), depth, ox, oy,
        tostring(pd.display.getInverted and pd.display.getInverted()), table.concat(calls, " ")))
    end
  end
  current = down
  if pd.sound._q2sequences then pd.sound._q2sequences() end
  if crank ~= 0 then
    crankAngle = (crankAngle + crank) % 360
  end
  for i = 1, #order do
    local bit = order[i]
    local name = buttonNames[bit]
    if pressed & bit ~= 0 then
      heldSince[bit] = native.clock()
      heldFired[bit] = false
      local fn = handlerFor(name .. "Down")
      if fn then fn() end
    end
    if released & bit ~= 0 then
      heldSince[bit] = nil
      local fn = handlerFor(name .. "Up")
      if fn then fn() end
    end
  end
  -- A and B report a hold after a second.
  local now = native.clock()
  for _, bit in ipairs({A, B}) do
    if down & bit ~= 0 and heldSince[bit] and not heldFired[bit] and now - heldSince[bit] >= 1000 then
      heldFired[bit] = true
      local fn = handlerFor(buttonNames[bit] .. "Held")
      if fn then fn() end
    end
  end
  if crank ~= 0 then
    local fn = handlerFor("cranked")
    if fn then
      local change = native.takeCrank()
      if change ~= 0 then fn(change, accelerate(change)) end
    end
  end
end

---------------------------------------------------------------------------
-- System.
---------------------------------------------------------------------------

local stopped = false
function pd.stop() stopped = true end
function pd.start() stopped = false end
function pd._q2stopped() return stopped end

function pd.wait(ms)
  native.wait(ms or 0)
end

function pd.restart() end
function pd.exitToLauncher() native.exitToLauncher() end
function pd.apiVersion() return 20701, 20700 end
function pd.getBatteryPercentage() return 100 end
function pd.getBatteryVoltage() return 4.1 end
function pd.getPowerStatus() return {charging = false, USB = false, screws = false} end
function pd.getSystemVolume() return 100 end
function pd.setCollectsGarbage(flag) collectgarbage(flag == false and "stop" or "restart") end
function pd.setMinimumGCTime() end
function pd.setGCScaling() end
function pd.setStatsInterval() end
function pd.getStats() return {kernel = 0, game = 1, GC = 0, wifi = 0, audio = 0, trace = 0, idle = 0} end
function pd.setButtonQueueSize() end
function pd.setNewlinePrinted() end
function pd.clearConsole() end
function pd.setDebugDrawColor() end
function pd.getReduceFlashing() return false end
function pd.getFlipped() return false end
pd.kVersion = pd.kVersion or 20701

-- Time. The Playdate's epoch is 2000-01-01 00:00:00 UTC. (No os library on
-- the Playdate: the calendar arithmetic is done here.)
local EPOCH_OFFSET = 946684800

-- Days since 1970-01-01 from a civil date, and back (H. Hinnant's method).
local function daysFromCivil(y, m, d)
  y = m <= 2 and y - 1 or y
  local era = (y >= 0 and y or y - 399) // 400
  local yoe = y - era * 400
  local doy = (153 * (m + (m > 2 and -3 or 9)) + 2) // 5 + d - 1
  local doe = yoe * 365 + yoe // 4 - yoe // 100 + doy
  return era * 146097 + doe - 719468
end

local function civilFromDays(z)
  z = z + 719468
  local era = (z >= 0 and z or z - 146096) // 146097
  local doe = z - era * 146097
  local yoe = (doe - doe // 1460 + doe // 36524 - doe // 146096) // 365
  local y = yoe + era * 400
  local doy = doe - (365 * yoe + yoe // 4 - yoe // 100)
  local mp = (5 * doy + 2) // 153
  local d = doy - (153 * mp + 2) // 5 + 1
  local m = mp + (mp < 10 and 3 or -9)
  return m <= 2 and y + 1 or y, m, d
end

local function breakDown(unix, ms)
  unix = math.floor(unix)
  local days = unix // 86400
  local rest = unix - days * 86400
  local y, m, d = civilFromDays(days)
  return {
    year = y, month = m, day = d, weekday = (days + 4) % 7 + 1,
    hour = rest // 3600, minute = rest % 3600 // 60, second = rest % 60,
    millisecond = ms or 0,
  }
end

local function unixOf(t)
  return daysFromCivil(t.year or 2000, t.month or 1, t.day or 1) * 86400 +
         (t.hour or 0) * 3600 + (t.minute or 0) * 60 + (t.second or 0)
end

function pd.getGMTTime()
  local s, ms = native.unixTime()
  return breakDown(s, ms)
end

function pd.timeFromEpoch(seconds, milliseconds)
  return breakDown(seconds + EPOCH_OFFSET + native.zoneOffset(), milliseconds)
end

function pd.GMTTimeFromEpoch(seconds, milliseconds)
  return breakDown(seconds + EPOCH_OFFSET, milliseconds)
end

function pd.epochFromGMTTime(t)
  return unixOf(t) - EPOCH_OFFSET, t.millisecond or 0
end

if not pd.epochFromTime then
  function pd.epochFromTime(t)
    return unixOf(t) - native.zoneOffset() - EPOCH_OFFSET, t.millisecond or 0
  end
end

function pd.getServerTime(callback)
  if callback then
    local s = native.unixTime()
    local t = breakDown(s)
    callback(string.format("%04d-%02d-%02dT%02d:%02d:%02dZ", t.year, t.month, t.day,
                           t.hour, t.minute, t.second), nil)
  end
end

function pd.getLocalizedText(key) return key end
function gfx.getLocalizedText(key) return key end

-- No accelerometer, keyboard or network on the Q2: quiet stand-ins.
pd.keyboard = pd.keyboard or {}
do
  local kb = pd.keyboard
  kb.text = ""
  kb.kCapitalizationNormal, kb.kCapitalizationWords, kb.kCapitalizationSentences = 1, 2, 3
  function kb.show(text) kb.text = text or "" end
  function kb.hide() end
  function kb.isVisible() return false end
  function kb.setCapitalizationBehavior() end
  function kb.left() return 400 end
  function kb.width() return 0 end
end

---------------------------------------------------------------------------
-- The runtime's table helpers and printTable.
---------------------------------------------------------------------------

function table.create(arrayCount, hashCount)
  return {}
end

function table.getsize(t)
  local array, hash = #t, 0
  for k in pairs(t) do
    if not (math.type(k) == "integer" and k >= 1 and k <= array) then hash = hash + 1 end
  end
  return array, hash
end

function table.indexOfElement(t, element)
  for i = 1, #t do
    if t[i] == element then return i end
  end
  return nil
end

function table.shallowcopy(source, destination)
  destination = destination or {}
  for k, v in pairs(source) do destination[k] = v end
  return destination
end

function table.deepcopy(source)
  local seen = {}
  local function copy(v)
    if type(v) ~= "table" then return v end
    if seen[v] then return seen[v] end
    local out = {}
    seen[v] = out
    for k, value in pairs(v) do out[copy(k)] = copy(value) end
    return setmetatable(out, getmetatable(v))
  end
  return copy(source)
end

function printTable(...)
  local function dump(v, indent, seen)
    if type(v) ~= "table" then return tostring(v) end
    if seen[v] then return "<cycle>" end
    seen[v] = true
    local lines = {"{"}
    for k, value in pairs(v) do
      lines[#lines + 1] = indent .. "  [" .. tostring(k) .. "] = " .. dump(value, indent .. "  ", seen)
    end
    lines[#lines + 1] = indent .. "}"
    return table.concat(lines, "\n")
  end
  local parts = {}
  for i = 1, select("#", ...) do parts[#parts + 1] = dump((select(i, ...)), "", {}) end
  print(table.concat(parts, " "))
end

---------------------------------------------------------------------------
-- playdate.geometry: vector2D, lineSegment, arc, polygon, affineTransform,
-- and what point and rect (src/image.c) lack.
---------------------------------------------------------------------------

local geo = pd.geometry
-- Geometry objects are userdata, as on the Playdate (CoreLibs tells them
-- from numbers with type(x) == "userdata"); their fields live in the
-- userdata's user value.
local box, getuv = native.box, debug.getuservalue
local function geometryClass(class, aliases)
  class.__index = function(u, k)
    if aliases and aliases[k] then k = aliases[k] end
    local v = (getuv(u, 1))[k]
    if v ~= nil then return v end
    return class[k]
  end
  class.__newindex = function(u, k, v)
    if aliases and aliases[k] then k = aliases[k] end
    (getuv(u, 1))[k] = v
  end
  return class
end
local sqrt, sin, cos, atan, rad, deg = math.sqrt, math.sin, math.cos, math.atan, math.rad, math.deg
local abs, floor, ceil, min, max = math.abs, math.floor, math.ceil, math.min, math.max
geo.kUnflipped, geo.kFlippedX, geo.kFlippedY, geo.kFlippedXY = 0, 1, 2, 3

function geo.squaredDistanceToPoint(x1, y1, x2, y2)
  local dx, dy = x2 - x1, y2 - y1
  return dx * dx + dy * dy
end
function geo.distanceToPoint(x1, y1, x2, y2)
  return sqrt(geo.squaredDistanceToPoint(x1, y1, x2, y2))
end

local function xyOf(a, b)
  if type(a) == "number" then return a, b end
  return a.x, a.y
end

-- vector2D
local vector = geometryClass({}, {x = "dx", y = "dy"})
vector.__name = "playdate.geometry.vector2D"
geo.vector2D = vector
local function newVector(x, y) return box(vector, {dx = x or 0, dy = y or 0}) end
function vector.new(x, y) return newVector(x, y) end
function vector.newPolar(length, angle)
  local a = rad(angle)
  return newVector(length * sin(a), -length * cos(a))
end
function vector:copy() return newVector(self.dx, self.dy) end
function vector:unpack() return self.dx, self.dy end
function vector:addVector(v) self.dx, self.dy = self.dx + v.dx, self.dy + v.dy end
function vector:scale(s) self.dx, self.dy = self.dx * s, self.dy * s end
function vector:scaledBy(s) return newVector(self.dx * s, self.dy * s) end
function vector:magnitudeSquared() return self.dx * self.dx + self.dy * self.dy end
function vector:magnitude() return sqrt(self:magnitudeSquared()) end
function vector:normalize()
  local m = self:magnitude()
  if m > 0 then self.dx, self.dy = self.dx / m, self.dy / m end
end
function vector:normalized() local v = self:copy(); v:normalize(); return v end
function vector:dotProduct(v) return self.dx * v.dx + self.dy * v.dy end
function vector:projectAlong(v)
  local m2 = v:magnitudeSquared()
  local s = m2 > 0 and self:dotProduct(v) / m2 or 0
  self.dx, self.dy = v.dx * s, v.dy * s
end
function vector:projectedAlong(v) local c = self:copy(); c:projectAlong(v); return c end
function vector:angleBetween(v)
  local a = deg(atan(v.dy, v.dx) - atan(self.dy, self.dx))
  if a > 180 then a = a - 360 elseif a < -180 then a = a + 360 end
  return a
end
function vector:leftNormal() return newVector(self.dy, -self.dx) end
function vector:rightNormal() return newVector(-self.dy, self.dx) end
function vector.__unm(v) return newVector(-v.dx, -v.dy) end
function vector.__add(a, b) return newVector(a.dx + b.dx, a.dy + b.dy) end
function vector.__sub(a, b) return newVector(a.dx - b.dx, a.dy - b.dy) end
function vector.__div(a, s) return newVector(a.dx / s, a.dy / s) end
function vector.__eq(a, b) return a.dx == b.dx and a.dy == b.dy end
function vector.__tostring(v) return "(" .. v.dx .. ", " .. v.dy .. ")" end
vector.__mul = function(a, b)
  if type(a) == "number" then return newVector(b.dx * a, b.dy * a) end
  if type(b) == "number" then return newVector(a.dx * b, a.dy * b) end
  if getmetatable(b) == vector then return a.dx * b.dx + a.dy * b.dy end
  if getmetatable(b) == geo.affineTransform then return b:transformedVector(a) end
  error("vector2D: cannot multiply by " .. type(b))
end

-- lineSegment
local segment = geometryClass({})
segment.__name = "playdate.geometry.lineSegment"
geo.lineSegment = segment
local function newSegment(x1, y1, x2, y2)
  return box(segment, {x1 = x1, y1 = y1, x2 = x2, y2 = y2})
end
function segment.new(x1, y1, x2, y2) return newSegment(x1, y1, x2, y2) end
function segment:copy() return newSegment(self.x1, self.y1, self.x2, self.y2) end
function segment:unpack() return self.x1, self.y1, self.x2, self.y2 end
function segment:length() return geo.distanceToPoint(self.x1, self.y1, self.x2, self.y2) end
function segment:offset(dx, dy)
  self.x1, self.y1, self.x2, self.y2 = self.x1 + dx, self.y1 + dy, self.x2 + dx, self.y2 + dy
end
function segment:offsetBy(dx, dy) local s = self:copy(); s:offset(dx, dy); return s end
function segment:midPoint() return geo.point.new((self.x1 + self.x2) / 2, (self.y1 + self.y2) / 2) end
function segment:pointOnLine(distance, extend)
  local length = self:length()
  if not extend then distance = max(0, min(length, distance)) end
  if length == 0 then return geo.point.new(self.x1, self.y1) end
  local t = distance / length
  return geo.point.new(self.x1 + (self.x2 - self.x1) * t, self.y1 + (self.y2 - self.y1) * t)
end
function segment:segmentVector() return newVector(self.x2 - self.x1, self.y2 - self.y1) end
function segment:closestPointOnLineToPoint(p)
  local dx, dy = self.x2 - self.x1, self.y2 - self.y1
  local l2 = dx * dx + dy * dy
  local t = l2 > 0 and ((p.x - self.x1) * dx + (p.y - self.y1) * dy) / l2 or 0
  t = max(0, min(1, t))
  return geo.point.new(self.x1 + dx * t, self.y1 + dy * t)
end
local function intersect(x1, y1, x2, y2, x3, y3, x4, y4)
  local d = (x1 - x2) * (y3 - y4) - (y1 - y2) * (x3 - x4)
  if d == 0 then return false end
  local t = ((x1 - x3) * (y3 - y4) - (y1 - y3) * (x3 - x4)) / d
  local u = -((x1 - x2) * (y1 - y3) - (y1 - y2) * (x1 - x3)) / d
  if t < 0 or t > 1 or u < 0 or u > 1 then return false end
  return true, x1 + t * (x2 - x1), y1 + t * (y2 - y1)
end
function segment:intersectsLineSegment(other)
  local hit, x, y = intersect(self.x1, self.y1, self.x2, self.y2, other.x1, other.y1, other.x2, other.y2)
  if hit then return true, geo.point.new(x, y) end
  return false
end
function segment.fast_intersection(x1, y1, x2, y2, x3, y3, x4, y4)
  return intersect(x1, y1, x2, y2, x3, y3, x4, y4)
end
function segment:intersectsPolygon(poly)
  local points = {}
  local n = poly:count()
  for i = 1, n - (poly:isClosed() and 0 or 1) do
    local a, b = poly:getPointAt(i), poly:getPointAt(i % n + 1)
    local hit, x, y = intersect(self.x1, self.y1, self.x2, self.y2, a.x, a.y, b.x, b.y)
    if hit then points[#points + 1] = geo.point.new(x, y) end
  end
  return #points > 0, points
end
function segment:intersectsRect(r)
  local x, y, w, h = r.x, r.y, r.width, r.height
  local edges = {{x, y, x + w, y}, {x + w, y, x + w, y + h}, {x + w, y + h, x, y + h}, {x, y + h, x, y}}
  local points = {}
  for _, e in ipairs(edges) do
    local hit, px, py = intersect(self.x1, self.y1, self.x2, self.y2, e[1], e[2], e[3], e[4])
    if hit then points[#points + 1] = geo.point.new(px, py) end
  end
  return #points > 0, points
end
function segment.__eq(a, b) return a.x1 == b.x1 and a.y1 == b.y1 and a.x2 == b.x2 and a.y2 == b.y2 end
function segment.__tostring(s) return string.format("(%g, %g)-(%g, %g)", s.x1, s.y1, s.x2, s.y2) end
segment.__mul = function(s, t) return t:transformedLineSegment(s) end

-- arc: angles in degrees, 0 up, clockwise.
local arc = geometryClass({})
arc.__name = "playdate.geometry.arc"
geo.arc = arc
function arc.new(x, y, radius, startAngle, endAngle, direction)
  local clockwise = direction
  if clockwise == nil then clockwise = endAngle >= startAngle end
  return box(arc, {x = x, y = y, radius = radius, startAngle = startAngle,
                       endAngle = endAngle, clockwise = clockwise})
end
function arc:copy()
  return arc.new(self.x, self.y, self.radius, self.startAngle, self.endAngle, self.clockwise)
end
function arc:isClockwise() return self.clockwise end
function arc:setIsClockwise(flag) self.clockwise = flag end
function arc:sweep()
  local s = self.endAngle - self.startAngle
  if self.clockwise then
    while s < 0 do s = s + 360 end
  else
    while s > 0 do s = s - 360 end
  end
  return s
end
function arc:length() return abs(rad(self:sweep())) * self.radius end
function arc:pointOnArc(distance, extend)
  local length = self:length()
  if not extend then distance = max(0, min(length, distance)) end
  local angle = self.startAngle + deg(distance / self.radius) * (self.clockwise and 1 or -1)
  local a = rad(angle)
  return geo.point.new(self.x + self.radius * sin(a), self.y - self.radius * cos(a))
end

-- polygon
local polygon = geometryClass({})
polygon.__name = "playdate.geometry.polygon"
geo.polygon = polygon
function polygon.new(...)
  local args = {...}
  local p = box(polygon, {_x = {}, _y = {}, _closed = false})
  if #args == 1 and type(args[1]) == "number" then
    for i = 1, args[1] do p._x[i], p._y[i] = 0, 0 end
    return p
  end
  local i = 1
  while i <= #args do
    local a = args[i]
    if type(a) == "number" then
      p._x[#p._x + 1], p._y[#p._y + 1] = a, args[i + 1]
      i = i + 2
    else
      p._x[#p._x + 1], p._y[#p._y + 1] = a.x, a.y
      i = i + 1
    end
  end
  local n = #p._x
  if n > 2 and p._x[1] == p._x[n] and p._y[1] == p._y[n] then
    p._x[n], p._y[n] = nil, nil
    p._closed = true
  end
  return p
end
function polygon:copy()
  local c = box(polygon, {_x = {}, _y = {}, _closed = self._closed})
  for i = 1, #self._x do c._x[i], c._y[i] = self._x[i], self._y[i] end
  return c
end
function polygon:close() self._closed = true end
function polygon:isClosed() return self._closed end
function polygon:count() return #self._x end
function polygon:getPointAt(n) return geo.point.new(self._x[n], self._y[n]) end
function polygon:setPointAt(n, x, y) self._x[n], self._y[n] = x, y end
function polygon:translate(dx, dy)
  for i = 1, #self._x do self._x[i], self._y[i] = self._x[i] + dx, self._y[i] + dy end
end
function polygon:getBounds()
  local n = #self._x
  if n == 0 then return 0, 0, 0, 0 end
  local x0, y0, x1, y1 = self._x[1], self._y[1], self._x[1], self._y[1]
  for i = 2, n do
    x0, x1 = min(x0, self._x[i]), max(x1, self._x[i])
    y0, y1 = min(y0, self._y[i]), max(y1, self._y[i])
  end
  return x0, y0, x1 - x0, y1 - y0
end
function polygon:getBoundsRect() return geo.rect.new(self:getBounds()) end
function polygon:length()
  local total, n = 0, #self._x
  for i = 1, n - 1 do
    total = total + geo.distanceToPoint(self._x[i], self._y[i], self._x[i + 1], self._y[i + 1])
  end
  if self._closed and n > 1 then
    total = total + geo.distanceToPoint(self._x[n], self._y[n], self._x[1], self._y[1])
  end
  return total
end
function polygon:pointOnPolygon(distance, extend)
  local n = #self._x
  local edges = self._closed and n or n - 1
  for i = 1, edges do
    local j = i % n + 1
    local l = geo.distanceToPoint(self._x[i], self._y[i], self._x[j], self._y[j])
    if distance <= l or i == edges then
      local s = newSegment(self._x[i], self._y[i], self._x[j], self._y[j])
      return s:pointOnLine(distance, extend and i == edges)
    end
    distance = distance - l
  end
  return geo.point.new(self._x[1] or 0, self._y[1] or 0)
end
function polygon:containsPoint(a, b, fillRule)
  local x, y = a, b
  if type(a) ~= "number" then x, y, fillRule = a.x, a.y, b end
  local n, inside, winding = #self._x, false, 0
  local j = n
  for i = 1, n do
    local xi, yi, xj, yj = self._x[i], self._y[i], self._x[j], self._y[j]
    if (yi > y) ~= (yj > y) then
      local cross = xi + (y - yi) / (yj - yi) * (xj - xi)
      if x < cross then
        inside = not inside
        winding = winding + (yj > yi and 1 or -1)
      end
    end
    j = i
  end
  if fillRule == gfx.kPolygonFillNonZero then return winding ~= 0 end
  return inside
end
function polygon:intersects(other)
  local n, m = #self._x, #other._x
  for i = 1, n do
    local i2 = i % n + 1
    for k = 1, m do
      local k2 = k % m + 1
      if intersect(self._x[i], self._y[i], self._x[i2], self._y[i2],
                   other._x[k], other._y[k], other._x[k2], other._y[k2]) then
        return true
      end
    end
  end
  return (n > 0 and other:containsPoint(self._x[1], self._y[1])) or
         (m > 0 and self:containsPoint(other._x[1], other._y[1]))
end
function polygon.__mul(p, t) return t:transformedPolygon(p) end
function polygon.__tostring(p) return "polygon(" .. #p._x .. ")" end

-- affineTransform: x' = m11 x + m12 y + tx, y' = m21 x + m22 y + ty
local transform = geometryClass({})
transform.__name = "playdate.geometry.affineTransform"
geo.affineTransform = transform
function transform.new(m11, m12, m21, m22, tx, ty)
  if m11 == nil then m11, m12, m21, m22, tx, ty = 1, 0, 0, 1, 0, 0 end
  return box(transform, {m11 = m11, m12 = m12, m21 = m21, m22 = m22, tx = tx, ty = ty})
end
function transform:copy() return transform.new(self.m11, self.m12, self.m21, self.m22, self.tx, self.ty) end
function transform:reset()
  self.m11, self.m12, self.m21, self.m22, self.tx, self.ty = 1, 0, 0, 1, 0, 0
end
function transform:invert()
  local det = self.m11 * self.m22 - self.m12 * self.m21
  if det == 0 then return end
  local m11, m12, m21, m22 = self.m22 / det, -self.m12 / det, -self.m21 / det, self.m11 / det
  local tx = -(m11 * self.tx + m12 * self.ty)
  local ty = -(m21 * self.tx + m22 * self.ty)
  self.m11, self.m12, self.m21, self.m22, self.tx, self.ty = m11, m12, m21, m22, tx, ty
end
-- self followed by t
function transform:concat(t)
  local m11 = t.m11 * self.m11 + t.m12 * self.m21
  local m12 = t.m11 * self.m12 + t.m12 * self.m22
  local m21 = t.m21 * self.m11 + t.m22 * self.m21
  local m22 = t.m21 * self.m12 + t.m22 * self.m22
  local tx = t.m11 * self.tx + t.m12 * self.ty + t.tx
  local ty = t.m21 * self.tx + t.m22 * self.ty + t.ty
  self.m11, self.m12, self.m21, self.m22, self.tx, self.ty = m11, m12, m21, m22, tx, ty
end
function transform:translate(dx, dy) self.tx, self.ty = self.tx + dx, self.ty + dy end
function transform:translatedBy(dx, dy) local c = self:copy(); c:translate(dx, dy); return c end
function transform:scale(sx, sy)
  sy = sy or sx
  self:concat(transform.new(sx, 0, 0, sy, 0, 0))
end
function transform:scaledBy(sx, sy) local c = self:copy(); c:scale(sx, sy); return c end
function transform:rotate(angle, a, b)
  local cx, cy = 0, 0
  if a ~= nil then cx, cy = xyOf(a, b) end
  local r = rad(angle)
  local c, s = cos(r), sin(r)
  self:translate(-cx, -cy)
  self:concat(transform.new(c, -s, s, c, 0, 0))
  self:translate(cx, cy)
end
function transform:rotatedBy(angle, a, b) local c = self:copy(); c:rotate(angle, a, b); return c end
function transform:skew(sx, sy)
  self:concat(transform.new(1, math.tan(rad(sx)), math.tan(rad(sy)), 1, 0, 0))
end
function transform:skewedBy(sx, sy) local c = self:copy(); c:skew(sx, sy); return c end
function transform:transformXY(x, y)
  return self.m11 * x + self.m12 * y + self.tx, self.m21 * x + self.m22 * y + self.ty
end
function transform:transformPoint(p)
  local x, y = self:transformXY(p.x, p.y)
  p.x, p.y = x, y
end
function transform:transformedPoint(p) return geo.point.new(self:transformXY(p.x, p.y)) end
function transform:transformedVector(v)
  return newVector(self.m11 * v.dx + self.m12 * v.dy, self.m21 * v.dx + self.m22 * v.dy)
end
function transform:transformLineSegment(s)
  s.x1, s.y1 = self:transformXY(s.x1, s.y1)
  s.x2, s.y2 = self:transformXY(s.x2, s.y2)
end
function transform:transformedLineSegment(s) local c = s:copy(); self:transformLineSegment(c); return c end
function transform:transformAABB(r)
  local x0, y0, x1, y1 = math.huge, math.huge, -math.huge, -math.huge
  for _, c in ipairs({{r.x, r.y}, {r.x + r.width, r.y}, {r.x, r.y + r.height},
                      {r.x + r.width, r.y + r.height}}) do
    local x, y = self:transformXY(c[1], c[2])
    x0, y0, x1, y1 = min(x0, x), min(y0, y), max(x1, x), max(y1, y)
  end
  r.x, r.y, r.width, r.height = x0, y0, x1 - x0, y1 - y0
end
function transform:transformedAABB(r)
  local c = geo.rect.new(r.x, r.y, r.width, r.height)
  self:transformAABB(c)
  return c
end
function transform:transformPolygon(p)
  for i = 1, #p._x do p._x[i], p._y[i] = self:transformXY(p._x[i], p._y[i]) end
end
function transform:transformedPolygon(p) local c = p:copy(); self:transformPolygon(c); return c end
transform.__mul = function(a, b)
  if getmetatable(a) == transform and getmetatable(b) == transform then
    local c = a:copy(); c:concat(b); return c
  end
  if getmetatable(b) == transform then
    local mt = getmetatable(a)
    if mt == vector then return b:transformedVector(a) end
    if mt == segment then return b:transformedLineSegment(a) end
    if mt == polygon then return b:transformedPolygon(a) end
    return b:transformedPoint(a)
  end
  error("affineTransform: bad multiplication")
end
function transform.__tostring(t)
  return string.format("[%g %g %g; %g %g %g]", t.m11, t.m12, t.tx, t.m21, t.m22, t.ty)
end

-- point (C userdata) extras
do
  local point = geo.point
  function point:distanceToPoint(p) return geo.distanceToPoint(self.x, self.y, p.x, p.y) end
  function point:squaredDistanceToPoint(p) return geo.squaredDistanceToPoint(self.x, self.y, p.x, p.y) end
  point.__concat = function(a, b) return newSegment(a.x, a.y, b.x, b.y) end
  local cmul = point.__mul
  point.__mul = function(a, b)
    if getmetatable(b) == transform then return b:transformedPoint(a) end
    return cmul(a, b)
  end
  local cadd, csub = point.__add, point.__sub
  point.__add = function(a, b)
    if getmetatable(b) == vector then return point.new(a.x + b.dx, a.y + b.dy) end
    return cadd(a, b)
  end
  point.__sub = function(a, b)
    if getmetatable(b) == vector then return point.new(a.x - b.dx, a.y - b.dy) end
    if type(b) ~= "number" and type(a) ~= "number" and getmetatable(b) == getmetatable(a) then
      return newVector(a.x - b.x, a.y - b.y)
    end
    return csub(a, b)
  end
end

-- rect extras
do
  local rect = geo.rect
  function rect:toPolygon()
    local x, y, w, h = self.x, self.y, self.width, self.height
    return polygon.new(x, y, x + w, y, x + w, y + h, x, y + h, x, y)
  end
  function rect:flipRelativeToRect(r, flip)
    if flip == geo.kFlippedX or flip == geo.kFlippedXY then
      self.x = r.x + r.width - (self.x - r.x) - self.width
    end
    if flip == geo.kFlippedY or flip == geo.kFlippedXY then
      self.y = r.y + r.height - (self.y - r.y) - self.height
    end
  end
  if not rect.getCenter then function rect:getCenter() return self.x + self.width / 2, self.y + self.height / 2 end end
  rect.kFlippedX, rect.kFlippedY = 1, 2
end

---------------------------------------------------------------------------
-- Sprites. Methods live on playdate.graphics.sprite, so classes that extend
-- it (CoreLibs/object) inherit them. A sprite's own state is kept in fields
-- named _q2..., out of the way of the game's fields; x, y, width and height
-- are readable, as on the Playdate. Instances made by a subclass never ran
-- sprite.new: they read defaults through the class chain.
---------------------------------------------------------------------------

local spritelib = gfx.sprite
local SCREEN_W, SCREEN_H = 400, 240
spritelib.kCollisionTypeSlide = spritelib.kCollisionTypeSlide or 0
spritelib.x, spritelib.y, spritelib.width, spritelib.height = 0, 0, 0, 0
spritelib._q2cx, spritelib._q2cy, spritelib._q2z = 0.5, 0.5, 0
spritelib._q2idx, spritelib._q2flip, spritelib._q2mode = 1, 0, 0

local sprites = {}      -- the display list: sprite -> true
local seq = 0
local function isImage(v) return v ~= nil and getmetatable(v) == gfx.image end
local function isTilemap(v) return v ~= nil and getmetatable(v) == gfx.tilemap end

-- The image a sprite shows now (its image, or its imagetable's frame).
local function imageOf(s)
  local img = s._q2img
  if img == nil and s._q2tab ~= nil then img = s._q2tab:getImage(s._q2idx or 1) end
  return img
end

-- Size from the image, scale and rotation.
local function resize(s)
  local w, h
  local img = imageOf(s)
  if img ~= nil then
    w, h = img:getSize()
  elseif s._q2map ~= nil then
    w, h = s._q2map:getPixelSize()
  else
    return
  end
  local sx, sy = s._q2sx or 1, s._q2sy or s._q2sx or 1
  w, h = w * sx, h * sy
  local a = s._q2rot or 0
  if a ~= 0 then
    local r = rad(a)
    local c, sn = abs(cos(r)), abs(sin(r))
    w, h = w * c + h * sn, w * sn + h * c
  end
  rawset(s, "width", w)
  rawset(s, "height", h)
end

function spritelib.new(imageOrTilemap)
  local s = setmetatable({}, spritelib)
  s:init(imageOrTilemap)
  return s
end
function spritelib:init(imageOrTilemap)
  rawset(self, "x", 0)
  rawset(self, "y", 0)
  rawset(self, "width", 0)
  rawset(self, "height", 0)
  if isImage(imageOrTilemap) then self:setImage(imageOrTilemap)
  elseif isTilemap(imageOrTilemap) then self:setTilemap(imageOrTilemap) end
end

function spritelib:moveTo(x, y)
  if type(x) ~= "number" then x, y = x.x, x.y end
  rawset(self, "x", x)
  rawset(self, "y", y)
end
function spritelib:moveBy(dx, dy) self:moveTo(self.x + dx, self.y + dy) end
function spritelib:getPosition() return self.x, self.y end
function spritelib:setSize(w, h)
  rawset(self, "width", w)
  rawset(self, "height", h)
end
function spritelib:getSize() return self.width, self.height end
function spritelib:setBounds(x, y, w, h)
  if type(x) ~= "number" then x, y, w, h = x.x, x.y, x.width, x.height end
  rawset(self, "width", w)
  rawset(self, "height", h)
  self:moveTo(x + self._q2cx * w, y + self._q2cy * h)
end
function spritelib:getBounds()
  return self.x - self._q2cx * self.width, self.y - self._q2cy * self.height, self.width, self.height
end
function spritelib:getBoundsRect() return geo.rect.new(self:getBounds()) end
-- The position stays; the sprite moves around it.
function spritelib:setCenter(x, y)
  self._q2cx, self._q2cy = x, y
end
function spritelib:getCenter() return self._q2cx, self._q2cy end
function spritelib:getCenterPoint() return geo.point.new(self._q2cx, self._q2cy) end
function spritelib:setZIndex(z) self._q2z = z end
function spritelib:getZIndex() return self._q2z end
function spritelib:setVisible(v) self._q2hidden = not v end
function spritelib:isVisible() return not self._q2hidden end
function spritelib:setUpdatesEnabled(v) self._q2noupd = not v end
function spritelib:updatesEnabled() return not self._q2noupd end
function spritelib:setIgnoresDrawOffset(v) self._q2ido = v and true or nil end
function spritelib:getIgnoresDrawOffset() return self._q2ido or false end
function spritelib:setTag(tag) self._q2tag = tag end
function spritelib:getTag() return self._q2tag or 0 end

-- Flips may be named, as in the SDK ("flipX"...).
local flips = {flipX = 1, flipY = 2, flipXY = 3}
local function flipOf(flip)
  if type(flip) == "string" then return flips[flip] or 0 end
  return flip or 0
end
local drawModes = {copy = 0, whiteTransparent = 1, blackTransparent = 2, fillWhite = 3,
                   fillBlack = 4, XOR = 5, NXOR = 6, inverted = 7}
local function modeOf(mode)
  if type(mode) == "string" then return drawModes[mode] or 0 end
  return mode or 0
end

function spritelib:setImage(image, flip, scale, yscale)
  self._q2img, self._q2tab, self._q2map = image, nil, nil
  if flip ~= nil then self._q2flip = flipOf(flip) end
  if scale ~= nil then self._q2sx, self._q2sy = scale, yscale or scale end
  resize(self)
end
function spritelib:getImage() return imageOf(self) end
function spritelib:setImageTable(t, index)
  self._q2tab, self._q2img, self._q2map = t, nil, nil
  self._q2idx = index or self._q2idx or 1
  resize(self)
end
function spritelib:getImageTable() return self._q2tab end
function spritelib:setImageIndex(i) self._q2idx = i end
function spritelib:getImageIndex() return self._q2idx end
function spritelib:setTilemap(t)
  self._q2map, self._q2img, self._q2tab = t, nil, nil
  resize(self)
end
function spritelib:getTilemap() return self._q2map end
function spritelib:setImageFlip(flip) self._q2flip = flipOf(flip) end
function spritelib:getImageFlip() return self._q2flip end
function spritelib:setImageDrawMode(mode) self._q2mode = modeOf(mode) end
function spritelib:getImageDrawMode() return self._q2mode end
function spritelib:setRotation(angle, scale, yscale)
  self._q2rot = angle or 0
  if scale then self._q2sx, self._q2sy = scale, yscale or scale end
  resize(self)
end
function spritelib:getRotation() return self._q2rot or 0 end
function spritelib:setScale(scale, yscale)
  self._q2sx, self._q2sy = scale, yscale or scale
  resize(self)
end
function spritelib:getScale() return self._q2sx or 1, self._q2sy or self._q2sx or 1 end
function spritelib:setOpaque(v) self._q2opaque = v end
function spritelib:isOpaque() return self._q2opaque or false end
-- setAlwaysRedraw is the module's: redraw the whole screen every update.
local alwaysRedraw = false
function spritelib.setAlwaysRedraw(a, b)
  if type(a) == "table" then a = b end
  alwaysRedraw = a and true or false
end
function spritelib.getAlwaysRedraw() return alwaysRedraw end
function spritelib:setRedrawsOnImageChange() end
function spritelib:setRedrawOnImageChange() end
function spritelib:setStencilImage() end
function spritelib:setStencilPattern() end
function spritelib:clearStencil() end
function spritelib:setClipRect(x, y, w, h)
  if type(x) ~= "number" then x, y, w, h = x.x, x.y, x.width, x.height end
  self._q2clip = {x, y, w, h}
end
function spritelib:clearClipRect() self._q2clip = nil end
function spritelib.setClipRectsInRange() end
function spritelib.clearClipRectsInRange() end
function spritelib:setAnimator() end
function spritelib:removeAnimator() end

-- Collisions (moving and checking are src/collisions.lua).
function spritelib:setCollideRect(x, y, w, h)
  if type(x) ~= "number" then x, y, w, h = x.x, x.y, x.width, x.height end
  self._q2crect = {x = x, y = y, width = w, height = h}
end
function spritelib:getCollideRect()
  local r = self._q2crect
  if r == nil then return geo.rect.new(0, 0, 0, 0) end
  return geo.rect.new(r.x, r.y, r.width, r.height)
end
-- The collide rect in the sprite's coordinates, as numbers.
local function collideRectXYWH(s)
  local r = s._q2crect
  if r == nil then return 0, 0, 0, 0 end
  return r.x, r.y, r.width, r.height
end
function spritelib:getCollideBounds() return collideRectXYWH(self) end
function spritelib:clearCollideRect() self._q2crect = nil end
function spritelib:setCollisionsEnabled(v) self._q2nocol = not v end
function spritelib:collisionsEnabled() return not self._q2nocol end
function spritelib:setGroups(groups)
  if type(groups) == "number" then groups = {groups} end
  self._q2groups = groups
end
function spritelib:setCollidesWithGroups(groups)
  if type(groups) == "number" then groups = {groups} end
  self._q2with = groups
end
local function maskOf(list)
  if list == nil then return 0 end
  local mask = 0
  for _, g in ipairs(list) do mask = mask | (1 << (g - 1)) end
  return mask
end
local function listOf(mask)
  local list = {}
  for g = 1, 32 do if mask & (1 << (g - 1)) ~= 0 then list[#list + 1] = g end end
  return list
end
function spritelib:setGroupMask(mask) self._q2groups = mask ~= 0 and listOf(mask) or nil end
function spritelib:getGroupMask() return maskOf(self._q2groups) end
function spritelib:resetGroupMask() self._q2groups = nil end
function spritelib:setCollidesWithGroupsMask(mask)
  self._q2with = (mask ~= 0 and mask ~= 0xFFFFFFFF) and listOf(mask) or nil
end
function spritelib:getCollidesWithGroupsMask()
  return self._q2with and maskOf(self._q2with) or 0xFFFFFFFF
end
function spritelib:resetCollidesWithGroupsMask() self._q2with = nil end

-- The display list.
function spritelib:add()
  if not sprites[self] then
    seq = seq + 1
    self._q2seq = seq
    sprites[self] = true
  end
end
function spritelib:remove() sprites[self] = nil end
function spritelib.addSprite(s) s:add() end
function spritelib.removeSprite(s) s:remove() end
function spritelib.removeSprites(list) for _, s in ipairs(list) do s:remove() end end
function spritelib.getAllSprites()
  local all = {}
  for s in pairs(sprites) do all[#all + 1] = s end
  table.sort(all, function(a, b) return (a._q2seq or 0) < (b._q2seq or 0) end)
  return all
end
function spritelib.spriteCount()
  local n = 0
  for _ in pairs(sprites) do n = n + 1 end
  return n
end
function spritelib.performOnAllSprites(fn)
  for _, s in ipairs(spritelib.getAllSprites()) do fn(s) end
end
function spritelib:copy()
  local c = setmetatable({}, getmetatable(self))
  for k, v in pairs(self) do c[k] = v end
  c._q2seq = nil
  return c
end

-- Queries, on collide rects in screen coordinates.
local function worldCollide(s)
  local bx, by = s:getBounds()
  local cx, cy, cw, ch = collideRectXYWH(s)
  return bx + cx, by + cy, cw, ch
end
function spritelib.querySpritesInRect(x, y, w, h)
  if type(x) ~= "number" then x, y, w, h = x.x, x.y, x.width, x.height end
  local found = {}
  for _, s in ipairs(spritelib.getAllSprites()) do
    local sx, sy, sw, sh = worldCollide(s)
    if sw > 0 and sh > 0 and sx < x + w and x < sx + sw and sy < y + h and y < sy + sh then
      found[#found + 1] = s
    end
  end
  return found
end
function spritelib.querySpritesAtPoint(x, y)
  if type(x) ~= "number" then x, y = x.x, x.y end
  local found = {}
  for _, s in ipairs(spritelib.getAllSprites()) do
    local sx, sy, sw, sh = worldCollide(s)
    if x >= sx and x < sx + sw and y >= sy and y < sy + sh then found[#found + 1] = s end
  end
  return found
end
-- The part of a segment inside a rect (Liang-Barsky): t0, t1 or nil.
local function clipSegment(x1, y1, dx, dy, rx, ry, rw, rh)
  local t0, t1 = 0, 1
  for _, edge in ipairs({{-dx, x1 - rx}, {dx, rx + rw - x1}, {-dy, y1 - ry}, {dy, ry + rh - y1}}) do
    local p, q = edge[1], edge[2]
    if p == 0 then
      if q < 0 then return nil end
    else
      local t = q / p
      if p < 0 then t0 = max(t0, t) else t1 = min(t1, t) end
    end
  end
  if t0 > t1 then return nil end
  return t0, t1
end
function spritelib.querySpritesAlongLine(x1, y1, x2, y2)
  if type(x1) ~= "number" then x1, y1, x2, y2 = x1.x1, x1.y1, x1.x2, x1.y2 end
  local found = {}
  for _, s in ipairs(spritelib.getAllSprites()) do
    local sx, sy, sw, sh = worldCollide(s)
    if sw > 0 and sh > 0 and clipSegment(x1, y1, x2 - x1, y2 - y1, sx, sy, sw, sh) then
      found[#found + 1] = s
    end
  end
  return found
end
function spritelib.querySpriteInfoAlongLine(x1, y1, x2, y2)
  if type(x1) ~= "number" then x1, y1, x2, y2 = x1.x1, x1.y1, x1.x2, x1.y2 end
  local info = {}
  local dx, dy = x2 - x1, y2 - y1
  for _, s in ipairs(spritelib.getAllSprites()) do
    local sx, sy, sw, sh = worldCollide(s)
    local t0, t1 = nil, nil
    if sw > 0 and sh > 0 then t0, t1 = clipSegment(x1, y1, dx, dy, sx, sy, sw, sh) end
    if t0 then
      info[#info + 1] = {
        sprite = s, ti1 = t0, ti2 = t1,
        entryPoint = geo.point.new(x1 + dx * t0, y1 + dy * t0),
        exitPoint = geo.point.new(x1 + dx * t1, y1 + dy * t1),
      }
    end
  end
  table.sort(info, function(a, b) return a.ti1 < b.ti1 end)
  return info, #info
end
function spritelib:alphaCollision(other)
  local ax, ay, aw, ah = self:getBounds()
  local bx, by, bw, bh = other:getBounds()
  if not (ax < bx + bw and bx < ax + aw and ay < by + bh and by < ay + ah) then return false end
  local ia, ib = imageOf(self), imageOf(other)
  if ia == nil or ib == nil then return true end
  return gfx.checkAlphaCollision(ia, ax, ay, self._q2flip or 0, ib, bx, by, other._q2flip or 0)
end
function spritelib:collisionResponse(other) return spritelib.kCollisionTypeFreeze end

-- Collision-only sprites, as CoreLibs makes them.
function spritelib.addEmptyCollisionSprite(x, y, w, h)
  if type(x) ~= "number" then x, y, w, h = x.x, x.y, x.width, x.height end
  local s = spritelib.new()
  s:setUpdatesEnabled(false)
  s:setVisible(false)
  s:setCenter(0, 0)
  s:setBounds(x, y, w, h)
  s:setCollideRect(0, 0, w, h)
  s:add()
  return s
end
function spritelib.addWallSprites(tilemap, emptyIDs, xOffset, yOffset)
  local added = {}
  for _, r in ipairs(tilemap:getCollisionRects(emptyIDs)) do
    added[#added + 1] = spritelib.addEmptyCollisionSprite(r.x + (xOffset or 0), r.y + (yOffset or 0),
                                                         r.width, r.height)
  end
  return added
end
function spritelib.spriteWithText(text, maxWidth, maxHeight, backgroundColor, leadingAdjustment,
                                  truncationString, alignment, font)
  local image = gfx.imageWithText(text, maxWidth, maxHeight, backgroundColor, leadingAdjustment,
                                  truncationString, alignment, font)
  if image == nil then return nil end
  return spritelib.new(image)
end

-- Drawing: dirty rects (screen coordinates) are filled with the background
-- (setBackgroundDrawingCallback, or the background colour) and the sprites
-- over them redrawn, each in its own coordinates and clipped to the rect.
local backgroundCallback
local dirty, fullRedraw = {}, true
local drawn = setmetatable({}, {__mode = "k"})

function spritelib.setBackgroundDrawingCallback(callback)
  backgroundCallback = callback
  fullRedraw = true
end
local function addDirty(x, y, w, h)
  if w <= 0 or h <= 0 then return end
  dirty[#dirty + 1] = {floor(x), floor(y), ceil(w) + 1, ceil(h) + 1}
end
function spritelib.addDirtyRect(a, b, c, d, e)
  -- The module form takes a screen rect; called as a method (XTRIS does),
  -- the sprite comes first.
  if type(a) == "table" then a, b, c, d = b, c, d, e end
  if type(a) ~= "number" then return end
  addDirty(a, b, c, d)
end
function spritelib.redrawBackground() fullRedraw = true end
-- Clearing the screen wipes the sprites too: the next update redraws all
-- (games commonly clear and then call sprite.update every frame).
do
  local clear = gfx.clear
  function gfx.clear(...)
    fullRedraw = true
    return clear(...)
  end
end
function spritelib:markDirty() self._q2dirty = true end

local function intersectRect(ax, ay, aw, ah, bx, by, bw, bh)
  local x0, y0 = max(ax, bx), max(ay, by)
  local x1, y1 = min(ax + aw, bx + bw), min(ay + ah, by + bh)
  if x1 <= x0 or y1 <= y0 then return nil end
  return x0, y0, x1 - x0, y1 - y0
end

-- The default draw: the image (or tilemap) at the sprite's origin.
function spritelib:draw(x, y, w, h)
  local img = imageOf(self)
  if img ~= nil then
    local mode = self._q2mode or 0
    local previous
    if mode ~= 0 then previous = gfx.getImageDrawMode(); gfx.setImageDrawMode(mode) end
    local angle, sx, sy = self._q2rot or 0, self._q2sx or 1, self._q2sy or self._q2sx or 1
    if angle ~= 0 then
      img:drawRotated(self.width / 2, self.height / 2, angle, sx, sy)
    elseif sx ~= 1 or sy ~= 1 then
      img:drawScaled(0, 0, sx, sy)
    else
      img:draw(0, 0, self._q2flip or 0)
    end
    if previous then gfx.setImageDrawMode(previous) end
  elseif self._q2map ~= nil then
    self._q2map:draw(0, 0)
  end
end

-- Q2_DEBUG_SPRITES=N prints the display list at the Nth update.
local debugAt = {}
for n in (native.env("Q2_DEBUG_SPRITES") or ""):gmatch("%d+") do debugAt[tonumber(n)] = true end
if next(debugAt) == nil then debugAt = nil end
local updates = 0
local function debugSprites(all)
  local ox, oy = gfx.getDrawOffset()
  print(string.format("sprites at update %d: %d, draw offset %d,%d, background %s, callback %s",
                      updates, #all, ox, oy, tostring(gfx.getBackgroundColor()), tostring(backgroundCallback)))
  for i, s in ipairs(all) do
    if i > 40 then break end
    local x, y, w, h = s:getBounds()
    local img = imageOf(s)
    print(string.format("  z=%s %s bounds %.0f,%.0f %.0fx%.0f visible=%s image=%s map=%s ido=%s draw=%s",
      tostring(s._q2z), tostring(s.className or ""), x, y, w, h, tostring(not s._q2hidden),
      img and (img.width .. "x" .. img.height) or "nil", tostring(s._q2map ~= nil),
      tostring(s._q2ido), tostring(s.draw == spritelib.draw)))
  end
end

local updating = false
function spritelib.update()
  if updating then return end
  updating = true
  updates = updates + 1
  local all = spritelib.getAllSprites()
  for i = 1, #all do
    local s = all[i]
    if sprites[s] and not s._q2noupd and s.update then s:update() end
  end
  all = spritelib.getAllSprites()
  table.sort(all, function(a, b)
    local za, zb = a._q2z or 0, b._q2z or 0
    if za ~= zb then return za < zb end
    return (a._q2seq or 0) < (b._q2seq or 0)
  end)
  if debugAt and debugAt[updates] then debugSprites(all) end

  local ox, oy = gfx.getDrawOffset()
  local now = setmetatable({}, {__mode = "k"})
  for i = 1, #all do
    local s = all[i]
    local x, y, w, h = s:getBounds()
    if not s._q2ido then x, y = x + ox, y + oy end
    local visible = not s._q2hidden
    local state = {x, y, w, h, visible, imageOf(s) or s._q2map, s._q2flip, s._q2mode,
                   s._q2rot, s._q2sx, s._q2z}
    local before = drawn[s]
    local changed = before == nil or s._q2dirty
    if not changed then
      for k = 1, #state do if before[k] ~= state[k] then changed = true break end end
    end
    if changed then
      if before and before[5] then addDirty(before[1], before[2], before[3], before[4]) end
      if visible then addDirty(x, y, w, h) end
    end
    s._q2dirty = nil
    now[s] = state
  end
  for s, before in pairs(drawn) do
    if not now[s] and before[5] then addDirty(before[1], before[2], before[3], before[4]) end
  end
  drawn = now

  local area = 0
  for _, r in ipairs(dirty) do area = area + r[3] * r[4] end
  if fullRedraw or alwaysRedraw or area > SCREEN_W * SCREEN_H * 0.6 then dirty = {{0, 0, SCREEN_W, SCREEN_H}} end
  fullRedraw = false

  local cx, cy, cw, ch = gfx.getScreenClipRect()
  local background = gfx.getBackgroundColor()
  local debugging = debugAt and debugAt[updates]
  if debugging then
    local screen, depth = native.target()
    print(string.format("  target screen=%s stack=%d; gfx.setDrawOffset=%s setScreenClipRect=%s fillRect=%s",
      tostring(screen), depth, tostring(gfx.setDrawOffset), tostring(gfx.setScreenClipRect),
      tostring(gfx.fillRect)))
    print(string.format("  dirty rects %d (first %s), black before %d, color %s, mode %s, clip %s,%s,%s,%s",
      #dirty, dirty[1] and table.concat(dirty[1], ",") or "-", native.screenBlack(),
      tostring(gfx.getColor()), tostring(gfx.getImageDrawMode()), tostring(cx), tostring(cy),
      tostring(cw), tostring(ch)))
  end
  for _, r in ipairs(dirty) do
    local rx, ry, rw, rh = intersectRect(r[1], r[2], r[3], r[4], 0, 0, SCREEN_W, SCREEN_H)
    if rx then
      gfx.setDrawOffset(0, 0)
      gfx.setScreenClipRect(rx, ry, rw, rh)
      -- Sprites draw with the game's graphics state (colour, draw mode,
      -- line width...): only the offset and clip are the sprite system's.
      if backgroundCallback then
        backgroundCallback(rx, ry, rw, rh)
        gfx.setDrawOffset(0, 0)
        gfx.setScreenClipRect(rx, ry, rw, rh)
      elseif background ~= gfx.kColorClear then
        local color = gfx.getColor()
        gfx.setColor(background)
        gfx.fillRect(rx, ry, rw, rh)
        gfx.setColor(color)
      end
      for i = 1, #all do
        local s = all[i]
        local state = now[s]
        if state[5] and s.draw then
          local ix, iy, iw, ih = intersectRect(state[1], state[2], state[3], state[4], rx, ry, rw, rh)
          if ix then
            local sx, sy = floor(state[1]), floor(state[2])
            local kx, ky, kw, kh = ix, iy, iw, ih
            if s._q2clip then
              local c = s._q2clip
              kx, ky, kw, kh = intersectRect(kx, ky, kw, kh, c[1] + sx, c[2] + sy, c[3], c[4])
            end
            if kx then
              gfx.setDrawOffset(sx, sy)
              gfx.setScreenClipRect(kx, ky, kw, kh)
              local before = debugging and native.screenBlack()
              s:draw(ix - sx, iy - sy, iw, ih)
              if debugging then
                local _, _, dox, doy = native.target()
                print(string.format("  drew %s at %s,%s clip %s,%s %sx%s offset %s,%s: black %s -> %s",
                  tostring(s.className or ""), sx, sy, kx, ky, kw, kh, dox, doy, before, native.screenBlack()))
              end
            end
          end
        end
      end
    end
  end
  if debugging then
    local calls = {}
    for k, v in pairs(pd._q2calls or {}) do calls[#calls + 1] = k .. "=" .. v end
    table.sort(calls)
    print("  black after drawing " .. native.screenBlack() .. "; calls so far: " .. table.concat(calls, " "))
    pd._q2frameDebug = true
  end
  dirty = {}
  gfx.setDrawOffset(ox, oy)
  if cw and cw >= 0 and not (cx == 0 and cy == 0 and cw == SCREEN_W and ch == SCREEN_H) then
    gfx.setScreenClipRect(cx, cy, cw, ch)
  else
    gfx.clearClipRect()
  end
  updating = false
end

function spritelib.removeAll()
  sprites = {}
  backgroundCallback = nil
  fullRedraw = true
end

---------------------------------------------------------------------------
-- Sound: every class the SDK has, so games load and run. Samples, sample
-- players and file players play (lua_sound.c); a synth plays its notes as a
-- square wave (runtime.c); the rest are accepted and silent.
---------------------------------------------------------------------------

local sound = pd.sound
local function noop() end
local function zero() return 0 end
local function one() return 1 end
local function no() return false end

-- An object whose unknown methods do nothing, with the given ones on top.
local function silentClass(methods)
  local class = methods or {}
  class.__index = function(_, key)
    local v = rawget(class, key)
    if v ~= nil then return v end
    if type(key) == "string" and key:sub(1, 1) == "_" then return nil end
    return noop
  end
  return class
end

local waveforms = {"kWaveSquare", "kWaveTriangle", "kWaveSine", "kWaveNoise", "kWaveSawtooth",
                   "kWavePOPhase", "kWavePODigital", "kWavePOVosim"}
for i, name in ipairs(waveforms) do sound[name] = i - 1 end
sound.kFilterLowPass, sound.kFilterHighPass, sound.kFilterBandPass = 0, 1, 2
sound.kFilterNotch, sound.kFilterPEQ, sound.kFilterLowShelf, sound.kFilterHighShelf = 3, 4, 5, 6
sound.kFormat8bitMono, sound.kFormat8bitStereo = 0, 1
sound.kFormat16bitMono, sound.kFormat16bitStereo = 2, 3
sound.kLFOSquare, sound.kLFOTriangle, sound.kLFOSine = 0, 1, 2
sound.kLFOSampleAndHold, sound.kLFOSawtoothUp, sound.kLFOSawtoothDown = 3, 4, 5

local noteNames = {C = 0, D = 2, E = 4, F = 5, G = 7, A = 9, B = 11}
local function midiToHz(note) return 440 * 2 ^ ((note - 69) / 12) end
-- playNote takes a frequency in Hz or a note name ("C4"); MIDI notes go
-- through playMIDINote.
local function frequencyOf(note)
  if type(note) == "string" then
    local letter, accidental, octave = note:match("^([A-Ga-g])([#b]?)(%-?%d+)$")
    if not letter then return 440 end
    local n = noteNames[letter:upper()] + (accidental == "#" and 1 or accidental == "b" and -1 or 0)
    return midiToHz((tonumber(octave) + 1) * 12 + n)
  end
  return note
end

-- Synths: notes are voices in lua_sound.c's mixer (waveform and ADSR).
local synthClass = silentClass({})
local function voice(self, pitch, volume, seconds)
  local f = frequencyOf(pitch)
  local v = (volume or 1) * (self._volume or 1)
  return sound._q2voice(self._waveform or 0, f, v, seconds, self._attack or 0, self._decay or 0,
                        self._sustain or 1, self._release or 0.05)
end
function synthClass:playNote(pitch, volume, length, when)
  self._voice = voice(self, pitch, volume, length or -1)
  return true
end
function synthClass:playMIDINote(note, volume, length, when)
  if type(note) == "number" then note = midiToHz(note) end
  return self:playNote(note, volume, length, when)
end
function synthClass:noteOn(pitch, volume) return self:playNote(pitch, volume, nil) end
function synthClass:noteOff() if self._voice then sound._q2voiceOff(self._voice) end end
function synthClass:stop() self:noteOff() end
function synthClass:isPlaying() return self._voice ~= nil and sound._q2voicePlaying(self._voice) end
function synthClass:setVolume(left, right) self._volume = left end
function synthClass:getVolume() return self._volume or 1 end
function synthClass:copy()
  local c = {}
  for k, v in pairs(self) do c[k] = v end
  c._voice = nil
  return setmetatable(c, synthClass)
end
function synthClass:setWaveform(w) self._waveform = type(w) == "number" and w or 0 end
function synthClass:getWaveform() return self._waveform or 0 end
function synthClass:setAttack(t) self._attack = t end
function synthClass:setDecay(t) self._decay = t end
function synthClass:setSustain(level) self._sustain = level end
function synthClass:setRelease(t) self._release = t end
function synthClass:setADSR(a, d, s, r) self._attack, self._decay, self._sustain, self._release = a, d, s, r end
function synthClass:getEnvelope()
  local synth = self
  return setmetatable({}, {__index = function(_, k)
    local setters = {setAttack = "setAttack", setDecay = "setDecay", setSustain = "setSustain",
                     setRelease = "setRelease"}
    if setters[k] then return function(_, v) synth[setters[k]](synth, v) end end
    return noop
  end})
end
sound.synth = sound.synth or {}
function sound.synth.new(waveform, sample)
  return setmetatable({_waveform = type(waveform) == "number" and waveform or 0}, synthClass)
end

-- Silent signal sources and effects.
local silentNames = {"lfo", "envelope", "controlsignal",
                     "bitcrusher", "ringmod", "onepolefilter", "twopolefilter", "overdrive",
                     "delayline", "micinput", "signal"}
for _, name in ipairs(silentNames) do
  local class = silentClass({})
  class.getVolume, class.getLength, class.getTempo = one, zero, function() return 120 end
  class.getCurrentStep, class.getTrackCount, class.getNotesActive = zero, zero, zero
  class.getPolyphony, class.getValue, class.getLevel = one, zero, zero
  class.isPlaying, class.isMuted = no, no
  class.getNotes = function() return {} end
  class.getTrackAtIndex = function(self, i)
    self._tracks = self._tracks or {}
    self._tracks[i] = self._tracks[i] or sound.track.new()
    return self._tracks[i]
  end
  class.getInstrument = function(self) return self._instrument or sound.instrument.new() end
  class.setInstrument = function(self, i) self._instrument = i end
  class.addVoice = function(self, v) self._voices = self._voices or {}; table.insert(self._voices, v); return v end
  class.addTap = function(self) return sound.delayline.new() end
  class.copy = function(self) return setmetatable(table.shallowcopy(self), class) end
  class.play = function(self, ...) self._playing = true; return true end
  -- An instrument plays notes on its synths.
  class.playNote = function(self, pitch, volume, length)
    local v = self._voices and self._voices[1]
    if v and v.playNote then return v:playNote(pitch, volume, length) end
    return true
  end
  class.playMIDINote = function(self, note, volume, length) return class.playNote(self, note, volume, length) end
  class.noteOn = function(self, note, volume) return class.playNote(self, note, volume) end
  class.noteOff = function(self)
    for _, v in ipairs(self._voices or {}) do if v.noteOff then v:noteOff() end end
  end
  sound[name] = {new = function(...) return setmetatable({}, class) end}
end

-- Instruments: synths (voices) over note ranges.
do
  local instrument = silentClass({})
  sound.instrument = {}
  function sound.instrument.new(synth)
    local i = setmetatable({_voices = {}, _volume = 1}, instrument)
    if synth then i:addVoice(synth) end
    return i
  end
  function instrument:addVoice(v, note, rangeEnd, transpose)
    if type(note) == "string" then note = nil end
    table.insert(self._voices, {synth = v, low = note or 0, high = rangeEnd or note or 127,
                                transpose = transpose or 0})
    return true
  end
  local function pick(self, note)
    for _, v in ipairs(self._voices) do
      if note >= v.low and note <= v.high then return v end
    end
    return self._voices[1]
  end
  function instrument:playMIDINote(note, volume, length, when)
    local v = pick(self, note)
    if not v then return nil end
    return v.synth:playMIDINote(note + v.transpose, (volume or 1) * self._volume, length, when)
  end
  function instrument:playNote(pitch, volume, length, when)
    local hz = frequencyOf(pitch)
    local note = 69 + 12 * math.log(hz / 440, 2)
    local v = pick(self, floor(note + 0.5))
    if not v then return nil end
    return v.synth:playNote(hz, (volume or 1) * self._volume, length, when)
  end
  function instrument:noteOn(note, volume) return self:playMIDINote(note, volume) end
  function instrument:noteOff()
    for _, v in ipairs(self._voices) do v.synth:noteOff() end
  end
  function instrument:allNotesOff() self:noteOff() end
  function instrument:setVolume(l) self._volume = l end
  function instrument:getVolume() return self._volume end
  function instrument:setTranspose(t) for _, v in ipairs(self._voices) do v.transpose = t end end
end

-- Tracks: notes at steps, played on an instrument.
do
  local track = silentClass({})
  sound.track = {}
  function sound.track.new()
    return setmetatable({_notes = {}, _length = 0}, track)
  end
  function track:addNote(step, note, length, velocity)
    if type(step) == "table" then
      local n = step
      step, note, length, velocity = n.step, n.note, n.length, n.velocity
    end
    if type(note) == "string" then
      local hz = frequencyOf(note)
      note = floor(69 + 12 * math.log(hz / 440, 2) + 0.5)
    end
    table.insert(self._notes, {step = step, note = note, length = length or 1, velocity = velocity or 1})
    self._sorted = false
    self._length = max(self._length, step + (length or 1))
  end
  function track:setNotes(list)
    self._notes, self._length = {}, 0
    for _, n in ipairs(list) do self:addNote(n) end
  end
  function track:getNotes(step, endStep)
    local out = {}
    for _, n in ipairs(self._notes) do
      if (step == nil or n.step >= step) and (endStep == nil or n.step <= endStep) then
        out[#out + 1] = {step = n.step, note = n.note, length = n.length, velocity = n.velocity}
      end
    end
    return out
  end
  function track:removeNote(step, note)
    for i = #self._notes, 1, -1 do
      local n = self._notes[i]
      if n.step == step and n.note == note then table.remove(self._notes, i) end
    end
  end
  function track:clearNotes() self._notes, self._length = {}, 0 end
  function track:getLength() return self._length end
  function track:getIndexForStep(step)
    self:_sort()
    for i, n in ipairs(self._notes) do if n.step >= step then return i end end
    return #self._notes + 1
  end
  function track:getNoteAtIndex(i)
    self:_sort()
    local n = self._notes[i]
    if n then return n.step, n.note, n.length, n.velocity end
  end
  function track:_sort()
    if not self._sorted then
      table.sort(self._notes, function(a, b) return a.step < b.step end)
      self._sorted = true
    end
  end
  function track:setInstrument(i) self._instrument = i end
  function track:getInstrument() return self._instrument end
  function track:setMuted(m) self._muted = m end
  function track:isMuted() return self._muted or false end
  function track:getPolyphony() return 1 end
  function track:getNotesActive() return 0 end
  function track:addControlSignal(s) return s end
  function track:getControlSignals() return {} end
  sound._track = track
end

-- Sequences: tracks played against a step clock, from a MIDI file or built
-- by the game. Driven each frame (src/compat.lua's input hook).
do
  local sequence = silentClass({})
  sound.sequence = {}
  local playing = {}

  local function u32(s, i) return (s:byte(i) << 24) | (s:byte(i + 1) << 16) | (s:byte(i + 2) << 8) | s:byte(i + 3) end
  local function u16(s, i) return (s:byte(i) << 8) | s:byte(i + 1) end

  -- A Standard MIDI File: notes per track, in ticks, and the first tempo.
  local function parseMIDI(data)
    if #data < 14 or data:sub(1, 4) ~= "MThd" then return nil end
    local division = u16(data, 13)
    if division & 0x8000 ~= 0 then division = 96 end
    local ntracks = u16(data, 11)
    local pos = 9 + u32(data, 5)
    local tracks, tempo = {}, nil
    for _ = 1, ntracks do
      if pos + 8 > #data + 1 or data:sub(pos, pos + 3) ~= "MTrk" then break end
      local len = u32(data, pos + 4)
      local p, stop = pos + 8, pos + 8 + len
      local tick, status, open, notes = 0, 0, {}, {}
      local function varlen()
        local v = 0
        repeat
          local b = data:byte(p); p = p + 1
          v = (v << 7) | (b & 0x7f)
        until b < 0x80 or p >= stop
        return v
      end
      while p < stop do
        tick = tick + varlen()
        local b = data:byte(p)
        if b >= 0x80 then status = b; p = p + 1 end
        local kind = status & 0xf0
        if status == 0xff then
          local meta = data:byte(p); p = p + 1
          local l = varlen()
          if meta == 0x51 and l == 3 and not tempo then
            tempo = (data:byte(p) << 16) | (data:byte(p + 1) << 8) | data:byte(p + 2)
          end
          p = p + l
        elseif status == 0xf0 or status == 0xf7 then
          p = p + varlen()
        elseif kind == 0x90 or kind == 0x80 then
          local note, vel = data:byte(p), data:byte(p + 1)
          p = p + 2
          local key = (status & 0x0f) * 128 + note
          if kind == 0x90 and vel > 0 then
            if open[key] then
              local n = open[key]
              n.length = max(1, tick - n.step)
            end
            local n = {step = tick, note = note, length = 1, velocity = vel / 127}
            notes[#notes + 1] = n
            open[key] = n
          elseif open[key] then
            open[key].length = max(1, tick - open[key].step)
            open[key] = nil
          end
        elseif kind == 0xc0 or kind == 0xd0 then
          p = p + 1
        else
          p = p + 2
        end
      end
      tracks[#tracks + 1] = notes
      pos = stop
    end
    local stepsPerSecond = division * 1000000 / (tempo or 500000)
    return tracks, stepsPerSecond
  end

  function sound.sequence.new(path)
    local seq = setmetatable({_tracks = {}, _tempo = 4, _step = 0, _loops = 1}, sequence)
    if type(path) == "string" then
      local f = pd.file.open(path, pd.file.kFileRead) or pd.file.open(path .. ".mid", pd.file.kFileRead)
      if f then
        local data = f:read(4 * 1024 * 1024)
        f:close()
        local tracks, tempo = parseMIDI(data or "")
        if tracks then
          seq._tempo = tempo
          for _, notes in ipairs(tracks) do
            if #notes > 0 then
              local t = sound.track.new()
              for _, n in ipairs(notes) do t:addNote(n.step, n.note, n.length, n.velocity) end
              -- Silent until the game gives it an instrument, as on the
              -- Playdate.
              seq._tracks[#seq._tracks + 1] = t
            end
          end
        end
      end
    end
    return seq
  end
  function sequence:getTrackCount() return #self._tracks end
  function sequence:getTrackAtIndex(i) return self._tracks[i] end
  function sequence:setTrackAtIndex(i, t) self._tracks[i] = t end
  function sequence:addTrack(t)
    t = t or sound.track.new()
    self._tracks[#self._tracks + 1] = t
    return t
  end
  function sequence:getLength()
    local n = 0
    for _, t in ipairs(self._tracks) do n = max(n, t:getLength()) end
    return n
  end
  function sequence:setTempo(stepsPerSecond) self._tempo = stepsPerSecond end
  function sequence:getTempo() return self._tempo end
  function sequence:getCurrentStep() return floor(self._step) end
  function sequence:goToStep(step, play)
    self._step = step
    if play then self:play() end
  end
  function sequence:setLoops(a, b, c)
    if b == nil then self._loopStart, self._loopEnd, self._loops = 0, nil, a
    else self._loopStart, self._loopEnd, self._loops = a, b, c or 0 end
  end
  function sequence:getLoops() return self._loops end
  function sequence:play(finishCallback)
    self._finish = finishCallback
    self._playing = true
    self._loopCount = 0
    self._last = native.clock()
    playing[self] = true
  end
  function sequence:stop()
    self._playing = false
    playing[self] = nil
  end
  function sequence:isPlaying() return self._playing or false end
  function sequence:allNotesOff()
    for _, t in ipairs(self._tracks) do
      local i = t:getInstrument()
      if i and i.noteOff then i:noteOff() end
    end
  end

  local function playRange(self, from, to)
    local secondsPerStep = 1 / self._tempo
    for _, t in ipairs(self._tracks) do
      local inst = t:getInstrument()
      if inst and not t._muted then
        t:_sort()
        for _, n in ipairs(t._notes) do
          if n.step >= from and n.step < to then
            inst:playMIDINote(n.note, n.velocity, n.length * secondsPerStep)
          elseif n.step >= to then
            break
          end
        end
      end
    end
  end

  -- Called every frame: advance each playing sequence.
  function sound._q2sequences()
    local now = native.clock()
    for seq in pairs(playing) do
      local from = seq._step
      local to = from + (now - seq._last) / 1000 * seq._tempo
      seq._last = now
      local length = seq._loopEnd or seq:getLength()
      if to >= length and length > 0 then
        playRange(seq, from, length)
        seq._loopCount = seq._loopCount + 1
        if seq._loops == 0 or seq._loopCount < seq._loops then
          seq._step = (seq._loopStart or 0) + (to - length)
          playRange(seq, seq._loopStart or 0, seq._step)
        else
          seq:stop()
          seq._step = 0
          if seq._finish then seq._finish(seq) end
        end
      else
        playRange(seq, from, to)
        seq._step = to
      end
    end
  end
end

sound.micinput = setmetatable({}, {__index = function() return noop end})
sound.micinput.getLevel = zero
sound.micinput.getSource = function() return "headset" end

-- The sound clock (seconds since sound started).
local soundStart = native.clock()
function sound.getCurrentTime() return (native.clock() - soundStart) / 1000 end
function sound.resetTime() soundStart = native.clock() end
function sound.playingSources() return {} end
function sound.getHeadphoneState() return true, false end
function sound.setOutputsActive() end
function sound.addEffect() end
function sound.removeEffect() end
function sound.getDefaultChannel()
  sound._default = sound._default or sound.channel.new()
  return sound._default
end

-- Unknown methods on the C players are quiet rather than fatal.
do
  local registry = debug.getregistry()
  for _, name in ipairs({"q2.sound.sample", "q2.sound.sampleplayer", "q2.sound.fileplayer"}) do
    local mt = registry[name]
    if type(mt) == "table" and type(mt.__index) == "table" then
      local methods = mt.__index
      methods.setVolume = methods.setVolume or noop
      methods.getVolume = methods.getVolume or one
      methods.setRateModulator = methods.setRateModulator or noop
      -- playAt(when, volume, rightVolume, rate): played now (no audio
      -- clock to schedule against).
      local play = methods.play
      if play and name ~= "q2.sound.fileplayer" then
        methods.playAt = function(self, when, volume, right, rate)
          if volume and methods.setVolume and name == "q2.sound.sampleplayer" then
            self:setVolume(volume, right)
          end
          return play(self, 1, rate)
        end
      end
      mt.__index = function(_, key)
        local v = methods[key]
        if v ~= nil then return v end
        return noop
      end
    end
  end
end

---------------------------------------------------------------------------
-- Graphics helpers on top of the C primitives.
---------------------------------------------------------------------------

gfx.kPolygonFillNonZero, gfx.kPolygonFillEvenOdd = 0, 1
gfx.kImageUnflipped, gfx.kImageFlippedX, gfx.kImageFlippedY, gfx.kImageFlippedXY = 0, 1, 2, 3
gfx.font.kLanguageEnglish, gfx.font.kLanguageJapanese = 0, 1
function pd.getSystemLanguage() return gfx.font.kLanguageEnglish end
local fillRule = gfx.kPolygonFillNonZero
function gfx.setPolygonFillRule(rule) fillRule = rule end

-- Drawing colour, for getColor.
do
  local setColor, color = gfx.setColor, gfx.kColorBlack
  function gfx.setColor(c)
    color = c
    return setColor(c)
  end
  function gfx.getColor() return color end
  local setPattern, setDither = gfx.setPattern, gfx.setDitherPattern
  function gfx.setPattern(...) color = gfx.kColorBlack; return setPattern(...) end
  function gfx.setDitherPattern(...) return setDither(...) end
end

-- Draw modes may be named (SDK 2.x).
do
  local modes = {copy = 0, whiteTransparent = 1, blackTransparent = 2, fillWhite = 3,
                 fillBlack = 4, XOR = 5, NXOR = 6, inverted = 7,
                 ["white transparent"] = 1, ["black transparent"] = 2, xor = 5, nxor = 6}
  local setMode = gfx.setImageDrawMode
  function gfx.setImageDrawMode(mode)
    if type(mode) == "string" then mode = modes[mode] or modes[mode:lower()] or 0 end
    return setMode(mode)
  end
end

function gfx.drawPixel(x, y)
  if type(x) ~= "number" then x, y = x.x, x.y end
  gfx.fillRect(x, y, 1, 1)
end

do
  local drawLine = gfx.drawLine
  function gfx.drawLine(a, b, c, d, e)
    if type(a) ~= "number" then return drawLine(a.x1, a.y1, a.x2, a.y2, b) end
    return drawLine(a, b, c, d, e)
  end
end

-- Points of a polygon given as a polygon, points, or numbers.
local function polygonPoints(...)
  local first = ...
  if first ~= nil and type(first) ~= "number" and getmetatable(first) == polygon then
    local xs, ys = {}, {}
    for i = 1, #first._x do xs[i], ys[i] = first._x[i], first._y[i] end
    return xs, ys, first._closed
  end
  local args, xs, ys = {...}, {}, {}
  local i = 1
  while i <= #args do
    if type(args[i]) == "number" then
      xs[#xs + 1], ys[#ys + 1] = args[i], args[i + 1]
      i = i + 2
    else
      xs[#xs + 1], ys[#ys + 1] = args[i].x, args[i].y
      i = i + 1
    end
  end
  return xs, ys, true
end

function gfx.drawPolygon(...)
  local xs, ys, closed = polygonPoints(...)
  local n = #xs
  for i = 1, n - 1 do gfx.drawLine(xs[i], ys[i], xs[i + 1], ys[i + 1]) end
  if closed and n > 2 then gfx.drawLine(xs[n], ys[n], xs[1], ys[1]) end
end

-- Scanline fill: spans between edge crossings at each pixel row's centre.
local function fillPoints(xs, ys, rule)
  local n = #xs
  if n < 3 then return end
  local top, bottom = math.huge, -math.huge
  for i = 1, n do top, bottom = min(top, ys[i]), max(bottom, ys[i]) end
  for y = floor(top), ceil(bottom) - 1 do
    local cy = y + 0.5
    local crossings = {}
    for i = 1, n do
      local j = i % n + 1
      local y1, y2 = ys[i], ys[j]
      if (y1 <= cy and y2 > cy) or (y2 <= cy and y1 > cy) then
        local x = xs[i] + (cy - y1) / (y2 - y1) * (xs[j] - xs[i])
        crossings[#crossings + 1] = {x, y2 > y1 and 1 or -1}
      end
    end
    table.sort(crossings, function(a, b) return a[1] < b[1] end)
    local winding = 0
    for k = 1, #crossings - 1 do
      winding = winding + crossings[k][2]
      local inside
      if rule == gfx.kPolygonFillEvenOdd then inside = k % 2 == 1 else inside = winding ~= 0 end
      if inside then
        local x0, x1 = floor(crossings[k][1] + 0.5), floor(crossings[k + 1][1] + 0.5)
        if x1 > x0 then gfx.fillRect(x0, y, x1 - x0, 1) end
      end
    end
  end
end

function gfx.fillPolygon(...)
  local xs, ys = polygonPoints(...)
  fillPoints(xs, ys, fillRule)
end

function gfx.drawTriangle(x1, y1, x2, y2, x3, y3)
  gfx.drawPolygon(x1, y1, x2, y2, x3, y3)
end
function gfx.fillTriangle(x1, y1, x2, y2, x3, y3)
  fillPoints({x1, x2, x3}, {y1, y2, y3}, gfx.kPolygonFillNonZero)
end

-- Arcs: angles in degrees, 0 at the top, clockwise.
function gfx.drawArc(x, y, radius, startAngle, endAngle)
  if type(x) ~= "number" then
    local a = x
    x, y, radius, startAngle, endAngle = a.x, a.y, a.radius, a.startAngle, a.endAngle
  end
  local sweep = endAngle - startAngle
  while sweep <= 0 do sweep = sweep + 360 end
  if sweep > 360 then sweep = 360 end
  local steps = max(6, ceil(sweep * radius / 90))
  local px, py
  for i = 0, steps do
    local a = rad(startAngle + sweep * i / steps)
    local qx, qy = x + radius * sin(a), y - radius * cos(a)
    if px then gfx.drawLine(px, py, qx, qy) end
    px, py = qx, qy
  end
end

function gfx.drawSineWave(startX, startY, endX, endY, startAmplitude, endAmplitude, period, phaseShift)
  local dx, dy = endX - startX, endY - startY
  local length = sqrt(dx * dx + dy * dy)
  if length == 0 then return end
  local nx, ny = -dy / length, dx / length
  local px, py
  for d = 0, length, 2 do
    local t = d / length
    local amp = startAmplitude + (endAmplitude - startAmplitude) * t
    local o = amp * sin(((d + (phaseShift or 0)) / (period or 20)) * 2 * math.pi)
    local qx, qy = startX + dx * t + nx * o, startY + dy * t + ny * o
    if px then gfx.drawLine(px, py, qx, qy) end
    px, py = qx, qy
  end
end

-- Perlin noise (Ken Perlin's improved noise), values 0..1 as the SDK gives.
do
  local p = {}
  local perm = {151,160,137,91,90,15,131,13,201,95,96,53,194,233,7,225,140,36,103,30,69,142,
    8,99,37,240,21,10,23,190,6,148,247,120,234,75,0,26,197,62,94,252,219,203,117,35,11,32,57,
    177,33,88,237,149,56,87,174,20,125,136,171,168,68,175,74,165,71,134,139,48,27,166,77,146,
    158,231,83,111,229,122,60,211,133,230,220,105,92,41,55,46,245,40,244,102,143,54,65,25,63,
    161,1,216,80,73,209,76,132,187,208,89,18,169,200,196,135,130,116,188,159,86,164,100,109,
    198,173,186,3,64,52,217,226,250,124,123,5,202,38,147,118,126,255,82,85,212,207,206,59,227,
    47,16,58,17,182,189,28,42,223,183,170,213,119,248,152,2,44,154,163,70,221,153,101,155,167,
    43,172,9,129,22,39,253,19,98,108,110,79,113,224,232,178,185,112,104,218,246,97,228,251,34,
    242,193,238,210,144,12,191,179,162,241,81,51,145,235,249,14,239,107,49,192,214,31,181,199,
    106,157,184,84,204,176,115,121,50,45,127,4,150,254,138,236,205,93,222,114,67,29,24,72,243,
    141,128,195,78,66,215,61,156,180}
  for i = 0, 511 do p[i] = perm[(i % 256) + 1] end
  local function fade(t) return t * t * t * (t * (t * 6 - 15) + 10) end
  local function lerp(t, a, b) return a + t * (b - a) end
  local function grad(hash, x, y, z)
    local h = hash & 15
    local u = h < 8 and x or y
    local v = h < 4 and y or ((h == 12 or h == 14) and x or z)
    return ((h & 1) == 0 and u or -u) + ((h & 2) == 0 and v or -v)
  end
  local function noise(x, y, z, rep)
    local function wrap(v) if rep and rep > 0 then return v % rep end return v end
    local xi, yi, zi = floor(x), floor(y), floor(z)
    local xf, yf, zf = x - xi, y - yi, z - zi
    local X0, Y0, Z0 = wrap(xi) & 255, wrap(yi) & 255, wrap(zi) & 255
    local X1, Y1, Z1 = wrap(xi + 1) & 255, wrap(yi + 1) & 255, wrap(zi + 1) & 255
    local u, v, w = fade(xf), fade(yf), fade(zf)
    local aa, ab = p[p[X0] + Y0], p[p[X0] + Y1]
    local ba, bb = p[p[X1] + Y0], p[p[X1] + Y1]
    local r = lerp(w,
      lerp(v, lerp(u, grad(p[aa + Z0], xf, yf, zf), grad(p[ba + Z0], xf - 1, yf, zf)),
              lerp(u, grad(p[ab + Z0], xf, yf - 1, zf), grad(p[bb + Z0], xf - 1, yf - 1, zf))),
      lerp(v, lerp(u, grad(p[aa + Z1], xf, yf, zf - 1), grad(p[ba + Z1], xf - 1, yf, zf - 1)),
              lerp(u, grad(p[ab + Z1], xf, yf - 1, zf - 1), grad(p[bb + Z1], xf - 1, yf - 1, zf - 1))))
    return r
  end
  function gfx.perlin(x, y, z, rep, octaves, persistence)
    octaves = octaves or 1
    persistence = persistence or 0.5
    local total, frequency, amplitude, maxValue = 0, 1, 1, 0
    for _ = 1, octaves do
      total = total + noise(x * frequency, y * frequency, z * frequency,
                            rep and rep > 0 and rep * frequency or 0) * amplitude
      maxValue = maxValue + amplitude
      amplitude = amplitude * persistence
      frequency = frequency * 2
    end
    return (total / maxValue + 1) / 2
  end
  function gfx.perlinArray(count, x, dx, y, dy, z, dz, rep, octaves, persistence)
    local out = {}
    for i = 0, count - 1 do
      out[i + 1] = gfx.perlin(x + dx * i, (y or 0) + (dy or 0) * i, (z or 0) + (dz or 0) * i,
                              rep, octaves, persistence)
    end
    return out
  end
end

-- Images.
do
  local image = gfx.image
  local getPixel = image.sample or image.getPixel
  function image:sample(x, y) return getPixel(self, floor(x), floor(y)) end
  -- Paths as written in the source (with .png, or an imagetable's
  -- -table-W-H suffix) name what pdc compiled.
  local function variants(path)
    local list = {path}
    local base = path:gsub("%.png$", ""):gsub("%.gif$", "")
    if base ~= path then list[#list + 1] = base end
    local untabled = base:gsub("%-table%-%d+%-%d+$", "")
    if untabled ~= base then list[#list + 1] = untabled end
    return list
  end
  local newImage = image.new
  function image.new(a, b, ...)
    -- An empty line of text measures 0 wide (Propeller Rat sizes its
    -- dialog image so): a zero size makes a 1-pixel image, not an error.
    if a == 0 and type(b) == "number" then a = 1 end
    if b == 0 and type(a) == "number" then b = 1 end
    if type(a) == "number" and type(b) == "number" then
      local ok, img = pcall(newImage, a, b, ...)
      if ok then return img end
      error(string.format("%s (%s x %s)", tostring(img), tostring(a), tostring(b)), 2)
    end
    if type(a) ~= "string" then return newImage(a, b, ...) end
    local rest = {b, ...}
    for _, path in ipairs(variants(a)) do
      local img, err = newImage(path, table.unpack(rest))
      if img then return img, err end
    end
    return nil, "could not load " .. a
  end
  local imagetable = gfx.imagetable
  local newTable = imagetable.new
  function imagetable.new(a, ...)
    if type(a) ~= "string" then return newTable(a, ...) end
    for _, path in ipairs(variants(a)) do
      local t, err = newTable(path, ...)
      if t then return t, err end
    end
    return nil, "could not load " .. a
  end
  function image:drawCentered(x, y, flip)
    local w, h = self:getSize()
    self:draw(x - w / 2, y - h / 2, flip)
  end
  function image:drawAnchored(x, y, ax, ay, flip)
    local w, h = self:getSize()
    self:draw(x - w * ax, y - h * ay, flip)
  end
  function image:drawTiled(x, y, w, h, flip)
    if type(x) ~= "number" then x, y, w, h, flip = x.x, x.y, x.width, x.height, y end
    local iw, ih = self:getSize()
    if iw <= 0 or ih <= 0 then return end
    gfx.pushContext()
    local ox, oy = gfx.getDrawOffset()
    local cx, cy, cw, ch = gfx.getScreenClipRect()
    local kx, ky, kw, kh = intersectRect(x + ox, y + oy, w, h, cx, cy, cw, ch)
    if kx then
      gfx.setScreenClipRect(kx, ky, kw, kh)
      for ty = y, y + h - 1, ih do
        for tx = x, x + w - 1, iw do self:draw(tx, ty, flip) end
      end
    end
    gfx.popContext()
  end
  function image:vcrPauseFilterImage() return self:copy() end
  function image:drawWithTransform(xform, x, y)
    self:transformedImage(xform):drawCentered(x, y)
  end
  function image:drawBlurred(x, y, radius, numPasses, ditherType, flip, xPhase, yPhase)
    self:blurredImage(radius, numPasses, ditherType, false, xPhase, yPhase):draw(x, y, flip)
  end
  function gfx.imageSizeAtPath(path)
    local img = image.new(path)
    if img then return img:getSize() end
    return nil
  end
end

-- Text.
gfx.kTextAlignment = gfx.kTextAlignment or {left = 0, right = 1, center = 2}
kTextAlignment = kTextAlignment or gfx.kTextAlignment
do
  local systemFont = gfx.getFont()
  function gfx.getSystemFont(variant) return systemFont end
  gfx.font.kVariantNormal, gfx.font.kVariantBold, gfx.font.kVariantItalic = 0, 1, 2
  function gfx.font.newFamily(paths)
    local family = {}
    for variant, path in pairs(paths or {}) do family[variant] = gfx.font.new(path) end
    return family
  end
  function gfx.setFontFamily(family)
    if family and family[gfx.font.kVariantNormal] then gfx.setFont(family[gfx.font.kVariantNormal]) end
  end
  if not gfx.drawTextAligned then
    function gfx.drawTextAligned(text, x, y, alignment, leading)
      text = tostring(text)
      local w = gfx.getTextSize(text)
      if alignment == gfx.kTextAlignment.right then x = x - w
      elseif alignment == gfx.kTextAlignment.center then x = x - w / 2 end
      return gfx.drawText(text, x, y)
    end
  end
  if not gfx.getTextSizeForMaxWidth then
    function gfx.getTextSizeForMaxWidth(text, maxWidth, leading, font)
      local width, lines, line = 0, 0, ""
      local _, lineHeight = gfx.getTextSize("Ag")
      for word in tostring(text):gmatch("%S+") do
        local try = line == "" and word or line .. " " .. word
        if gfx.getTextSize(try) > maxWidth and line ~= "" then
          width = max(width, gfx.getTextSize(line))
          lines, line = lines + 1, word
        else
          line = try
        end
      end
      if line ~= "" then width, lines = max(width, gfx.getTextSize(line)), lines + 1 end
      return width, lines * (lineHeight + (leading or 0))
    end
  end
  function gfx.imageWithText(text, maxWidth, maxHeight, backgroundColor, leading, truncator, alignment, font)
    text = tostring(text)
    local previous = gfx.getFont()
    if font then gfx.setFont(font) end
    local w, h = gfx.getTextSize(text)
    if maxWidth and w > maxWidth then w, h = gfx.getTextSizeForMaxWidth(text, maxWidth, leading) end
    if maxHeight and h > maxHeight then h = maxHeight end
    w, h = max(1, ceil(w)), max(1, ceil(h))
    local img = gfx.image.new(w, h, backgroundColor or gfx.kColorClear)
    gfx.pushContext(img)
    if maxWidth then
      gfx.drawTextInRect(text, 0, 0, w, h, leading, truncator, alignment)
    else
      gfx.drawText(text, 0, 0)
    end
    gfx.popContext()
    if font then gfx.setFont(previous) end
    return img
  end
end

-- Stencils from patterns.
function gfx.clearStencilImage() return gfx.clearStencil() end
function gfx.setStencilPattern(pattern, ditherType)
  if type(pattern) == "number" then
    -- a level (0..1) and a dither type: let the dither code make the rows
    local img = gfx.image.new(8, 8, gfx.kColorWhite)
    gfx.pushContext(img)
    gfx.setDitherPattern(1 - pattern, ditherType)
    gfx.fillRect(0, 0, 8, 8)
    gfx.popContext()
    return gfx.setStencilImage(img, true)
  end
  local rows = pattern
  local img = gfx.image.new(8, 8, gfx.kColorBlack)
  gfx.pushContext(img)
  gfx.setColor(gfx.kColorWhite)
  for y = 0, 7 do
    local row = rows[y + 1] or 0
    for x = 0, 7 do
      if row & (0x80 >> x) ~= 0 then gfx.fillRect(x, y, 1, 1) end
    end
  end
  gfx.popContext()
  return gfx.setStencilImage(img, true)
end

-- Pixel-exact overlap of two images, each drawn at a place with a flip.
function gfx.checkAlphaCollision(image1, x1, y1, flip1, image2, x2, y2, flip2)
  local w1, h1 = image1:getSize()
  local w2, h2 = image2:getSize()
  local ix, iy, iw, ih = intersectRect(x1, y1, w1, h1, x2, y2, w2, h2)
  if not ix then return false end
  local function opaque(img, w, h, flip, x, y)
    if flip == 1 or flip == 3 then x = w - 1 - x end
    if flip == 2 or flip == 3 then y = h - 1 - y end
    return img:sample(x, y) ~= gfx.kColorClear
  end
  for y = floor(iy), floor(iy + ih) - 1 do
    for x = floor(ix), floor(ix + iw) - 1 do
      if opaque(image1, w1, h1, flip1 or 0, x - floor(x1), y - floor(y1)) and
         opaque(image2, w2, h2, flip2 or 0, x - floor(x2), y - floor(y2)) then
        return true
      end
    end
  end
  return false
end

-- Tilemaps.
do
  local tilemap = gfx.tilemap
  function tilemap:getTileAtPosition(x, y)
    local tiles, width = self:getTiles()
    if not tiles or x < 1 or y < 1 or x > width then return nil end
    return tiles[(y - 1) * width + x]
  end
  function tilemap:setTileAtPosition(x, y, index)
    local tiles, width = self:getTiles()
    if not tiles or x < 1 or y < 1 or x > width then return end
    tiles[(y - 1) * width + x] = index
    self:setTiles(tiles, width)
  end
  function tilemap:setSize(width, height)
    local tiles = {}
    for i = 1, width * height do tiles[i] = 0 end
    self:setTiles(tiles, width)
  end
end

-- Menu items: titles readable back.
do
  local getSystemMenu = pd.getSystemMenu
  local menu
  function pd.getSystemMenu()
    if menu then return menu end
    menu = getSystemMenu()
    local items = {}
    -- kind: "plain", "check" (value true/false) or "options" (a list).
    local function wrap(add, kind)
      return function(self, title, a, b, c)
        local item = add(self, title, a, b, c)
        if type(item) ~= "table" then item = {} end
        local options, value, callback
        if kind == "plain" then callback = a
        elseif kind == "check" then value, callback = a and true or false, b
        else options, value, callback = a or {}, b or (a and a[1]), c end
        item.getTitle = function() return title end
        item.setTitle = function(_, t) title = t end
        item.getValue = function() return value end
        item.setValue = function(_, v) value = v end
        item.setCallback = function(_, f) callback = f end
        item._choose = function()
          if kind == "check" then value = not value
          elseif kind == "options" and #options > 0 then
            local at = table.indexOfElement(options, value) or 0
            value = options[at % #options + 1]
          end
          if callback then
            if kind == "plain" then callback() else callback(value) end
          end
        end
        item._label = function()
          if kind == "check" then return title .. (value and ": ON" or ": OFF") end
          if kind == "options" then return title .. ": " .. tostring(value) end
          return title
        end
        items[#items + 1] = item
        return item
      end
    end
    function pd._q2menuLabels()
      local labels = {}
      for i = 1, math.min(3, #items) do labels[i] = items[i]._label() end
      return labels
    end
    function pd._q2menuSelect(i)
      if items[i] then items[i]._choose() end
    end
    menu.addMenuItem = wrap(menu.addMenuItem, "plain")
    menu.addCheckmarkMenuItem = wrap(menu.addCheckmarkMenuItem, "check")
    menu.addOptionsMenuItem = wrap(menu.addOptionsMenuItem, "options")
    menu.getMenuItems = function() return items end
    local removeAll = menu.removeAllMenuItems
    menu.removeAllMenuItems = function(...) items = {}; return removeAll(...) end
    local remove = menu.removeMenuItem
    menu.removeMenuItem = function(self, item)
      for i, v in ipairs(items) do if v == item then table.remove(items, i) break end end
      return remove(self, item)
    end
    return menu
  end
end

---------------------------------------------------------------------------
-- playdate.pathfinder: graphs and A*.
---------------------------------------------------------------------------

do
  local pathfinder = {}
  pd.pathfinder = pathfinder
  local nodeClass, graphClass = {}, {}
  nodeClass.__index, graphClass.__index = nodeClass, graphClass

  local function newNode(id, x, y)
    return setmetatable({id = id, x = x or 0, y = y or 0, _links = {}}, nodeClass)
  end
  function nodeClass:addConnection(node, weight, addReverse)
    self._links[#self._links + 1] = {node = node, weight = weight or 1}
    if addReverse then node._links[#node._links + 1] = {node = self, weight = weight or 1} end
  end
  function nodeClass:addConnections(nodes, weights, addReverse)
    for i, n in ipairs(nodes) do self:addConnection(n, weights and weights[i] or 1, addReverse) end
  end
  function nodeClass:addConnectionToNodeWithXY(x, y, weight, addReverse)
    local n = self._graph and self._graph:nodeWithXY(x, y)
    if n then self:addConnection(n, weight, addReverse) end
  end
  function nodeClass:connectedNodes()
    local out = {}
    for _, l in ipairs(self._links) do out[#out + 1] = l.node end
    return out
  end
  function nodeClass:removeConnection(node, removeReverse)
    for i = #self._links, 1, -1 do if self._links[i].node == node then table.remove(self._links, i) end end
    if removeReverse then node:removeConnection(self) end
  end
  function nodeClass:removeAllConnections(removeIncoming)
    if removeIncoming and self._graph then
      for _, n in ipairs(self._graph._nodes) do n:removeConnection(self) end
    end
    self._links = {}
  end
  function nodeClass:setXY(x, y) self.x, self.y = x, y end

  pathfinder.graph = {}
  pathfinder.node = nodeClass
  function pathfinder.graph.new(nodeCount, coordinates)
    local g = setmetatable({_nodes = {}, _byId = {}}, graphClass)
    for i = 1, nodeCount or 0 do
      local c = coordinates and coordinates[i]
      g:addNewNode(i, c and c[1], c and c[2])
    end
    return g
  end
  -- Every cell is a node; only included ones (all, without the list) are
  -- connected to their included neighbours.
  function pathfinder.graph.new2DGrid(width, height, allowDiagonals, includedNodes)
    local g = setmetatable({_nodes = {}, _byId = {}, _w = width, _h = height}, graphClass)
    local function included(x, y)
      return includedNodes == nil or includedNodes[(y - 1) * width + x] == 1
    end
    for y = 1, height do
      for x = 1, width do g:addNewNode((y - 1) * width + x, x, y) end
    end
    for y = 1, height do
      for x = 1, width do
        if included(x, y) then
          local n = g._byId[(y - 1) * width + x]
          for dy = -1, 1 do
            for dx = -1, 1 do
              local nx, ny = x + dx, y + dy
              if (dx ~= 0 or dy ~= 0) and (allowDiagonals or dx == 0 or dy == 0) and
                 nx >= 1 and nx <= width and ny >= 1 and ny <= height and included(nx, ny) then
                n:addConnection(g._byId[(ny - 1) * width + nx], (dx ~= 0 and dy ~= 0) and 14 or 10)
              end
            end
          end
        end
      end
    end
    return g
  end
  function graphClass:addNewNode(id, x, y, connectedNodes, weights, addReverse)
    local n = newNode(id, x, y)
    n._graph = self
    self._nodes[#self._nodes + 1] = n
    self._byId[id] = n
    if connectedNodes then n:addConnections(connectedNodes, weights, addReverse) end
    return n
  end
  function graphClass:addNewNodes(count)
    local out = {}
    for _ = 1, count do out[#out + 1] = self:addNewNode(#self._nodes + 1) end
    return out
  end
  function graphClass:addNode(node, connectedNodes, weights, addReverse)
    node._graph = self
    self._nodes[#self._nodes + 1] = node
    self._byId[node.id] = node
    if connectedNodes then node:addConnections(connectedNodes, weights, addReverse) end
  end
  function graphClass:addNodes(nodes) for _, n in ipairs(nodes) do self:addNode(n) end end
  function graphClass:allNodes() return self._nodes end
  function graphClass:nodeWithID(id) return self._byId[id] end
  function graphClass:nodeWithXY(x, y)
    if self._w and x >= 1 and y >= 1 and x <= self._w and y <= self._h then
      local n = self._byId[(y - 1) * self._w + x]
      if n and n.x == x and n.y == y then return n end
    end
    for _, n in ipairs(self._nodes) do if n.x == x and n.y == y then return n end end
    return nil
  end
  function graphClass:removeNode(node)
    for i, n in ipairs(self._nodes) do if n == node then table.remove(self._nodes, i) break end end
    self._byId[node.id] = nil
    for _, n in ipairs(self._nodes) do n:removeConnection(node) end
  end
  function graphClass:removeNodeWithXY(x, y)
    local n = self:nodeWithXY(x, y)
    if n then self:removeNode(n) end
  end
  function graphClass:removeNodeWithID(id)
    local n = self._byId[id]
    if n then self:removeNode(n) end
  end
  function graphClass:addConnections(connections)
    for id, list in pairs(connections) do
      local n = self._byId[id]
      for i = 1, #list, 2 do
        local other = self._byId[list[i]]
        if n and other then n:addConnection(other, list[i + 1]) end
      end
    end
  end
  function graphClass:addConnectionToNodeWithID(fromID, toID, weight, addReverse)
    local a, b = self._byId[fromID], self._byId[toID]
    if a and b then a:addConnection(b, weight, addReverse) end
  end
  function graphClass:removeAllConnections()
    for _, n in ipairs(self._nodes) do n._links = {} end
  end
  function graphClass:removeAllConnectionsFromNodeWithID(id, removeIncoming)
    local n = self._byId[id]
    if n then n:removeAllConnections(removeIncoming) end
  end
  function graphClass:setXYForNodeWithID(id, x, y)
    local n = self._byId[id]
    if n then n:setXY(x, y) end
  end

  local function manhattan(a, b) return (abs(a.x - b.x) + abs(a.y - b.y)) * 10 end
  function graphClass:findPath(start, goal, heuristic, findPathToGoalAdjacentNodes)
    heuristic = heuristic or manhattan
    local open, came, g, f = {start}, {}, {[start] = 0}, {[start] = heuristic(start, goal)}
    local inOpen = {[start] = true}
    local goals = {[goal] = true}
    if findPathToGoalAdjacentNodes then
      for _, l in ipairs(goal._links) do goals[l.node] = true end
    end
    while #open > 0 do
      local best, bi = nil, nil
      for i, n in ipairs(open) do
        if best == nil or f[n] < f[best] then best, bi = n, i end
      end
      if goals[best] then
        local path = {best}
        while came[best] do best = came[best]; table.insert(path, 1, best) end
        return path
      end
      table.remove(open, bi)
      inOpen[best] = nil
      for _, l in ipairs(best._links) do
        local n = l.node
        local tentative = g[best] + l.weight
        if g[n] == nil or tentative < g[n] then
          came[n], g[n] = best, tentative
          f[n] = tentative + heuristic(n, goal)
          if not inOpen[n] then open[#open + 1] = n; inOpen[n] = true end
        end
      end
    end
    return nil
  end
  function graphClass:findPathWithIDs(startID, goalID, heuristic, adjacent)
    local a, b = self._byId[startID], self._byId[goalID]
    if not (a and b) then return nil end
    local path = self:findPath(a, b, heuristic, adjacent)
    if not path then return nil end
    local ids = {}
    for i, n in ipairs(path) do ids[i] = n.id end
    return ids
  end
end


-- Q2_DEBUG_SPRITES: count drawing calls, for the compatibility report.
if native.env("Q2_DEBUG_SPRITES") then
  pd._q2calls = {}
  local function counted(tbl, name, label)
    local fn = tbl[name]
    if type(fn) ~= "function" then return end
    tbl[name] = function(...)
      pd._q2calls[label] = (pd._q2calls[label] or 0) + 1
      return fn(...)
    end
  end
  for _, n in ipairs({"fillRect", "drawRect", "drawLine", "drawPolygon", "fillPolygon", "drawText",
                      "drawCircleAtPoint", "fillCircleAtPoint", "drawEllipseInRect", "clear",
                      "setColor", "setLineWidth", "drawPixel", "fillTriangle"}) do
    counted(gfx, n, n)
  end
  counted(gfx.image, "draw", "image:draw")
  counted(gfx.image, "drawRotated", "image:drawRotated")
end
