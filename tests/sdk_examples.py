"""Build the Playdate SDK's C examples and run each in q2-playdate.

Each example is built with the SDK's own makefiles (arm-none-eabi-gcc and
pdc), then run headless for a few seconds of frames with the crank turning
and A pressed now and then. The last frame of each is written as a PNG to
the output directory, with a summary in results.md. Examples that mix Lua
and C (main.pdz and pdex.bin) are listed but not run: q2-playdate does not
support those yet.

Exits nonzero when an example fails to build or stops with an error.

Usage: python3 tests/sdk_examples.py SDK_PATH path/to/q2-playdate OUT_DIR [wrapper...]
"""
import os
import pathlib
import shutil
import subprocess
import sys


def main():
    sdk = pathlib.Path(sys.argv[1])
    runner = str(pathlib.Path(sys.argv[2]).resolve())
    out = pathlib.Path(sys.argv[3]).resolve()
    wrapper = sys.argv[4:]
    out.mkdir(parents=True, exist_ok=True)
    examples = sorted(p.parent for p in (sdk / "C_API/Examples").glob("*/Makefile"))
    rows, failed = [], []
    for example in examples:
        name = example.name
        work = out / "src" / name
        if work.exists():
            shutil.rmtree(work)
        shutil.copytree(example, work)
        env = dict(os.environ, PLAYDATE_SDK_PATH=str(sdk))
        build = subprocess.run(["make", "-j2"], cwd=work, env=env, capture_output=True, text=True)
        bundles = [p for p in work.glob("*.pdx") if (p / "pdex.bin").exists()]
        if build.returncode != 0 or not bundles:
            rows.append((name, "build failed", build.stderr[-400:].replace("\n", " ")))
            failed.append(name)
            continue
        bundle = bundles[0]
        if os.environ.get("Q2_PRINT_SOURCES"):
            print("FILES", name, sorted(str(p.relative_to(bundle)) for p in bundle.rglob("*")))
            for asset in sorted(bundle.rglob("*.pdt"))[:2]:
                raw = asset.read_bytes()
                print("ASSET", asset.name, len(raw), raw[:32].hex())
                try:
                    import struct
                    import zlib
                    payload = zlib.decompress(raw[32:])
                    count, columns = struct.unpack_from("<HH", payload)
                    ends = struct.unpack_from("<%dI" % min(count, 6), payload, 4)
                    start = 4 + 4 * count
                    print("ASSET payload", len(payload), count, columns, ends, payload[:16].hex(),
                          payload[start:start + 48].hex())
                except Exception as error:  # noqa: BLE001
                    print("ASSET decode failed", error)
            sources = [p for p in [*work.rglob("*.c"), *work.rglob("*.lua")]
                       if "build" not in p.relative_to(work).parts and ".pdx" not in str(p)]
            for source in sorted(sources):
                print("SOURCE", name, source.name)
                print(source.read_text(errors="replace"))
        mixed = (bundle / "main.pdz").exists()
        frame = out / (name.replace(" ", "_") + ".pbm")
        env = dict(os.environ, Q2_CARD_ROOT=str(out / "card"), Q2_FRAMES="150", Q2_CRANK="3",
                   Q2_BUTTONS="30:32,32:0,60:2,90:0,100:32,102:0", Q2_FRAME_OUT=str(frame))
        try:
            run = subprocess.run([*wrapper, runner, str(bundle)], env=env, capture_output=True,
                                 text=True, timeout=300)
        except subprocess.TimeoutExpired:
            rows.append((name, "timeout", ""))
            failed.append(name)
            continue
        log = (run.stdout + run.stderr).strip().splitlines()
        unimplemented = sorted({line.split()[-1] for line in log if "unimplemented" in line})
        detail = "; ".join(log[-3:])[-300:]
        if unimplemented:
            detail += " | unimplemented: " + ", ".join(unimplemented)
        if mixed and "mixes Lua and C" in detail:
            rows.append((name, "skipped", "mixes Lua and C"))
            continue
        if run.returncode != 0:
            pdex = (bundle / "pdex.bin").read_bytes()
            print(name, "pdex.bin", len(pdex), "bytes; header:", pdex[:64].hex())
            rows.append((name, "error", detail))
            failed.append(name)
        else:
            rows.append((name, "ran", detail))
        if frame.exists():
            try:
                from PIL import Image
                Image.open(frame).convert("1").save(frame.with_suffix(".png"), optimize=True)
                frame.unlink()
                # Also in the log, for runs whose artifacts cannot be fetched.
                import base64
                print("FRAME", name.replace(" ", "_"),
                      base64.b64encode(frame.with_suffix(".png").read_bytes()).decode())
            except ImportError:
                pass
    report = ["| Example | Result | Notes |", "|---|---|---|"]
    report += ["| %s | %s | %s |" % row for row in rows]
    (out / "results.md").write_text("\n".join(report) + "\n")
    print("\n".join(report))
    if failed:
        sys.exit("failed: " + ", ".join(failed))


if __name__ == "__main__":
    main()
