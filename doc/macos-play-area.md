<!--
Copyright 2026, Nick Kennedy
SPDX-License-Identifier: BSL-1.0
-->

# PS VR2 play-area setup on macOS

The WSI display host can preview an editable floor outline over passthrough and
draw that outline above either a service-rendered or a client-hosted app. Enable
`PSVR2_CAMERA_STREAMS=1`, `XRT_MACOS_WSI_PASSTHROUGH=1`, and
`XRT_MACOS_PLAY_AREA=1` in the Monado service environment. The camera button
toggle is a separate setting. Reload the service before opening the editor.

1. Measure the floor with `monado-ctl --floor-eye-height <standing-eye-height>`
   or configure the [automatic floor calibration](macos-floor-calibration.md).
2. Choose **Draw Boundary** in Threshold XR's Play Area settings or run
   `monado-ctl --play-area setup`. The command keeps the connection open until
   confirmation or cancellation, including when there is no game running.
3. Aim the right Sense controller at the floor and use Trigger to add corners
   in order around the clear area. Circle undoes a corner, Cross confirms the
   closed outline, and Options cancels. Use the visible floor grid to check
   the floor height before confirming. The controller needs tracked position.
4. Review a saved outline using **Review Saved Boundary** or
   `monado-ctl --play-area review-live`. Commands `begin`, `review`, `mark`,
   `mark-head`, `undo`, `confirm`, `cancel` and `status` can also drive the
   editor from a separate client. Head marking projects the gaze direction to
   the floor and requires the user to look down.

Monado rejects crossing outlines and saves only a confirmed polygon, with
private permissions, in `play-area-v1.txt` in its user config directory.
A saved outline starts unconfirmed after service restart. Tracking loss or a
detected pose discontinuity suspends it. The warning appears when the tracked
head approaches within 0.5 m of the edge or leaves the polygon. Applications
can query conservative STAGE bounds when the STAGE centre is inside the
confirmed polygon and the calibrated floors agree. The rectangle may be
smaller than the polygon. The headset warning, tracking-loss behaviour and
Game Mode presentation still require physical acceptance testing.

The MoltenVK desktop check reopened an unconfirmed 0.8 m square, showed it
over passthrough, saved it with mode 0600, and reported a 0.49 m square for
STAGE. The in-process client check repeated the camera handoff and returned
to a hosted OpenXR app after confirmation.

## Check stereo alignment with the room

Use the [camera capture procedure](macos-psvr2-passthrough-calibration.md)
to save synchronized, uncropped mode-0x10 left and right images from several
views of a stationary, textured room. Include the edges of the overlapping
field of view. Score snapshots using the saved passthrough profile:

```sh
.venv/bin/python scripts/psvr2_room_validate.py \
  "$HOME/Library/Application Support/monado/psvr2/passthrough.json" \
  --pair left.png right.png --pair left2.png right2.png
```

The tool reports feature coverage and the signed median and 95th-percentile
absolute vertical stereo residual in rectified pixels. Low coverage reports
insufficient evidence. It evaluates the supplied geometry and leaves the
profile untouched. This first check does not measure metric scale, validate
camera-to-head alignment during motion, fit the Sense rig, or infer which
floor space is clear of obstacles.

On a synthetic stereo pair with matched fisheye projection, the 95th-percentile
vertical residual was 0.14 px with the generating profile and 8.18 px after
adding 0.025 radians of relative camera pitch.

The Antigravity video work estimated depth from individual images with
Depth Anything V2 and DA360. For a PS VR2 room scan, synchronized calibrated
stereo provides metric depth wherever the two outward-facing images overlap
and match reliably. Fuse high-confidence depth across headset poses to cover
more of the room. A monocular model could fill holes in a preview after
alignment to the measured depths. Treat inferred surfaces and unobserved
space as unknown when suggesting a play area.
[Depth Anything V2](https://depth-anything-v2.github.io/) ·
[DA360](https://arxiv.org/abs/2512.22819)

## Offline stereo room scan prototype

Once `scripts/psvr2_room_validate.py` confirms tight stereo alignment on
`passthrough.json`, you can record posed stereo keyframes from the service and
generate an unconfirmed play-area candidate offline:

1. Start `monado-service` with `PSVR2_CAMERA_STREAMS=1`,
   `XRT_MACOS_WSI_PASSTHROUGH=1`, `XRT_MACOS_PLAY_AREA=1`, and
   `XRT_MACOS_ROOM_SCAN_DIR=/path/to/new-scan`. Use a fresh directory name
   under an existing parent for each capture. The recorder creates it with
   private permissions.
2. Calibrate the floor and open `monado-ctl --play-area setup`. Slowly look
   around the room while standing in the clear area, then cancel the editor
   with Options. The service queues a stereo pair and its 6DoF head pose
   after a rotation of at least 10° or a translation of at least 15 cm at low
   angular speed. If the writer is busy, the compositor can drop a keyframe.
   Each manifest update publishes only completed image pairs.
3. Keep the same service running and generate a candidate:

```sh
.venv/bin/python scripts/psvr2_room_scan.py \
  "$HOME/Library/Application Support/monado/psvr2/passthrough.json" \
  /path/to/new-scan --stage-candidate \
  --out-debug-png /path/to/new-scan/clearance.png
```

4. Inspect `clearance.png`. Green indicates observed clearance through the
   required height, red indicates an obstacle, and dark grey is unknown.
   An outline is staged only when its whole interior fits the eroded clear
   region and a measured floor is available. Use `--floor-y` with a measured
   height in tracking-origin metres if the capture did not record one.
5. After the scanner succeeds, run `monado-ctl --play-area review-scan`.
   This previews the candidate over passthrough in the capture session.
   Cross saves it as the play area, and Options closes the preview and keeps
   the previous outline. If the service restarts or detects tracking loss
   after acquiring tracking, start a new scan before previewing.

You can verify the scanner without hardware using:

```sh
.venv/bin/python scripts/psvr2_room_scan.py --self-test
```

Pass `--auto-floor` to estimate `floor_y` from the lowest horizontal surface
cluster below the head, and `--out-mesh-obj /path/to/room.obj` to export a
triangulated surface mesh.

### Live room-mesh preview, IPC controls, and native Sense self-calibration

* **Zero-restart IPC control (`monado-ctl`):** Threshold XR and end users do
  not need to edit LaunchAgent plists, pre-calibrate the floor, or install a
  Python `.venv`:
  * Choose **Scan Room & Set Up** in Threshold XR or run
    `monado-ctl --room-scan setup`. Wear the headset during startup so it
    can acquire tracking. Scan slowly across the floor and around the walls
    from several positions. The preview draws stereo surface triangles that
    agree across views. A suggested outline appears when Monado has sufficient
    floor and clearance evidence.
  * A dashed amber grid marks the estimated floor while the scan is still
    looking for a reliable floor plane. A solid blue grid shows the floor
    used by the editor. If the grid is dashed or sits at the wrong height,
    rest the tracked right Sense controller on the floor and click its stick.
    This measures the floor and clears the draft corners. Use Trigger to draw
    a boundary if there is no suggestion, Cross to save, or Options to close.
    Circle clears a suggested outline so you can draw your own.
  * Setup holds its IPC connection open, including when the idle-exit timer
    is enabled. The service releases the editor when that connection closes.
    `--room-scan start|stop|status|stage` remains available for scripted use.
    Saving the boundary applies the confirmed floor directly to OpenXR STAGE.
  * `monado-ctl [--json] --sense-cal <start|stop|status|capture>`: starts/stops
    the privacy-safe LED centroid dump (`<config_dir>/psvr2/sense-cal-observations.jsonl`,
    mode `0600`, zero camera images) and reports live per-camera observation
    counts (`cam0..cam3`).
  * `monado-sense-calibrate` (installed into `<prefix>/bin/` alongside
    `monado-ctl`): native C++/Eigen/OpenCV 4-camera Sense self-calibrator that
    refines `head_from_cam1..3` extrinsics and `cx/cy` from a nominal PS VR2
    calibration and prints a machine-readable JSON report.
* **Scripted / dev tools:** `XRT_MACOS_ROOM_SCAN_LIVE=1` and
  `PSVR2_SENSE_CAL_DUMP=<path>` remain available for headless/dev runs;
  `scripts/psvr2_sense_self_calibrate.py --self-test` verifies the optimizer
  without a second headset, and `scripts/psvr2_scan_preview.py <target> --open`
  generates a local privacy review gallery (with `--drop` / `--export-redacted`)
  for room scans or a 4-camera dot-coverage plot for Sense dumps.
