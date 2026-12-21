#!/usr/bin/env python3
# Copyright 2026, Nick Kennedy
# SPDX-License-Identifier: BSL-1.0
"""Guided 4-camera PS VR2 Sense self-calibration starting from a nominal headset prior.

Uses known 3D Sense LED constellation geometry + multi-camera IF8 2D blob centroids
collected while waving the controller(s) across the 4 tracking cameras to refine:
  - Camera 1..3 relative 6DoF extrinsics (T_rig_camera, with camera 0 as rig origin)
  - Per-camera principal points (cx, cy) and optional focal lengths (fx, fy)
while keeping fisheye distortion (k1..k4) fixed to the nominal PS VR2 lens model.

Run `--self-test` to simulate calibrating a second headset with perturbed extrinsics
and principal points starting from a nominal calibration.
"""

from __future__ import annotations

import argparse
import copy
import json
import math
from pathlib import Path
from typing import Any

import cv2
import numpy as np
from scipy.optimize import least_squares

from psvr2_tracking_calibration_assemble import FORMAT, xrt_pose_from_opencv_transform


def rodrigues(rvec: np.ndarray) -> np.ndarray:
    R, _ = cv2.Rodrigues(np.asarray(rvec, dtype=np.float64).reshape(3, 1))
    return R


def rvec_from_rot(R: np.ndarray) -> np.ndarray:
    rvec, _ = cv2.Rodrigues(np.asarray(R, dtype=np.float64))
    return rvec.reshape(3)


def project_fisheye_equidistant4(
    pts_cam: np.ndarray, fx: float, fy: float, cx: float, cy: float, k: np.ndarray
) -> tuple[np.ndarray, np.ndarray]:
    """Project (N, 3) OpenCV camera-frame points with OpenCV's 4-term equidistant model."""
    x, y, z = pts_cam[:, 0], pts_cam[:, 1], pts_cam[:, 2]
    r = np.hypot(x, y)
    theta = np.arctan2(r, z)
    t2 = theta * theta
    theta_d = theta * (1.0 + t2 * (k[0] + t2 * (k[1] + t2 * (k[2] + t2 * k[3]))))
    scale = np.where(r > 1e-9, theta_d / np.where(r > 1e-9, r, 1.0), 1.0)
    u = fx * (x * scale) + cx
    v = fy * (y * scale) + cy
    valid = (z > 0.05) & (theta < math.radians(88.0))
    return np.stack([u, v], axis=-1), valid


def default_sense_led_ring() -> np.ndarray:
    """17-LED representative 3D ring geometry (metres) used for self-test / fallback."""
    angles = np.linspace(0.0, 2.0 * math.pi, 17, endpoint=False)
    r = 0.062
    x = r * np.cos(angles)
    y = r * np.sin(angles)
    z = 0.022 * np.sin(2.0 * angles) + 0.012 * np.cos(3.0 * angles)
    return np.stack([x, y, z], axis=-1)


def _extract_rig(calib: dict[str, Any]) -> tuple[list[dict[str, Any]], list[np.ndarray], list[np.ndarray]]:
    cams = sorted(calib["cameras"], key=lambda c: int(c["camera"]))
    if [int(c["camera"]) for c in cams] != [0, 1, 2, 3]:
        raise ValueError("Nominal calibration must contain cameras 0..3")
    intr = []
    R_rig_cam = []
    t_rig_cam = []
    for c in cams:
        ci = c["calibration"]["intrinsics"]
        cd = c["calibration"]["distortion"]
        intr.append(
            {
                "fx": float(ci["fx"]),
                "fy": float(ci["fy"]),
                "cx": float(ci["cx"]),
                "cy": float(ci["cy"]),
                "k": np.array([float(cd[f"k{i}"]) for i in range(1, 5)], dtype=np.float64),
            }
        )
        T = np.asarray(c["transform_to_rig_T_rig_camera_opencv"], dtype=np.float64)
        R_rig_cam.append(T[:3, :3].copy())
        t_rig_cam.append(T[:3, 3].copy())
    return intr, R_rig_cam, t_rig_cam


def _init_frame_pose(
    obs: list[dict[str, Any]],
    led_points: np.ndarray,
    intr: list[dict[str, Any]],
    R_rig_cam: list[np.ndarray],
    t_rig_cam: list[np.ndarray],
) -> tuple[np.ndarray, np.ndarray] | None:
    """Initialize controller pose T_rig_ctrl via per-camera fisheye PnP on the camera with most blobs."""
    by_cam: dict[int, list[dict[str, Any]]] = {}
    for o in obs:
        by_cam.setdefault(int(o["camera"]), []).append(o)
    for cam_id, cam_obs in sorted(by_cam.items(), key=lambda kv: -len(kv[1])):
        if len(cam_obs) < 4:
            continue
        ci = intr[cam_id]
        K = np.array([[ci["fx"], 0.0, ci["cx"]], [0.0, ci["fy"], ci["cy"]], [0.0, 0.0, 1.0]], dtype=np.float64)
        D = ci["k"].reshape(4, 1)
        pts_3d = np.array(
            [o["led_pos"] if "led_pos" in o else led_points[int(o["led_id"])] for o in cam_obs],
            dtype=np.float64,
        )
        pts_2d = np.array([[float(o["u"]), float(o["v"])] for o in cam_obs], dtype=np.float64).reshape(-1, 1, 2)
        undist = cv2.fisheye.undistortPoints(pts_2d, K, D).reshape(-1, 2)
        ok, rvec_c, tvec_c, _ = cv2.solvePnPRansac(
            pts_3d,
            undist,
            np.eye(3, dtype=np.float64),
            None,
            reprojectionError=0.05,
            flags=cv2.SOLVEPNP_EPNP,
        )
        if not ok:
            continue
        R_c_ctrl = rodrigues(rvec_c)
        t_c_ctrl = tvec_c.reshape(3)
        # Convert T_cam_ctrl -> T_rig_ctrl = T_rig_cam @ T_cam_ctrl
        R_r_ctrl = R_rig_cam[cam_id] @ R_c_ctrl
        t_r_ctrl = R_rig_cam[cam_id] @ t_c_ctrl + t_rig_cam[cam_id]
        return rvec_from_rot(R_r_ctrl), t_r_ctrl
    return None


def self_calibrate(
    nominal_calib: dict[str, Any],
    frames: list[dict[str, Any]],
    led_points: np.ndarray,
    refine_principal_point: bool = True,
    refine_focal: bool = False,
    headset_serial: str | None = None,
) -> tuple[dict[str, Any], dict[str, Any]]:
    nom_intr, nom_R, nom_t = _extract_rig(nominal_calib)

    # Filter frames that can be initialized with PnP.
    usable_frames = []
    init_poses = []
    for f in frames:
        pose = _init_frame_pose(f["observations"], led_points, nom_intr, nom_R, nom_t)
        if pose is not None:
            usable_frames.append(f)
            init_poses.append(pose)
    if len(usable_frames) < 6:
        raise ValueError(f"Need at least 6 valid multi-camera frames, got {len(usable_frames)}")

    # Pack flat observation arrays for vectorized residual evaluation.
    obs_frame = []
    obs_cam = []
    obs_pts3d_list = []
    obs_uv = []
    cam_counts = [0, 0, 0, 0]
    for fi, f in enumerate(usable_frames):
        for o in f["observations"]:
            c = int(o["camera"])
            obs_frame.append(fi)
            obs_cam.append(c)
            obs_pts3d_list.append(o["led_pos"] if "led_pos" in o else led_points[int(o["led_id"])])
            obs_uv.append([float(o["u"]), float(o["v"])])
            cam_counts[c] += 1

    obs_frame_arr = np.asarray(obs_frame, dtype=np.int32)
    obs_cam_arr = np.asarray(obs_cam, dtype=np.int32)
    obs_pts3d = np.asarray(obs_pts3d_list, dtype=np.float64)
    obs_uv_arr = np.asarray(obs_uv, dtype=np.float64)

    # Parameter vector:
    # [cam1..3 rvec(3)+tvec(3) = 18] + [cx,cy for cam0..3 = 8 if refine_principal_point]
    # + [fx,fy for cam0..3 = 8 if refine_focal] + [frame poses = 6 * num_frames]
    nom_cam_rvecs = [rvec_from_rot(R) for R in nom_R]
    x0_parts: list[np.ndarray] = []
    for c in (1, 2, 3):
        x0_parts.append(nom_cam_rvecs[c])
        x0_parts.append(nom_t[c])
    pp_offset = 18
    if refine_principal_point:
        for c in range(4):
            x0_parts.append(np.array([nom_intr[c]["cx"], nom_intr[c]["cy"]], dtype=np.float64))
    focal_offset = pp_offset + (8 if refine_principal_point else 0)
    if refine_focal:
        for c in range(4):
            x0_parts.append(np.array([nom_intr[c]["fx"], nom_intr[c]["fy"]], dtype=np.float64))
    pose_offset = focal_offset + (8 if refine_focal else 0)
    for rvec, tvec in init_poses:
        x0_parts.append(rvec)
        x0_parts.append(tvec)
    x0 = np.concatenate(x0_parts)

    def unpack(x: np.ndarray):
        R_rc = [nom_R[0]]
        t_rc = [nom_t[0]]
        for idx, c in enumerate((1, 2, 3)):
            off = idx * 6
            R_rc.append(rodrigues(x[off : off + 3]))
            t_rc.append(x[off + 3 : off + 6])
        intr = [dict(ci) for ci in nom_intr]
        if refine_principal_point:
            for c in range(4):
                intr[c]["cx"] = float(x[pp_offset + 2 * c])
                intr[c]["cy"] = float(x[pp_offset + 2 * c + 1])
        if refine_focal:
            for c in range(4):
                intr[c]["fx"] = float(x[focal_offset + 2 * c])
                intr[c]["fy"] = float(x[focal_offset + 2 * c + 1])
        n_f = len(usable_frames)
        poses = x[pose_offset:].reshape(n_f, 6)
        return intr, R_rc, t_rc, poses

    def data_residuals(x: np.ndarray) -> np.ndarray:
        intr, R_rc, t_rc, poses = unpack(x)
        # Precompute per-frame controller transforms.
        n_f = len(usable_frames)
        R_rf = np.empty((n_f, 3, 3), dtype=np.float64)
        t_rf = poses[:, 3:6]
        for fi in range(n_f):
            R_rf[fi] = rodrigues(poses[fi, 0:3])

        # Transform LED points to rig space.
        pts_rig = np.einsum("nij,nj->ni", R_rf[obs_frame_arr], obs_pts3d) + t_rf[obs_frame_arr]

        res = np.empty_like(obs_uv_arr)
        for c in range(4):
            mask = obs_cam_arr == c
            if not np.any(mask):
                continue
            # T_cam_rig = inv(T_rig_cam)
            R_cr = R_rc[c].T
            pts_cam = (pts_rig[mask] - t_rc[c]) @ R_cr.T
            ci = intr[c]
            proj, _ = project_fisheye_equidistant4(pts_cam, ci["fx"], ci["fy"], ci["cx"], ci["cy"], ci["k"])
            res[mask] = proj - obs_uv_arr[mask]
        return res.reshape(-1)

    def full_residuals(x: np.ndarray) -> np.ndarray:
        r_data = data_residuals(x)
        # Gentle prior regularization toward nominal Sony PS VR2 geometry.
        priors = []
        for idx, c in enumerate((1, 2, 3)):
            off = idx * 6
            # ~3 deg rotation prior, ~5 mm translation prior (in pixel-equivalent units).
            priors.append((x[off : off + 3] - nom_cam_rvecs[c]) / 0.05)
            priors.append((x[off + 3 : off + 6] - nom_t[c]) / 0.005)
        if refine_principal_point:
            for c in range(4):
                priors.append(
                    (x[pp_offset + 2 * c : pp_offset + 2 * c + 2] - np.array([nom_intr[c]["cx"], nom_intr[c]["cy"]]))
                    / 15.0
                )
        if refine_focal:
            for c in range(4):
                priors.append(
                    (
                        x[focal_offset + 2 * c : focal_offset + 2 * c + 2]
                        - np.array([nom_intr[c]["fx"], nom_intr[c]["fy"]])
                    )
                    / 10.0
                )
        return np.concatenate([r_data, np.concatenate(priors)])

    init_err = data_residuals(x0).reshape(-1, 2)
    init_rms = float(np.sqrt(np.mean(np.sum(init_err * init_err, axis=1))))

    sol = least_squares(full_residuals, x0, method="trf", loss="huber", f_scale=2.0, max_nfev=120)
    final_err = data_residuals(sol.x).reshape(-1, 2)
    final_norms = np.linalg.norm(final_err, axis=1)
    final_rms = float(np.sqrt(np.mean(final_norms * final_norms)))
    final_p95 = float(np.percentile(final_norms, 95))

    per_cam_rms = {}
    for c in range(4):
        m = obs_cam_arr == c
        per_cam_rms[f"camera{c}"] = float(np.sqrt(np.mean(final_norms[m] ** 2))) if np.any(m) else None

    intr, R_rc, t_rc, _ = unpack(sol.x)
    out = copy.deepcopy(nominal_calib)
    out["format"] = FORMAT
    out["headset_serial"] = headset_serial or nominal_calib.get("headset_serial")
    all_covered = all(cnt >= 30 for cnt in cam_counts)
    out["runtime_usable"] = bool(all_covered and final_rms < 1.5 and final_p95 < 3.0)
    out["status"] = "self_calibrated_from_nominal_prior" if out["runtime_usable"] else "self_calibration_incomplete"

    for c_obj in out["cameras"]:
        c = int(c_obj["camera"])
        ci = intr[c]
        c_obj["calibration"]["intrinsics"].update(
            {"fx": ci["fx"], "fy": ci["fy"], "cx": ci["cx"], "cy": ci["cy"]}
        )
        T = np.eye(4, dtype=np.float64)
        T[:3, :3] = R_rc[c]
        T[:3, 3] = t_rc[c]
        c_obj["transform_to_rig_T_rig_camera_opencv"] = T.tolist()
        c_obj["pose_in_tracking_origin_xrt"] = xrt_pose_from_opencv_transform(T)

    report = {
        "usable_frames": len(usable_frames),
        "observations_per_camera": cam_counts,
        "initial_rms_px": init_rms,
        "final_rms_px": final_rms,
        "final_p95_px": final_p95,
        "per_camera_rms_px": per_cam_rms,
        "runtime_usable": out["runtime_usable"],
    }
    return out, report


def run_self_test() -> int:
    rng = np.random.default_rng(42)
    leds = default_sense_led_ring()

    # Build a realistic nominal 4-camera PS VR2 rig (front-L, front-R, side-L, side-R).
    def make_T(yaw_deg: float, pitch_deg: float, pos: tuple[float, float, float]) -> np.ndarray:
        Ry = rodrigues(np.array([0.0, math.radians(yaw_deg), 0.0]))
        Rx = rodrigues(np.array([math.radians(pitch_deg), 0.0, 0.0]))
        T = np.eye(4, dtype=np.float64)
        T[:3, :3] = Ry @ Rx
        T[:3, 3] = np.array(pos, dtype=np.float64)
        return T

    nom_Ts = [
        np.eye(4, dtype=np.float64),
        make_T(12.0, 0.0, (0.082, 0.0, 0.0)),
        make_T(-32.0, 4.0, (-0.065, 0.015, 0.030)),
        make_T(42.0, 4.0, (0.145, 0.015, 0.030)),
    ]
    nom_calib: dict[str, Any] = {
        "format": FORMAT,
        "headset_serial": "NOMINAL",
        "cameras": [],
    }
    for c in range(4):
        nom_calib["cameras"].append(
            {
                "camera": c,
                "calibration": {
                    "resolution": {"width": 512, "height": 508},
                    "model": "fisheye_equidistant4",
                    "intrinsics": {"fx": 240.0, "fy": 240.0, "cx": 256.0, "cy": 254.0},
                    "distortion": {"k1": -0.04, "k2": 0.008, "k3": -0.002, "k4": 0.0},
                },
                "transform_to_rig_T_rig_camera_opencv": nom_Ts[c].tolist(),
                "pose_in_tracking_origin_xrt": xrt_pose_from_opencv_transform(nom_Ts[c]),
            }
        )

    # Simulate a second headset with +/-2 deg rotation, +/-3 mm translation, and +/-7 px principal point shifts.
    true_calib = copy.deepcopy(nom_calib)
    for c in range(4):
        ci = true_calib["cameras"][c]["calibration"]["intrinsics"]
        ci["cx"] += float(rng.uniform(-7.0, 7.0))
        ci["cy"] += float(rng.uniform(-7.0, 7.0))
        if c > 0:
            T = np.asarray(true_calib["cameras"][c]["transform_to_rig_T_rig_camera_opencv"], dtype=np.float64)
            dR = rodrigues(rng.uniform(-math.radians(2.0), math.radians(2.0), size=3))
            dt = rng.uniform(-0.003, 0.003, size=3)
            T[:3, :3] = dR @ T[:3, :3]
            T[:3, 3] = T[:3, 3] + dt
            true_calib["cameras"][c]["transform_to_rig_T_rig_camera_opencv"] = T.tolist()

    true_intr, true_R, true_t = _extract_rig(true_calib)

    # Generate 36 controller wave poses spanning front and side camera overlap.
    frames = []
    for fi in range(36):
        x_pos = -0.35 + 0.75 * (fi / 35.0)
        y_pos = 0.12 * math.sin(fi * 0.7)
        z_pos = 0.42 + 0.22 * math.cos(fi * 0.5)
        R_rf = rodrigues(rng.uniform(-0.8, 0.8, size=3))
        t_rf = np.array([x_pos, y_pos, z_pos], dtype=np.float64)
        pts_rig = leds @ R_rf.T + t_rf
        obs = []
        for c in range(4):
            pts_cam = (pts_rig - true_t[c]) @ true_R[c]
            ci = true_intr[c]
            uv, valid = project_fisheye_equidistant4(pts_cam, ci["fx"], ci["fy"], ci["cx"], ci["cy"], ci["k"])
            for lid in range(len(leds)):
                u, v = uv[lid]
                if valid[lid] and 8.0 <= u <= 504.0 and 8.0 <= v <= 500.0:
                    obs.append(
                        {
                            "camera": c,
                            "led_id": lid,
                            "u": float(u + rng.normal(0.0, 0.35)),
                            "v": float(v + rng.normal(0.0, 0.35)),
                        }
                    )
        frames.append({"frame": fi, "observations": obs})

    recovered, report = self_calibrate(nom_calib, frames, leds, refine_principal_point=True, headset_serial="UNIT2")
    rec_intr, rec_R, rec_t = _extract_rig(recovered)

    max_rot_err_deg = 0.0
    max_trans_err_mm = 0.0
    max_pp_err_px = 0.0
    for c in range(4):
        max_pp_err_px = max(
            max_pp_err_px,
            math.hypot(rec_intr[c]["cx"] - true_intr[c]["cx"], rec_intr[c]["cy"] - true_intr[c]["cy"]),
        )
        if c > 0:
            dR = rec_R[c].T @ true_R[c]
            ang_deg = math.degrees(math.acos(np.clip((np.trace(dR) - 1.0) * 0.5, -1.0, 1.0)))
            t_mm = float(np.linalg.norm(rec_t[c] - true_t[c]) * 1000.0)
            max_rot_err_deg = max(max_rot_err_deg, ang_deg)
            max_trans_err_mm = max(max_trans_err_mm, t_mm)

    assert report["runtime_usable"], f"Expected runtime_usable=True, got {report}"
    assert report["initial_rms_px"] > 5.0
    assert report["final_rms_px"] < 0.7
    assert max_rot_err_deg < 0.25, f"Rotation error too high: {max_rot_err_deg:.3f} deg"
    assert max_trans_err_mm < 1.5, f"Translation error too high: {max_trans_err_mm:.2f} mm"
    assert max_pp_err_px < 2.0, f"Principal point error too high: {max_pp_err_px:.2f} px"

    print(
        json.dumps(
            {
                "self_test": "PASS",
                "initial_rms_px": round(report["initial_rms_px"], 3),
                "final_rms_px": round(report["final_rms_px"], 3),
                "max_rot_err_deg": round(max_rot_err_deg, 4),
                "max_trans_err_mm": round(max_trans_err_mm, 3),
                "max_pp_err_px": round(max_pp_err_px, 3),
                "observations_per_camera": report["observations_per_camera"],
            },
            indent=2,
        )
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Simulate calibrating a second PS VR2 headset")
    parser.add_argument("nominal_calibration", nargs="?", type=Path, help="Reference mode-4 calibration JSON")
    parser.add_argument("observations", nargs="?", type=Path, help="Multi-camera IF8 LED observation JSON/JSONL")
    parser.add_argument("--output", type=Path, default=None, help="Output refined calibration JSON")
    parser.add_argument("--headset-serial", type=str, default=None, help="Target headset serial")
    parser.add_argument("--fix-principal-point", action="store_true", help="Hold cx/cy fixed to nominal")
    parser.add_argument("--refine-focal", action="store_true", help="Also refine fx/fy with nominal prior")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()
    if args.nominal_calibration is None or args.observations is None:
        parser.error("Provide nominal_calibration and observations (or use --self-test)")

    nominal = json.loads(args.nominal_calibration.read_text())
    raw_text = args.observations.read_text().strip()
    if raw_text.startswith("["):
        frames = json.loads(raw_text)
    elif raw_text.startswith("{") and "\n" not in raw_text:
        frames = json.loads(raw_text).get("frames", [])
    else:
        frames = [json.loads(line) for line in raw_text.splitlines() if line.strip()]

    calibrated, report = self_calibrate(
        nominal,
        frames,
        default_sense_led_ring(),
        refine_principal_point=not args.fix_principal_point,
        refine_focal=args.refine_focal,
        headset_serial=args.headset_serial,
    )
    if args.output is not None:
        args.output.write_text(json.dumps(calibrated, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    return 0 if report["runtime_usable"] else 2


if __name__ == "__main__":
    raise SystemExit(main())
