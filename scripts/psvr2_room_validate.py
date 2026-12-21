#!/usr/bin/env python3
# Copyright 2026, Nick Kennedy
# SPDX-License-Identifier: BSL-1.0
"""Score the stereo alignment of a fixed PS VR2 profile on ordinary room images."""

import argparse
import json
from pathlib import Path

import cv2
import numpy as np


def camera(view):
    k = view["intrinsics"]
    d = view["distortion"]
    pose = view["head_from_camera_xrt"]
    q = pose["orientation"]
    x, y, z, w = (float(q[key]) for key in "xyzw")
    if not np.isclose(x*x + y*y + z*z + w*w, 1, atol=0.001):
        raise ValueError("The camera orientation must be a unit quaternion")
    rotation = np.array([
        [1-2*(y*y+z*z), 2*(x*y-z*w), 2*(x*z+y*w)],
        [2*(x*y+z*w), 1-2*(x*x+z*z), 2*(y*z-x*w)],
        [2*(x*z-y*w), 2*(y*z+x*w), 1-2*(x*x+y*y)],
    ])
    matrix = np.array([[k["fx"], 0, k["cx"]], [0, k["fy"], k["cy"]], [0, 0, 1]], dtype=float)
    distortion = np.array([d[f"k{i}"] for i in range(1, 5)], dtype=float)
    position = np.array([pose["position"][key] for key in "xyz"], dtype=float)
    if not all(np.isfinite(a).all() for a in (matrix, distortion, position)) or min(k["fx"], k["fy"]) <= 0:
        raise ValueError("Invalid camera calibration values")
    # OpenCV uses right/down/forward; the profile uses right/up/back.
    return matrix, distortion, rotation @ np.diag([1, -1, -1]), position


def rectify(views):
    first, second = map(camera, views)
    k0, d0, r0, t0 = first
    k1, d1, r1, t1 = second
    size = (views[0]["width"], views[0]["height"])
    if size != (views[1]["width"], views[1]["height"]):
        raise ValueError("Both calibration images must have the same dimensions")
    translation = r1.T @ (t0 - t1)
    if np.linalg.norm(translation) < 0.01:
        raise ValueError("The calibration has no usable stereo baseline")
    rects = cv2.fisheye.stereoRectify(k0, d0, k1, d1, size, r1.T @ r0, translation,
                                     flags=cv2.CALIB_ZERO_DISPARITY)
    return size, first, second, rects


def reciprocal_matches(left, right):
    sift = cv2.SIFT_create(nfeatures=2000)
    kp0, desc0 = sift.detectAndCompute(left, None)
    kp1, desc1 = sift.detectAndCompute(right, None)
    if desc0 is None or desc1 is None or min(len(desc0), len(desc1)) < 2:
        return np.empty((0, 2)), np.empty((0, 2))
    matcher = cv2.BFMatcher(cv2.NORM_L2)

    def nearest(a, b):
        return {p.queryIdx: p.trainIdx for pair in matcher.knnMatch(a, b, k=2)
                if len(pair) == 2 for p, q in [pair] if p.distance < 0.75 * q.distance}

    forward, reverse = nearest(desc0, desc1), nearest(desc1, desc0)
    pairs = [(a, b) for a, b in forward.items() if reverse.get(b) == a]
    return (np.array([kp0[a].pt for a, _ in pairs], dtype=float).reshape(-1, 2),
            np.array([kp1[b].pt for _, b in pairs], dtype=float).reshape(-1, 2))


def score_pair(left_path, right_path, stereo):
    size, first, second, (r0, r1, p0, p1, _) = stereo
    images = [cv2.imread(str(path), cv2.IMREAD_GRAYSCALE) for path in (left_path, right_path)]
    if any(im is None or im.shape[::-1] != size for im in images):
        raise ValueError(f"Expected readable, uncropped {size[0]}x{size[1]} camera images")
    left, right = reciprocal_matches(*images)
    report = {"left": str(left_path), "right": str(right_path), "matches": len(left)}
    if len(left) < 24:
        return {**report, "status": "insufficient matches"}
    k0, d0, _, _ = first
    k1, d1, _, _ = second
    a, b = left.reshape(-1, 1, 2), right.reshape(-1, 1, 2)
    # Use image correspondences to reject mismatches separately from the
    # supplied camera-to-camera rotation. Keep profile quality out of this fit.
    a_ray = cv2.fisheye.undistortPoints(a, k0, d0, P=k0)
    b_ray = cv2.fisheye.undistortPoints(b, k1, d1, P=k1)
    finite = np.isfinite(a_ray[:, 0]).all(axis=1) & np.isfinite(b_ray[:, 0]).all(axis=1)
    if finite.sum() < 24:
        return {**report, "status": "insufficient matches"}
    a, b, left = a[finite], b[finite], left[finite]
    _, mask = cv2.findFundamentalMat(a_ray[finite], b_ray[finite], cv2.FM_RANSAC, 2.0, 0.995)
    good = mask.ravel().astype(bool) if mask is not None else np.zeros(len(left), dtype=bool)
    cells = len(set(zip((left[good, 0] * 3 / size[0]).astype(int),
                        (left[good, 1] * 3 / size[1]).astype(int))))
    report.update(inliers=int(good.sum()), covered_cells=cells)
    if good.sum() < 20 or cells < 4:
        return {**report, "status": "insufficient coverage"}
    a_rect = cv2.fisheye.undistortPoints(a[good], k0, d0, R=r0, P=p0)
    b_rect = cv2.fisheye.undistortPoints(b[good], k1, d1, R=r1, P=p1)
    delta = a_rect[:, 0, 1] - b_rect[:, 0, 1]
    if not np.isfinite(delta).all():
        return {**report, "status": "invalid rectification"}
    return {**report, "status": "measured", "median_signed_vertical_px": float(np.median(delta)),
            "p95_absolute_vertical_px": float(np.percentile(np.abs(delta), 95))}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("calibration", type=Path)
    parser.add_argument("--pair", action="append", nargs=2, required=True, type=Path, metavar=("LEFT", "RIGHT"))
    args = parser.parse_args()
    views = sorted(json.loads(args.calibration.read_text())["cameras"], key=lambda v: v["view"])
    if [v["view"] for v in views] != [0, 1]:
        parser.error("Expected one left and one right passthrough calibration view")
    stereo = rectify(views)
    results = [score_pair(left, right, stereo) for left, right in args.pair]
    print(json.dumps({"rectification": "fixed profile", "pairs": results}, indent=2))
    return 0 if any(r["status"] == "measured" for r in results) else 2


if __name__ == "__main__":
    raise SystemExit(main())
