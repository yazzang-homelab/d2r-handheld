#!/usr/bin/env bash
# Master quantitative benchmark + pixel-fidelity verification suite for d2r-brick-fork.
#
# Runs:
#   1. out/host/replay on traces/short.trace (2 loops + PPM capture)
#   2. out/host/replay on traces/steady.trace (default, 2 loops + PPM capture)
#   3. out/host/replay on traces/steady.trace (D2R_GPU_KEEP_UNSEEN=1, 1 loop)
#   4. out/host/replay on traces/legacy3-field.trace (352-frame PPM capture per gjc gate)
#   5. out/host/tex_bench (BC1/BC3/BC4/BC5/BC7 + 500-texture texlist2 suite)
#   6. out/host/mem_bench (cold_mix throughput + sparse 256 MiB mmap behavior)
#   7. bench/ppm_diff.py against baseline PPMs (short, steady, legacy3)
#
# Outputs a Before/After Markdown table to stdout (and saves report to <out>/report.md).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

SHADERS="baseline-glsl"
BASELINE=""
RUN_DIR="out/perf_run"
TEX_LIMIT=""
RUN_LEGACY3=1
DO_BUILD=1

while [[ $# -gt 0 ]]; do
	case "$1" in
		--shaders) SHADERS="$2"; shift 2 ;;
		--baseline) BASELINE="$2"; shift 2 ;;
		--out) RUN_DIR="$2"; shift 2 ;;
		--texture-limit) TEX_LIMIT="$2"; shift 2 ;;
		--no-legacy3) RUN_LEGACY3=0; shift ;;
		--no-build) DO_BUILD=0; shift ;;
		-h|--help)
			echo "Usage: $0 [--shaders DIR] [--baseline DIR] [--out DIR] [--texture-limit N] [--no-legacy3] [--no-build]"
			exit 0
			;;
		*) echo "Unknown option: $1" >&2; exit 2 ;;
	esac
done

if [[ -z "$BASELINE" ]]; then
	if [[ -d "${BASELINE_DIR:-}" ]]; then
		BASELINE="$BASELINE_DIR"
	elif [[ -d "$ROOT/out/baseline" ]]; then
		BASELINE="$ROOT/out/baseline"
	fi
fi

HOSTCC="${HOSTCC:-cc}"
mkdir -p out/host "$RUN_DIR"

if [[ "$DO_BUILD" -eq 1 ]]; then
	echo "[perf_suite] Building host replay, tex_bench, mem_bench..." >&2
	"$HOSTCC" -std=gnu11 -O2 -no-pie -Iruntime -Isysroot/include \
		tools/replay.c tools/host/glctx_egl.c runtime/gpu.c runtime/gputex.c \
		runtime/gl.c runtime/nvncmd.c runtime/nvncopy.c runtime/nvnobj.c \
		runtime/sprites.c runtime/blocks.c runtime/gputrace.c \
		-o out/host/replay -lEGL -lGLESv2 -ldl -lm -pthread
	"$HOSTCC" -std=gnu11 -O2 -Wall -Wextra -Iruntime \
		bench/tex_bench.c runtime/blocks.c -lm -o out/host/tex_bench
	"$HOSTCC" -std=gnu11 -O2 -Wall -Wextra \
		bench/mem_bench.c -o out/host/mem_bench
fi

EXTRA_ARGS=()
if [[ -n "$TEX_LIMIT" ]]; then
	EXTRA_ARGS+=(--texture-limit "$TEX_LIMIT")
fi

rm -f "$RUN_DIR"/short_*.ppm "$RUN_DIR"/steady_*.ppm
mkdir -p "$RUN_DIR/legacy3"
rm -f "$RUN_DIR"/legacy3/legacy3_*.ppm

echo "[perf_suite] 1/6 Running replay: traces/short.trace..." >&2
D2R_REPLAY_TIMING=1 D2R_GPU_PROFILE=1 ./out/host/replay traces/short.trace \
	--shaders "$SHADERS" --loops 2 --ppm "$RUN_DIR/short_" "${EXTRA_ARGS[@]}" \
	> "$RUN_DIR/short.out" 2> "$RUN_DIR/short.err"

echo "[perf_suite] 2/6 Running replay: traces/steady.trace (default)..." >&2
D2R_REPLAY_TIMING=1 D2R_GPU_PROFILE=1 ./out/host/replay traces/steady.trace \
	--shaders "$SHADERS" --loops 2 --ppm "$RUN_DIR/steady_" "${EXTRA_ARGS[@]}" \
	> "$RUN_DIR/steady.out" 2> "$RUN_DIR/steady.err"

echo "[perf_suite] 3/6 Running replay: traces/steady.trace (D2R_GPU_KEEP_UNSEEN=1)..." >&2
D2R_GPU_KEEP_UNSEEN=1 D2R_REPLAY_TIMING=1 D2R_GPU_PROFILE=1 ./out/host/replay traces/steady.trace \
	--shaders "$SHADERS" --loops 2 "${EXTRA_ARGS[@]}" \
	> "$RUN_DIR/steady_unseen.out" 2> "$RUN_DIR/steady_unseen.err"

if [[ "$RUN_LEGACY3" -eq 1 && -f traces/legacy3-field.trace ]]; then
	echo "[perf_suite] 4/6 Running replay: traces/legacy3-field.trace (352 frames)..." >&2
	D2R_REPLAY_TIMING=1 ./out/host/replay traces/legacy3-field.trace \
		--shaders "$SHADERS" --loops 1 --ppm "$RUN_DIR/legacy3/legacy3_" "${EXTRA_ARGS[@]}" \
		> "$RUN_DIR/legacy3.out" 2> "$RUN_DIR/legacy3.err"
else
	echo "[perf_suite] 4/6 Skipping traces/legacy3-field.trace" >&2
fi

echo "[perf_suite] 5/6 Running microbenchmarks (tex_bench + mem_bench)..." >&2
./out/host/tex_bench > "$RUN_DIR/tex_bench.out"
./out/host/mem_bench > "$RUN_DIR/mem_bench.out"

echo "[perf_suite] 6/6 Running PPM pixel-fidelity diff vs baseline ($BASELINE)..." >&2
if [[ -n "$BASELINE" && -d "$BASELINE" ]]; then
	python3 bench/ppm_diff.py "$BASELINE" "$RUN_DIR" --prefix short_ --json > "$RUN_DIR/ppm_short.json" || true
	python3 bench/ppm_diff.py "$BASELINE" "$RUN_DIR" --prefix steady_ --json > "$RUN_DIR/ppm_steady.json" || true
	if [[ "$RUN_LEGACY3" -eq 1 && -d "$BASELINE/legacy3" ]]; then
		python3 bench/ppm_diff.py "$BASELINE/legacy3" "$RUN_DIR/legacy3" --prefix legacy3_ --json > "$RUN_DIR/ppm_legacy3.json" || true
	fi
fi

python3 - "$RUN_DIR" "$BASELINE" "$SHADERS" "${TEX_LIMIT:-0}" <<'PYEOF' | tee "$RUN_DIR/report.md"
import json
import re
import sys
from pathlib import Path

run_dir = Path(sys.argv[1])
base_dir = Path(sys.argv[2]) if sys.argv[2] else None
shaders = sys.argv[3]
tex_limit = sys.argv[4]

def parse_replay(out_path: Path, err_path: Path = None):
    if not out_path.exists():
        return {}
    txt = out_path.read_text(errors="replace")
    err = err_path.read_text(errors="replace") if err_path and err_path.exists() else ""
    combined = txt + "\n" + err

    loops = [float(m) for m in re.findall(r"LOOP \d+ ([0-9.]+) ms", combined)]
    submits = [float(m) for m in re.findall(r"submit_ms=([0-9.]+)", combined)]
    drains = [float(m) for m in re.findall(r"drain_ms=([0-9.]+)", combined)]
    uploads = [int(m) for m in re.findall(r"PROFILE \d+ .*?uploaded=(\d+)", combined)]
    textures = [int(m) for m in re.findall(r"FRAME \d+ .*?textures=(\d+)", combined)]
    per_frame_up = None
    if len(uploads) >= 2 and uploads[-1] >= uploads[-2]:
        per_frame_up = (uploads[-1] - uploads[-2]) / (1024 * 1024)
    elif uploads:
        per_frame_up = uploads[-1] / (1024 * 1024)
    return {
        "loop_ms": loops[-1] if loops else (sum(submits) if submits else None),
        "avg_submit_ms": sum(submits) / len(submits) if submits else None,
        "avg_drain_ms": sum(drains) / len(drains) if drains else None,
        "frames": len(submits),
        "uploaded_per_frame_mb": per_frame_up,
        "textures_mb": textures[-1] / (1024 * 1024) if textures else None,
    }

def parse_baseline_summary(summary_path: Path):
    if not summary_path or not summary_path.exists():
        return {}, {}, {}
    txt = summary_path.read_text(errors="replace")
    sections = re.split(r"=== BASELINE (.+?) ===", txt)
    res = {}
    for i in range(1, len(sections), 2):
        name = sections[i].strip()
        body = sections[i + 1]
        loops = [float(m) for m in re.findall(r"LOOP \d+ ([0-9.]+) ms", body)]
        submits = [float(m) for m in re.findall(r"submit_ms=([0-9.]+)", body)]
        drains = [float(m) for m in re.findall(r"drain_ms=([0-9.]+)", body)]
        uploads = [int(m) for m in re.findall(r"PROFILE \d+ .*?uploaded=(\d+)", body)]
        per_frame_up = None
        if len(uploads) >= 2 and uploads[-1] >= uploads[-2]:
            per_frame_up = (uploads[-1] - uploads[-2]) / (1024 * 1024)
        elif uploads:
            per_frame_up = uploads[-1] / (1024 * 1024)
        res[name] = {
            "loop_ms": loops[-1] if loops else None,
            "avg_submit_ms": sum(submits) / len(submits) if submits else None,
            "avg_drain_ms": sum(drains) / len(drains) if drains else None,
            "uploaded_per_frame_mb": per_frame_up,
        }
    return (
        res.get("short.trace", {}),
        res.get("steady.trace (default)", {}),
        res.get("steady.trace (KEEP_UNSEEN=1 3D)", {}),
    )

def fmt(v, unit="", dec=2):
    if v is None:
        return "-"
    return f"{v:.{dec}f}{unit}"

def delta_str(before, after, lower_is_better=True):
    if before is None or after is None or before == 0:
        return "-"
    pct = (after - before) / before * 100.0
    if lower_is_better and after > 0:
        sp = before / after
        return f"{pct:+.1f}% ({sp:.2f}x)"
    return f"{pct:+.1f}%"

b_short, b_steady, b_unseen = parse_baseline_summary(base_dir / "summary.txt" if base_dir else None)
b_legacy3 = parse_replay(base_dir / "legacy3" / "legacy3.out") if base_dir else {}

c_short = parse_replay(run_dir / "short.out", run_dir / "short.err")
c_steady = parse_replay(run_dir / "steady.out", run_dir / "steady.err")
c_unseen = parse_replay(run_dir / "steady_unseen.out", run_dir / "steady_unseen.err")
c_legacy3 = parse_replay(run_dir / "legacy3.out", run_dir / "legacy3.err")

print(f"# d2r-brick Performance & Fidelity Report")
print(f"- Shaders: `{shaders}` | Texture limit: `{tex_limit}` | Baseline: `{base_dir}`\n")
print("## Replay Benchmarks (Before vs After)\n")
print("| Benchmark | Metric | Before (Baseline) | After (Current) | Delta |")
print("|---|---|---:|---:|---:|")

rows = [
    ("`short.trace` (loop 2)", "Loop ms", b_short.get("loop_ms"), c_short.get("loop_ms"), " ms", True),
    ("`short.trace`", "Avg drain ms", b_short.get("avg_drain_ms"), c_short.get("avg_drain_ms"), " ms", True),
    ("`steady.trace` (default)", "Loop 2 ms", b_steady.get("loop_ms"), c_steady.get("loop_ms"), " ms", True),
    ("`steady.trace` (default)", "Uploaded / frame", b_steady.get("uploaded_per_frame_mb"), c_steady.get("uploaded_per_frame_mb"), " MiB", True),
    ("`steady.trace` (KEEP_UNSEEN=1)", "Warm loop ms", b_unseen.get("loop_ms"), c_unseen.get("loop_ms"), " ms", True),
    ("`steady.trace` (KEEP_UNSEEN=1)", "Uploaded / frame", b_unseen.get("uploaded_per_frame_mb"), c_unseen.get("uploaded_per_frame_mb"), " MiB", True),
]
if c_legacy3:
    rows.extend([
        ("`legacy3-field.trace` (352f)", "Avg submit ms", b_legacy3.get("avg_submit_ms"), c_legacy3.get("avg_submit_ms"), " ms", True),
        ("`legacy3-field.trace` (352f)", "Avg drain ms", b_legacy3.get("avg_drain_ms"), c_legacy3.get("avg_drain_ms"), " ms", True),
        ("`legacy3-field.trace` (352f)", "GL textures", b_legacy3.get("textures_mb"), c_legacy3.get("textures_mb"), " MiB", True),
    ])

for bench, metric, b, a, unit, lib in rows:
    print(f"| {bench} | {metric} | {fmt(b, unit)} | {fmt(a, unit)} | {delta_str(b, a, lib)} |")

print("\n## Pixel Fidelity vs Baseline (`ppm_diff.py`)\n")
print("| Trace | Frames | Exact | Max Diff | MAE | Diff Pixels % | PSNR (dB) |")
print("|---|---:|---:|---:|---:|---:|---:|")
for label, jname in [("`short.trace`", "ppm_short.json"), ("`steady.trace`", "ppm_steady.json"), ("`legacy3-field.trace`", "ppm_legacy3.json")]:
    jp = run_dir / jname
    if jp.exists() and jp.stat().st_size > 0:
        d = json.loads(jp.read_text())
        psnr = d["psnr_db"] if isinstance(d["psnr_db"], str) else f"{d['psnr_db']:.2f}"
        print(f"| {label} | {d['files']} | {d['exact_files']}/{d['files']} | {d['max_diff']} | {d['mae']:.6f} | {d['pct_diff']:.4f}% | {psnr} |")

print("\n## Microbenchmarks (`tex_bench` & `mem_bench`)\n")
print("```")
if (run_dir / "tex_bench.out").exists():
    print((run_dir / "tex_bench.out").read_text().strip())
if (run_dir / "mem_bench.out").exists():
    print((run_dir / "mem_bench.out").read_text().strip())
print("```")
PYEOF
