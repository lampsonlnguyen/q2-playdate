"""Lua sound smoke test: playdate.sound.sample, sampleplayer and fileplayer
on a .pda sample and a .wav file, run headless (the mix advances each
frame without an audio device, so sounds end and callbacks run).

Usage: python3 tests/sound_smoke.py build/luac build/host/q2-playdate [qemu-mipsel]
"""
import math
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from smoke import entry  # noqa: E402


def tone(frames):
    return b"".join(struct.pack("<h", int(8000 * math.sin(i / 8))) for i in range(frames))


def pda(frames):
    # "Playdate AUD", u24 rate, u8 format (2 = 16-bit mono), then PCM.
    return b"Playdate AUD" + struct.pack("<I", 44100 | 2 << 24) + tone(frames)


def wav(frames):
    data = tone(frames)
    fmt = struct.pack("<HHIIHH", 1, 1, 22050, 44100, 2, 16)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(data)) + data
    return b"RIFF" + struct.pack("<I", len(body)) + body


MAIN = r'''
local snd = playdate.sound
local s = snd.sample.new("sfx/beep")
assert(s and math.abs(s:getLength() - 100 / 44100) < 1e-6 and s:getSampleRate() == 44100, "sample")
local missing, err = snd.sample.new("nothing")
assert(missing and missing:getLength() == 0 and err, "missing sample")
local p = snd.sampleplayer.new(s)
done = nil
p:setFinishCallback(function(player, arg) done = player == p and arg end, "finished")
assert(p:play() and p:isPlaying(), "sampleplayer plays")
assert(p:getSample() == s and p:getLength() > 0, "sampleplayer sample")
local q = snd.sampleplayer.new("sfx/beep")
assert(q:getLength() > 0, "sampleplayer from a path")
f = snd.fileplayer.new("music")
assert(f and math.abs(f:getLength() - 1.0) < 1e-6, "fileplayer length " .. tostring(f and f:getLength()))
f:setVolume(0.5, 0.25)
local l, r = f:getVolume()
assert(l == 0.5 and r == 0.25, "volume")
assert(f:play(0) and f:isPlaying(), "fileplayer loops")
f:setOffset(0.5)
assert(math.abs(f:getOffset() - 0.5) < 0.01, "offset")
assert(not snd.fileplayer.new():play(), "empty fileplayer")
assert(s:play(), "sample:play")
frames = 0
function playdate.update()
    frames = frames + 1
    if frames == 4 then
        assert(done == "finished" and not p:isPlaying(), "finish callback " .. tostring(done))
        assert(f:isPlaying(), "a looping file keeps playing")
        f:stop()
        assert(not f:isPlaying(), "stop")
        print("sound ok")
    end
end
'''


def main():
    luac, runner, *prefix = sys.argv[1:]
    with tempfile.TemporaryDirectory() as tmp:
        work = pathlib.Path(tmp)
        bundle = work / "Sound.pdx"
        (bundle / "sfx").mkdir(parents=True)
        (bundle / "sfx/beep.pda").write_bytes(pda(100))
        (bundle / "music.wav").write_bytes(wav(22050))
        (work / "main.lua").write_text(MAIN)
        subprocess.run([luac, "-o", str(work / "main.luac"), str(work / "main.lua")], check=True)
        chunk = (work / "main.luac").read_bytes()
        (bundle / "main.pdz").write_bytes(b"Playdate PDZ" + bytes(4) + entry(b"main", 1, chunk))
        env = dict(os.environ, Q2_CARD_ROOT=str(work / "card"))
        result = subprocess.run([*prefix, runner, str(bundle)], env=env, capture_output=True,
                                text=True, timeout=60)
        assert result.returncode == 0 and "sound ok" in result.stdout, result
    print("Lua sound smoke test passed")


if __name__ == "__main__":
    main()
