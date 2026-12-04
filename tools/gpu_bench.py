"""What each graphics option costs the graphics card, pass by pass.

Shows a snapshot (F9, or LW_SNAP_AT) once with the default settings and once
with each option changed, each for 4 reports of SR2_GPUTIME=1 (one every 300
images, about 20 s at 60 Hz; the first left out), and
prints the average milliseconds per image of every pass and how far each
variant is from the default. The table also goes to out/gpu_bench.csv.

Usage (from the game's folder):
    python3 tools/gpu_bench.py out/snap/snap_N.bin [more snapshots...]
    python3 tools/gpu_bench.py --reports 6 out/snap/snap_N.bin
    python3 tools/gpu_bench.py --only "no prepass,no haze" out/snap/*.bin

Snapshots without pressing anything: LW_SNAP_AT=first,every,count, for
example LW_SNAP_AT=2400,600,4 ./SegaRally2 saves 5 snapshots in the race
(frames 2400, 3000, 3600...) to out/snap/.
"""
import csv
import os
import queue
import re
import subprocess
import sys
import threading
import time

VARIANTS = [
    ("default", []),
    ("default again", []),
    ("no sun shadows", ["--no-shadows"]),
    ("no car probes", ["--no-car-probes"]),
    ("no car shadows", ["--no-car-shadows"]),
    ("no sun", ["--no-sun"]),
    ("no hdr", ["--no-hdr"]),
    ("no haze", ["--no-haze"]),
    ("no soft", ["--no-soft"]),
    ("no bloom", ["--no-bloom"]),
    ("no sharpen", ["--no-sharpen"]),
    ("classic dust", ["--classic-dust"]),
    ("aniso 0", ["--aniso", "0"]),
    ("aniso 8", ["--aniso", "8"]),
    ("ao on", ["--ao", "1"]),
    ("ao before", ["--ao", "1", "SR2_AO_BEFORE=1"]),   # (the same picture, without the speed-ups)
    ("pixel 2d", ["--pixel2d"]),
    ("msaa 4x", ["--aa", "msaa", "--msaa", "4"]),
    ("no prepass", ["SR2_NO_PREPASS=1"]),   # (NAME=VALUE: an environment variable)
    # The final composition part by part (compose.frag's SKIP; the picture is then wrong)
    ("compose -fxaa", ["SR2_COMPOSE_SKIP=1"]),
    ("compose -back", ["SR2_COMPOSE_SKIP=2"]),
    ("compose -front", ["SR2_COMPOSE_SKIP=4"]),
    ("compose -pictures", ["SR2_COMPOSE_SKIP=8"]),
    ("compose -bloom", ["SR2_COMPOSE_SKIP=16"]),
    ("compose -fog", ["SR2_COMPOSE_SKIP=32"]),
    ("compose -all", ["SR2_COMPOSE_SKIP=63"]),
    ("compose before", ["SR2_COMPOSE_SKIP=64"]),   # (the same picture, without the speed-ups)
    # The 3D part by part (r3d.frag's SKIP; the picture is then wrong)
    ("3d -textures", ["SR2_3D_SKIP=1"]),
    ("3d -light", ["SR2_3D_SKIP=2"]),
    ("3d -car shine", ["SR2_3D_SKIP=4"]),
    ("3d -fog light", ["SR2_3D_SKIP=8"]),
    ("3d -soft", ["SR2_3D_SKIP=16"]),
    ("3d -all", ["SR2_3D_SKIP=31"]),
    ("mist before", ["SR2_MIST_BEFORE=1"]),   # (the same picture: the light in the fog worked out in the 3D pass)
    ("metalfx 67", ["SR2_METALFX=67"]),   # (macOS: 3D at 67% of the window, MetalFX's spatial upscale)
    ("metalfx 75", ["SR2_METALFX=75"]),
    ("metalfx temporal 75", ["SR2_METALFX=75", "SR2_METALFX_TEMPORAL=1"]),   # (MetalFX's temporal upscale, on trial)
    ("metalfx temporal 67", ["SR2_METALFX=67", "SR2_METALFX_TEMPORAL=1"]),
]
# --replay leaves save/settings.ini out (the code's defaults, MSAA 4x): as the
# game starts on a Mac (no NVIDIA card, nothing saved), FXAA
BASE = ["--aa", "fxaa"]
PASSES = ["total", "shadows", "3D", "AO", "bloom", "diffusion", "exposure", "compose"]
GPU_LINE = re.compile(r"^\[gpu\] ms/image (\d+)x(\d+): total ([\d.]+) \|(.*)$")


def game_exe():
    for exe in ("./SegaRally2", "SegaRally2.exe"):
        if os.path.exists(exe):
            return exe
    sys.exit("SegaRally2 not found: run this from the game's folder (after ./build.sh)")


def measure(exe, snap, args, reports, timeout):
    """Average ms per image of each pass over `reports` [gpu] lines (one every
    300 images), the first one left out (start-up). Also the game's last lines."""
    env = dict(os.environ, SR2_GPUTIME="1", SR2_METALFX="0")   # (MetalFX: only the variants that ask for it)
    env.update(a.split("=", 1) for a in args if "=" in a and not a.startswith("-"))
    args = [a for a in args if not ("=" in a and not a.startswith("-"))]
    p = subprocess.Popen([exe, "--replay", snap] + BASE + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         env=env, text=True, bufsize=1)
    lines = queue.Queue()
    threading.Thread(target=lambda: [lines.put(l) for l in p.stdout] + [lines.put(None)], daemon=True).start()
    rows, size, tail, end = [], "", [], time.time() + timeout
    try:
        while len(rows) < reports + 1 and time.time() < end:
            try:
                line = lines.get(timeout=1)
            except queue.Empty:
                continue
            if line is None:   # the game ended
                break
            tail = (tail + [line.rstrip()])[-15:]
            if line.startswith("[metalfx]"):   # (what the upscaler says: shown as it comes)
                print("    " + line.rstrip(), flush=True)
            m = GPU_LINE.match(line.strip())
            if m:
                size = f"{m.group(1)}x{m.group(2)}"
                row = {"total": float(m.group(3))}
                for name, value in re.findall(r"([A-Za-z][A-Za-z0-9]*(?: [A-Za-z][A-Za-z0-9]*)*|3D) ([\d.]+)", m.group(4)):
                    row[name.strip()] = float(value)
                rows.append(row)
    finally:
        p.terminate()
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill()
    rows = rows[1:]
    if not rows:
        return None, size, tail
    return {k: sum(r.get(k, 0.0) for r in rows) / len(rows) for k in PASSES}, size, tail


def main():
    argv = sys.argv[1:]
    reports, only = 3, None
    while len(argv) >= 2 and argv[0] in ("--reports", "--only"):
        if argv[0] == "--reports":
            reports = int(argv[1])
        else:   # --only "no prepass,no haze": the default and these
            only = {"default"} | {v.strip() for v in argv[1].split(",")}
        argv = argv[2:]
    if not argv:
        print(__doc__)
        return 1
    exe = game_exe()
    os.makedirs("out", exist_ok=True)
    table = []
    for snap in argv:
        name = os.path.splitext(os.path.basename(snap))[0]
        base = None
        print(f"\n{name}  (ms per image; in brackets: against the default)")
        print(f"{'variant':16s}" + "".join(f"{p:>16s}" for p in PASSES))
        for var, args in VARIANTS:
            if only is not None and var not in only:
                continue
            avg, size, tail = measure(exe, snap, args, reports, 30 + reports * 15)
            if avg is None:
                print(f"{var:16s}  no [gpu] lines; the game's last lines:")
                print("\n".join("    " + l for l in tail) or "    (nothing)")
                if base is None:
                    break   # the default does not work: the other variants would not either
                continue
            if base is None:
                base = avg
            cells = "".join(f"{avg[p]:7.2f} ({avg[p] - base[p]:+5.2f})" for p in PASSES)
            print(f"{var:16s}{cells}  {size}", flush=True)
            table.append([name, var, size] + [f"{avg[p]:.3f}" for p in PASSES])
    with open("out/gpu_bench.csv", "w", newline="") as fp:
        w = csv.writer(fp)
        w.writerow(["snapshot", "variant", "size"] + PASSES)
        w.writerows(table)
    print("\nDone: out/gpu_bench.csv")
    return 0


if __name__ == "__main__":
    sys.exit(main())
