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
function pd._q2input(down, pressed, released, crank)
  current = down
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
