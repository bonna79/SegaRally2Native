"""What each graphics option costs the graphics card, pass by pass.

Shows a snapshot (F9, or LW_SNAP_AT) once with the default settings and once
with each option changed, each for a few seconds with SR2_GPUTIME=1, and
prints the average milliseconds per image of every pass and how far each
variant is from the default. The table also goes to out/gpu_bench.csv.

Usage (from the game's folder):
    python3 tools/gpu_bench.py out/snap/snap_N.bin [more snapshots...]
    python3 tools/gpu_bench.py --seconds 20 out/snap/snap_N.bin

Snapshots without pressing anything: LW_SNAP_AT=first,every,count, for
example LW_SNAP_AT=2400,600,4 ./SegaRally2 saves 5 snapshots in the race
(frames 2400, 3000, 3600...) to out/snap/.
"""
import csv
import os
import re
import subprocess
import sys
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
    ("pixel 2d", ["--pixel2d"]),
]
PASSES = ["total", "shadows", "3D", "AO", "bloom", "diffusion", "exposure", "compose"]
GPU_LINE = re.compile(r"^\[gpu\] ms/image (\d+)x(\d+): total ([\d.]+) \|(.*)$")


def game_exe():
    for exe in ("./SegaRally2", "SegaRally2.exe"):
        if os.path.exists(exe):
            return exe
    sys.exit("SegaRally2 not found: run this from the game's folder (after ./build.sh)")


def measure(exe, snap, args, seconds):
    """Average ms per image of each pass, the first report left out (start-up)."""
    env = dict(os.environ, SR2_GPUTIME="1")
    p = subprocess.Popen([exe, "--replay", snap] + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         env=env, text=True, bufsize=1)
    rows, size, end = [], "", time.time() + seconds
    try:
        for line in p.stdout:
            m = GPU_LINE.match(line.strip())
            if m:
                size = f"{m.group(1)}x{m.group(2)}"
                row = {"total": float(m.group(3))}
                for name, value in re.findall(r"([A-Za-z][A-Za-z0-9]*(?: [A-Za-z][A-Za-z0-9]*)*|3D) ([\d.]+)", m.group(4)):
                    row[name.strip()] = float(value)
                rows.append(row)
            if time.time() > end:
                break
    finally:
        p.terminate()
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill()
    rows = rows[1:]
    if not rows:
        return None, size
    return {k: sum(r.get(k, 0.0) for r in rows) / len(rows) for k in PASSES}, size


def main():
    argv = sys.argv[1:]
    seconds = 12
    if len(argv) >= 2 and argv[0] == "--seconds":
        seconds, argv = float(argv[1]), argv[2:]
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
            avg, size = measure(exe, snap, args, seconds)
            if avg is None:
                print(f"{var:16s}  no [gpu] lines (does the snapshot load?)")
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
