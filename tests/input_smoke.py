"""Input and system smoke test: button callbacks, input handlers, the crank,
playdate.stop/start, the runtime's table helpers.

Usage: python3 tests/input_smoke.py build/luac build/host/q2-playdate [qemu-mipsel ...]
"""
import os
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from smoke import entry  # noqa: E402

GAME = r'''
local log = {}
local function note(s) log[#log + 1] = s end
function playdate.AButtonDown() note("A down") end
function playdate.AButtonUp() note("A up") end
function playdate.AButtonHeld() note("A held") end
function playdate.upButtonDown() note("up down (base)") end
function playdate.cranked(change, accelerated)
  assert(change > 0 and accelerated >= change, "cranked " .. tostring(change))
  note("cranked")
end
local masked = {upButtonDown = function() note("up down (handler)") end}
local passing = {BButtonDown = function() note("B down (handler)") end}
local frame = 0
function playdate.update()
  frame = frame + 1
  if frame == 2 then playdate.inputHandlers.push(passing) end
  if frame == 50 then playdate.inputHandlers.push(masked, true) end
  if frame == 60 then
    local state = playdate.getButtonState()
    assert(state & playdate.kButtonUp ~= 0, "button state " .. state)
  end
  if frame == 70 then playdate.inputHandlers.pop() end
  if frame == 79 then print("LOG " .. table.concat(log, ",")) end
  if frame == 80 then
    -- cranked() took this frame's turn already
    assert(playdate.getCrankChange() == 0)
    local position = playdate.getCrankPosition()
    assert(position > 0 and position < 360, "position " .. position)
    assert(playdate.isCrankDocked() == false)
    local t = {1, 2, 3, x = 4}
    local a, h = table.getsize(t)
    assert(a == 3 and h == 1)
    assert(table.indexOfElement(t, 3) == 3)
    local copy = table.deepcopy({a = {b = 1}})
    assert(copy.a.b == 1)
    assert(table.shallowcopy(t).x == 4)
    local g = playdate.getGMTTime()
    assert(g.year >= 2024)
    local back = playdate.GMTTimeFromEpoch(playdate.epochFromGMTTime(g))
    assert(back.hour == g.hour and back.minute == g.minute, "GMT round trip")
    playdate.stop()
    stopAt = frame
  end
  if frame > 80 then error("update ran while stopped") end
end
'''

EXPECT = ["A down", "A held", "A up", "B down (handler)", "up down (base)",
          "up down (handler)", "cranked"]


def main():
    luac, runner, *wrapper = sys.argv[1:]
    with tempfile.TemporaryDirectory() as temp:
        bundle = pathlib.Path(temp) / "input.pdx"
        bundle.mkdir()
        source = bundle / "main.lua"
        source.write_text(GAME)
        bytecode = bundle / "main.luac"
        subprocess.run([luac, "-o", bytecode, source], check=True)
        header = b"Playdate PDZ" + bytes(4)
        (bundle / "main.pdz").write_bytes(header + entry(b"main", 1, bytecode.read_bytes()))
        # A down at 10, up at 45; B at 20; up at 30 (base) and again at 55,
        # under the masking handler. The crank turns every frame. (A held
        # needs a second of real time, which a headless run doesn't take.)
        env = dict(os.environ, Q2_FRAMES="120", Q2_CRANK="5",
                   Q2_BUTTONS="10:32,20:48,22:32,30:36,32:32,45:0,55:4,62:0")
        result = subprocess.run([*wrapper, runner, bundle], capture_output=True, text=True,
                                timeout=60, env=env)
        out = result.stdout + result.stderr
        assert result.returncode == 0, out
        line = next((l for l in out.splitlines() if l.startswith("LOG ")), None)
        assert line, out
        events = line[4:].split(",")
        for want in EXPECT:
            if want != "A held":
                assert want in events, (want, events)
        assert events.index("A down") < events.index("A up"), events
        assert "up down (base)" in events and "up down (handler)" in events, events
        # The masked handler hid the base upButtonDown at frame 55.
        assert events.count("up down (base)") == 1, events
    print("Input smoke test passed")


if __name__ == "__main__":
    main()
