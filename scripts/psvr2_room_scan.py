#!/usr/bin/env python3
# Copyright 2026, Nick Kennedy
# SPDX-License-Identifier: BSL-1.0
"""Offline calibrated stereo room scanner for PS VR2 play-area suggestions.

Consumes:
  - A PS VR2 passthrough calibration profile (`passthrough.json`), and
  - A posed stereo keyframe directory recorded with `XRT_MACOS_ROOM_SCAN_DIR`.

Pipeline:
  1. Fisheye stereo rectification (`cv2.fisheye.stereoRectify`)
  2. StereoSGBM with left-right consistency check -> metric 3D points
  3. Multi-view 3D occupancy fusion keeping free, occupied, and unknown distinct
  4. 2D floor-clearance projection, safety erosion, and conservative polygon export
     for live preview via `monado-ctl --play-area review-scan`.

Run `--self-test` to verify the full pipeline on a synthetic textured 3D room.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import tempfile
from pathlib import Path
from typing import Any

import cv2
import numpy as np


def quat_to_rot(q: dict[str, float]) -> np.ndarray:
    x, y, z, w = (float(q[k]) for k in "xyzw")
    n = x * x + y * y + z * z + w * w
    if not np.isclose(n, 1.0, atol=1e-3):
        raise ValueError("Orientation must be a unit quaternion")
    return np.array(
        [
            [1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
            [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
            [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)],
        ],
        dtype=np.float64,
    )


def decode_bc4_unorm(payload: bytes, width: int, height: int) -> np.ndarray:
    """Vectorized BC4 unsigned normalized (4x4 block) decoder -> uint8 (H, W)."""
    if width % 4 != 0 or height % 4 != 0:
        raise ValueError(f"BC4 dimensions must be multiples of 4, got {width}x{height}")
    bx, by = width // 4, height // 4
    expected = bx * by * 8
    if len(payload) < expected:
        raise ValueError(f"BC4 payload too small: {len(payload)} < {expected}")
    raw = np.frombuffer(payload[:expected], dtype=np.uint8).reshape(by, bx, 8)
    r0 = raw[:, :, 0].astype(np.int32)
    r1 = raw[:, :, 1].astype(np.int32)

    # Build 8-entry palette per block.
    pal = np.zeros((by, bx, 8), dtype=np.uint8)
    pal[:, :, 0] = r0
    pal[:, :, 1] = r1
    gt = r0 > r1
    for i in range(1, 7):
        pal[:, :, i + 1] = np.where(gt, ((7 - i) * r0 + i * r1 + 3) // 7, 0)
    for i in range(1, 5):
        pal[:, :, i + 1] = np.where(~gt, ((5 - i) * r0 + i * r1 + 2) // 5, pal[:, :, i + 1])
    pal[:, :, 6] = np.where(~gt, 0, pal[:, :, 6])
    pal[:, :, 7] = np.where(~gt, 255, pal[:, :, 7])

    # Unpack 48 bits of 3-bit indices (little-endian) into 16 indices per block.
    bits = np.zeros((by, bx), dtype=np.uint64)
    for b in range(6):
        bits |= raw[:, :, 2 + b].astype(np.uint64) << np.uint64(8 * b)
    idx = np.stack([(bits >> np.uint64(3 * i)) & np.uint64(7) for i in range(16)], axis=-1).astype(np.intp)
    decoded = np.take_along_axis(pal, idx, axis=-1).reshape(by, bx, 4, 4)
    return decoded.transpose(0, 2, 1, 3).reshape(height, width)


def load_camera_image(path: Path, fmt: str, width: int, height: int) -> np.ndarray:
    if fmt == "bc4" or path.suffix.lower() == ".bc4":
        return decode_bc4_unorm(path.read_bytes(), width, height)
    if fmt == "l8" or path.suffix.lower() == ".raw":
        arr = np.frombuffer(path.read_bytes(), dtype=np.uint8)
        if arr.size != width * height:
            raise ValueError(f"Expected {width * height} raw bytes in {path}, got {arr.size}")
        return arr.reshape(height, width)
    img = cv2.imread(str(path), cv2.IMREAD_GRAYSCALE)
    if img is None or img.shape != (height, width):
        raise ValueError(f"Expected readable {width}x{height} image at {path}")
    return img


def load_calibration(path: Path) -> tuple[tuple[int, int], list[dict[str, Any]]]:
    data = json.loads(path.read_text())
    views = sorted(data["cameras"], key=lambda v: v["view"])
    if [v["view"] for v in views] != [0, 1]:
        raise ValueError("Calibration must contain views 0 and 1")
    size = (int(views[0]["width"]), int(views[0]["height"]))
    if size != (int(views[1]["width"]), int(views[1]["height"])):
        raise ValueError("Calibration left/right image sizes must match")
    parsed = []
    for v in views:
        k = v["intrinsics"]
        d = v["distortion"]
        pose = v["head_from_camera_xrt"]
        K = np.array([[k["fx"], 0.0, k["cx"]], [0.0, k["fy"], k["cy"]], [0.0, 0.0, 1.0]], dtype=np.float64)
        D = np.array([d[f"k{i}"] for i in range(1, 5)], dtype=np.float64)
        R_head_from_xrt = quat_to_rot(pose["orientation"])
        t_head_from_cam = np.array([pose["position"][a] for a in "xyz"], dtype=np.float64)
        # OpenCV camera frame is +X right, +Y down, +Z forward; XRT is +X right, +Y up, -Z forward.
        R_head_from_cv = R_head_from_xrt @ np.diag([1.0, -1.0, -1.0])
        parsed.append(
            {
                "K": K,
                "D": D,
                "R_head_from_cv": R_head_from_cv,
                "t_head_from_cam": t_head_from_cam,
            }
        )
    return size, parsed


class StereoRig:
    def __init__(self, size: tuple[int, int], cams: list[dict[str, Any]], rect_scale: float = 0.5):
        self.src_size = size
        self.cams = cams
        c0, c1 = cams[0], cams[1]
        R = c1["R_head_from_cv"].T @ c0["R_head_from_cv"]
        T = c1["R_head_from_cv"].T @ (c0["t_head_from_cam"] - c1["t_head_from_cam"])
        self.baseline = float(np.linalg.norm(T))
        if self.baseline < 0.01:
            raise ValueError("Stereo baseline is too small")

        rw = max(128, int(round(size[0] * rect_scale)) & ~3)
        rh = max(128, int(round(size[1] * rect_scale)) & ~3)
        self.rect_size = (rw, rh)

        # Use fisheye.stereoRectify for the exact epipolar rotations R0/R1, then construct a
        # centered pinhole projection matrix. OpenCV's automatic P0/P1 can place cx outside
        # the output image on wide-angle outward-toed fisheye rigs like PS VR2.
        R0, R1, _, P1_cv, Q = cv2.fisheye.stereoRectify(
            c0["K"],
            c0["D"],
            c1["K"],
            c1["D"],
            size,
            R,
            T,
            flags=cv2.CALIB_ZERO_DISPARITY,
            newImageSize=self.rect_size,
            balance=0.0,
            fov_scale=1.0,
        )
        tx_sign = -1.0 if float(P1_cv[0, 3]) < 0.0 else 1.0
        f_rect = 0.43 * float(rw)
        cx_rect = 0.5 * float(rw)
        cy_rect = 0.5 * float(rh)
        P0 = np.array([[f_rect, 0.0, cx_rect, 0.0], [0.0, f_rect, cy_rect, 0.0], [0.0, 0.0, 1.0, 0.0]], dtype=np.float64)
        P1 = np.array(
            [[f_rect, 0.0, cx_rect, tx_sign * f_rect * self.baseline], [0.0, f_rect, cy_rect, 0.0], [0.0, 0.0, 1.0, 0.0]],
            dtype=np.float64,
        )
        self.R0 = R0
        self.P0 = P0
        self.P1 = P1
        self.Q = Q
        self.fx = f_rect
        self.fy = f_rect
        self.cx = cx_rect
        self.cy = cy_rect
        self.rect_baseline = self.baseline
        self.map0 = cv2.fisheye.initUndistortRectifyMap(c0["K"], c0["D"], R0, P0, self.rect_size, cv2.CV_32FC1)
        self.map1 = cv2.fisheye.initUndistortRectifyMap(c1["K"], c1["D"], R1, P1, self.rect_size, cv2.CV_32FC1)
        self.clahe = cv2.createCLAHE(clipLimit=3.0, tileGridSize=(8, 8))

        # Head-from-rectified-left-camera rotation.
        self.R_head_from_rect0 = c0["R_head_from_cv"] @ R0.T
        self.t_head_from_cam0 = c0["t_head_from_cam"]

        num_disp = 64
        block = 7
        self.sgbm = cv2.StereoSGBM_create(
            minDisparity=0,
            numDisparities=num_disp,
            blockSize=block,
            P1=8 * block * block,
            P2=32 * block * block,
            disp12MaxDiff=1,
            uniquenessRatio=10,
            speckleWindowSize=100,
            speckleRange=2,
            mode=cv2.STEREO_SGBM_MODE_SGBM_3WAY,
        )

    def depth_map(self, left: np.ndarray, right: np.ndarray, min_z: float = 0.35, max_z: float = 4.5) -> np.ndarray:
        rect_l = cv2.remap(left, self.map0[0], self.map0[1], cv2.INTER_LINEAR, borderMode=cv2.BORDER_CONSTANT)
        rect_r = cv2.remap(right, self.map1[0], self.map1[1], cv2.INTER_LINEAR, borderMode=cv2.BORDER_CONSTANT)
        # Enhance dark linear IR images locally before stereo matching.
        eq_l = self.clahe.apply(rect_l)
        eq_r = self.clahe.apply(rect_r)

        disp_l = self.sgbm.compute(eq_l, eq_r).astype(np.float32) / 16.0
        # Reverse pass on horizontally flipped images for strict left-right consistency check.
        disp_r_flip = self.sgbm.compute(eq_r[:, ::-1], eq_l[:, ::-1]).astype(np.float32) / 16.0
        disp_r = disp_r_flip[:, ::-1]

        h, w = disp_l.shape
        xs = np.arange(w, dtype=np.float32)[None, :]
        valid = disp_l > 1.5
        xr = np.rint(xs - disp_l).astype(np.int32)
        in_bounds = valid & (xr >= 0) & (xr < w)
        xr_safe = np.clip(xr, 0, w - 1)
        ys = np.arange(h, dtype=np.int32)[:, None]
        lr_ok = in_bounds & (np.abs(disp_l - disp_r[ys, xr_safe]) <= 1.5)

        depth = np.zeros_like(disp_l, dtype=np.float32)
        denom = np.where(lr_ok, disp_l, 1.0)
        z = (self.fx * self.rect_baseline) / denom
        good = lr_ok & (z >= min_z) & (z <= max_z)
        depth[good] = z[good]
        return depth


class VoxelRoomGrid:
    """Bounded 3D occupancy grid keeping free, occupied, and unknown explicitly separate."""

    def __init__(self, center_xz: tuple[float, float], floor_y: float, half_extent_m: float = 4.0, voxel_m: float = 0.05):
        self.voxel_m = float(voxel_m)
        self.floor_y = float(floor_y)
        self.min_bound = np.array(
            [center_xz[0] - half_extent_m, floor_y - 0.35, center_xz[1] - half_extent_m], dtype=np.float64
        )
        nx = int(round((2.0 * half_extent_m) / self.voxel_m))
        ny = int(round(2.65 / self.voxel_m))
        nz = nx
        self.shape = (nx, ny, nz)
        self.occ = np.zeros(self.shape, dtype=np.uint16)
        self.free = np.zeros(self.shape, dtype=np.uint16)
        self.keyframes_fused = 0

    def _world_to_idx(self, pts: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
        idx = np.floor((pts - self.min_bound) / self.voxel_m).astype(np.int32)
        in_bounds = (
            (idx[:, 0] >= 0)
            & (idx[:, 0] < self.shape[0])
            & (idx[:, 1] >= 0)
            & (idx[:, 1] < self.shape[1])
            & (idx[:, 2] >= 0)
            & (idx[:, 2] < self.shape[2])
        )
        return idx, in_bounds

    def fuse_depth(
        self,
        rig: StereoRig,
        depth: np.ndarray,
        R_world_from_head: np.ndarray,
        t_world_from_head: np.ndarray,
        stride: int = 3,
    ) -> int:
        sub = depth[::stride, ::stride]
        ys, xs = np.nonzero(sub > 0)
        if ys.size == 0:
            return 0
        u = xs.astype(np.float64) * stride
        v = ys.astype(np.float64) * stride
        z = sub[ys, xs].astype(np.float64)

        pts_rect = np.stack([(u - rig.cx) * z / rig.fx, (v - rig.cy) * z / rig.fy, z], axis=-1)
        R_world_from_rect0 = R_world_from_head @ rig.R_head_from_rect0
        cam_origin = R_world_from_head @ rig.t_head_from_cam0 + t_world_from_head
        pts_world = pts_rect @ R_world_from_rect0.T + cam_origin

        # 1. Mark occupied surface voxels (deduplicated per keyframe).
        idx, valid = self._world_to_idx(pts_world)
        hit_idx = idx[valid]
        if hit_idx.size == 0:
            return 0
        occ_unique = np.unique(hit_idx, axis=0)
        self.occ[occ_unique[:, 0], occ_unique[:, 1], occ_unique[:, 2]] = np.minimum(
            self.occ[occ_unique[:, 0], occ_unique[:, 1], occ_unique[:, 2]].astype(np.uint32) + 1, 65535
        ).astype(np.uint16)

        # 2. Carve free space strictly in front of confirmed hits (stop 2.5 voxels before surface).
        vecs = pts_world[valid] - cam_origin
        dists = np.linalg.norm(vecs, axis=1)
        max_free_dist = dists - 2.5 * self.voxel_m
        usable = max_free_dist > 0.25
        if np.any(usable):
            vecs_u = vecs[usable]
            dists_u = dists[usable]
            dirs = vecs_u / dists_u[:, None]
            # Vectorized ray marching at 1.5 * voxel_m step along rays (up to 4.2m).
            step = self.voxel_m * 1.5
            s_vals = np.arange(0.20, float(max_free_dist[usable].max()), step, dtype=np.float64)
            free_chunks = []
            for s in s_vals:
                active = max_free_dist[usable] > s
                if not np.any(active):
                    continue
                sample_pts = cam_origin + dirs[active] * s
                fidx, fvalid = self._world_to_idx(sample_pts)
                if np.any(fvalid):
                    free_chunks.append(fidx[fvalid])
            if free_chunks:
                all_free = np.unique(np.concatenate(free_chunks, axis=0), axis=0)
                self.free[all_free[:, 0], all_free[:, 1], all_free[:, 2]] = np.minimum(
                    self.free[all_free[:, 0], all_free[:, 1], all_free[:, 2]].astype(np.uint32) + 1, 65535
                ).astype(np.uint16)

        self.keyframes_fused += 1
        return int(hit_idx.shape[0])

    def build_clearance_map(self, min_hits: int = 2) -> tuple[np.ndarray, np.ndarray]:
        """Return (clear_mask, obstacle_mask) as 2D (nx, nz) boolean arrays."""
        req = 1 if self.keyframes_fused < 2 else min_hits
        occupied = (self.occ >= req) & (self.occ.astype(np.float32) >= 0.25 * self.free.astype(np.float32))
        free_vox = (self.free >= req) & (self.occ == 0)

        def y_to_iy(y: float) -> int:
            return int(np.clip(math.floor((y - self.min_bound[1]) / self.voxel_m), 0, self.shape[1] - 1))

        f0, f1 = y_to_iy(self.floor_y - 0.10), y_to_iy(self.floor_y + 0.10) + 1
        o0, o1 = y_to_iy(self.floor_y + 0.12), y_to_iy(self.floor_y + 2.00) + 1

        floor_seen = np.any(occupied[:, f0:f1, :], axis=1)
        obstacle = np.any(occupied[:, o0:o1, :], axis=1)
        clear = floor_seen & np.all(free_vox[:, o0:o1, :], axis=1)
        return clear, obstacle

    def estimate_floor_y(self, median_head_y: float, min_hits: int = 2, min_cells: int = 60) -> float | None:
        """Estimate floor elevation as the lowest strong horizontal surface below the head."""
        req = 1 if self.keyframes_fused < 2 else min_hits
        occupied = (self.occ >= req) & (self.occ.astype(np.float32) >= 0.25 * self.free.astype(np.float32))
        # Upward-facing surface voxels: occupied with non-occupied cell immediately above.
        top_exposed = occupied.copy()
        top_exposed[:, :-1, :] &= ~occupied[:, 1:, :]
        counts = top_exposed.sum(axis=(0, 2)).astype(np.float64)

        y_min = median_head_y - 2.30
        y_max = median_head_y - 0.70
        lo = max(1, int(math.floor((y_min - self.min_bound[1]) / self.voxel_m)))
        hi = min(self.shape[1] - 2, int(math.ceil((y_max - self.min_bound[1]) / self.voxel_m)))
        if hi <= lo:
            return None

        # 3-slice (+/-1 voxel) horizontal support per elevation.
        support = np.array([counts[iy - 1 : iy + 2].sum() for iy in range(lo, hi + 1)], dtype=np.float64)
        peak = float(support.max()) if support.size > 0 else 0.0
        threshold = max(float(min_cells), 0.25 * peak)
        candidates = np.nonzero(support >= threshold)[0]
        if candidates.size == 0:
            return None

        # Pick the lowest qualifying local peak (avoids desktops/beds winning over the floor).
        best_rel = int(candidates[0])
        while best_rel + 1 < support.size and support[best_rel + 1] >= support[best_rel]:
            best_rel += 1
        best_iy = lo + best_rel
        w_slice = counts[best_iy - 1 : best_iy + 2]
        ys = self.min_bound[1] + (np.arange(best_iy - 1, best_iy + 2) + 0.5) * self.voxel_m
        return float(np.sum(w_slice * ys) / np.sum(w_slice))

    def export_mesh_obj(self, path: Path, min_hits: int = 2) -> int:
        """Export exposed faces of occupied voxels as a triangulated Wavefront OBJ mesh."""
        req = 1 if self.keyframes_fused < 2 else min_hits
        occupied = (self.occ >= req) & (self.occ.astype(np.float32) >= 0.25 * self.free.astype(np.float32))
        nx, ny, nz = self.shape
        v_size = self.voxel_m
        ox, oy, oz = self.min_bound

        # Face definitions: (dx, dy, dz, 4 corner offsets in (x,y,z) CCW from outside).
        faces = [
            (1, 0, 0, ((1, 0, 0), (1, 1, 0), (1, 1, 1), (1, 0, 1))),
            (-1, 0, 0, ((0, 0, 1), (0, 1, 1), (0, 1, 0), (0, 0, 0))),
            (0, 1, 0, ((0, 1, 0), (0, 1, 1), (1, 1, 1), (1, 1, 0))),
            (0, -1, 0, ((0, 0, 1), (0, 0, 0), (1, 0, 0), (1, 0, 1))),
            (0, 0, 1, ((0, 0, 1), (1, 0, 1), (1, 1, 1), (0, 1, 1))),
            (0, 0, -1, ((1, 0, 0), (0, 0, 0), (0, 1, 0), (1, 1, 0))),
        ]
        lines = ["# PS VR2 stereo room scan surface mesh\n"]
        vert_idx = 1
        tri_count = 0
        for dx, dy, dz, corners in faces:
            neighbor = np.zeros_like(occupied)
            sx0, sx1 = max(0, -dx), min(nx, nx - dx)
            sy0, sy1 = max(0, -dy), min(ny, ny - dy)
            sz0, sz1 = max(0, -dz), min(nz, nz - dz)
            neighbor[sx0:sx1, sy0:sy1, sz0:sz1] = occupied[sx0 + dx : sx1 + dx, sy0 + dy : sy1 + dy, sz0 + dz : sz1 + dz]
            exposed = occupied & (~neighbor)
            ixs, iys, izs = np.nonzero(exposed)
            for ix, iy, iz in zip(ixs.tolist(), iys.tolist(), izs.tolist()):
                for cx, cy, cz in corners:
                    lines.append(f"v {ox + (ix + cx) * v_size:.4f} {oy + (iy + cy) * v_size:.4f} {oz + (iz + cz) * v_size:.4f}\n")
                lines.append(f"f {vert_idx} {vert_idx + 1} {vert_idx + 2}\n")
                lines.append(f"f {vert_idx} {vert_idx + 2} {vert_idx + 3}\n")
                vert_idx += 4
                tri_count += 2
        path.write_text("".join(lines))
        return tri_count


def polygon_valid(points: list[tuple[float, float]]) -> bool:
    """Matches u_play_area_valid() in src/xrt/auxiliary/util/u_play_area.c."""
    n = len(points)
    if n < 3 or n > 32:
        return False

    def cross(a, b, c):
        return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])

    def on_seg(a, b, p):
        return (
            abs(cross(a, b, p)) < 1e-6
            and min(a[0], b[0]) <= p[0] <= max(a[0], b[0])
            and min(a[1], b[1]) <= p[1] <= max(a[1], b[1])
        )

    def intersects(a, b, c, d):
        return (
            (cross(a, b, c) * cross(a, b, d) < 0 and cross(c, d, a) * cross(c, d, b) < 0)
            or on_seg(a, b, c)
            or on_seg(a, b, d)
            or on_seg(c, d, a)
            or on_seg(c, d, b)
        )

    twice_area = 0.0
    for i in range(n):
        a = points[i]
        b = points[(i + 1) % n]
        if math.hypot(a[0] - b[0], a[1] - b[1]) < 0.05:
            return False
        twice_area += a[0] * b[1] - b[0] * a[1]
        for j in range(i + 2, n):
            if i == 0 and j == n - 1:
                continue
            if intersects(a, b, points[j], points[(j + 1) % n]):
                return False
    return abs(twice_area) >= 0.2


def contour_fits_component(contour: np.ndarray, component: np.ndarray) -> bool:
    filled = np.zeros_like(component)
    cv2.fillPoly(filled, [contour], 1)
    if np.any(filled & (component == 0)):
        return False

    # Rasterization can miss an edge that clips an unsafe cell without covering its centre.
    points = contour[:, 0, :]
    for start, end in zip(points, np.roll(points, -1, axis=0)):
        z0, x0 = np.minimum(start, end)
        z1, x1 = np.maximum(start, end)
        rows, cols = np.where(component[x0 : x1 + 1, z0 : z1 + 1] == 0)
        offsets = (cols + z0 - start[0], rows + x0 - start[1])
        enter = np.zeros(rows.size)
        leave = np.ones(rows.size)
        for delta, offset in zip(end - start, offsets):
            if delta == 0:
                leave[offset != 0] = 0
                continue
            first = (offset - 0.5) / delta
            second = (offset + 0.5) / delta
            enter = np.maximum(enter, np.minimum(first, second))
            leave = np.minimum(leave, np.maximum(first, second))
        if np.any(enter < leave):
            return False
    return True


def extract_play_area_polygon(
    grid: VoxelRoomGrid,
    clear: np.ndarray,
    obstacle: np.ndarray,
    seed_xz: tuple[float, float],
    margin_m: float = 0.30,
) -> list[tuple[float, float]]:
    clean = (clear & ~obstacle).astype(np.uint8)

    margin_vox = max(1, int(math.ceil(margin_m / grid.voxel_m)))
    k_erode = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (2 * margin_vox + 1, 2 * margin_vox + 1))
    safe = cv2.erode(clean, k_erode, borderType=cv2.BORDER_CONSTANT, borderValue=0)

    num_labels, labels, stats, _ = cv2.connectedComponentsWithStats(safe, connectivity=4)
    if num_labels <= 1:
        return []

    sx = int(np.clip(math.floor((seed_xz[0] - grid.min_bound[0]) / grid.voxel_m), 0, grid.shape[0] - 1))
    sz = int(np.clip(math.floor((seed_xz[1] - grid.min_bound[2]) / grid.voxel_m), 0, grid.shape[2] - 1))
    seed_label = int(labels[sx, sz])
    if seed_label == 0:
        # Fallback to largest safe connected component.
        areas = stats[1:, cv2.CC_STAT_AREA]
        seed_label = int(np.argmax(areas)) + 1

    comp = (labels == seed_label).astype(np.uint8)
    contours, _ = cv2.findContours(comp, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
    if not contours:
        return []
    contour = max(contours, key=cv2.contourArea)

    # Try increasing Douglas-Peucker epsilon until we get a valid polygon with <= 32 vertices.
    for eps in (0.0, 0.8, 1.5, 2.5, 4.0, 6.0, 9.0):
        approx = cv2.approxPolyDP(contour, eps, closed=True)
        if not contour_fits_component(approx, comp):
            continue
        pts = []
        for pt in approx[:, 0, :]:
            # OpenCV contour coords are (col=iz, row=ix) on our (nx, nz) array.
            iz, ix = float(pt[0]), float(pt[1])
            wx = grid.min_bound[0] + (ix + 0.5) * grid.voxel_m
            wz = grid.min_bound[2] + (iz + 0.5) * grid.voxel_m
            pts.append((round(wx, 4), round(wz, 4)))
        if polygon_valid(pts):
            return pts
    return []


def write_play_area_candidate(path: Path, session: str, floor_y: float, points: list[tuple[float, float]]) -> None:
    lines = [f"room-scan-v1 {session}\n", f"{len(points)} {floor_y:.9g}\n"]
    for x, z in points:
        lines.append(f"{x:.9g} {z:.9g}\n")
    fd, temp_path = tempfile.mkstemp(dir=path.parent, prefix=".play-area-candidate-")
    try:
        with os.fdopen(fd, "w") as output:
            output.writelines(lines)
            output.flush()
            os.fsync(output.fileno())
        os.replace(temp_path, path)
    finally:
        Path(temp_path).unlink(missing_ok=True)


def save_debug_png(
    path: Path,
    grid: VoxelRoomGrid,
    clear: np.ndarray,
    obstacle: np.ndarray,
    polygon: list[tuple[float, float]],
    head_positions: list[tuple[float, float]],
) -> None:
    nx, _, nz = grid.shape
    img = np.full((nx, nz, 3), 36, dtype=np.uint8)  # Dark gray = unknown
    img[clear] = (60, 170, 75)  # Green = verified clear floor
    img[obstacle] = (50, 60, 220)  # Red (BGR) = obstacle

    if polygon:
        poly_px = np.array(
            [
                [
                    int(round((z - grid.min_bound[2]) / grid.voxel_m)),
                    int(round((x - grid.min_bound[0]) / grid.voxel_m)),
                ]
                for x, z in polygon
            ],
            dtype=np.int32,
        ).reshape(-1, 1, 2)
        cv2.polylines(img, [poly_px], isClosed=True, color=(255, 230, 60), thickness=2)

    for hx, hz in head_positions:
        ix = int(round((hx - grid.min_bound[0]) / grid.voxel_m))
        iz = int(round((hz - grid.min_bound[2]) / grid.voxel_m))
        if 0 <= ix < nx and 0 <= iz < nz:
            cv2.circle(img, (iz, ix), 2, (0, 235, 255), -1)

    cv2.imwrite(str(path), cv2.resize(img, (nz * 4, nx * 4), interpolation=cv2.INTER_NEAREST))


def run_scan(
    calibration_path: Path,
    capture_dir: Path,
    floor_y_override: float | None = None,
    auto_floor: bool = False,
    margin_m: float = 0.30,
    voxel_m: float = 0.05,
    rect_scale: float = 0.5,
) -> dict[str, Any]:
    size, cams = load_calibration(calibration_path)
    rig = StereoRig(size, cams, rect_scale=rect_scale)

    manifest_path = capture_dir / "keyframes.jsonl"
    records = [json.loads(line) for line in manifest_path.read_text().splitlines() if line.strip()]
    if not records:
        raise ValueError(f"No keyframes in {manifest_path}")

    images = {r[eye] for r in records for eye in ("left", "right")}
    if len(images) != 2 * len(records):
        raise ValueError("Capture manifest reuses keyframe image paths")
    sessions = {r.get("capture_session") for r in records}
    if len(sessions) != 1:
        raise ValueError("Capture manifest contains multiple sessions")
    session = sessions.pop()
    if session is not None and (not isinstance(session, str) or re.fullmatch(r"[0-9a-f]{32}", session) is None):
        raise ValueError("Invalid capture session identifier")

    head_positions = [(float(r["head_pose"]["position"]["x"]), float(r["head_pose"]["position"]["z"])) for r in records]
    median_head_y = float(np.median([float(r["head_pose"]["position"]["y"]) for r in records]))
    floor_samples = [float(r["floor_y"]) for r in records if r.get("floor_y") is not None]
    if floor_y_override is not None:
        floor_y = float(floor_y_override)
    elif floor_samples and not auto_floor:
        floor_y = float(np.median(floor_samples))
    else:
        # Initial grid anchor 1.6 m below median head height; refined below if auto_floor finds a plane.
        floor_y = median_head_y - 1.6

    center_xz = (float(np.mean([p[0] for p in head_positions])), float(np.mean([p[1] for p in head_positions])))
    if not all(math.isfinite(v) for v in (floor_y, *center_xz)):
        raise ValueError("Floor and capture positions must be finite")
    grid = VoxelRoomGrid(center_xz=center_xz, floor_y=floor_y, half_extent_m=4.0, voxel_m=voxel_m)

    total_points = 0
    for rec in records:
        w, h = int(rec["width"]), int(rec["height"])
        fmt = str(rec.get("format", "png"))
        left = load_camera_image(capture_dir / rec["left"], fmt, w, h)
        right = load_camera_image(capture_dir / rec["right"], fmt, w, h)
        depth = rig.depth_map(left, right)
        R_wh = quat_to_rot(rec["head_pose"]["orientation"])
        t_wh = np.array([rec["head_pose"]["position"][a] for a in "xyz"], dtype=np.float64)
        total_points += grid.fuse_depth(rig, depth, R_wh, t_wh)

    estimated_floor_y = grid.estimate_floor_y(median_head_y)
    if (auto_floor or (floor_y_override is None and not floor_samples)) and estimated_floor_y is not None:
        floor_y = estimated_floor_y
        grid.floor_y = floor_y

    clear, obstacle = grid.build_clearance_map()
    polygon = extract_play_area_polygon(grid, clear, obstacle, seed_xz=head_positions[0], margin_m=margin_m)
    return {
        "capture_session": session,
        "has_measured_floor": floor_y_override is not None or bool(floor_samples) or (estimated_floor_y is not None),
        "keyframes": len(records),
        "fused_points": total_points,
        "floor_y": floor_y,
        "estimated_floor_y": estimated_floor_y,
        "polygon": polygon,
        "valid_polygon": polygon_valid(polygon),
        "grid": grid,
        "clear": clear,
        "obstacle": obstacle,
        "head_positions": head_positions,
    }


def _render_synthetic_fisheye(
    size: tuple[int, int],
    K: np.ndarray,
    D: np.ndarray,
    R_world_from_cv: np.ndarray,
    t_world_from_cam: np.ndarray,
    room_half_w: float,
    room_half_d: float,
    room_h: float,
    box_min: np.ndarray,
    box_max: np.ndarray,
) -> tuple[np.ndarray, np.ndarray]:
    """Ray-cast a textured 3D room + obstacle box through an exact OpenCV fisheye camera."""
    w, h = size
    us, vs = np.meshgrid(np.arange(w, dtype=np.float64), np.arange(h, dtype=np.float64))
    pts = np.stack([us, vs], axis=-1).reshape(-1, 1, 2)
    undist = cv2.fisheye.undistortPoints(pts, K, D).reshape(h, w, 2)
    rays_cv = np.concatenate([undist, np.ones((h, w, 1), dtype=np.float64)], axis=-1)
    rays_cv /= np.linalg.norm(rays_cv, axis=-1, keepdims=True)
    rays_w = rays_cv @ R_world_from_cv.T

    orig = t_world_from_cam
    t_best = np.full((h, w), 1e9, dtype=np.float64)

    # Intersect floor (y=0), ceiling (y=room_h), and 4 walls (x=+-W, z=+-D).
    planes = [
        (1, 0.0),
        (1, room_h),
        (0, -room_half_w),
        (0, room_half_w),
        (2, -room_half_d),
        (2, room_half_d),
    ]
    for axis, val in planes:
        denom = rays_w[:, :, axis]
        safe = np.abs(denom) > 1e-6
        t = np.where(safe, (val - orig[axis]) / np.where(safe, denom, 1.0), 1e9)
        hit = (t > 0.1) & (t < t_best)
        t_best = np.where(hit, t, t_best)

    # Intersect axis-aligned obstacle box.
    inv_d = np.where(np.abs(rays_w) > 1e-6, 1.0 / np.where(np.abs(rays_w) > 1e-6, rays_w, 1.0), 1e9)
    t0 = (box_min - orig) * inv_d
    t1 = (box_max - orig) * inv_d
    tmin = np.max(np.minimum(t0, t1), axis=-1)
    tmax = np.min(np.maximum(t0, t1), axis=-1)
    box_hit = (tmax >= np.maximum(tmin, 0.1)) & (tmin < t_best)
    t_best = np.where(box_hit, tmin, t_best)

    hit_w = orig + rays_w * t_best[:, :, None]
    # Rich multi-frequency procedural texture so SGBM has crisp correspondences everywhere.
    tex = (
        128.0
        + 45.0 * np.sin(hit_w[:, :, 0] * 19.0) * np.cos(hit_w[:, :, 2] * 17.0)
        + 35.0 * np.sin((hit_w[:, :, 0] + hit_w[:, :, 1]) * 31.0)
        + 25.0 * np.cos((hit_w[:, :, 1] * 29.0) - hit_w[:, :, 2] * 23.0)
    )
    img = np.clip(tex, 10, 245).astype(np.uint8)
    z_cv = np.einsum("ijk,ijk->ij", hit_w - orig, np.broadcast_to(R_world_from_cv[:, 2], rays_w.shape))
    return img, z_cv.astype(np.float32)


def run_self_test() -> int:
    size = (512, 508)
    K = np.array([[240.0, 0.0, 256.0], [0.0, 240.0, 254.0], [0.0, 0.0, 1.0]], dtype=np.float64)
    D = np.array([-0.04, 0.008, -0.002, 0.0], dtype=np.float64)
    calib = {
        "cameras": [
            {
                "view": 0,
                "width": size[0],
                "height": size[1],
                "intrinsics": {"fx": 240.0, "fy": 240.0, "cx": 256.0, "cy": 254.0},
                "distortion": {"k1": -0.04, "k2": 0.008, "k3": -0.002, "k4": 0.0},
                "head_from_camera_xrt": {
                    "position": {"x": -0.07, "y": 0.0, "z": 0.0},
                    "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0},
                },
            },
            {
                "view": 1,
                "width": size[0],
                "height": size[1],
                "intrinsics": {"fx": 240.0, "fy": 240.0, "cx": 256.0, "cy": 254.0},
                "distortion": {"k1": -0.04, "k2": 0.008, "k3": -0.002, "k4": 0.0},
                "head_from_camera_xrt": {
                    "position": {"x": 0.07, "y": 0.0, "z": 0.0},
                    "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0},
                },
            },
        ]
    }

    # 4m x 4m room with a solid obstacle box at x in [0.6, 1.8], z in [-1.8, -0.6], y in [0, 1.2].
    box_min = np.array([0.6, 0.0, -1.8])
    box_max = np.array([1.8, 1.2, -0.6])

    with tempfile.TemporaryDirectory(prefix="psvr2_room_scan_selftest_") as tmp:
        tmp_dir = Path(tmp)
        calib_path = tmp_dir / "passthrough.json"
        calib_path.write_text(json.dumps(calib))

        # Render 8 views looking around the room (pitched slightly down to see floor + walls + box).
        manifest_lines = []
        pitch = math.radians(-22.0)
        for i in range(8):
            yaw = i * (2.0 * math.pi / 8.0)
            cy, sy = math.cos(yaw / 2.0), math.sin(yaw / 2.0)
            cp, sp = math.cos(pitch / 2.0), math.sin(pitch / 2.0)
            # q = q_yaw * q_pitch
            q = {"x": cy * sp, "y": sy * cp, "z": -sy * sp, "w": cy * cp}
            pos = {"x": 0.0, "y": 1.55, "z": 0.0}
            R_wh = quat_to_rot(q)
            t_wh = np.array([pos["x"], pos["y"], pos["z"]])

            imgs = []
            for view_idx, cx in enumerate((-0.07, 0.07)):
                R_w_cv = R_wh @ np.diag([1.0, -1.0, -1.0])
                t_w_cam = R_wh @ np.array([cx, 0.0, 0.0]) + t_wh
                img, _ = _render_synthetic_fisheye(size, K, D, R_w_cv, t_w_cam, 2.0, 2.0, 2.5, box_min, box_max)
                imgs.append(img)

            l_name, r_name = f"kf_{i:04d}_left.png", f"kf_{i:04d}_right.png"
            cv2.imwrite(str(tmp_dir / l_name), imgs[0])
            cv2.imwrite(str(tmp_dir / r_name), imgs[1])
            manifest_lines.append(
                json.dumps(
                    {
                        "index": i,
                        "timestamp_ns": (i + 1) * 1_000_000_000,
                        "width": size[0],
                        "height": size[1],
                        "format": "png",
                        "left": l_name,
                        "right": r_name,
                        "head_pose": {"position": pos, "orientation": q},
                        "floor_y": 0.0,
                    }
                )
            )
        (tmp_dir / "keyframes.jsonl").write_text("\n".join(manifest_lines) + "\n")

        res = run_scan(calib_path, tmp_dir, auto_floor=True, margin_m=0.25, voxel_m=0.05, rect_scale=1.0)
        assert res["fused_points"] > 10000
        assert res["estimated_floor_y"] is not None
        assert abs(res["estimated_floor_y"] - 0.0) < 0.08, f"Auto floor error: {res['estimated_floor_y']}"
        assert np.any(res["obstacle"])
        assert not res["valid_polygon"], "Sparse clearance observations should withhold export"
        mesh_path = tmp_dir / "room_mesh.obj"
        tri_count = res["grid"].export_mesh_obj(mesh_path)
        assert tri_count > 500 and mesh_path.stat().st_size > 1000

        # Use dense, known geometry to exercise successful export and enclosed holes.
        grid = VoxelRoomGrid(center_xz=(0, 0), floor_y=0, half_extent_m=2.0, voxel_m=0.05)
        grid.keyframes_fused = 2
        floor_index = int((0.0 - grid.min_bound[1]) / grid.voxel_m)
        air_start = int((0.12 - grid.min_bound[1]) / grid.voxel_m)
        air_end = int((2.0 - grid.min_bound[1]) / grid.voxel_m) + 1
        grid.occ[5:75, floor_index, 5:75] = 2
        grid.free[5:75, air_start:air_end, 5:75] = 2
        clear, obstacle = grid.build_clearance_map()
        poly = extract_play_area_polygon(grid, clear, obstacle, seed_xz=(1, 1))
        assert polygon_valid(poly)

        grid.free[40, air_end - 1, 40] = 0
        clear, obstacle = grid.build_clearance_map()
        assert not clear[40, 40] and not obstacle[40, 40]
        assert not extract_play_area_polygon(grid, clear, obstacle, seed_xz=(1, 1))
        grid.occ[40, air_end - 1, 40] = 2
        clear, obstacle = grid.build_clearance_map()
        assert not clear[40, 40] and obstacle[40, 40]
        assert not extract_play_area_polygon(grid, clear, obstacle, seed_xz=(1, 1))

        candidate = tmp_dir / "play-area-candidate-v1.txt"
        session = "00" * 16
        write_play_area_candidate(candidate, session, 0.0, poly)
        assert candidate.read_text().splitlines()[0] == f"room-scan-v1 {session}"
        assert candidate.stat().st_mode & 0o777 == 0o600

        # Verify BC4 decoder round-trip on a synthetic gradient block.
        test_block = bytes([200, 50, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88])
        bc4_img = decode_bc4_unorm(test_block, 4, 4)
        assert bc4_img.shape == (4, 4) and bc4_img[0, 0] == 200

        print(
            json.dumps(
                {
                    "self_test": "PASS",
                    "keyframes": res["keyframes"],
                    "fused_points": res["fused_points"],
                    "estimated_floor_y": round(res["estimated_floor_y"], 4),
                    "mesh_triangles": tri_count,
                    "sparse_capture_exported": res["valid_polygon"],
                    "fully_observed_polygon_vertices": len(poly),
                },
                indent=2,
            )
        )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Run synthetic 3D room self-test")
    parser.add_argument("calibration", nargs="?", type=Path, help="Path to passthrough.json")
    parser.add_argument("capture_dir", nargs="?", type=Path, help="Directory with keyframes.jsonl and stereo frames")
    parser.add_argument("--floor-y", type=float, default=None, help="Override floor Y in tracking-origin metres")
    parser.add_argument("--auto-floor", action="store_true", help="Estimate floor Y from lowest horizontal scan surface")
    parser.add_argument("--margin-m", type=float, default=0.30, help="Safety erosion margin in metres (default: 0.30)")
    parser.add_argument("--voxel-m", type=float, default=0.05, help="Voxel size in metres (default: 0.05)")
    parser.add_argument("--rect-scale", type=float, default=0.5, help="Rectified stereo scale factor (default: 0.5)")
    parser.add_argument(
        "--stage-candidate", action="store_true", help="Stage a draft inside the active capture directory"
    )
    parser.add_argument("--out-debug-png", type=Path, default=None, help="Write top-down clearance debug PNG")
    parser.add_argument("--out-mesh-obj", type=Path, default=None, help="Write triangulated surface mesh (.obj)")
    parser.add_argument("--out-json", type=Path, default=None, help="Write summary JSON")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()
    if args.calibration is None or args.capture_dir is None:
        parser.error("Provide both calibration and capture_dir (or use --self-test)")

    res = run_scan(
        args.calibration,
        args.capture_dir,
        floor_y_override=args.floor_y,
        auto_floor=args.auto_floor,
        margin_m=args.margin_m,
        voxel_m=args.voxel_m,
        rect_scale=args.rect_scale,
    )
    summary = {
        "keyframes": res["keyframes"],
        "fused_points": res["fused_points"],
        "floor_y": res["floor_y"],
        "estimated_floor_y": res["estimated_floor_y"],
        "valid_polygon": res["valid_polygon"],
        "polygon_vertices": len(res["polygon"]),
        "polygon": res["polygon"],
    }
    if args.out_mesh_obj is not None:
        summary["mesh_triangles"] = res["grid"].export_mesh_obj(args.out_mesh_obj)
    if args.out_debug_png is not None:
        save_debug_png(
            args.out_debug_png,
            res["grid"],
            res["clear"],
            res["obstacle"],
            res["polygon"],
            res["head_positions"],
        )
    if args.out_json is not None:
        args.out_json.write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))
    if not res["valid_polygon"]:
        return 2
    if args.stage_candidate:
        if res["capture_session"] is None:
            parser.exit(2, "This capture has no session identifier. Start a new capture to stage a candidate.\n")
        if not res["has_measured_floor"]:
            parser.exit(2, "Provide a measured floor in tracking-origin metres with --floor-y.\n")
        write_play_area_candidate(
            args.capture_dir / "play-area-candidate-v1.txt", res["capture_session"], res["floor_y"], res["polygon"]
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
