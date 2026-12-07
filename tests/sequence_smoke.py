"""MIDI sequence smoke test: a sequence loaded from a .mid file plays its
notes on the instrument a track is given, then calls its finish callback.

Usage: python3 tests/sequence_smoke.py build/luac build/host/q2-playdate [qemu-mipsel ...]
"""
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from smoke import entry  # noqa: E402

GAME = r'''
local snd = playdate.sound
local seq = snd.sequence.new("song.mid")
assert(seq:getTrackCount() == 1, "tracks " .. seq:getTrackCount())
assert(seq:getLength() == 192, "length " .. seq:getLength())
assert(math.abs(seq:getTempo() - 384) < 1e-6, "tempo " .. seq:getTempo())
local synth = snd.synth.new(snd.kWaveSquare)
local notes = {}
local play = synth.playNote
synth.playNote = function(self, hz, ...)
  notes[#notes + 1] = math.floor(hz + 0.5)
  return play(self, hz, ...)
end
seq:getTrackAtIndex(1):setInstrument(snd.instrument.new(synth))
seq:play(function() print("DONE " .. table.concat(notes, ",")) end)
-- Frames run faster than real time headless: let each take 40 ms.
function playdate.update()
  local t = snd.getCurrentTime()
  while snd.getCurrentTime() - t < 0.04 do end
end
'''


def midi():
    def var(n):
        out = [n & 0x7f]
        n >>= 7
        while n:
            out.insert(0, (n & 0x7f) | 0x80)
            n >>= 7
        return bytes(out)
    events = var(0) + b"\xff\x51\x03" + (250000).to_bytes(3, "big")  # 240 bpm
    for note in (60, 64, 67, 72):
        events += var(0) + bytes([0x90, note, 100]) + var(48) + bytes([0x80, note, 0])
    events += var(0) + b"\xff\x2f\x00"
    return (b"MThd" + struct.pack(">IHHH", 6, 0, 1, 96) + b"MTrk" +
            struct.pack(">I", len(events)) + events)


def main():
    luac, runner, *wrapper = sys.argv[1:]
    with tempfile.TemporaryDirectory() as temp:
        bundle = pathlib.Path(temp) / "seq.pdx"
        bundle.mkdir()
        (bundle / "song.mid").write_bytes(midi())
        (bundle / "main.lua").write_text(GAME)
        subprocess.run([luac, "-o", bundle / "main.luac", bundle / "main.lua"], check=True)
        (bundle / "main.pdz").write_bytes(b"Playdate PDZ" + bytes(4) +
                                          entry(b"main", 1, (bundle / "main.luac").read_bytes()))
        result = subprocess.run([*wrapper, runner, bundle], capture_output=True, text=True,
                                timeout=120, env=dict(os.environ, Q2_FRAMES="40"))
        out = result.stdout + result.stderr
        assert result.returncode == 0, out
        done = next((l for l in out.splitlines() if l.startswith("DONE ")), None)
        assert done == "DONE 262,330,392,523", out
    print("Sequence smoke test passed")


if __name__ == "__main__":
    main()
