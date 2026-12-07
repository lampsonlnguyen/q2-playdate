"""Compatibility sweep: real Playdate games built with the real SDK, run headless.

Builds the Playdate SDK's Lua examples and a list of open-source games from
GitHub with pdc (and C games with the SDK's makefiles), runs each in
q2-playdate for some seconds of frames with buttons pressed and the crank
turning, and reports which run, which stop with an error (and where), and
which leave a blank screen. Report only: always exits 0.

Usage: python3 tests/compat.py SDK_PATH path/to/q2-playdate OUT_DIR [wrapper...]
"""
import os
import pathlib
import re
import shutil
import subprocess
import sys

# name, repository, folder with the game's main.lua (or Makefile for C)
GAMES = [
    ("BrickCrusher2020", "aliasaria/BrickCrusher2020", "Source"),
    ("Celeste", "hteumeuleu/celeste", "Source"),
    ("Playorama", "hteumeuleu/playorama", "Source"),
    ("PlayBook", "IdreesInc/PlayBook", "source"),
    ("PropellerRat", "SquidGodDev/propeller-rat", "source"),
    ("CoreFault", "SquidGodDev/core-fault", "."),
    ("KingsDungeon", "SquidGodDev/the-kings-dungeon", "."),
    ("Template", "SquidGodDev/playdate-template", "source"),
    ("PDSnake", "brettchalupa/pdsnake", "source"),
    ("PlaydateJam", "carmon/playdate_jam", "source"),
    ("Friction", "notpeter/playdate-friction", "src"),
    ("Etiquette", "neil-morrison44/playdate_jam_etiquette", "src"),
    ("Playlate", "downie/playlate", "source"),
    ("Gallery", "artsy/hack-playdate-gallery", "source"),
    ("PlaynoteStudio", "jaames/playnote-studio", "Source"),
    ("FactoryFarming", "timboe/FactoryFarming", "make"),
]


def button_script(frames):
    """A at the start screens, then movement, B, A again: enough to get
    past most title screens and into play."""
    events = []
    t = 20
    pattern = [(32, 4), (0, 25), (32, 4), (0, 25), (2, 30), (0, 5), (1, 30), (0, 5),
               (4, 15), (0, 5), (8, 15), (0, 5), (16, 4), (0, 20), (32, 4), (0, 40)]
    while t < frames:
        for mask, length in pattern:
            events.append("%d:%d" % (t, mask))
            t += length
    return ",".join(events)


def build_lua(sdk, source, bundle):
    run = subprocess.run([str(sdk / "bin/pdc"), "-sdkpath", str(sdk), str(source), str(bundle)],
                         capture_output=True, text=True, timeout=600)
    return run.returncode == 0 and (bundle / "main.pdz").exists(), (run.stdout + run.stderr)[-600:]


def build_c(sdk, work):
    env = dict(os.environ, PLAYDATE_SDK_PATH=str(sdk))
    run = subprocess.run(["make", "-j2"], cwd=work, env=env, capture_output=True, text=True,
                         timeout=900)
    bundles = [p for p in work.glob("*.pdx") if (p / "pdex.bin").exists()]
    return (bundles[0] if run.returncode == 0 and bundles else None), (run.stdout + run.stderr)[-600:]


def blank_ratio(pbm):
    try:
        data = pbm.read_bytes()
        parts = data.split(b"\n", 2)
        bits = parts[2]
        black = sum(bin(b).count("1") for b in bits)
        return black / (len(bits) * 8)
    except Exception:  # noqa: BLE001
        return None


def source_context(detail, roots):
    """The source lines an error names, so the log shows what failed."""
    lines = []
    for match in re.finditer(r"([\w./-]+\.lua):(\d+):", detail):
        path, number = match.group(1).lstrip("./"), int(match.group(2))
        for root in roots:
            source = root / path
            if source.is_file():
                text = source.read_text(errors="replace").splitlines()
                for i in range(max(0, number - 8), min(len(text), number + 2)):
                    lines.append("  %s:%d: %s" % (path, i + 1, text[i].rstrip()))
                break
        if len(lines) > 40:
            break
    return "\n".join(dict.fromkeys(lines))


def thumbnail(pbm, columns=100, rows=30):
    """The frame as text, for the log: '#' mostly black, '+' some, ' ' white."""
    try:
        data = pbm.read_bytes()
        parts = data.split(b"\n", 2)
        width, height = (int(v) for v in parts[1].split())
        bits = parts[2]
        stride = (width + 7) // 8
        lines = []
        for r in range(rows):
            line = ""
            for c in range(columns):
                x0, x1 = c * width // columns, (c + 1) * width // columns
                y0, y1 = r * height // rows, (r + 1) * height // rows
                black = total = 0
                for y in range(y0, y1):
                    for x in range(x0, x1):
                        black += (bits[y * stride + x // 8] >> (7 - x % 8)) & 1
                        total += 1
                f = black / max(total, 1)
                line += "#" if f > 0.66 else "+" if f > 0.33 else "." if f > 0.05 else " "
            lines.append("|" + line + "|")
        return "\n".join(lines)
    except Exception:  # noqa: BLE001
        return ""


def run_game(player, wrapper, bundle, out, name, frames):
    frame = out / (name + ".pbm")
    card = out / "card" / name
    card.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, Q2_CARD_ROOT=str(card), Q2_FRAMES=str(frames), Q2_CRANK="4",
               Q2_BUTTONS=button_script(frames), Q2_FRAME_OUT=str(frame), Q2_FRAME_EVERY="100",
               Q2_DEBUG_SPRITES="2,300")
    try:
        run = subprocess.run([*wrapper, player, str(bundle)], env=env, capture_output=True,
                             text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return "timeout", "", None
    log = (run.stdout + run.stderr).strip()
    status = "ok" if run.returncode == 0 else "error"
    lines = log.splitlines()
    unimplemented = sorted({line.split()[-1] for line in lines if "unimplemented" in line})
    if status == "error":
        first = next((i for i, line in enumerate(lines)
                      if line.startswith("frame ") or "error" in line.lower()), max(0, len(lines) - 12))
        detail = "\n".join(lines[first:first + 14])
    else:
        detail = lines[-1] if lines else ""
        listing = [l for l in lines if l.startswith("sprites at update") or l.startswith("  z=")
                   or l.startswith("  dirty rects") or l.startswith("  black ")
                   or l.startswith("  target ") or l.startswith("  drew ") or l.startswith("frame 299:")]
        if listing:
            detail += "\n" + "\n".join(l for l in listing if not l.startswith("  drew "))
    if unimplemented:
        detail += "\nunimplemented: " + ", ".join(unimplemented)
    ratio = blank_ratio(frame) if frame.exists() else None
    picture = thumbnail(frame) if frame.exists() else ""
    # How much of the screen is black every 100 frames: shows whether a
    # game drew at all, and when it stopped.
    over_time = []
    for n in range(100, frames, 100):
        snap = pathlib.Path(str(frame) + "-%d.pbm" % n)
        if snap.exists():
            value = blank_ratio(snap)
            over_time.append("%.3f" % value if value is not None else "?")
            snap.unlink()
    if over_time:
        detail += "\nblack over time: " + " ".join(over_time)
    if picture:
        detail += "\nlast frame:\n" + picture
    return status, detail, ratio


def main():
    sdk = pathlib.Path(sys.argv[1])
    player = str(pathlib.Path(sys.argv[2]).resolve())
    out = pathlib.Path(sys.argv[3]).resolve()
    wrapper = sys.argv[4:]
    out.mkdir(parents=True, exist_ok=True)
    frames = int(os.environ.get("COMPAT_FRAMES", "900"))
    entries = []

    # The SDK's Lua examples, and its single-file examples one at a time.
    for source in sorted((sdk / "Examples").glob("*/Source")):
        if (source / "main.lua").exists():
            entries.append(("sdk-" + source.parent.name.replace(" ", "_"), "lua", source))
    single = sdk / "Examples" / "Single File Examples"
    for lua in sorted(single.glob("*.lua")) if single.exists() else []:
        work = out / "single" / lua.stem
        if work.exists():
            shutil.rmtree(work)
        shutil.copytree(single, work)
        (work / "main.lua").unlink(missing_ok=True)
        shutil.copy(lua, work / "main.lua")
        entries.append(("single-" + lua.stem.replace(" ", "_"), "lua", work))

    games = out / "games"
    games.mkdir(exist_ok=True)
    for name, repo, folder in GAMES:
        dest = games / name
        if not dest.exists():
            clone = subprocess.run(["git", "clone", "-q", "--depth", "1", "--recurse-submodules",
                                    "--shallow-submodules", "https://github.com/" + repo, str(dest)],
                                   capture_output=True, text=True, timeout=600)
            if clone.returncode != 0:
                entries.append((name, "clone-failed", clone.stderr[-300:]))
                continue
        if folder == "make":
            entries.append((name, "c", dest))
        else:
            entries.append((name, "lua", dest / folder))

    rows = []
    detail_rows = {}
    for name, kind, where in entries:
        if kind == "clone-failed":
            rows.append((name, "clone failed", where, None))
            continue
        if kind == "lua":
            bundle = out / "pdx" / (name + ".pdx")
            if bundle.exists():
                shutil.rmtree(bundle)
            bundle.parent.mkdir(exist_ok=True)
            ok, log = build_lua(sdk, where, bundle)
            if not ok:
                rows.append((name, "build failed", log, None))
                continue
        else:
            bundle, log = build_c(sdk, where)
            if not bundle:
                rows.append((name, "build failed", log, None))
                continue
        status, detail, ratio = run_game(player, wrapper, bundle, out, name, frames)
        if status == "error":
            context = source_context(detail, [where, sdk])
            if context:
                detail += "\n" + context
        if status == "ok" and ratio is not None and (ratio < 0.002 or ratio > 0.998):
            status = "blank"
        rows.append((name, status, detail, ratio))
        print("COMPAT %-28s %-12s %s" % (name, status, detail.splitlines()[0] if detail else ""),
              flush=True)
        detail_rows[name] = detail

    report = ["| game | status | detail |", "| --- | --- | --- |"]
    for name, status, detail, ratio in rows:
        short = (detail or "").split("\nlast frame:")[0].replace("|", "/").replace("\n", " <br> ")[:700]
        report.append("| %s | %s | %s |" % (name, status, short))
    counts = {}
    for _, status, _, _ in rows:
        counts[status] = counts.get(status, 0) + 1
    summary = "Compatibility: " + ", ".join("%s %d" % kv for kv in sorted(counts.items()))
    text = summary + "\n\n" + "\n".join(report) + "\n"
    (out / "results.md").write_text(text)
    print("\n" + text)
    for name, status, detail, _ in rows:
        print("==== %s (%s)\n%s\n" % (name, status, detail))
    step = os.environ.get("GITHUB_STEP_SUMMARY")
    if step:
        with open(step, "a") as fh:
            fh.write(text)


if __name__ == "__main__":
    main()
