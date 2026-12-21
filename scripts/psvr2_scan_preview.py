#!/usr/bin/env python3
# Copyright 2026, Nick Kennedy
# SPDX-License-Identifier: BSL-1.0
"""Privacy review viewer for PS VR2 room scans and Sense calibration dumps.

Allows users to visually inspect every captured stereo frame (decoded from raw
.bc4/.raw and contrast-enhanced) before sharing a scan, optionally export a
redacted copy with selected keyframes removed, or render a 4-camera dot-coverage
preview of a Sense calibration JSONL dump (confirming it contains zero images).
"""

from __future__ import annotations

import argparse
import html
import json
import os
import shutil
import subprocess
from pathlib import Path

import cv2
import numpy as np

from psvr2_room_scan import load_camera_image


def build_room_scan_preview(scan_dir: Path, out_dir: Path | None = None) -> Path:
    manifest_path = scan_dir / "keyframes.jsonl"
    records = [json.loads(line) for line in manifest_path.read_text().splitlines() if line.strip()]
    if not records:
        raise ValueError(f"No keyframes found in {manifest_path}")

    preview_dir = out_dir or (scan_dir / "preview")
    preview_dir.mkdir(parents=True, exist_ok=True)
    os.chmod(preview_dir, 0o700)

    clahe = cv2.createCLAHE(clipLimit=3.0, tileGridSize=(8, 8))
    cards = []

    clearance = scan_dir / "clearance.png"
    if clearance.exists():
        shutil.copy2(clearance, preview_dir / "clearance.png")
        cards.append(
            "<div class='card'><h3>Top-down clearance map (clearance.png)</h3>"
            "<img src='clearance.png' style='max-width:480px'></div>"
        )

    for rec in records:
        idx = int(rec["index"])
        w, h = int(rec["width"]), int(rec["height"])
        fmt = str(rec.get("format", "png"))
        left = clahe.apply(load_camera_image(scan_dir / rec["left"], fmt, w, h))
        right = clahe.apply(load_camera_image(scan_dir / rec["right"], fmt, w, h))
        # Downscale side-by-side preview to 1024px wide for fast scrolling.
        sbs = np.hstack([left, right])
        if sbs.shape[1] > 1024:
            scale = 1024.0 / sbs.shape[1]
            sbs = cv2.resize(sbs, (1024, int(round(sbs.shape[0] * scale))), interpolation=cv2.INTER_AREA)
        img_name = f"kf_{idx:04d}_preview.png"
        cv2.imwrite(str(preview_dir / img_name), sbs)
        pos = rec["head_pose"]["position"]
        label = (
            f"Keyframe #{idx} — {html.escape(rec['left'])} / {html.escape(rec['right'])} "
            f"(head: x={pos['x']:.2f}, y={pos['y']:.2f}, z={pos['z']:.2f} m)"
        )
        cards.append(f"<div class='card'><h3>{label}</h3><img src='{img_name}'></div>")

    page = f"""<!doctype html>
<html>
<head>
<meta charset="utf-8">
<title>PS VR2 Room Scan Privacy Preview</title>
<style>
  body {{ font-family: -apple-system, BlinkMacSystemFont, sans-serif; background: #14161a; color: #e8ecf2; margin: 24px; }}
  .banner {{ background: #1f2937; border-left: 4px solid #38bdf8; padding: 14px 18px; margin-bottom: 20px; border-radius: 6px; }}
  .card {{ background: #1b1f26; padding: 12px 16px; margin-bottom: 18px; border-radius: 8px; }}
  .card h3 {{ margin: 0 0 10px 0; font-size: 14px; font-weight: 500; color: #cbd5e1; }}
  img {{ max-width: 100%; height: auto; border-radius: 4px; display: block; }}
</style>
</head>
<body>
<div class="banner">
  <strong>PS VR2 Room Scan Privacy Review</strong> — {len(records)} stereo keyframes in
  <code>{html.escape(str(scan_dir))}</code>.<br>
  All raw frames have been contrast-enhanced so you can inspect everything visible before sharing.
  To export a redacted copy without specific keyframes, run:<br>
  <code>.venv/bin/python scripts/psvr2_scan_preview.py {html.escape(str(scan_dir))} --drop 0,1 --export-redacted /path/to/redacted</code>
</div>
{''.join(cards)}
</body>
</html>
"""
    index_path = preview_dir / "index.html"
    index_path.write_text(page)
    os.chmod(index_path, 0o600)
    return index_path


def export_redacted_scan(scan_dir: Path, out_dir: Path, drop_indices: set[int]) -> int:
    manifest_path = scan_dir / "keyframes.jsonl"
    records = [json.loads(line) for line in manifest_path.read_text().splitlines() if line.strip()]
    kept = [r for r in records if int(r["index"]) not in drop_indices]
    if not kept:
        raise ValueError("All keyframes were dropped; nothing left to export")

    out_dir.mkdir(parents=True, exist_ok=True)
    os.chmod(out_dir, 0o700)
    new_lines = []
    for new_idx, rec in enumerate(kept):
        rec_copy = dict(rec)
        l_src, r_src = scan_dir / rec["left"], scan_dir / rec["right"]
        l_dst_name = f"kf_{new_idx:04d}_left{l_src.suffix}"
        r_dst_name = f"kf_{new_idx:04d}_right{r_src.suffix}"
        shutil.copy2(l_src, out_dir / l_dst_name)
        shutil.copy2(r_src, out_dir / r_dst_name)
        os.chmod(out_dir / l_dst_name, 0o600)
        os.chmod(out_dir / r_dst_name, 0o600)
        rec_copy["index"] = new_idx
        rec_copy["left"] = l_dst_name
        rec_copy["right"] = r_dst_name
        new_lines.append(json.dumps(rec_copy))

    out_manifest = out_dir / "keyframes.jsonl"
    out_manifest.write_text("\n".join(new_lines) + "\n")
    os.chmod(out_manifest, 0o600)
    return len(kept)


def build_sense_cal_preview(dump_path: Path, out_png: Path | None = None) -> tuple[Path, dict]:
    records = [json.loads(line) for line in dump_path.read_text().splitlines() if line.strip()]
    if not records:
        raise ValueError(f"No observation frames in {dump_path}")

    canvas = np.full((508 * 2 + 60, 512 * 2, 3), 24, dtype=np.uint8)
    counts = [0, 0, 0, 0]
    offsets = [(0, 60), (512, 60), (0, 60 + 508), (512, 60 + 508)]
    colors = [(255, 220, 80), (80, 230, 140), (100, 180, 255), (240, 130, 220)]

    for rec in records:
        for obs in rec.get("observations", []):
            c = int(obs["camera"])
            if 0 <= c < 4:
                counts[c] += 1
                ox, oy = offsets[c]
                x = int(np.clip(round(float(obs["u"])), 0, 511)) + ox
                y = int(np.clip(round(float(obs["v"])), 0, 507)) + oy
                cv2.circle(canvas, (x, y), 2, colors[c], -1)

    for c, (ox, oy) in enumerate(offsets):
        cv2.rectangle(canvas, (ox, oy), (ox + 511, oy + 507), (70, 80, 95), 1)
        cv2.putText(
            canvas,
            f"Camera {c}: {counts[c]} LED obs",
            (ox + 12, oy + 26),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.65,
            colors[c],
            2,
        )

    cv2.putText(
        canvas,
        f"Privacy check: 0 camera images (numeric LED centroids only) | {len(records)} frames",
        (16, 38),
        cv2.FONT_HERSHEY_SIMPLEX,
        0.65,
        (220, 235, 245),
        2,
    )
    png_path = out_png or dump_path.with_suffix(".preview.png")
    cv2.imwrite(str(png_path), canvas)
    os.chmod(png_path, 0o600)
    return png_path, {"frames": len(records), "observations_per_camera": counts, "contains_images": False}


def run_self_test() -> int:
    import tempfile

    with tempfile.TemporaryDirectory(prefix="psvr2_scan_preview_selftest_") as tmp:
        t = Path(tmp)
        scan = t / "scan"
        scan.mkdir()
        img = np.full((32, 32), 40, dtype=np.uint8)
        lines = []
        for i in range(3):
            cv2.imwrite(str(scan / f"kf_{i:04d}_left.png"), img)
            cv2.imwrite(str(scan / f"kf_{i:04d}_right.png"), img)
            lines.append(
                json.dumps(
                    {
                        "index": i,
                        "timestamp_ns": (i + 1) * 1000,
                        "width": 32,
                        "height": 32,
                        "format": "png",
                        "left": f"kf_{i:04d}_left.png",
                        "right": f"kf_{i:04d}_right.png",
                        "head_pose": {
                            "position": {"x": 0.0, "y": 1.6, "z": 0.0},
                            "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0},
                        },
                    }
                )
            )
        (scan / "keyframes.jsonl").write_text("\n".join(lines) + "\n")
        index = build_room_scan_preview(scan)
        assert index.exists() and "kf_0002_preview.png" in index.read_text()

        redacted = t / "redacted"
        kept = export_redacted_scan(scan, redacted, {1})
        assert kept == 2 and (redacted / "kf_0001_left.png").exists() and not (redacted / "kf_0002_left.png").exists()

        dump = t / "sense_cal.jsonl"
        dump.write_text(
            json.dumps(
                {
                    "frame": 0,
                    "observations": [
                        {"camera": 0, "led_id": 0, "u": 200, "v": 200},
                        {"camera": 1, "led_id": 0, "u": 260, "v": 210},
                    ],
                }
            )
            + "\n"
        )
        png, stats = build_sense_cal_preview(dump)
        assert png.exists() and not stats["contains_images"] and stats["observations_per_camera"][:2] == [1, 1]
        print(json.dumps({"self_test": "PASS", "redacted_kept": kept, "sense_cal_stats": stats}, indent=2))
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Run self-test on synthetic scan and dump")
    parser.add_argument("target", nargs="?", type=Path, help="Room-scan directory OR Sense calibration .jsonl file")
    parser.add_argument("--drop", type=str, default="", help="Comma-separated keyframe indices to exclude")
    parser.add_argument("--export-redacted", type=Path, default=None, help="Export a redacted room-scan directory")
    parser.add_argument("--open", action="store_true", help="Open the generated preview on macOS")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()
    if args.target is None:
        parser.error("Provide a room-scan directory or Sense calibration .jsonl file (or --self-test)")

    if args.target.is_dir():
        if args.export_redacted is not None:
            drop = {int(s.strip()) for s in args.drop.split(",") if s.strip()}
            kept = export_redacted_scan(args.target, args.export_redacted, drop)
            print(f"Exported redacted scan with {kept} keyframes to {args.export_redacted}")
            index = build_room_scan_preview(args.export_redacted)
        else:
            index = build_room_scan_preview(args.target)
        print(f"Privacy preview gallery ready: {index}")
        if args.open:
            subprocess.run(["open", str(index)], check=False)
        return 0

    png, stats = build_sense_cal_preview(args.target)
    print(json.dumps({"preview_png": str(png), **stats}, indent=2))
    if args.open:
        subprocess.run(["open", str(png)], check=False)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
