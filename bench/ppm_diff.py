#!/usr/bin/env python3
"""Compare P6 PPM files (or directories of matching PPMs) for pixel fidelity.

Outputs exact max channel diff, mean absolute error (MAE), % differing pixels,
and PSNR (dB). Uses numpy when available for speed, with a pure-Python fallback.
"""

import argparse
import json
import math
import os
import sys
from pathlib import Path

try:
    import numpy as np
except ImportError:
    np = None


def read_ppm(path: Path):
    """Read a binary P6 PPM file and return (width, height, raw_bytes)."""
    with open(path, "rb") as f:
        data = f.read()

    n = len(data)
    i = 0
    tokens = []
    while len(tokens) < 4:
        while i < n and data[i] in b" \t\r\n":
            i += 1
        if i >= n:
            raise ValueError(f"{path}: truncated PPM header")
        if data[i] == ord("#"):
            while i < n and data[i] != ord("\n"):
                i += 1
            continue
        start = i
        while i < n and data[i] not in b" \t\r\n#":
            i += 1
        tokens.append(data[start:i].decode("ascii"))

    magic, w_s, h_s, maxval_s = tokens
    if magic != "P6":
        raise ValueError(f"{path}: expected P6 PPM, got {magic!r}")
    width, height, maxval = int(w_s), int(h_s), int(maxval_s)
    if maxval != 255:
        raise ValueError(f"{path}: unsupported maxval {maxval} (expected 255)")
    # Exactly one whitespace byte separates header from binary pixel data.
    if i >= n or data[i] not in b" \t\r\n":
        raise ValueError(f"{path}: missing header terminator whitespace")
    i += 1
    expected = width * height * 3
    pixels = data[i:]
    if len(pixels) != expected:
        raise ValueError(
            f"{path}: expected {expected} pixel bytes ({width}x{height}x3), got {len(pixels)}"
        )
    return width, height, pixels


def compare_bytes(a: bytes, b: bytes, width: int, height: int):
    """Compare two equal-length RGB24 buffers.

    Returns dict with: max_diff, mae, mse, diff_pixels, total_pixels, pct_diff, psnr_db.
    """
    total_pixels = width * height
    total_channels = total_pixels * 3
    if a == b:
        return {
            "max_diff": 0,
            "mae": 0.0,
            "mse": 0.0,
            "diff_pixels": 0,
            "total_pixels": total_pixels,
            "pct_diff": 0.0,
            "psnr_db": float("inf"),
        }

    if np is not None:
        arr_a = np.frombuffer(a, dtype=np.uint8).astype(np.int16)
        arr_b = np.frombuffer(b, dtype=np.uint8).astype(np.int16)
        diff = np.abs(arr_a - arr_b)
        max_diff = int(diff.max())
        mae = float(diff.mean())
        mse = float(np.mean(diff.astype(np.float64) ** 2))
        diff_px = int(np.count_nonzero(diff.reshape(total_pixels, 3).any(axis=1)))
    else:
        max_diff = 0
        sum_abs = 0
        sum_sq = 0
        diff_px = 0
        mv_a = memoryview(a)
        mv_b = memoryview(b)
        for p in range(0, total_channels, 3):
            dr = abs(mv_a[p] - mv_b[p])
            dg = abs(mv_a[p + 1] - mv_b[p + 1])
            db = abs(mv_a[p + 2] - mv_b[p + 2])
            if dr or dg or db:
                diff_px += 1
                m = dr if dr >= dg else dg
                if db > m:
                    m = db
                if m > max_diff:
                    max_diff = m
                sum_abs += dr + dg + db
                sum_sq += dr * dr + dg * dg + db * db
        mae = sum_abs / total_channels
        mse = sum_sq / total_channels

    pct_diff = 100.0 * diff_px / total_pixels if total_pixels else 0.0
    psnr_db = float("inf") if mse == 0.0 else 10.0 * math.log10((255.0 * 255.0) / mse)
    return {
        "max_diff": max_diff,
        "mae": mae,
        "mse": mse,
        "diff_pixels": diff_px,
        "total_pixels": total_pixels,
        "pct_diff": pct_diff,
        "psnr_db": psnr_db,
    }


def compare_files(ref_path: Path, test_path: Path):
    w1, h1, b1 = read_ppm(ref_path)
    w2, h2, b2 = read_ppm(test_path)
    if (w1, h1) != (w2, h2):
        raise ValueError(
            f"dimension mismatch: {ref_path} is {w1}x{h1}, {test_path} is {w2}x{h2}"
        )
    res = compare_bytes(b1, b2, w1, h1)
    res["width"] = w1
    res["height"] = h1
    res["ref"] = str(ref_path)
    res["test"] = str(test_path)
    return res


def fmt_psnr(psnr: float) -> str:
    return "inf" if math.isinf(psnr) else f"{psnr:.2f}"


def main() -> int:
    ap = argparse.ArgumentParser(description="Compare P6 PPM files or directories.")
    ap.add_argument("ref", help="Reference P6 PPM file or directory")
    ap.add_argument("test", help="Test P6 PPM file or directory")
    ap.add_argument(
        "--prefix",
        default="",
        help="In directory mode, only compare *.ppm files starting with PREFIX",
    )
    ap.add_argument(
        "--max-diff",
        type=int,
        default=None,
        help="Fail (exit 1) if max channel diff exceeds this value",
    )
    ap.add_argument(
        "--summary-only",
        action="store_true",
        help="In directory mode, only print the aggregate summary (plus mismatches)",
    )
    ap.add_argument("--json", action="store_true", help="Emit JSON output")
    args = ap.parse_args()

    ref_p = Path(args.ref)
    test_p = Path(args.test)

    if ref_p.is_file() and test_p.is_file():
        res = compare_files(ref_p, test_p)
        if args.json:
            out = dict(res)
            if math.isinf(out["psnr_db"]):
                out["psnr_db"] = "inf"
            print(json.dumps(out, indent=2))
        else:
            print(
                f"{test_p.name}: {res['width']}x{res['height']} "
                f"max_diff={res['max_diff']} mae={res['mae']:.6f} "
                f"diff_pixels={res['diff_pixels']}/{res['total_pixels']} "
                f"({res['pct_diff']:.4f}%) psnr={fmt_psnr(res['psnr_db'])} dB"
            )
        if args.max_diff is not None and res["max_diff"] > args.max_diff:
            return 1
        return 0

    if ref_p.is_dir() and test_p.is_dir():
        ref_files = sorted(
            p.name
            for p in ref_p.iterdir()
            if p.is_file() and p.name.endswith(".ppm") and p.name.startswith(args.prefix)
        )
        test_files = set(
            p.name
            for p in test_p.iterdir()
            if p.is_file() and p.name.endswith(".ppm") and p.name.startswith(args.prefix)
        )
        common = [name for name in ref_files if name in test_files]
        if not common:
            print(
                f"ppm_diff: no matching *.ppm files (prefix={args.prefix!r}) between {ref_p} and {test_p}",
                file=sys.stderr,
            )
            return 2

        per_file = []
        worst_max_diff = 0
        total_abs_err = 0.0
        total_sq_err = 0.0
        total_channels = 0
        total_diff_px = 0
        total_px = 0
        exact_count = 0

        for name in common:
            r = compare_files(ref_p / name, test_p / name)
            r["name"] = name
            per_file.append(r)
            if r["max_diff"] > worst_max_diff:
                worst_max_diff = r["max_diff"]
            ch = r["total_pixels"] * 3
            total_abs_err += r["mae"] * ch
            total_sq_err += r["mse"] * ch
            total_channels += ch
            total_diff_px += r["diff_pixels"]
            total_px += r["total_pixels"]
            if r["max_diff"] == 0:
                exact_count += 1
            if not args.json and (not args.summary_only or r["max_diff"] > 0):
                print(
                    f"{name}: max_diff={r['max_diff']} mae={r['mae']:.6f} "
                    f"pct_diff={r['pct_diff']:.4f}% psnr={fmt_psnr(r['psnr_db'])} dB"
                )

        agg_mae = total_abs_err / total_channels if total_channels else 0.0
        agg_mse = total_sq_err / total_channels if total_channels else 0.0
        agg_pct = 100.0 * total_diff_px / total_px if total_px else 0.0
        agg_psnr = float("inf") if agg_mse == 0.0 else 10.0 * math.log10((255.0 * 255.0) / agg_mse)

        summary = {
            "files": len(common),
            "exact_files": exact_count,
            "max_diff": worst_max_diff,
            "mae": agg_mae,
            "diff_pixels": total_diff_px,
            "total_pixels": total_px,
            "pct_diff": agg_pct,
            "psnr_db": "inf" if math.isinf(agg_psnr) else agg_psnr,
        }
        if args.json:
            print(json.dumps(summary, indent=2))
        else:
            print(
                f"SUMMARY files={len(common)} exact={exact_count}/{len(common)} "
                f"max_diff={worst_max_diff} mae={agg_mae:.6f} "
                f"pct_diff={agg_pct:.4f}% psnr={fmt_psnr(agg_psnr)} dB"
            )
        if args.max_diff is not None and worst_max_diff > args.max_diff:
            return 1
        return 0

    print("ppm_diff: both arguments must be files or both must be directories", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
